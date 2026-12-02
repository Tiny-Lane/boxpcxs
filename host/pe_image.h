#pragma once
#include <windows.h>
#include <array>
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

// Single file-offset mutation required to transform a native EXE into its
// DLL-shaped hosted derivative without copying the entire image in memory.
struct PreparedPatch {
    size_t offset = 0;
    size_t size = 0;
    std::array<uint8_t, sizeof(IMAGE_NT_HEADERS64)> bytes{};
};

struct PreparedPlan {
    std::array<PreparedPatch, 3> patches{};
    size_t count = 0;
};

// RAII read-only memory-mapped PE file (zero heap copy for large titles).
class MappedPeFile {
public:
    MappedPeFile() noexcept = default;
    ~MappedPeFile() noexcept { Close(); }
    MappedPeFile(const MappedPeFile&) = delete;
    MappedPeFile& operator=(const MappedPeFile&) = delete;

    HRESULT Open(const std::filesystem::path& path) noexcept;
    void Close() noexcept;
    [[nodiscard]] std::span<const uint8_t> Bytes() const noexcept { return {view_, size_}; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    const uint8_t* view_ = nullptr;
    size_t size_ = 0;
};

// Read a file-backed PE without mapping executable pages or running code.
HRESULT InspectPe(std::span<const uint8_t> bytes, PeImage& image) noexcept;
HRESULT ReadPe(const std::filesystem::path& path, std::vector<uint8_t>& bytes,
               PeImage& image) noexcept;

// Compute the exact sorted, disjoint file mutations needed to prepare an EXE
// without allocating or mutating a full in-memory copy.
HRESULT PlanPreparedExecutable(std::span<const uint8_t> bytes, PeImage& original,
                               PreparedPlan& plan) noexcept;

// Verify byte-for-byte that 'prepared' is the exact checked derivative of
// 'original' without copying either image into heap vectors.
HRESULT ValidatePreparedExecutable(std::span<const uint8_t> original,
                                   std::span<const uint8_t> prepared,
                                   PeImage& outOriginal) noexcept;

// Prepare a disposable copy; defer the first TLS callback pointer until
// title-local TLS access is bound. Windows owns import binding, relocation,
// static TLS allocation and unwind registration.
// Signed, managed, fixed-address and non-native images are not converted.
HRESULT PrepareExecutable(std::vector<uint8_t>& bytes, PeImage& original) noexcept;
}
