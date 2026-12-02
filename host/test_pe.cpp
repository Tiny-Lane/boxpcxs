#include "pe_image.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

using namespace boxpcxs::host;
namespace {
unsigned failures = 0;
void Check(bool passed, const char* name)
{
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", name);
    failures += !passed;
}
template<class T>
T ReadAt(const std::vector<uint8_t>& bytes, size_t offset)
{
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}
template<class T>
void WriteAt(std::vector<uint8_t>& bytes, size_t offset, const T& value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 1;
    std::vector<uint8_t> source;
    PeImage info{};
    if (FAILED(ReadPe(argv[1], source, info))) return 2;
    Check(!info.dll && info.relocatable && info.entryRva && info.hasImports &&
          info.hasTls && info.hasUnwind, "native EXE PE directories");
    const auto nt = ReadAt<IMAGE_NT_HEADERS64>(source, info.ntOffset);
    const auto offset = info.ntOffset;
    const size_t sectionOffset = offset + sizeof(nt);
    auto prepared = source;
    PeImage original{}, converted{};
    Check(SUCCEEDED(PrepareExecutable(prepared, original)) &&
          SUCCEEDED(InspectPe(prepared, converted)) && converted.dll && !converted.entryRva &&
          original.entryRva == info.entryRva, "checked native EXE loader preparation");
    auto restored = prepared;
    WriteAt(restored, offset, nt);
    const auto& tls = original.deferredTls;
    if (tls.callbackArrayRva) {
        const uint64_t first = ReadAt<uint64_t>(source, tls.firstCallbackFileOffset);
        const uint16_t reloc = ReadAt<uint16_t>(source, tls.relocationFileOffset);
        Check(ReadAt<uint64_t>(prepared, tls.firstCallbackFileOffset) == 0 &&
              ReadAt<uint16_t>(prepared, tls.relocationFileOffset) == 0 &&
              first && (reloc >> 12) == IMAGE_REL_BASED_DIR64,
              "TLS callback deferred together with its relocation");
        WriteAt(restored, tls.firstCallbackFileOffset, first);
        WriteAt(restored, tls.relocationFileOffset, reloc);
    }
    Check(restored == source && prepared.size() == source.size(),
          "no changes outside PE loader fields and deferred TLS callback");
    {
        // Verify zero-copy ValidatePreparedExecutable against valid, tampered, and truncated images.
        MappedPeFile mapped;
        PeImage validated{};
        Check(SUCCEEDED(mapped.Open(argv[1])) &&
              mapped.Bytes().size() == source.size() &&
              SUCCEEDED(ValidatePreparedExecutable(mapped.Bytes(), prepared, validated)) &&
              validated.entryRva == info.entryRva,
              "zero-copy MappedPeFile + ValidatePreparedExecutable accepts valid derivative");
        auto tamperedUnmodified = prepared;
        tamperedUnmodified.back() ^= 0x01u;
        Check(FAILED(ValidatePreparedExecutable(mapped.Bytes(), tamperedUnmodified, validated)),
              "ValidatePreparedExecutable rejects tampering outside patched spans");
        auto tamperedHeader = prepared;
        tamperedHeader[info.ntOffset + offsetof(IMAGE_NT_HEADERS64, OptionalHeader.AddressOfEntryPoint)] ^= 0x01u;
        Check(FAILED(ValidatePreparedExecutable(mapped.Bytes(), tamperedHeader, validated)),
              "ValidatePreparedExecutable rejects tampering inside patched header");
        auto truncated = prepared;
        truncated.pop_back();
        Check(FAILED(ValidatePreparedExecutable(mapped.Bytes(), truncated, validated)),
              "ValidatePreparedExecutable rejects size mismatch");
    }
    const auto rejects = [&](std::vector<uint8_t> bytes, const char* label) {
        PeImage ignored{};
        Check(FAILED(InspectPe(bytes, ignored)), label);
    };
    rejects({0x4d, 0x5a}, "truncated DOS header");
    auto bytes = source;
    auto dos = ReadAt<IMAGE_DOS_HEADER>(bytes, 0);
    dos.e_lfanew = 0x7fffffff;
    WriteAt(bytes, 0, dos);
    rejects(bytes, "out-of-bounds NT header");
    auto changed = nt;
    changed.FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
    bytes = source; WriteAt(bytes, offset, changed);
    rejects(bytes, "non-x64 machine");
    changed = nt; changed.OptionalHeader.AddressOfEntryPoint = changed.OptionalHeader.SizeOfImage;
    bytes = source; WriteAt(bytes, offset, changed);
    rejects(bytes, "entry outside image");
    changed = nt; changed.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress =
        changed.OptionalHeader.SizeOfImage;
    bytes = source; WriteAt(bytes, offset, changed);
    rejects(bytes, "import directory outside image");
    auto first = ReadAt<IMAGE_SECTION_HEADER>(source, sectionOffset);
    auto section = first;
    section.PointerToRawData = 0xfffffff0;
    bytes = source; WriteAt(bytes, sectionOffset, section);
    rejects(bytes, "section raw data outside file");
    if (info.sectionCount > 1) {
        section = ReadAt<IMAGE_SECTION_HEADER>(source, sectionOffset + sizeof(section));
        section.VirtualAddress = first.VirtualAddress;
        bytes = source; WriteAt(bytes, sectionOffset + sizeof(section), section);
        rejects(bytes, "overlapping virtual sections");
    }
    changed = nt; changed.FileHeader.Characteristics |= IMAGE_FILE_RELOCS_STRIPPED;
    bytes = source; WriteAt(bytes, offset, changed);
    auto before = bytes;
    Check(FAILED(PrepareExecutable(bytes, original)) && bytes == before,
          "fixed-address executable rejected without mutation");
    changed = nt; changed.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY] =
        {static_cast<DWORD>(source.size() - 8), 8};
    bytes = source; WriteAt(bytes, offset, changed);
    before = bytes;
    Check(FAILED(PrepareExecutable(bytes, original)) && bytes == before,
          "signed-image marker rejected without mutation");
    changed = nt; changed.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR] =
        {first.VirtualAddress, 8};
    bytes = source; WriteAt(bytes, offset, changed);
    before = bytes;
    Check(FAILED(PrepareExecutable(bytes, original)) && bytes == before,
          "managed image rejected without mutation");
    before = prepared;
    Check(FAILED(PrepareExecutable(prepared, original)) && prepared == before,
          "already prepared DLL rejected without mutation");
    return failures ? 1 : 0;
}
