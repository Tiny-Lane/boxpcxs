#include "pe_image.h"
#include <cstring>
#include <algorithm>
#include <fstream>
#include <limits>
#include <new>

namespace boxpcxs::host {
namespace {
constexpr HRESULT BadImage = HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);

bool Fits(size_t offset, size_t length, size_t limit) noexcept
{
    return offset <= limit && length <= limit - offset;
}

template<class T>
bool Read(std::span<const uint8_t> bytes, size_t offset, T& value) noexcept
{
    if (!Fits(offset, sizeof(T), bytes.size())) return false;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return true;
}

// Convert a complete file-backed RVA span; no virtual zero-fill or raw
// bytes outside a section may serve as TLS metadata.
bool RvaOffset(std::span<const uint8_t> bytes, const IMAGE_NT_HEADERS64& nt,
               size_t ntOffset, uint32_t rva, size_t length, size_t& offset) noexcept
{
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER s{};
        if (!Read(bytes, ntOffset + sizeof(nt) + i * sizeof(s), s)) return false;
        if (rva < s.VirtualAddress) continue;
        const size_t delta = rva - s.VirtualAddress;
        if (!Fits(delta, length, s.SizeOfRawData)) continue;
        offset = size_t(s.PointerToRawData) + delta;
        return Fits(offset, length, bytes.size());
    }
    return false;
}

HRESULT LocateDeferredTls(std::span<const uint8_t> bytes, const IMAGE_NT_HEADERS64& nt,
                          size_t ntOffset, DeferredTls& plan) noexcept
{
    plan = {};
    const auto& opt = nt.OptionalHeader;
    if (opt.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_TLS) return S_OK;
    const auto tlsDir = opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!tlsDir.VirtualAddress) return S_OK;
    size_t tlsOffset{};
    IMAGE_TLS_DIRECTORY64 tls{};
    if (tlsDir.Size < sizeof(tls) ||
        !RvaOffset(bytes, nt, ntOffset, tlsDir.VirtualAddress, sizeof(tls), tlsOffset) ||
        !Read(bytes, tlsOffset, tls)) return BadImage;
    if (!tls.AddressOfCallBacks) return S_OK;
    const auto asRva = [&](uint64_t va, size_t count, uint32_t& out) {
        if (va < opt.ImageBase || va - opt.ImageBase > UINT32_MAX) return false;
        out = static_cast<uint32_t>(va - opt.ImageBase);
        return Fits(out, count, opt.SizeOfImage);
    };
    uint32_t arrayRva{};
    if (!asRva(tls.AddressOfCallBacks, sizeof(uint64_t), arrayRva)) return BadImage;
    size_t firstOffset{};
    uint64_t first{};
    if (!RvaOffset(bytes, nt, ntOffset, arrayRva, sizeof(first), firstOffset) ||
        !Read(bytes, firstOffset, first)) return BadImage;
    if (!first) return S_OK;
    uint32_t firstRva{};
    if (!asRva(first, 1, firstRva)) return BadImage;

    // An unterminated or non-image callback list is malformed. Require every
    // callback to point into executable image code before preparing a copy.
    for (uint64_t cursor = arrayRva;; cursor += sizeof(uint64_t)) {
        size_t fileOffset{};
        uint64_t callback{};
        if (cursor > UINT32_MAX ||
            !RvaOffset(bytes, nt, ntOffset, static_cast<uint32_t>(cursor), sizeof(callback), fileOffset) ||
            !Read(bytes, fileOffset, callback)) return BadImage;
        if (!callback) break;
        uint32_t callbackRva{};
        if (!asRva(callback, 1, callbackRva)) return BadImage;
        bool executable = false;
        for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
            IMAGE_SECTION_HEADER s{};
            if (!Read(bytes, ntOffset + sizeof(nt) + i * sizeof(s), s)) return BadImage;
            if ((s.Characteristics & IMAGE_SCN_MEM_EXECUTE) && callbackRva >= s.VirtualAddress &&
                callbackRva - s.VirtualAddress < s.SizeOfRawData) executable = true;
        }
        if (!executable) return BadImage;
    }

    // Only the first callback slot is suppressed. Preserve the remaining
    // relocated callbacks so the host can deliver native lifecycle notices
    // after binding. The mapped array stays terminated for Windows.
    const auto reloc = opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    size_t relocOffset{};
    if (!reloc.Size || !RvaOffset(bytes, nt, ntOffset, reloc.VirtualAddress, reloc.Size, relocOffset))
        return BadImage;
    bool found = false;
    size_t relocationOffset{};
    for (size_t pos = 0; pos < reloc.Size;) {
        IMAGE_BASE_RELOCATION block{};
        if (!Read(bytes, relocOffset + pos, block) ||
            block.SizeOfBlock < sizeof(block) || !Fits(pos, block.SizeOfBlock, reloc.Size) ||
            (block.SizeOfBlock - sizeof(block)) % sizeof(uint16_t)) return BadImage;
        for (size_t entry = sizeof(block); entry < block.SizeOfBlock; entry += sizeof(uint16_t)) {
            uint16_t value{};
            const size_t at = relocOffset + pos + entry;
            if (!Read(bytes, at, value)) return BadImage;
            if ((value >> 12) == IMAGE_REL_BASED_ABSOLUTE ||
                uint64_t(block.VirtualAddress) + (value & 0xfffu) != arrayRva) continue;
            if (found || (value >> 12) != IMAGE_REL_BASED_DIR64) return BadImage;
            found = true;
            relocationOffset = at;
        }
        pos += block.SizeOfBlock;
    }
    if (!found) return BadImage;
    plan = {arrayRva, firstRva, firstOffset, relocationOffset};
    return S_OK;
}
}

