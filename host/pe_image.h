#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <span>
#include <vector>

namespace boxpcxs::host {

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
};

// Read a file-backed PE without mapping executable pages or running code.
HRESULT InspectPe(std::span<const uint8_t> bytes, PeImage& image) noexcept;
HRESULT ReadPe(const std::filesystem::path& path, std::vector<uint8_t>& bytes,
               PeImage& image) noexcept;

// Prepare only the loader-facing header fields on a disposable copy.
// Windows remains responsible for imports, relocations, TLS and unwind.
// Signed, managed, fixed-address and non-native images are not converted.
HRESULT PrepareExecutable(std::vector<uint8_t>& bytes, PeImage& original) noexcept;
}
