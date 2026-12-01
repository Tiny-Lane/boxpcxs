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
        has(IMAGE_DIRECTORY_ENTRY_EXCEPTION)};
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
    // Do not run an EXE CRT entry as DllMain under the loader lock.
    nt.FileHeader.Characteristics |= IMAGE_FILE_DLL;
    nt.OptionalHeader.AddressOfEntryPoint = 0;
    nt.OptionalHeader.CheckSum = 0;
    std::memcpy(bytes.data() + original.ntOffset, &nt, sizeof(nt));
    return S_OK;
}
}