HRESULT InspectPe(std::span<const uint8_t> bytes, PeImage& image) noexcept
{
    image = {};
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!Read(bytes, 0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew < static_cast<LONG>(sizeof(dos))) return BadImage;
    const size_t offset = static_cast<size_t>(dos.e_lfanew);
    if (!Read(bytes, offset, nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt.FileHeader.SizeOfOptionalHeader != sizeof(IMAGE_OPTIONAL_HEADER64) ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        !(nt.FileHeader.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) ||
        !nt.FileHeader.NumberOfSections || nt.FileHeader.NumberOfSections > 96 ||
        nt.OptionalHeader.NumberOfRvaAndSizes > IMAGE_NUMBEROF_DIRECTORY_ENTRIES)
        return BadImage;
    const auto& opt = nt.OptionalHeader;
    const size_t sectionOffset = offset + sizeof(nt);
    const size_t sectionBytes = size_t(nt.FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (!opt.SizeOfImage || !opt.SectionAlignment || !opt.FileAlignment ||
        !Fits(sectionOffset, sectionBytes, opt.SizeOfHeaders) ||
        opt.SizeOfHeaders > bytes.size() || opt.SizeOfHeaders > opt.SizeOfImage)
        return BadImage;
    bool executableEntry = opt.AddressOfEntryPoint == 0;
    // PE permits up to 96 sections; fixed storage keeps inspection noexcept.
    IMAGE_SECTION_HEADER sections[96]{};
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        auto& section = sections[i];
        if (!Read(bytes, sectionOffset + i * sizeof(section), section)) return BadImage;
        const size_t extent = (std::max)(section.Misc.VirtualSize, section.SizeOfRawData);
        if (!Fits(section.VirtualAddress, extent, opt.SizeOfImage) ||
            (extent && section.VirtualAddress < opt.SizeOfHeaders) ||
            (section.SizeOfRawData && (!Fits(section.PointerToRawData, section.SizeOfRawData, bytes.size()) ||
             section.PointerToRawData < opt.SizeOfHeaders))) return BadImage;
        const auto overlaps = [](size_t a, size_t an, size_t b, size_t bn) {
            return an && bn && a < b + bn && b < a + an;
        };
        for (unsigned j = 0; j < i; ++j) {
            const auto& previous = sections[j];
            const size_t previousExtent = (std::max)(previous.Misc.VirtualSize, previous.SizeOfRawData);
            if (overlaps(section.VirtualAddress, extent, previous.VirtualAddress, previousExtent) ||
                overlaps(section.PointerToRawData, section.SizeOfRawData,
                         previous.PointerToRawData, previous.SizeOfRawData)) return BadImage;
        }
        if (opt.AddressOfEntryPoint >= section.VirtualAddress &&
            opt.AddressOfEntryPoint - section.VirtualAddress < section.SizeOfRawData &&
            (section.Characteristics & IMAGE_SCN_MEM_EXECUTE)) executableEntry = true;
    }
    if (!executableEntry) return BadImage;
    for (unsigned i = 0; i < opt.NumberOfRvaAndSizes; ++i) {
        const auto& dir = opt.DataDirectory[i];
        if (!dir.VirtualAddress && !dir.Size) continue;
        if (!dir.VirtualAddress || !dir.Size ||
            !Fits(dir.VirtualAddress, dir.Size,
                i == IMAGE_DIRECTORY_ENTRY_SECURITY ? bytes.size() : opt.SizeOfImage))
            return BadImage;
    }
    const auto has = [&](unsigned i) {
        return i < opt.NumberOfRvaAndSizes && opt.DataDirectory[i].Size != 0;
    };
    image = {offset, opt.AddressOfEntryPoint, opt.SizeOfImage,
        nt.FileHeader.NumberOfSections,
        bool(nt.FileHeader.Characteristics & IMAGE_FILE_DLL),
        !(nt.FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED) &&
            has(IMAGE_DIRECTORY_ENTRY_BASERELOC),
        has(IMAGE_DIRECTORY_ENTRY_SECURITY), has(IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR),
        has(IMAGE_DIRECTORY_ENTRY_TLS), has(IMAGE_DIRECTORY_ENTRY_IMPORT),
        has(IMAGE_DIRECTORY_ENTRY_EXCEPTION), opt.SizeOfStackReserve};
    return S_OK;
}

HRESULT ReadPe(const std::filesystem::path& path, std::vector<uint8_t>& bytes,
               PeImage& image) noexcept
try
{
    bytes.clear();
    image = {};
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    const auto size = file.tellg();
    if (size <= 0 || static_cast<uint64_t>(size) > (std::numeric_limits<uint32_t>::max)())
        return BadImage;
    bytes.resize(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return E_FAIL;
    return InspectPe(bytes, image);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

HRESULT PrepareExecutable(std::vector<uint8_t>& bytes, PeImage& original) noexcept
{
    HRESULT hr = InspectPe(bytes, original);
    if (FAILED(hr)) return hr;
    IMAGE_NT_HEADERS64 nt{};
    if (!Read(bytes, original.ntOffset, nt)) return BadImage;
    if (original.dll || !original.entryRva || !original.relocatable ||
        original.signedImage || original.managed ||
        (nt.OptionalHeader.Subsystem != IMAGE_SUBSYSTEM_WINDOWS_CUI &&
         nt.OptionalHeader.Subsystem != IMAGE_SUBSYSTEM_WINDOWS_GUI) ||
        (nt.OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    // Locate and validate the complete callback/relocation metadata before
    // making any changes. A failure never leaves a partially prepared file.
    if (FAILED(hr = LocateDeferredTls(bytes, nt, original.ntOffset, original.deferredTls))) return hr;
    if (original.deferredTls.callbackArrayRva) {
        const uint64_t endOfCallbacks = 0;
        const uint16_t absoluteRelocation = 0;
        std::memcpy(bytes.data() + original.deferredTls.firstCallbackFileOffset,
                    &endOfCallbacks, sizeof(endOfCallbacks));
        std::memcpy(bytes.data() + original.deferredTls.relocationFileOffset,
                    &absoluteRelocation, sizeof(absoluteRelocation));
    }
    // Do not run an EXE CRT entry as DllMain under the loader lock.
    nt.FileHeader.Characteristics |= IMAGE_FILE_DLL;
    nt.OptionalHeader.AddressOfEntryPoint = 0;
    nt.OptionalHeader.CheckSum = 0;
    std::memcpy(bytes.data() + original.ntOffset, &nt, sizeof(nt));
    return S_OK;
}
}
