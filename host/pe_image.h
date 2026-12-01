#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <span>
#include <vector>

namespace boxpcxs::host {

struct DeferredTls {
    uint32_t callbackArrayRva = 0;
    uint32_t firstCallbackRva = 0;
    size_t firstCallbackFileOffset = 0;
    size_t relocationFileOffset = 0;
};

struct PeImage {
    size_t ntOffset = 0;
    uint32_t entryRva = 0;
    uint32_t imageSize = 0;
    uint16_t sectionCount = 0;
    bool dll = false;
    bool relocatable = false;
    bool signedImage = false;
    bool managed = false;
    bool hasTls = false;
    bool hasImports = false;
    bool hasUnwind = false;
    uint64_t stackReserve = 0;
    DeferredTls deferredTls{};
};

// Read a file-backed PE without mapping executable pages or running code.
HRESULT InspectPe(std::span<const uint8_t> bytes, PeImage& image) noexcept;
HRESULT ReadPe(const std::filesystem::path& path, std::vector<uint8_t>& bytes,
               PeImage& image) noexcept;

// Prepare a disposable copy; defer the first TLS callback pointer until
// title-local TLS access is bound. Windows owns import binding, relocation,
// static TLS allocation and unwind registration.
// Signed, managed, fixed-address and non-native images are not converted.
HRESULT PrepareExecutable(std::vector<uint8_t>& bytes, PeImage& original) noexcept;
}
