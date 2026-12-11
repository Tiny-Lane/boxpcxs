#include "xcrdapi_internal.h"
#include "xcrdapi_bcpack_cache.h"
#include "../debug_trace.h"

#include "libdeflate.h"
#include "scarlett_bcpack_decoder.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>

namespace xcrdapi_internal {
namespace {

// Map Xbox DirectStorage DSTORAGE_BCPACK_MODE to Scarlett RDS5 BCPack codec ID.
bool MapBcPackModeToScarlettCodec(DSTORAGE_BCPACK_MODE mode, uint8_t& outRawCodec) noexcept {
    switch (mode) {
    case DSTORAGE_BCPACK_MODE_BC1:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc1);  return true;
    case DSTORAGE_BCPACK_MODE_BC2:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc2);  return true;
    case DSTORAGE_BCPACK_MODE_BC3:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc3);  return true;
    case DSTORAGE_BCPACK_MODE_BC4:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc4);  return true;
    case DSTORAGE_BCPACK_MODE_BC5:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc5);  return true;
    case DSTORAGE_BCPACK_MODE_BC6H: outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc6H); return true;
    case DSTORAGE_BCPACK_MODE_BC7:  outRawCodec = static_cast<uint8_t>(pc_compat::BcPackCodecId::Bc7);  return true;
    default:                        outRawCodec = 0u; return false;
    }
}

struct BcPackCodecStats {
    std::atomic<uint64_t> decodedChunks{0u};
    std::atomic<uint64_t> fallbackChunks{0u};
    std::atomic<uint64_t> failedChunks{0u};
    std::atomic<uint64_t> decodedBytes{0u};
    std::atomic<uint64_t> elapsedUs{0u};
};

BcPackCodecStats g_bcpackStats[8]{};
std::atomic<uint64_t> g_bcpackDecodeTraceCounter{0u};
std::atomic<uint64_t> g_bcpackFallbackTraceCounter{0u};

uint64_t GetQpcFrequency() noexcept {
    static const uint64_t s_freq = []() noexcept {
        LARGE_INTEGER f{};
        return (QueryPerformanceFrequency(&f) && f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    return s_freq;
}

bool IsBcPackDecodeEnabled() noexcept {
    static const bool s_bcpackDecodeEnabled = []() noexcept {
        const DWORD lastError = GetLastError();
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", buf, ARRAYSIZE(buf));
        SetLastError(lastError);
        // Default ON (=1); explicitly setting "0" disables real decode for A/B placeholder comparison.
        return !(len == 1u && buf[0] == L'0');
    }();
    return s_bcpackDecodeEnabled;
}

// Local SDK backend: the official library is never shipped or linked into
// the compatibility DLL. Use the installed reference for unverified codecs
// unless explicitly overridden by the developer.
using SdkBcPackDecompress = HRESULT (__cdecl*)(size_t, void*, size_t, const void*, size_t);

bool IsBcPackSdkRequested(DSTORAGE_BCPACK_MODE mode) noexcept {
    // Unset or invalid = native decoder for every codec. The native decoder
    // matched the SDK byte-for-byte on the full archived corpus (including
    // BC6H/BC7) and measured faster in queue replay, so it is the default.
    // 0 = native-only, 1 = reference-only, 2 = legacy automatic (BC6H/BC7 via
    // the SDK, other codecs native), retained for A/B replay and SDK cache
    // population.
    static const int policy = []() noexcept {
        wchar_t flag[8]{};
        if (GetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_SDK", flag, ARRAYSIZE(flag)) == 1u) {
            if (flag[0] == L'0') return 0;
            if (flag[0] == L'1') return 1;
            if (flag[0] == L'2') return 2;
        }
        return -1;
    }();
    if (policy == 0 || policy == 1) return policy == 1;
    if (policy == 2) return mode == DSTORAGE_BCPACK_MODE_BC6H || mode == DSTORAGE_BCPACK_MODE_BC7;
    return false;
}

SdkBcPackDecompress GetSdkBcPackDecompress() noexcept {
    static const auto fn = []() noexcept -> SdkBcPackDecompress {
        wchar_t path[32768]{};
        const DWORD n = GetEnvironmentVariableW(L"GameDKXboxLatest", path, ARRAYSIZE(path));
        constexpr wchar_t suffix[] = L"\\xbox\\bin\\devpctools\\gen9\\BCPack.dll";
        if (!n || n >= ARRAYSIZE(path) || n + ARRAYSIZE(suffix) > ARRAYSIZE(path)) return nullptr;
        DWORD end = n;
        while (end && (path[end-1] == L'\\' || path[end-1] == L'/')) --end;
        if (!end || (path[1] != L':' && !(path[0] == L'\\' && path[1] == L'\\'))) return nullptr;
        std::memcpy(path + end, suffix, sizeof(suffix));
        HMODULE module = LoadLibraryExW(path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module) return nullptr;
        const auto proc = GetProcAddress(module, "BCPackDecompress");
        HMODULE pinned = nullptr;
        if (!proc || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                         reinterpret_cast<LPCWSTR>(proc), &pinned)) {
            FreeLibrary(module);
            return nullptr;
        }
        FreeLibrary(module);
        return reinterpret_cast<SdkBcPackDecompress>(proc);
    }();
    return fn;
}

// The SDK does not promise concurrent calls; serialize only the SDK path.
SRWLOCK g_sdkBcPackLock = SRWLOCK_INIT;

bool IsBcPackNeutralOkEnabled() noexcept {
    static const bool s_bcpackNeutralOk = []() noexcept {
        wchar_t buf[8]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", buf, 8) == 1 && buf[0] == L'1';
    }();
    return s_bcpackNeutralOk;
}

bool IsBcPackPlaceholderWhite() noexcept {
    static const bool s_bcpackPlaceholderWhite = []() noexcept {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", buf, ARRAYSIZE(buf));
        return len > 0u && len < ARRAYSIZE(buf) && _wcsicmp(buf, L"white") == 0;
    }();
    return s_bcpackPlaceholderWhite;
}

// Fill outBuf with valid solid-black or solid-white BC blocks for the given mode.
// Every 8B/16B block is identical, so output is invariant under RDNA2 4KB/64KB block tiling.
// BC5 normal maps always emit flat tangent-space normal (0.5, 0.5 -> (0, 0, 1)) regardless of color.
bool FillBcPackPlaceholderBlocks(DSTORAGE_BCPACK_MODE mode, bool white, uint8_t* dst, size_t totalBytes) noexcept {
    // 8-byte BC block patterns (little-endian byte order)
    static constexpr uint8_t kBc1Black[8] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc1White[8] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc4Black[8] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc4White[8] = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};

    // 16-byte BC block patterns (little-endian byte order)
    // BC3: opaque BC4 alpha (0xFF, 0xFF, idx=0) + BC1 color
    static constexpr uint8_t kBc3Black[16] = {
        0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static constexpr uint8_t kBc3White[16] = {
        0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u
    };
    // BC5: flat tangent normal (R=0x80, G=0x80 -> nx=0, ny=0, nz=1) regardless of black/white
    static constexpr uint8_t kBc5FlatNormal[16] = {
        0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    // BC6H Mode 10 (5-bit mode=0x03, 1-subset untransformed 10-bit endpoints, 0 indices):
    //   black: endpoints=0 -> UF16/SF16 0x0000 (0.0)
    //   white: endpoints=495 (0x1EF) -> UF16 unq=31712 -> FinishUnquantize=(31712*31)>>6 = 0x3C00 (1.0)
    static constexpr uint8_t kBc6hBlack[16] = {
        0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static constexpr uint8_t kBc6hWhite[16] = {
        0xE3u, 0xBDu, 0xF7u, 0xDEu, 0x7Bu, 0xEFu, 0xBDu, 0xF7u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    // BC7 Mode 6 (7-bit mode=0x40, 1-subset 7-bit RGBA endpoints + 1 p-bit each, 0 indices):
    //   black: R=G=B=0, A=127, P0=P1=1 -> RGB=(1,1,1), A=255 (exact opaque alpha=1.0, valid Mode 6)
    //   white: R=G=B=127, A=127, P0=P1=1 -> RGB=(255,255,255), A=255 (exact opaque white)
    static constexpr uint8_t kBc7Black[16] = {
        0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFEu, 0xFFu,
        0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static constexpr uint8_t kBc7White[16] = {
        0xC0u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };

    // BC2: opaque explicit 4-bit alpha (0xFF..0xFF) + BC1 color
    static constexpr uint8_t kBc2Black[16] = {
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static constexpr uint8_t kBc2White[16] = {
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u
    };

    const uint8_t* block = nullptr;
    size_t blockBytes = 0u;
    switch (mode) {
    case DSTORAGE_BCPACK_MODE_BC1:  block = white ? kBc1White : kBc1Black; blockBytes = 8u;  break;
    case DSTORAGE_BCPACK_MODE_BC2:  block = white ? kBc2White : kBc2Black; blockBytes = 16u; break;
    case DSTORAGE_BCPACK_MODE_BC3:  block = white ? kBc3White : kBc3Black; blockBytes = 16u; break;
    case DSTORAGE_BCPACK_MODE_BC4:  block = white ? kBc4White : kBc4Black; blockBytes = 8u;  break;
    case DSTORAGE_BCPACK_MODE_BC5:  block = kBc5FlatNormal;                blockBytes = 16u; break;
    case DSTORAGE_BCPACK_MODE_BC6H: block = white ? kBc6hWhite : kBc6hBlack; blockBytes = 16u; break;
    case DSTORAGE_BCPACK_MODE_BC7:  block = white ? kBc7White : kBc7Black; blockBytes = 16u; break;
    default: return false;
    }

    if (!dst || (totalBytes % blockBytes) != 0u) {
        return false;
    }
    if (blockBytes == 8u) {
        uint64_t pat = 0ull;
        std::memcpy(&pat, block, 8u);
        for (size_t off = 0u; off < totalBytes; off += 8u) {
            std::memcpy(dst + off, &pat, 8u);
        }
    } else {
        uint64_t lo = 0ull;
        uint64_t hi = 0ull;
        std::memcpy(&lo, block, 8u);
        std::memcpy(&hi, block + 8u, 8u);
        for (size_t off = 0u; off < totalBytes; off += 16u) {
            std::memcpy(dst + off, &lo, 8u);
            std::memcpy(dst + off + 8u, &hi, 8u);
        }
    }
    return true;
}

template<class Byte>
Byte* ResolveContiguousGuestSpan(const XMemPhysicalBridge& bridge, Byte* ptr, size_t bytes) noexcept {
    const auto va = reinterpret_cast<UINT64>(ptr);
    if (!va || bytes > UINTPTR_MAX - va) return nullptr;
    if (!bridge.queryUmaRange) return ptr;

    UINT64 cpu = va;
    const DWORD state = bridge.queryUmaRange(va, bytes, &cpu);
    if (state == MEM_COMMIT) return reinterpret_cast<Byte*>(cpu);
    // Unmanaged addresses keep native Win32 validation for I/O and guarded copies.
    return state == 0 ? ptr : nullptr;
}

template<class Byte, class Transfer>
bool TransferGuestSpan(const XMemPhysicalBridge& bridge, Byte* ptr, size_t bytes,
                       Transfer transfer) noexcept {
    const auto begin = reinterpret_cast<UINT64>(ptr);
    if (!begin || bytes > UINTPTR_MAX - begin) return false;
    if (auto* direct = ResolveContiguousGuestSpan(bridge, ptr, bytes)) {
        return transfer(direct, 0u, bytes);
    }

    // The fast map uses 64 KiB pages. Slow pools can split those pages into
    // 4 KiB direct and alias spans, so probe that granularity only when needed.
    constexpr UINT64 kFastPage = 64ull * 1024ull;
    constexpr UINT64 kSlowPage = 4ull * 1024ull;
    const UINT64 end = begin + bytes;
    for (UINT64 va = begin; va < end;) {
        const size_t chunk = static_cast<size_t>((std::min)(end - va, kFastPage - va % kFastPage));
        auto* addr = reinterpret_cast<Byte*>(va);
        if (auto* direct = ResolveContiguousGuestSpan(bridge, addr, chunk)) {
            if (!transfer(direct, static_cast<size_t>(va - begin), chunk)) return false;
            va += chunk;
            continue;
        }
        if (chunk <= kSlowPage - va % kSlowPage) return false;
        const UINT64 chunkEnd = va + chunk;
        while (va < chunkEnd) {
            const size_t sub = static_cast<size_t>((std::min)(chunkEnd - va, kSlowPage - va % kSlowPage));
            auto* cpu = ResolveContiguousGuestSpan(bridge, reinterpret_cast<Byte*>(va), sub);
            if (!cpu || !transfer(cpu, static_cast<size_t>(va - begin), sub)) return false;
            va += sub;
        }
    }
    return true;
}

bool IsReadFileBufferAccessError(HRESULT hr) noexcept {
    return hr == HRESULT_FROM_WIN32(ERROR_NOACCESS) ||
           hr == HRESULT_FROM_WIN32(ERROR_INVALID_USER_BUFFER) ||
           hr == HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY) ||
           hr == E_DSTORAGE_ACCESS_VIOLATION;
}

inline std::atomic<size_t> g_totalRetainedRawScratchBytes{0u};

struct RawScratchBuf {
    // Preserve scratch reuse for a full 4 MiB cache hit read with its header.
    static constexpr size_t kMaxRetainedBytes = 4u * 1024u * 1024u + BcPackDiskCache::kDataHeaderBytes;
    static constexpr size_t kMaxGlobalRetainedBytes = 8u * kMaxRetainedBytes;
    std::unique_ptr<uint8_t[]> ptr;
    size_t cap = 0u;

    ~RawScratchBuf() noexcept {
        if (cap != 0u) {
            g_totalRetainedRawScratchBytes.fetch_sub(cap, std::memory_order_relaxed);
            cap = 0u;
        }
    }

    uint8_t* Ensure(size_t needed) noexcept {
        if (needed == 0u) {
            return ptr.get();
        }
        if (needed <= cap) {
            return ptr.get();
        }
        const size_t capacity = (needed <= kMaxRetainedBytes)
            ? (std::min)(kMaxRetainedBytes, (std::max)(needed, cap + cap / 2u))
            : needed;
        std::unique_ptr<uint8_t[]> next(new (std::nothrow) uint8_t[capacity]);
        if (!next) {
            return nullptr;
        }
        if (cap != 0u) {
            g_totalRetainedRawScratchBytes.fetch_sub(cap, std::memory_order_relaxed);
        }
        g_totalRetainedRawScratchBytes.fetch_add(capacity, std::memory_order_relaxed);
        ptr = std::move(next);
        cap = capacity;
        return ptr.get();
    }

    void TrimAfterRequest() noexcept {
        if (cap == 0u) {
            return;
        }
        const bool overGlobal =
            g_totalRetainedRawScratchBytes.load(std::memory_order_relaxed) > kMaxGlobalRetainedBytes;
        if (cap > kMaxRetainedBytes || overGlobal) {
            g_totalRetainedRawScratchBytes.fetch_sub(cap, std::memory_order_relaxed);
            ptr.reset();
            cap = 0u;
        }
    }
};

struct RawScratchPair {
    RawScratchBuf stage;
    RawScratchBuf mid;
    RawScratchBuf out;
};

RawScratchPair& GetThreadLocalRawScratch() noexcept {
    thread_local RawScratchPair s_raw;
    return s_raw;
}

// Thread-local reusable libdeflate decompressor (allocated once per worker thread,
// freed on thread exit; zero per-request allocation and 100% lock-free across workers).
struct ThreadLocalZlibDecompressor {
    libdeflate_decompressor* handle = nullptr;
    ThreadLocalZlibDecompressor() noexcept : handle(libdeflate_alloc_decompressor()) {}
    ~ThreadLocalZlibDecompressor() {
        if (handle) {
            libdeflate_free_decompressor(handle);
            handle = nullptr;
        }
    }
    ThreadLocalZlibDecompressor(const ThreadLocalZlibDecompressor&) = delete;
    ThreadLocalZlibDecompressor& operator=(const ThreadLocalZlibDecompressor&) = delete;
};

libdeflate_decompressor* GetThreadLocalLibdeflate() noexcept {
    thread_local ThreadLocalZlibDecompressor s_decomp;
    return s_decomp.handle;
}

// Single-pass exact-size RFC 1950 Zlib decompression directly into raw caller buffer
// (no std::vector zero-fill, no 4x-cap retry double-decompression).
HRESULT DecompressZlibStrictRaw(
    const uint8_t* src,
    size_t srcLen,
    UINT32 expectedOutSize,
    uint8_t* dst) noexcept {
    if (!src || srcLen < 2u) {
        return E_DSTORAGE_ZLIB_BAD_HEADER;
    }
    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u ||
        (cmf >> 4u) > 7u ||
        (((static_cast<UINT32>(cmf) << 8u) | static_cast<UINT32>(flg)) % 31u) != 0u ||
        (flg & 0x20u) != 0u) {
        return E_DSTORAGE_ZLIB_BAD_HEADER;
    }
    libdeflate_decompressor* decomp = GetThreadLocalLibdeflate();
    if (!decomp) {
        return E_OUTOFMEMORY;
    }
    uint8_t dummy = 0u;
    void* outPtr = (expectedOutSize > 0u) ? static_cast<void*>(dst) : static_cast<void*>(&dummy);
    if (expectedOutSize > 0u && !dst) {
        return E_INVALIDARG;
    }
    size_t actualIn = 0u;
    size_t actualOut = 0u;
    const enum libdeflate_result res = libdeflate_zlib_decompress_ex(
        decomp,
        src,
        srcLen,
        outPtr,
        static_cast<size_t>(expectedOutSize),
        &actualIn,
        &actualOut);
    if (res != LIBDEFLATE_SUCCESS || actualOut != static_cast<size_t>(expectedOutSize)) {
        return E_DSTORAGE_ZLIB_BAD_DATA;
    }
    return S_OK;
}

bool TryDecompressZlibRawSEH(
    const uint8_t* src,
    size_t srcLen,
    UINT32 expectedOutSize,
    uint8_t* dst,
    HRESULT* outHr,
    DWORD* outExceptionCode) noexcept {
    __try {
        *outHr = DecompressZlibStrictRaw(src, srcLen, expectedOutSize, dst);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        if (outExceptionCode) {
            *outExceptionCode = GetExceptionCode();
        }
        *outHr = E_DSTORAGE_ACCESS_VIOLATION;
        return false;
    }
}

bool TryDecodeBcPackIntoSEH(
    const uint8_t* src,
    size_t srcLen,
    uint8_t rawCodec,
    uint8_t* dst,
    size_t dstSize,
    bool* outTouchedDst,
    DWORD* outExceptionCode,
    SdkBcPackDecompress sdk = nullptr) noexcept {
    __try {
        if (sdk) {
            if (!pc_compat::ValidateScarlettBcPackHeader(src, srcLen, rawCodec, static_cast<uint32_t>(dstSize)) || !dst)
                return false;
            *outTouchedDst = true;
            HRESULT hr = E_FAIL;
            AcquireSRWLockExclusive(&g_sdkBcPackLock);
            __try {
                hr = sdk(rawCodec / 4u, dst, dstSize, src, srcLen);
            } __finally {
                ReleaseSRWLockExclusive(&g_sdkBcPackLock);
            }
            if (hr != S_OK) std::memset(dst, 0, dstSize);
            return hr == S_OK;
        }
        return pc_compat::DecodeScarlettBcPackChunkInto(src, srcLen, rawCodec, dst, dstSize, nullptr, outTouchedDst);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        if (outExceptionCode) {
            *outExceptionCode = GetExceptionCode();
        }
        return false;
    }
}

bool ValidateBcPackHeaderSEH(
    const uint8_t* src, size_t size, uint8_t codec, UINT32 outputSize, bool& fault) noexcept {
    __try {
        return pc_compat::ValidateScarlettBcPackHeader(src, size, codec, outputSize);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        fault = true;
        return false;
    }
}

void ClearBcPackOutputSEH(uint8_t* dst, size_t size) noexcept {
    __try {
        std::memset(dst, 0, size);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
    }
}

bool TryFillBcPackPlaceholderSEH(
    DSTORAGE_BCPACK_MODE mode,
    bool white,
    uint8_t* dst,
    size_t totalBytes,
    DWORD* outExceptionCode) noexcept {
    __try {
        return FillBcPackPlaceholderBlocks(mode, white, dst, totalBytes);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        if (outExceptionCode) {
            *outExceptionCode = GetExceptionCode();
        }
        return false;
    }
}

HRESULT EmitBcPackPlaceholderOutputInto(
    DSTORAGE_BCPACK_MODE mode,
    uint8_t* dst,
    UINT32 expectedOutSize,
    bool* outAccessViolation) noexcept {
    if (outAccessViolation) {
        *outAccessViolation = false;
    }
    const bool white = IsBcPackPlaceholderWhite();
    DWORD excCode = 0u;
    if (!TryFillBcPackPlaceholderSEH(mode, white, dst, static_cast<size_t>(expectedOutSize), &excCode)) {
        if (excCode != 0u) {
            if (outAccessViolation) {
                *outAccessViolation = true;
            }
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        return E_DSTORAGE_BCPACK_BAD_HEADER;
    }
    static std::atomic<UINT64> s_neutralCount{0};
    const UINT64 idx = s_neutralCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
        pc_compat::Trace("[pc_compat][xcrdapi] bcpack_neutral_ok #%llu mode=%u color=%s bytes=0x%X",
                         static_cast<unsigned long long>(idx),
                         static_cast<unsigned>(mode),
                         (mode == DSTORAGE_BCPACK_MODE_BC5) ? "flat_normal" : (white ? "white" : "black"),
                         expectedOutSize);
    }
    return S_OK;
}

HRESULT DecompressBcPackStrictInto(
    const uint8_t* src,
    size_t srcLen,
    DSTORAGE_BCPACK_MODE mode,
    uint8_t* dst,
    UINT32 expectedOutSize,
    std::string& outDiag,
    bool* outWasRealDecode,
    uint64_t* outElapsedUs,
    bool* outAccessViolation) {
    outDiag.clear();
    if (outWasRealDecode) {
        *outWasRealDecode = false;
    }
    if (outElapsedUs) {
        *outElapsedUs = 0ULL;
    }
    if (outAccessViolation) {
        *outAccessViolation = false;
    }

    const UINT64 rawMode = static_cast<UINT64>(mode);
    if (rawMode > static_cast<UINT64>(DSTORAGE_BCPACK_MODE_BC7)) {
        outDiag = "BcpackMode enum value out of range";
        return E_DSTORAGE_INVALID_BCPACK_MODE;
    }

    uint8_t rawCodec = 0u;
    if (!MapBcPackModeToScarlettCodec(mode, rawCodec)) {
        outDiag = "Unsupported BcpackMode";
        return E_DSTORAGE_INVALID_BCPACK_MODE;
    }

    const size_t modeIdx = static_cast<size_t>(rawMode);
    BcPackCodecStats& codecStats = g_bcpackStats[modeIdx];
    const bool decodeEnabled = IsBcPackDecodeEnabled() && pc_compat::CanDecodeBcPackCodec(rawCodec);

    const auto emitNeutral = [&]() {
        const HRESULT result = EmitBcPackPlaceholderOutputInto(mode, dst, expectedOutSize, outAccessViolation);
        if (SUCCEEDED(result)) codecStats.fallbackChunks.fetch_add(1u, std::memory_order_relaxed);
        return result;
    };
    bool headerFault = false;
    if (!decodeEnabled) {
        const bool headerOk = ValidateBcPackHeaderSEH(src, srcLen, rawCodec, expectedOutSize, headerFault);
        if (headerFault) {
            *outAccessViolation = true;
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        if (!headerOk) {
            outDiag = "Invalid Scarlett BCPack chunk header";
            return E_DSTORAGE_BCPACK_BAD_HEADER;
        }
        if (IsBcPackNeutralOkEnabled()) {
            return emitNeutral();
        }
        outDiag = "Scarlett BCPack hardware codec unsupported";
        return E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC;
    }

    const bool sdkRequested = IsBcPackSdkRequested(mode);
    const auto sdk = sdkRequested ? GetSdkBcPackDecompress() : nullptr;
    if (sdkRequested && !sdk) {
        const bool headerOk = ValidateBcPackHeaderSEH(src, srcLen, rawCodec, expectedOutSize, headerFault);
        if (headerFault) {
            if (outAccessViolation) *outAccessViolation = true;
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        outDiag = headerOk ? "Required local GDKX BCPack backend is unavailable"
                           : "Invalid Scarlett BCPack chunk header";
        return headerOk ? E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC : E_DSTORAGE_BCPACK_BAD_HEADER;
    }
    LARGE_INTEGER qpcStart{};
    LARGE_INTEGER qpcEnd{};
    QueryPerformanceCounter(&qpcStart);

    bool touchedDst = false;
    DWORD excCode = 0u;
    const bool decoded = TryDecodeBcPackIntoSEH(
        src,
        srcLen,
        rawCodec,
        dst,
        static_cast<size_t>(expectedOutSize),
        &touchedDst,
        &excCode,
        sdk);

    QueryPerformanceCounter(&qpcEnd);
    const uint64_t ticks = (qpcEnd.QuadPart > qpcStart.QuadPart)
        ? static_cast<uint64_t>(qpcEnd.QuadPart - qpcStart.QuadPart)
        : 0ULL;
    const uint64_t elapsedUs = (ticks * 1000000ULL) / GetQpcFrequency();
    if (outElapsedUs) {
        *outElapsedUs = elapsedUs;
    }

    if (excCode != 0u) {
        if (touchedDst) ClearBcPackOutputSEH(dst, expectedOutSize);
        if (outAccessViolation) {
            *outAccessViolation = true;
        }
        outDiag = "BCPack source or destination access violation";
        return E_DSTORAGE_ACCESS_VIOLATION;
    }

    if (decoded) {
        if (outWasRealDecode) {
            *outWasRealDecode = true;
        }
        const uint64_t okCount = codecStats.decodedChunks.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint64_t totBytes = codecStats.decodedBytes.fetch_add(expectedOutSize, std::memory_order_relaxed) + expectedOutSize;
        const uint64_t totUs = codecStats.elapsedUs.fetch_add(elapsedUs, std::memory_order_relaxed) + elapsedUs;
        if (pc_compat::ShouldSampleHotTrace(g_bcpackDecodeTraceCounter)) {
            const double totMib = static_cast<double>(totBytes) / (1024.0 * 1024.0);
            const double mbps = (totUs > 0u) ? (totMib / (static_cast<double>(totUs) / 1000000.0)) : 0.0;
            pc_compat::Trace(
                "[pc_compat][xcrdapi] bcpack_decode_ok codec=%s src=0x%zX dst=0x%X us=%llu | codec_ok=%llu codec_fb=%llu tot_mib=%.2f tot_us=%llu avg_mbs=%.1f",
                pc_compat::BcPackCodecName(rawCodec),
                srcLen,
                expectedOutSize,
                static_cast<unsigned long long>(elapsedUs),
                static_cast<unsigned long long>(okCount),
                static_cast<unsigned long long>(codecStats.fallbackChunks.load(std::memory_order_relaxed)),
                totMib,
                static_cast<unsigned long long>(totUs),
                mbps);
        }
        return S_OK;
    }

    const bool headerOk = ValidateBcPackHeaderSEH(src, srcLen, rawCodec, expectedOutSize, headerFault);
    if (headerFault) {
        *outAccessViolation = true;
        return E_DSTORAGE_ACCESS_VIOLATION;
    }
    outDiag = "BCPack decode failed";
    const uint64_t failCount = codecStats.failedChunks.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (pc_compat::ShouldSampleHotTrace(g_bcpackFallbackTraceCounter)) {
        pc_compat::Trace(
            "[pc_compat][xcrdapi] bcpack_decode_fail codec=%s src=0x%zX dst=0x%X hdr=%u neutral=%u diag=%s | codec_ok=%llu codec_fail=%llu",
            pc_compat::BcPackCodecName(rawCodec),
            srcLen,
            expectedOutSize,
            headerOk ? 1u : 0u,
            IsBcPackNeutralOkEnabled() ? 1u : 0u,
            outDiag.c_str(),
            static_cast<unsigned long long>(codecStats.decodedChunks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(failCount));
    }
    // Never substitute neutral blocks or fall back to the native decoder
    // when the reference backend rejects a compressed stream.
    if (sdkRequested) return headerOk ? E_DSTORAGE_BCPACK_BAD_DATA : E_DSTORAGE_BCPACK_BAD_HEADER;
    if (headerOk && IsBcPackNeutralOkEnabled()) return emitNeutral();
    return headerOk ? E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC : E_DSTORAGE_BCPACK_BAD_HEADER;
}

} // namespace

void TraceCodecSummary() noexcept {
    for (size_t i = 0; i < std::size(g_bcpackStats); ++i) {
        uint8_t codec = 0u;
        if (!MapBcPackModeToScarlettCodec(static_cast<DSTORAGE_BCPACK_MODE>(i), codec)) continue;
        const auto& counts = g_bcpackStats[i];
        const auto decoded = counts.decodedChunks.load(std::memory_order_relaxed);
        const auto neutral = counts.fallbackChunks.load(std::memory_order_relaxed);
        const auto failed = counts.failedChunks.load(std::memory_order_relaxed);
        if (decoded || neutral || failed) {
            pc_compat::Trace("[pc_compat][xcrdapi] bcpack codec=%s decoded=%llu neutral=%llu decodeFailed=%llu bytes=%llu decodeUs=%llu",
                pc_compat::BcPackCodecName(codec), decoded, neutral, failed,
                counts.decodedBytes.load(std::memory_order_relaxed),
                counts.elapsedUs.load(std::memory_order_relaxed));
        }
    }
}

// =============================================================================
// Decompression & Request Execution Pipeline
// =============================================================================

void StorageQueue::TraceRead(const QueueEntry& entry, const char* phase, const void* writeAddress,
                             UINT32 written, HRESULT result) const noexcept {
    if (!entry.traceId) return;
    const DWORD lastError = GetLastError();
    LARGE_INTEGER ticks{};
    QueryPerformanceCounter(&ticks);
    MEMORY_BASIC_INFORMATION mapping{};
    if (writeAddress) VirtualQuery(writeAddress, &mapping, sizeof(mapping));
    char line[512]{};
    std::snprintf(line, sizeof(line),
        "[xcrdapi-read] %s q=%p id=%llu qpc=%lld file=%ls off=0x%llx src=0x%x "
        "dst=%p len=0x%x write=%p done=0x%x type=0x%lx base=%p z=%u bc=%u options=0x%llx hr=0x%08lx\n",
        phase, static_cast<const void*>(this), entry.traceId, ticks.QuadPart,
        entry.SourceBasename(), entry.fileOffset, entry.sourceSize,
        entry.destination, entry.destinationSize, writeAddress, written, mapping.Type,
        mapping.AllocationBase, static_cast<unsigned>(entry.options.ZlibDecompress),
        static_cast<unsigned>(entry.options.BcpackMode), entry.options.AsUINT64, static_cast<DWORD>(result));
    OutputDebugStringA(line);
    SetLastError(lastError);
}

void StorageQueue::ExecuteRequest(
    const QueueEntry& entry,
    WorkerScratch& scratch,
    const std::atomic<bool>& cancelledFlag,
    RequestExecOutcome& outOutcome) {
    RawScratchPair& rawScratch = GetThreadLocalRawScratch();
    struct RawScratchTrimGuard {
        RawScratchPair& pair;
        ~RawScratchTrimGuard() {
            pair.stage.TrimAfterRequest();
            pair.mid.TrimAfterRequest();
            pair.out.TrimAfterRequest();
        }
    } rawTrimGuard{rawScratch};
    const uint8_t* directAuditSample = nullptr;
    const XMemPhysicalBridge reqBridge = ResolveXMemPhysicalBridge();

    const bool useZlib   = (entry.options.ZlibDecompress != 0u);
    const bool useBcPack = (entry.options.BcpackMode != DSTORAGE_BCPACK_MODE_NONE);
    const bool useDecomp = useZlib || useBcPack;
    const bool isFile    = (entry.options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE);

    if (m_factory) {
        m_factory->OnRequestStart(m_desc.Priority, isFile, useDecomp, entry.sourceSize, entry.destinationSize);
    }

    HRESULT hr = entry.preError;
    bool decompError = false;
    std::string diag;

    auto finish = [&](HRESULT result, bool isDecompErr, const char* msg) {
        TraceRead(entry, "finish", nullptr, 0, result);
        const bool cancelled = cancelledFlag.load(std::memory_order_relaxed);
        if (auto* const auditEntries = reinterpret_cast<pc_compat::XcrdapiAuditEntry*>(
                static_cast<uintptr_t>(g_xcrdapiAuditRing.entriesAddress.load(std::memory_order_acquire)))) {
            const uint64_t seq = g_xcrdapiAuditRing.writeSeq.fetch_add(1ull, std::memory_order_relaxed);
            auto& rec = auditEntries[seq & (pc_compat::kXcrdapiAuditCapacity - 1u)];
            rec.seq           = seq + 1ull;
            rec.dstVa         = (entry.options.DestinationIsPhysicalPages != 0u)
                                    ? 0ull
                                    : reinterpret_cast<uint64_t>(entry.destination);
            rec.dstPfn0       = (!entry.destPageArray.empty())
                                    ? static_cast<uint64_t>(entry.destPageArray[0])
                                    : 0ull;
            rec.fileOffset    = entry.fileOffset;
            rec.options       = entry.options.AsUINT64;
            rec.dstSize       = entry.destinationSize;
            rec.srcSize       = entry.sourceSize;
            rec.dstPageOffset = entry.destPageOffset;
            rec.hr            = static_cast<uint32_t>(result);
            rec.tid           = GetCurrentThreadId();
            rec.flags         = (entry.options.DestinationIsPhysicalPages ? 1u : 0u) |
                                (entry.options.SourceIsPhysicalPages ? 2u : 0u) |
                                (isFile ? 4u : 0u) |
                                (useZlib ? 8u : 0u) |
                                (useBcPack ? 16u : 0u) |
                                (cancelled ? 32u : 0u);
            std::memset(rec.head16, 0, sizeof(rec.head16));
            if (SUCCEEDED(result) && entry.destinationSize > 0u) {
                const size_t size = (std::min<size_t>)(entry.destinationSize, sizeof(rec.head16));
                if (directAuditSample) {
                    (void)TrySafeMemcpyToDest(rec.head16, directAuditSample, size, nullptr);
                } else if (entry.options.DestinationIsPhysicalPages == 0u && entry.destination) {
                    (void)TransferGuestSpan(reqBridge, static_cast<const uint8_t*>(entry.destination), size,
                        [&](const uint8_t* src, size_t off, size_t count) noexcept {
                            return TrySafeMemcpyToDest(rec.head16 + off, src, count, nullptr);
                        });
                }
            }
            std::memset(rec.fileName, 0, sizeof(rec.fileName));
            const wchar_t* bn = entry.SourceBasename();
            for (size_t i = 0u; i + 1u < sizeof(rec.fileName) && bn[i] != 0; ++i) {
                rec.fileName[i] = (bn[i] < 128u) ? static_cast<char>(bn[i]) : '?';
            }
        }
        if (m_factory) {
            m_factory->OnRequestFinish(m_desc.Priority, isFile, useDecomp, result, isDecompErr);
        }
        if (SUCCEEDED(result) &&
            !cancelled &&
            entry.destinationSize > 0u &&
            IsWriteNotifyActive()) {
            if (entry.options.DestinationIsPhysicalPages == 0u) {
                if (entry.destination != nullptr) {
                    // Publish the logical write once. Consumers resolve any mapped peers.
                    const XcrdapiWriteRange completed{entry.destination, entry.destinationSize};
                    NotifyCompletedWriteRanges(&completed, 1u);
                }
            } else if (reqBridge.enumMappedRanges != nullptr && !entry.destPageArray.empty()) {
                // Batch physical-page mapped ranges on the stack so multi-view
                // completions acquire ring/callback locks once per chunk instead
                // of once per mapped run, with zero heap allocation.
                struct PhysNotifyBatch {
                    enum : size_t { kCap = 32u };
                    XcrdapiWriteRange ranges[kCap]{};
                    size_t count = 0u;

                    void Flush() noexcept {
                        if (count > 0u) {
                            NotifyCompletedWriteRanges(ranges, count);
                            count = 0u;
                        }
                    }

                    static void WINAPI Run(UINT64 va, UINT64 bytes, void* ctx) noexcept {
                        auto* self = static_cast<PhysNotifyBatch*>(ctx);
                        if (!self || va < 0x10000ull || bytes == 0ull) {
                            return;
                        }
                        self->ranges[self->count++] = XcrdapiWriteRange{
                            reinterpret_cast<void*>(static_cast<uintptr_t>(va)),
                            bytes,
                        };
                        if (self->count == kCap) {
                            self->Flush();
                        }
                    }
                };
                PhysNotifyBatch physBatch{};
                (void)reqBridge.enumMappedRanges(
                    entry.destPageArray.data(),
                    entry.destPageArray.size(),
                    entry.destPageOffset,
                    static_cast<SIZE_T>(entry.destinationSize),
                    &PhysNotifyBatch::Run,
                    &physBatch);
                physBatch.Flush();
            }
        }
        outOutcome.hr = result;
        outOutcome.isDecompErr = isDecompErr;
        if (FAILED(result)) {
            if (msg) {
                outOutcome.detail = msg;
            } else {
                outOutcome.detail = std::move(diag);
            }
        } else {
            outOutcome.detail.clear();
        }
    };

    auto readFile = [&](uint8_t* target) {
        UINT32 bytesRead = 0;
        TraceRead(entry, "read-begin", target, 0, E_PENDING);
        const HRESULT result = entry.file->ReadRange(
            entry.fileOffset, entry.sourceSize, target, scratch.ioEvent, bytesRead);
        TraceRead(entry, "read-end", target, bytesRead, result);
        if (entry.traceId && !useDecomp && bytesRead) {
            const DWORD lastError = GetLastError();
            const auto& filter = GetReadTraceFilter();
            if (!filter.count) {
                TraceReadSample(this, entry.traceId, entry.fileOffset, target,
                                (std::min)(bytesRead, kTraceSampleSize));
            }
            for (unsigned i = 0; i < filter.count; ++i) {
                const UINT64 first = (std::max)(entry.fileOffset, filter.offsets[i]);
                const UINT64 end = (std::min)(entry.fileOffset + bytesRead, filter.offsets[i] + kTraceSampleSize);
                if (first < end) {
                    TraceReadSample(this, entry.traceId, first, target + (first - entry.fileOffset),
                                    static_cast<UINT32>(end - first));
                }
            }
            SetLastError(lastError);
        }
        return result;
    };

    const bool dstIsPhys = (entry.options.DestinationIsPhysicalPages != 0u);
    const bool srcIsPhys = (!isFile && entry.options.SourceIsPhysicalPages != 0u);

    auto writeDestination = [&](const uint8_t* data, UINT32 size) -> HRESULT {
        if (size == 0u) {
            return S_OK;
        }
        if (dstIsPhys) {
            if (!reqBridge.Available()) {
                return E_NOTIMPL;
            }
            if (entry.destPageArray.empty()) {
                return E_DSTORAGE_ACCESS_VIOLATION;
            }
            if (!reqBridge.writePages(entry.destPageArray.data(), entry.destPageArray.size(),
                                   entry.destPageOffset, data, size)) {
                return E_DSTORAGE_ACCESS_VIOLATION;
            }
            return S_OK;
        }
        TraceRead(entry, "copy-begin", entry.destination, 0, E_PENDING);
        if (cancelledFlag.load(std::memory_order_acquire)) {
            TraceRead(entry, "copy-cancelled", entry.destination, 0, S_OK);
            return S_OK;
        }
        void* targetDst = entry.destination;
        DWORD excCode = 0u;
        if (!TransferGuestSpan(reqBridge, static_cast<uint8_t*>(entry.destination), size,
                [&](uint8_t* target, size_t offset, size_t count) noexcept {
                    if (offset == 0u) targetDst = target;
                    return TrySafeMemcpyToDest(target, data + offset, count, &excCode);
                })) {
            if (cancelledFlag.load(std::memory_order_acquire)) {
                TraceRead(entry, "copy-cancelled-av", entry.destination, 0, S_OK);
                return S_OK;
            }
            MEMORY_BASIC_INFORMATION mbi{};
            VirtualQuery(entry.destination, &mbi, sizeof(mbi));
            pc_compat::Trace("[pc_compat][xcrdapi] writeDestination AV exc=0x%08lX file=%ls off=0x%llX dst=%p len=0x%X tag=0x%llX mbiState=0x%lX prot=0x%lX alloc=%p regSize=0x%zX type=0x%lX firstWrite=%p",
                             excCode, entry.SourceBasename(),
                             static_cast<unsigned long long>(entry.fileOffset),
                             entry.destination, size,
                             static_cast<unsigned long long>(entry.cancellationTag),
                             mbi.State, mbi.Protect, mbi.AllocationBase, mbi.RegionSize, mbi.Type,
                             targetDst);
            TraceRead(entry, "copy-av", entry.destination, 0, E_DSTORAGE_ACCESS_VIOLATION);
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        TraceRead(entry, "copy-end", targetDst, size, S_OK);
        return S_OK;
    };
    const auto readGuestSource = [&](uint8_t* buffer) noexcept {
        return TransferGuestSpan(reqBridge, static_cast<const uint8_t*>(entry.source), entry.sourceSize,
            [&](const uint8_t* src, size_t offset, size_t count) noexcept {
                return TrySafeMemcpyToDest(buffer + offset, src, count, nullptr);
            });
    };

    if (FAILED(hr)) {
        finish(hr, false, "enqueue validation failed");
        return;
    }

    const UINT64 rawBcPack = static_cast<UINT64>(entry.options.BcpackMode);
    if (rawBcPack > static_cast<UINT64>(DSTORAGE_BCPACK_MODE_BC7)) {
        finish(E_DSTORAGE_INVALID_BCPACK_MODE, true, "invalid BcpackMode value");
        return;
    }

    const UINT64 rawSwizzle = static_cast<UINT64>(entry.options.SwizzleMode);
    if (rawSwizzle > static_cast<UINT64>(DSTORAGE_SWIZZLE_MODE_4K_12K_4K_12K)) {
        finish(E_DSTORAGE_INVALID_SWIZZLE_MODE, true, "invalid SwizzleMode value");
        return;
    }
    if (rawSwizzle != static_cast<UINT64>(DSTORAGE_SWIZZLE_MODE_NONE)) {
        finish(E_NOTIMPL, true, "Xbox hardware texture swizzle mode not supported on desktop PC");
        return;
    }

    if (entry.destinationSize > 0u && !dstIsPhys && !entry.destination) {
        finish(E_DSTORAGE_ACCESS_VIOLATION, false, "null destination pointer");
        return;
    }
    if (entry.destinationSize > 0u && dstIsPhys && entry.destPageArray.empty()) {
        finish(E_DSTORAGE_ACCESS_VIOLATION, false, "empty physical destination page array");
        return;
    }
    if (entry.sourceSize > 0u && srcIsPhys && entry.srcPageArray.empty()) {
        finish(E_DSTORAGE_ACCESS_VIOLATION, false, "empty physical source page array");
        return;
    }

    if (!useDecomp) {
        if (entry.destinationSize != entry.sourceSize) {
            finish(E_DSTORAGE_INVALID_DESTINATION_SIZE, false, "uncompressed DestinationSize != SourceSize");
            return;
        }
        if (entry.sourceSize == 0u) {
            finish(S_OK, false, nullptr);
            return;
        }
        if (isFile) {
            if (!entry.file) {
                finish(E_DSTORAGE_INVALID_FILE_HANDLE, false, "null file handle");
                return;
            }
            if (cancelledFlag.load(std::memory_order_acquire)) {
                TraceRead(entry, "read-cancelled", entry.destination, 0, S_OK);
                finish(S_OK, false, nullptr);
                return;
            }
            if (!dstIsPhys) {
                auto* directDst = ResolveContiguousGuestSpan(reqBridge,
                    static_cast<uint8_t*>(entry.destination), entry.destinationSize);
                if (directDst) {
                    hr = readFile(directDst);
                    if (cancelledFlag.load(std::memory_order_acquire)) {
                        TraceRead(entry, "read-cancelled", entry.destination, 0, S_OK);
                        finish(S_OK, false, nullptr);
                        return;
                    }
                    if (!IsReadFileBufferAccessError(hr)) {
                        if (SUCCEEDED(hr)) directAuditSample = directDst;
                        finish(hr, false, FAILED(hr) ? "file read failed" : nullptr);
                        return;
                    }
                }
            }
            // File I/O requires one CPU span. Stage once for a physical or split destination.
            uint8_t* rawOutPtr = rawScratch.out.Ensure(entry.sourceSize);
            if (!rawOutPtr) {
                finish(E_OUTOFMEMORY, false, "file output staging allocation failed");
                return;
            }
            hr = readFile(rawOutPtr);
            if (SUCCEEDED(hr)) {
                directAuditSample = rawOutPtr;
                hr = writeDestination(rawOutPtr, entry.destinationSize);
                finish(hr, false, FAILED(hr) ? "destination write failed" : nullptr);
            } else {
                finish(hr, false, "file read failed");
            }
            return;
        } else {
            if (srcIsPhys) {
                if (!reqBridge.Available()) {
                    finish(E_NOTIMPL, false, "xmem physical page bridge unavailable");
                    return;
                }
                uint8_t* stagePtr = rawScratch.stage.Ensure(entry.sourceSize);
                if (!stagePtr) {
                    finish(E_OUTOFMEMORY, false, "physical src staging allocation failed");
                    return;
                }
                if (!reqBridge.readPages(entry.srcPageArray.data(), entry.srcPageArray.size(),
                                         entry.srcPageOffset, stagePtr, entry.sourceSize)) {
                    finish(E_DSTORAGE_ACCESS_VIOLATION, false, "physical page read failed");
                    return;
                }
                directAuditSample = stagePtr;
                hr = writeDestination(stagePtr, entry.destinationSize);
                finish(hr, false, FAILED(hr) ? "physical page write failed" : nullptr);
                return;
            } else {
                if (!entry.source) {
                    finish(E_DSTORAGE_ACCESS_VIOLATION, false, "null memory source pointer");
                    return;
                }
                if (cancelledFlag.load(std::memory_order_acquire)) {
                    finish(S_OK, false, nullptr);
                    return;
                }
                if (!dstIsPhys) {
                    const auto* directSrc = ResolveContiguousGuestSpan(reqBridge,
                        static_cast<const uint8_t*>(entry.source), entry.sourceSize);
                    auto* directDst = ResolveContiguousGuestSpan(reqBridge,
                        static_cast<uint8_t*>(entry.destination), entry.destinationSize);
                    if (directSrc && directDst &&
                        TrySafeMemmove(directDst, directSrc, entry.sourceSize, nullptr)) {
                        directAuditSample = directDst;
                        finish(S_OK, false, nullptr);
                        return;
                    }
                }
                // Preserve memmove semantics between split spans by capturing the source first.
                uint8_t* stagePtr = rawScratch.stage.Ensure(entry.sourceSize);
                if (!stagePtr) {
                    finish(E_OUTOFMEMORY, false, "memory source staging allocation failed");
                    return;
                }
                if (!readGuestSource(stagePtr)) {
                    if (cancelledFlag.load(std::memory_order_acquire)) {
                        finish(S_OK, false, nullptr);
                    } else {
                        finish(E_DSTORAGE_ACCESS_VIOLATION, false, "memory source access violation");
                    }
                    return;
                }
                directAuditSample = stagePtr;
                hr = writeDestination(stagePtr, entry.destinationSize);
                finish(hr, false, FAILED(hr) ? "destination write failed" : nullptr);
                return;
            }
        }
    }

    // Compressed request validation
    if (entry.sourceSize == 0u || entry.destinationSize == 0u) {
        finish(E_DSTORAGE_INVALID_DESTINATION_SIZE, true, "zero source or destination size for compressed request");
        return;
    }
    if (useZlib && useBcPack && entry.intermediateSize == 0u) {
        finish(E_DSTORAGE_INVALID_INTERMEDIATE_SIZE, true, "missing IntermediateSize for chained Zlib+BCPack request");
        return;
    }

    const bool sdkBcPack = useBcPack && IsBcPackSdkRequested(entry.options.BcpackMode);
    bool hasCacheKey = false;
    BcPackCacheKey cacheKey{};
    if (useBcPack && isFile && entry.file && IsBcPackDecodeEnabled()) {
        uint8_t cacheCodec = 0u;
        const auto mode = static_cast<uint8_t>(entry.options.BcpackMode);
        auto& cache = BcPackDiskCache::Get();
        if (MapBcPackModeToScarlettCodec(entry.options.BcpackMode, cacheCodec) &&
            pc_compat::CanDecodeBcPackCodec(cacheCodec) && cache.CanUseCodec(mode, sdkBcPack)) {
            BY_HANDLE_FILE_INFORMATION fileInfo{};
            if (SUCCEEDED(entry.file->QueryFileInformation(&fileInfo))) {
                const uint64_t fileSize =
                    (static_cast<uint64_t>(fileInfo.nFileSizeHigh) << 32u) | fileInfo.nFileSizeLow;
                const uint64_t fileId =
                    (static_cast<uint64_t>(fileInfo.nFileIndexHigh) << 32u) | fileInfo.nFileIndexLow;
                // Fail open when a filesystem does not report a distinct archive identity.
                if (fileId != 0u && entry.fileOffset <= fileSize && entry.sourceSize <= fileSize - entry.fileOffset) {
                    cacheKey.archiveFileId       = fileId;
                    cacheKey.archiveVolumeSerial = fileInfo.dwVolumeSerialNumber;
                    cacheKey.fileOffset          = entry.fileOffset;
                    cacheKey.fileSize            = fileSize;
                    cacheKey.fileMtime           =
                        (static_cast<uint64_t>(fileInfo.ftLastWriteTime.dwHighDateTime) << 32u) |
                        fileInfo.ftLastWriteTime.dwLowDateTime;
                    cacheKey.srcSize             = entry.sourceSize;
                    cacheKey.dstSize             = entry.destinationSize;
                    cacheKey.intermediateSize    = useZlib ? entry.intermediateSize : 0u;
                    cacheKey.decoderVersion      = BcPackDiskCache::kDecoderVersion;
                    cacheKey.bcpackMode          = mode;
                    cacheKey.flags               = useZlib ? 1u : 0u;
                    hasCacheKey                  = true;

                    if (cancelledFlag.load(std::memory_order_acquire)) {
                        finish(S_OK, false, nullptr);
                        return;
                    }
                    auto* buffer = cache.TryReadHit(cacheKey, scratch.ioEvent,
                        [](void* ctx, UINT32 size) noexcept {
                            return static_cast<RawScratchBuf*>(ctx)->Ensure(size);
                        }, &rawScratch.out);
                    if (buffer) {
                        // Only validated bytes reach guest memory, which can be write-combined.
                        directAuditSample = buffer;
                        hr = writeDestination(buffer, entry.destinationSize);
                        finish(hr, false, FAILED(hr) ? "destination write failed" : nullptr);
                        return;
                    }
                }
            }
        }
    }

    const auto* directGuestSrc = (isFile || srcIsPhys) ? nullptr : ResolveContiguousGuestSpan(
        reqBridge, static_cast<const uint8_t*>(entry.source), entry.sourceSize);
    const bool stageSource = directGuestSrc == nullptr;
    // Reserve both buffers at once. A chained request never holds the input
    // allocation while waiting for capacity for its intermediate BC stream.
    const UINT64 stagingBytes =
        (stageSource ? static_cast<UINT64>(entry.sourceSize) : 0u) +
        ((useZlib && useBcPack) ? entry.intermediateSize : 0u);
    auto* stagingBudget = m_factory ? &m_factory->GetStagingBudget() : nullptr;
    if (stagingBudget && !stagingBudget->Acquire(stagingBytes)) {
        finish(E_DSTORAGE_STAGING_BUFFER_TOO_SMALL, false, "compressed source staging exceeds configured limit");
        return;
    }
    struct StagingLease {
        StagingBudget* budget;
        UINT64 bytes;
        ~StagingLease() { if (budget) budget->Release(bytes); }
        void Release(UINT64 count) noexcept {
            if (budget) budget->Release(count);
            bytes -= count;
        }
    } lease{stagingBudget, stagingBytes};
    if (cancelledFlag.load(std::memory_order_acquire)) {
        finish(S_OK, false, nullptr);
        return;
    }

    const size_t srcLen = entry.sourceSize;
    const uint8_t* srcPtr = directGuestSrc;
    bool hasSourceStage = false;
    if (stageSource) {
        if (isFile && !entry.file) {
            finish(E_DSTORAGE_INVALID_FILE_HANDLE, false, "null file handle");
            return;
        }
        if (srcIsPhys && !reqBridge.Available()) {
            finish(E_NOTIMPL, false, "xmem physical page bridge unavailable");
            return;
        }
        uint8_t* stagePtr = rawScratch.stage.Ensure(srcLen);
        if (!stagePtr) {
            finish(E_OUTOFMEMORY, false, "compressed source staging allocation failed");
            return;
        }
        hasSourceStage = true;
        if (isFile) {
            hr = readFile(stagePtr);
            if (FAILED(hr)) {
                finish(hr, false, "compressed source file read failed");
                return;
            }
        } else {
            const bool readOk = srcIsPhys ? reqBridge.readPages(entry.srcPageArray.data(), entry.srcPageArray.size(),
                entry.srcPageOffset, stagePtr, srcLen) != FALSE : readGuestSource(stagePtr);
            if (!readOk) {
                if (cancelledFlag.load(std::memory_order_acquire)) {
                    finish(S_OK, false, nullptr);
                } else {
                    finish(E_DSTORAGE_ACCESS_VIOLATION, false, "compressed source read failed");
                }
                return;
            }
        }
        srcPtr = stagePtr;
    }

    const auto releaseSourceStage = [&]() noexcept {
        if (hasSourceStage) {
            hasSourceStage = false;
            rawScratch.stage.TrimAfterRequest();
            lease.Release(srcLen);
        }
    };
    const bool mappedMemorySource = !stageSource;
    const auto inflate = [&](UINT32 outputSize, uint8_t* dst) {
        if (!mappedMemorySource) return DecompressZlibStrictRaw(srcPtr, srcLen, outputSize, dst);
        HRESULT result = E_FAIL;
        if (!TryDecompressZlibRawSEH(srcPtr, srcLen, outputSize, dst, &result, nullptr)) {
            const auto* retry = ResolveContiguousGuestSpan(
                reqBridge, static_cast<const uint8_t*>(entry.source), srcLen);
            if (retry && retry != srcPtr) TryDecompressZlibRawSEH(retry, srcLen, outputSize, dst, &result, nullptr);
        }
        return result;
    };

    // Execute documented hardware decompression order: DEFLATE (Zlib) -> BCPack
    if (useZlib && !useBcPack) {
        uint8_t* rawOutPtr = rawScratch.out.Ensure(entry.destinationSize);
        if (!rawOutPtr) {
            finish(E_OUTOFMEMORY, true, "Zlib output staging allocation failed");
            return;
        }
        hr = inflate(entry.destinationSize, rawOutPtr);
        releaseSourceStage();
        if (hr == E_DSTORAGE_ACCESS_VIOLATION && cancelledFlag.load(std::memory_order_acquire)) {
            finish(S_OK, false, nullptr);
            return;
        }
        if (FAILED(hr)) {
            decompError = hr != E_DSTORAGE_ACCESS_VIOLATION;
            finish(hr, decompError, "RFC 1950 Zlib decompression failed");
            return;
        }
        directAuditSample = rawOutPtr;
        hr = writeDestination(rawOutPtr, entry.destinationSize);
        finish(hr, false, FAILED(hr) ? "destination write failed" : nullptr);
        return;
    }

    auto executeBcPackStage = [&](const uint8_t* bcSrc, size_t bcSrcLen) {
        const bool mappedBcSource = mappedMemorySource && !useZlib;
        const auto decode = [&](const uint8_t* source, uint8_t* dst, bool& fault) {
            bool wasRealDecode = false;
            uint64_t decodeElapsedUs = 0u;
            const HRESULT result = DecompressBcPackStrictInto(
                source, bcSrcLen, entry.options.BcpackMode, dst, entry.destinationSize,
                diag, &wasRealDecode, &decodeElapsedUs, &fault);
            // v3 stores reference-decoded bytes only. Native decoding is
            // still available, but its partial parity must not poison v3.
            if (wasRealDecode && hasCacheKey && sdkBcPack) {
                BcPackDiskCache::Get().EnqueueWrite(cacheKey, dst, decodeElapsedUs);
            }
            return result;
        };

        const auto decodeToDestination = [&](const uint8_t* source, uint8_t* dst, bool& fault) -> HRESULT {
            // The decoder reads forward while emitting blocks, so stage the
            // output if writing it could overwrite unread compressed bytes.
            const auto srcAddress = reinterpret_cast<uintptr_t>(source);
            const auto dstAddress = reinterpret_cast<uintptr_t>(dst);
            const bool overlap = mappedBcSource && !dstIsPhys &&
                (srcAddress <= dstAddress ? dstAddress - srcAddress < bcSrcLen
                                          : srcAddress - dstAddress < entry.destinationSize);
            // SDK output may be consumed by CRC or persistence and must stay write-back.
            if (dst && !sdkBcPack && !overlap) {
                const auto result = decode(source, dst, fault);
                if (SUCCEEDED(result)) directAuditSample = dst;
                return result;
            }

            uint8_t* buffer = rawScratch.out.Ensure(entry.destinationSize);
            if (!buffer) return E_OUTOFMEMORY;
            const HRESULT result = decode(source, buffer, fault);
            if (FAILED(result)) return result;
            directAuditSample = buffer;
            return writeDestination(buffer, entry.destinationSize);
        };

        if (cancelledFlag.load(std::memory_order_acquire)) {
            finish(S_OK, false, nullptr);
            return;
        }
        const auto resolveDst = [&] {
            return dstIsPhys || sdkBcPack ? nullptr : ResolveContiguousGuestSpan(
                reqBridge, static_cast<uint8_t*>(entry.destination), entry.destinationSize);
        };
        auto* dst = resolveDst();
        bool fault = false;
        hr = decodeToDestination(bcSrc, dst, fault);
        if (fault && !cancelledFlag.load(std::memory_order_acquire)) {
            const auto* retrySrc = mappedBcSource
                ? ResolveContiguousGuestSpan(reqBridge, static_cast<const uint8_t*>(entry.source), bcSrcLen)
                : bcSrc;
            auto* retryDst = resolveDst();
            if (retrySrc && (retrySrc != bcSrc || retryDst != dst)) hr = decodeToDestination(retrySrc, retryDst, fault);
        }
        if (hr == E_DSTORAGE_ACCESS_VIOLATION && cancelledFlag.load(std::memory_order_acquire)) hr = S_OK;
        const bool codecError = FAILED(hr) && hr != E_DSTORAGE_ACCESS_VIOLATION && hr != E_OUTOFMEMORY;
        finish(hr, codecError, nullptr);
    };

    if (!useZlib && useBcPack) {
        executeBcPackStage(srcPtr, srcLen);
        return;
    }

    // Chained Zlib -> BCPack
    uint8_t* const midPtr = rawScratch.mid.Ensure(entry.intermediateSize);
    if (!midPtr) {
        finish(E_OUTOFMEMORY, true, "chained Zlib staging allocation failed");
        return;
    }
    hr = inflate(entry.intermediateSize, midPtr);
    releaseSourceStage();
    if (hr == E_DSTORAGE_ACCESS_VIOLATION && cancelledFlag.load(std::memory_order_acquire)) {
        finish(S_OK, false, nullptr);
        return;
    }
    if (FAILED(hr)) {
        decompError = hr != E_DSTORAGE_ACCESS_VIOLATION;
        finish(hr, decompError, "chained Zlib stage failed");
        return;
    }
    executeBcPackStage(midPtr, entry.intermediateSize);
}

StorageQueue::ResolvedRequestSpans StorageQueue::ResolveRequestSpans(
    const QueueEntry& entry, const XMemPhysicalBridge& bridge) noexcept {
    ResolvedRequestSpans spans{};
    if (FAILED(entry.preError)) return spans;
    if (!entry.options.DestinationIsPhysicalPages && entry.destinationSize) {
        spans.destination = reinterpret_cast<UINT64>(ResolveContiguousGuestSpan(
            bridge, static_cast<const uint8_t*>(entry.destination), entry.destinationSize));
    }
    if (entry.options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY &&
        !entry.options.SourceIsPhysicalPages && entry.sourceSize) {
        spans.source = reinterpret_cast<UINT64>(ResolveContiguousGuestSpan(
            bridge, static_cast<const uint8_t*>(entry.source), entry.sourceSize));
    }
    return spans;
}

namespace {

template <typename EntryT, typename SpansT>
bool EntriesOverlap(
    const EntryT& a,
    const SpansT& aSpans,
    const EntryT& b,
    const SpansT& bSpans) noexcept {
    if (FAILED(a.preError) || FAILED(b.preError)) {
        return false;
    }

    const bool aDstPhys = (a.options.DestinationIsPhysicalPages != 0u);
    const bool bDstPhys = (b.options.DestinationIsPhysicalPages != 0u);
    const bool aSrcPhys = (a.options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY &&
                           a.options.SourceIsPhysicalPages != 0u);
    const bool bSrcPhys = (b.options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY &&
                           b.options.SourceIsPhysicalPages != 0u);
    if ((aDstPhys || aSrcPhys) != (bDstPhys || bSrcPhys)) {
        return true;
    }

    auto rangesOverlap = [](UINT64 u1, UINT32 len1, UINT64 u2, UINT32 len2) noexcept {
        return (u1 < u2) ? ((u2 - u1) < static_cast<UINT64>(len1))
                         : ((u1 - u2) < static_cast<UINT64>(len2));
    };
    auto vaOverlap = [&rangesOverlap](const void* p1, UINT32 s1, UINT64 alias1,
                                     const void* p2, UINT32 s2, UINT64 alias2) noexcept {
        if (!p1 || !p2 || s1 == 0u || s2 == 0u) {
            return false;
        }
        const UINT64 raw1 = reinterpret_cast<UINT64>(p1);
        const UINT64 raw2 = reinterpret_cast<UINT64>(p2);
        if (rangesOverlap(raw1, s1, raw2, s2)) {
            return true;
        }
        // A split request can touch a peer on any covered page. Keep FIFO order
        // unless both requests provide contiguous spans we can compare directly.
        return !alias1 || !alias2 || rangesOverlap(alias1, s1, alias2, s2);
    };

    auto pfnOverlap = [&rangesOverlap](const std::vector<ULONG_PTR>& v1, UINT16 offset1, UINT32 size1,
                                       const std::vector<ULONG_PTR>& v2, UINT16 offset2, UINT32 size2) noexcept {
        if (v1.empty() || v2.empty()) {
            return false;
        }
        if (v1.size() == 1u && v2.size() == 1u) {
            // Single-page transfers touch exactly these byte ranges in XMem.
            return v1[0] == v2[0] && rangesOverlap(offset1, size1, offset2, size2);
        }
        for (ULONG_PTR p1 : v1) {
            for (ULONG_PTR p2 : v2) {
                if (p1 == p2) {
                    return true;
                }
            }
        }
        return false;
    };

    if (!aDstPhys && !bDstPhys) {
        if (vaOverlap(a.destination, a.destinationSize, aSpans.destination,
                      b.destination, b.destinationSize, bSpans.destination)) {
            return true;
        }
    } else if (aDstPhys && bDstPhys) {
        if (pfnOverlap(a.destPageArray, a.destPageOffset, a.destinationSize,
                       b.destPageArray, b.destPageOffset, b.destinationSize)) {
            return true;
        }
    }

    const bool aMemSrc = (a.options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY);
    const bool bMemSrc = (b.options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY);
    if (aMemSrc) {
        if (!aSrcPhys && !bDstPhys && vaOverlap(a.source, a.sourceSize, aSpans.source,
            b.destination, b.destinationSize, bSpans.destination)) {
            return true;
        }
        if (aSrcPhys && bDstPhys && pfnOverlap(a.srcPageArray, a.srcPageOffset, a.sourceSize,
                                            b.destPageArray, b.destPageOffset, b.destinationSize)) {
            return true;
        }
    }
    if (bMemSrc) {
        if (!bSrcPhys && !aDstPhys && vaOverlap(b.source, b.sourceSize, bSpans.source,
            a.destination, a.destinationSize, aSpans.destination)) {
            return true;
        }
        if (bSrcPhys && aDstPhys && pfnOverlap(b.srcPageArray, b.srcPageOffset, b.sourceSize,
                                            a.destPageArray, a.destPageOffset, a.destinationSize)) {
            return true;
        }
    }
    return false;
}

UINT32 ResolveContinuousWorkerCount() noexcept {
    const unsigned hw = std::thread::hardware_concurrency();
    const UINT32 defaultCount = static_cast<UINT32>((std::clamp)(hw > 0u ? hw : 4u, 4u, 12u));
    char buf[32]{};
    const DWORD len = GetEnvironmentVariableA(
        "PC_COMPAT_XCRDAPI_WORKERS", buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 0u || len >= sizeof(buf)) {
        return defaultCount;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(buf, &endPtr, 10);
    if (endPtr != buf && *endPtr == '\0' && parsed > 0L) {
        return static_cast<UINT32>((std::clamp<long>)(parsed, 1L, 32L));
    }
    return defaultCount;
}

template <typename EntryT>
uint64_t EstimateRequestCost(const EntryT& e) noexcept {
    uint64_t weight = 1ULL;
    if (e.options.BcpackMode != DSTORAGE_BCPACK_MODE_NONE) {
        weight = (e.options.BcpackMode == DSTORAGE_BCPACK_MODE_BC6H ||
                  e.options.BcpackMode == DSTORAGE_BCPACK_MODE_BC7) ? 12ULL : 8ULL;
    } else if (e.options.ZlibDecompress != 0u) {
        weight = 3ULL;
    }
    return static_cast<uint64_t>(e.destinationSize) * weight;
}

std::mutex g_continuousPoolMutex;
ContinuousWorkerPool* g_continuousPool = nullptr;
UINT32 g_continuousPoolRefs = 0u;

} // namespace

// =============================================================================
// ContinuousWorkerPool (lock-light per-item work-stealing across queues)
// =============================================================================

ContinuousWorkerPool* ContinuousWorkerPool::Acquire(UINT64 cpuAffinity) noexcept {
    std::lock_guard<std::mutex> lock(g_continuousPoolMutex);
    if (!g_continuousPool) {
        const UINT32 threadCount = ResolveContinuousWorkerCount();
        g_continuousPool = new (std::nothrow) ContinuousWorkerPool(threadCount, cpuAffinity);
    }
    if (g_continuousPool) {
        ++g_continuousPoolRefs;
    }
    return g_continuousPool;
}

void ContinuousWorkerPool::Release(ContinuousWorkerPool* pool) noexcept {
    ContinuousWorkerPool* toDelete = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_continuousPoolMutex);
        if (pool && pool == g_continuousPool && g_continuousPoolRefs > 0u) {
            --g_continuousPoolRefs;
            if (g_continuousPoolRefs == 0u) {
                toDelete = g_continuousPool;
                g_continuousPool = nullptr;
            }
        }
    }
    delete toDelete;
}

ContinuousWorkerPool::ContinuousWorkerPool(UINT32 threadCount, UINT64 cpuAffinity) noexcept {
    try {
        m_threads.reserve(threadCount);
        for (UINT32 i = 0u; i < threadCount; ++i) {
            m_threads.emplace_back(&ContinuousWorkerPool::WorkerMain, this, cpuAffinity);
        }
    } catch (...) {
        // Keep any helpers already started; StorageQueue falls back inline if 0.
    }
}

ContinuousWorkerPool::~ContinuousWorkerPool() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_cv.notify_all();
    for (auto& t : m_threads) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void ContinuousWorkerPool::PushBackChannelLocked(size_t tier, StorageQueue::QueueChannel* ch) noexcept {
    TierList& list = m_tiers[tier];
    ch->prev = list.tail;
    ch->next = nullptr;
    if (list.tail) {
        list.tail->next = ch;
    } else {
        list.head = ch;
    }
    list.tail = ch;
    ch->queuedInPool = true;
}

StorageQueue::QueueChannel* ContinuousWorkerPool::PopFrontChannelLocked(size_t tier) noexcept {
    TierList& list = m_tiers[tier];
    StorageQueue::QueueChannel* ch = list.head;
    if (!ch) {
        return nullptr;
    }
    list.head = ch->next;
    if (list.head) {
        list.head->prev = nullptr;
    } else {
        list.tail = nullptr;
    }
    ch->prev = nullptr;
    ch->next = nullptr;
    ch->queuedInPool = false;
    return ch;
}

void ContinuousWorkerPool::RemoveChannelLocked(size_t tier, StorageQueue::QueueChannel* ch) noexcept {
    if (!ch || !ch->queuedInPool) {
        return;
    }
    TierList& list = m_tiers[tier];
    if (ch->prev) {
        ch->prev->next = ch->next;
    } else {
        list.head = ch->next;
    }
    if (ch->next) {
        ch->next->prev = ch->prev;
    } else {
        list.tail = ch->prev;
    }
    ch->prev = nullptr;
    ch->next = nullptr;
    ch->queuedInPool = false;
}

bool ContinuousWorkerPool::Enqueue(
    StorageQueue::QueueChannel* channel,
    StorageQueue::InFlightSlot* const* slots,
    size_t count,
    bool fromPoolWorker) noexcept {
    if (!channel || !slots || count == 0u || m_threads.empty()) {
        return false;
    }
    const size_t tier = static_cast<size_t>(channel->priority - DSTORAGE_PRIORITY_LOW);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const size_t prevSize = channel->readySlots.size();
        try {
            const bool activate = m_tiers[tier].empty();
            for (size_t i = 0u; i < count; ++i) {
                channel->readySlots.push_back(slots[i]);
            }
            if (!channel->queuedInPool) {
                PushBackChannelLocked(tier, channel);
            }
            if (activate) {
                m_scheduler.Activate(tier);
            }
            m_pendingItems += count;
        } catch (...) {
            channel->readySlots.resize(prevSize);
            return false;
        }
    }

    const size_t extraWake = fromPoolWorker ? (count - 1u) : count;
    if (extraWake >= m_threads.size()) {
        m_cv.notify_all();
    } else {
        for (size_t i = 0u; i < extraWake; ++i) {
            m_cv.notify_one();
        }
    }
    return true;
}

void ContinuousWorkerPool::UnregisterChannel(StorageQueue::QueueChannel* channel) noexcept {
    if (!channel) {
        return;
    }
    const size_t tier = static_cast<size_t>(channel->priority - DSTORAGE_PRIORITY_LOW);
    std::lock_guard<std::mutex> lock(m_mutex);
    RemoveChannelLocked(tier, channel);
    if (m_pendingItems >= channel->readySlots.size()) {
        m_pendingItems -= channel->readySlots.size();
    } else {
        m_pendingItems = 0u;
    }
    channel->readySlots.clear();
}

void ContinuousWorkerPool::WorkerMain(UINT64 cpuAffinity) noexcept {
    SetThreadPriority(GetCurrentThread(), ResolveWorkerThreadPriority());
    if (cpuAffinity != 0ULL) {
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(cpuAffinity));
    }
    for (;;) {
        StorageQueue::InFlightSlot* slot = nullptr;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return m_stop || m_pendingItems != 0u; });
            if (m_pendingItems == 0u) {
                if (m_stop) {
                    break;
                }
                continue;
            }
            std::array<bool, DSTORAGE_PRIORITY_COUNT> available{};
            for (size_t tier = 0u; tier < available.size(); ++tier) {
                available[tier] = !m_tiers[tier].empty();
            }
            const size_t tier = m_scheduler.Select(available);
            StorageQueue::QueueChannel* ch = PopFrontChannelLocked(tier);
            slot = ch->readySlots.front();
            ch->readySlots.pop_front();
            --m_pendingItems;
            m_scheduler.Charge(tier, slot->entry.sourceSize);
            if (!ch->readySlots.empty()) {
                PushBackChannelLocked(tier, ch);
            }
        }

        slot->queue->RunSlot(slot);
    }
}

// =============================================================================
// StorageQueue Continuous Per-Item Dispatch & Strict FIFO Commit
// =============================================================================

std::unique_ptr<StorageQueue::InFlightSlot> StorageQueue::AcquireSlotLocked(QueueEntry&& e) {
    std::unique_ptr<InFlightSlot> slot;
    if (!m_slotFreeList.empty()) {
        slot = std::move(m_slotFreeList.back());
        m_slotFreeList.pop_back();
    } else {
        slot = std::make_unique<InFlightSlot>();
    }
    slot->seq = m_nextSeq++;
    slot->state = SlotState::Pending;
    slot->cancelFlag.store(e.cancelled, std::memory_order_relaxed);
    slot->skippedCancelled = false;
    slot->cancelledTraced = false;
    slot->outcome.hr = S_OK;
    slot->outcome.isDecompErr = false;
    slot->outcome.detail.clear();
    slot->queue = this;
    slot->entry = std::move(e);
    slot->resolvedMapGen = 0u;
    return slot;
}

void StorageQueue::RecycleSlotLocked(std::unique_ptr<InFlightSlot> slot) noexcept {
    if (!slot) {
        return;
    }
    if (m_slotFreeList.size() < 256u) {
        slot->entry.destPageArray.clear();
        slot->entry.srcPageArray.clear();
        slot->outcome.detail.clear();
        slot->queue = nullptr;
        m_slotFreeList.push_back(std::move(slot));
    }
}

void StorageQueue::RunSlot(InFlightSlot* slot) noexcept {
    if (slot->cancelFlag.load(std::memory_order_acquire)) {
        slot->skippedCancelled = true;
        slot->cancelledTraced = true;
        TraceRead(slot->entry, "cancelled", nullptr, 0, S_OK);
    } else {
        ExecuteRequest(slot->entry, GetThreadLocalScratch(), slot->cancelFlag, slot->outcome);
    }
    OnSlotCompleted(slot);
}

void StorageQueue::OnSlotCompleted(InFlightSlot* slot) noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    slot->state = SlotState::Done;
    auto it = std::find(m_unfinishedReqs.begin(), m_unfinishedReqs.end(), slot);
    if (it != m_unfinishedReqs.end()) {
        m_unfinishedReqs.erase(it);
    }

    DispatchPendingLocked(/*fromPoolWorker=*/true);

    if (CanDispatchFromSubmittedLocked() ||
        (!m_inFlight.empty() &&
         (m_inFlight.front()->entry.kind != EntryKind::Request ||
          m_inFlight.front()->state == SlotState::Done ||
          m_inFlight.front()->state == SlotState::Pending))) {
        m_workCv.notify_one();
    }
}

bool StorageQueue::HasContinuousPoolLocked() const noexcept {
    return m_continuousPool != nullptr && m_continuousPool->ThreadCount() > 0u;
}

bool StorageQueue::CanDispatchFromSubmittedLocked() const noexcept {
    if (m_submitted.empty()) {
        return false;
    }
    if (!HasContinuousPoolLocked()) {
        return m_inFlight.empty();
    }
    return m_unfinishedReqs.size() < kMaxUnfinishedWindow &&
           m_inFlight.size() < kMaxInFlightEntries;
}

void StorageQueue::DispatchPendingLocked(bool fromPoolWorker) noexcept {
    const bool hasPool = HasContinuousPoolLocked();
    const XMemPhysicalBridge bridge = hasPool ? ResolveXMemPhysicalBridge() : XMemPhysicalBridge{};

    m_dispatchScratch.clear();
    UINT64 mapGen = 0u;
    const auto sampleGeneration = bridge.tryGetStableMappingGeneration;
    const bool needsOverlap = hasPool && (m_pendingReqCount > 0u || CanDispatchFromSubmittedLocked());
    if (needsOverlap && sampleGeneration && !sampleGeneration(&mapGen)) mapGen = 0u;
    const auto resolveSlot = [&](InFlightSlot& slot) {
        if (mapGen && slot.resolvedMapGen == mapGen) return;
        slot.resolvedMapGen = 0u;
        // Unknown aliases keep FIFO order during an XMem mapping batch.
        slot.resolvedSpans = (!sampleGeneration || mapGen)
            ? ResolveRequestSpans(slot.entry, bridge) : ResolvedRequestSpans{};
        UINT64 after = 0u;
        if (mapGen && sampleGeneration(&after) && after == mapGen) {
            slot.resolvedMapGen = mapGen;
        } else if (sampleGeneration) {
            slot.resolvedSpans = {};
        }
    };
    if (needsOverlap) {
        for (InFlightSlot* slot : m_unfinishedReqs) resolveSlot(*slot);
    }

    if (hasPool && m_pendingReqCount > 0u) {
        for (size_t i = 0u; i < m_unfinishedReqs.size();) {
            InFlightSlot* candidate = m_unfinishedReqs[i];
            if (candidate->state != SlotState::Pending) {
                ++i;
                continue;
            }
            if (candidate->cancelFlag.load(std::memory_order_acquire)) {
                candidate->skippedCancelled = true;
                candidate->state = SlotState::Done;
                --m_pendingReqCount;
                m_unfinishedReqs.erase(m_unfinishedReqs.begin() + static_cast<ptrdiff_t>(i));
                continue;
            }
            bool conflict = false;
            for (size_t j = 0u; j < i; ++j) {
                const auto& earlier = *m_unfinishedReqs[j];
                if (EntriesOverlap(earlier.entry, earlier.resolvedSpans,
                                   candidate->entry, candidate->resolvedSpans)) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                candidate->state = SlotState::Running;
                --m_pendingReqCount;
                m_dispatchScratch.push_back(candidate);
            }
            ++i;
        }
    }

    if (!hasPool) {
        if (m_inFlight.empty() && !m_submitted.empty()) {
            QueueEntry e = std::move(m_submitted.front());
            m_submitted.pop_front();
            std::unique_ptr<InFlightSlot> slotPtr = AcquireSlotLocked(std::move(e));
            if (slotPtr->entry.kind == EntryKind::Request && slotPtr->entry.cancelled) {
                slotPtr->skippedCancelled = true;
                slotPtr->state = SlotState::Done;
            }
            m_inFlight.push_back(std::move(slotPtr));
        }
        m_activeCount = m_inFlight.size() + m_committingCount;
        return;
    }

    while (!m_submitted.empty() &&
           m_unfinishedReqs.size() < kMaxUnfinishedWindow &&
           m_inFlight.size() < kMaxInFlightEntries) {
        QueueEntry e = std::move(m_submitted.front());
        m_submitted.pop_front();
        std::unique_ptr<InFlightSlot> slotPtr = AcquireSlotLocked(std::move(e));
        InFlightSlot* slot = slotPtr.get();
        if (slot->entry.kind != EntryKind::Request) {
            slot->state = SlotState::Pending;
            m_inFlight.push_back(std::move(slotPtr));
        } else if (slot->entry.cancelled) {
            slot->skippedCancelled = true;
            slot->state = SlotState::Done;
            m_inFlight.push_back(std::move(slotPtr));
        } else {
            bool conflict = false;
            resolveSlot(*slot);
            for (const InFlightSlot* earlier : m_unfinishedReqs) {
                if (EntriesOverlap(earlier->entry, earlier->resolvedSpans,
                                   slot->entry, slot->resolvedSpans)) {
                    conflict = true;
                    break;
                }
            }
            m_inFlight.push_back(std::move(slotPtr));
            m_unfinishedReqs.push_back(slot);
            if (!conflict) {
                slot->state = SlotState::Running;
                m_dispatchScratch.push_back(slot);
            } else {
                slot->state = SlotState::Pending;
                ++m_pendingReqCount;
            }
        }
    }

    m_activeCount = m_inFlight.size() + m_committingCount;

    if (!m_dispatchScratch.empty()) {
        if (m_dispatchScratch.size() > 2u) {
            std::sort(
                m_dispatchScratch.begin(),
                m_dispatchScratch.end(),
                [](const InFlightSlot* a, const InFlightSlot* b) noexcept {
                    const uint64_t ca = EstimateRequestCost(a->entry);
                    const uint64_t cb = EstimateRequestCost(b->entry);
                    if (ca != cb) {
                        return ca > cb;
                    }
                    return a->seq < b->seq;
                });
        }
        if (!m_continuousPool->Enqueue(&m_channel, m_dispatchScratch.data(), m_dispatchScratch.size(), fromPoolWorker)) {
            for (InFlightSlot* slot : m_dispatchScratch) {
                slot->state = SlotState::Pending;
                ++m_pendingReqCount;
            }
            m_workCv.notify_one();
        }
        m_dispatchScratch.clear();
    }
}

bool StorageQueue::TryRunInlineSmallBatchLocked(std::unique_lock<std::mutex>& lock) noexcept {
    if (!m_inFlight.empty() || m_submitted.empty() || m_submitted.front().kind != EntryKind::Request) {
        return false;
    }
    constexpr size_t kInlineMaxCount = 64u;
    constexpr uint64_t kInlineMemoryWaveBytes = 64u * 1024u;
    size_t count = 0u;
    uint64_t inlineBytes = 0u;
    const size_t limit = (std::min)(kInlineMaxCount, m_submitted.size());
    for (; count < limit; ++count) {
        const QueueEntry& entry = m_submitted[count];
        if (entry.kind != EntryKind::Request) {
            break;
        }
        if (entry.options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE ||
            entry.options.BcpackMode != DSTORAGE_BCPACK_MODE_NONE) {
            return false;
        }
        inlineBytes += (std::max)(entry.sourceSize, entry.destinationSize);
        if (inlineBytes > kInlineMemoryWaveBytes) {
            return false;
        }
    }
    if (count == 0u) {
        return false;
    }

    std::array<InFlightSlot*, kInlineMaxCount> inlineSlots{};
    for (size_t i = 0u; i < count; ++i) {
        QueueEntry e = std::move(m_submitted.front());
        m_submitted.pop_front();
        std::unique_ptr<InFlightSlot> slotPtr = AcquireSlotLocked(std::move(e));
        slotPtr->state = SlotState::Running;
        inlineSlots[i] = slotPtr.get();
        m_inFlight.push_back(std::move(slotPtr));
    }
    m_activeCount = m_inFlight.size() + m_committingCount;
    lock.unlock();

    for (size_t i = 0u; i < count; ++i) {
        InFlightSlot* slot = inlineSlots[i];
        if (slot->cancelFlag.load(std::memory_order_acquire)) {
            slot->skippedCancelled = true;
            slot->cancelledTraced = true;
            TraceRead(slot->entry, "cancelled", nullptr, 0, S_OK);
        } else {
            ExecuteRequest(slot->entry, GetThreadLocalScratch(), slot->cancelFlag, slot->outcome);
        }
    }

    lock.lock();
    for (size_t i = 0u; i < count; ++i) {
        inlineSlots[i]->state = SlotState::Done;
    }
    return true;
}

void StorageQueue::CommitDoneRequestsLocked(std::unique_lock<std::mutex>& lock) noexcept {
    m_commitScratch.clear();
    while (!m_inFlight.empty()) {
        InFlightSlot* front = m_inFlight.front().get();
        if (front->entry.kind != EntryKind::Request || front->state != SlotState::Done) {
            break;
        }
        m_commitScratch.push_back(std::move(m_inFlight.front()));
        m_inFlight.pop_front();
        if (m_commitScratch.size() >= 64u) {
            break;
        }
    }
    if (m_commitScratch.empty()) {
        return;
    }
    m_committingCount = m_commitScratch.size();
    m_activeCount = m_inFlight.size() + m_committingCount;
    lock.unlock();

    size_t lastWaveReqIdx = SIZE_MAX;
    size_t lastWaveNonBcPackIdx = SIZE_MAX;
    for (size_t i = 0u; i < m_commitScratch.size(); ++i) {
        InFlightSlot* slot = m_commitScratch[i].get();
        QueueEntry& reqEntry = slot->entry;
        if (slot->skippedCancelled) {
            if (!slot->cancelledTraced && reqEntry.traceId != 0u) {
                TraceRead(reqEntry, "cancelled", nullptr, 0, S_OK);
            }
        } else {
            ++m_batchReqCount;
            const bool isBcPackReq = (reqEntry.options.BcpackMode != DSTORAGE_BCPACK_MODE_NONE);
            lastWaveReqIdx = i;
            if (!isBcPackReq) {
                ++m_batchNonBcPackReqCount;
                lastWaveNonBcPackIdx = i;
            }
            const RequestExecOutcome& outcome = slot->outcome;
            if (FAILED(outcome.hr)) {
                RecordRequestFailure(
                    reqEntry,
                    outcome.hr,
                    outcome.detail.empty() ? nullptr : outcome.detail.c_str());
                if (outcome.hr == E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC) {
                    ++m_batchBcPackFailCount;
                } else {
                    ++m_batchOtherFailCount;
                }
                if (SUCCEEDED(m_batchFirstFailure)) {
                    m_batchFirstFailure = outcome.hr;
                    m_batchFirstFailFile = reqEntry.SourceBasename();
                }
            }
        }
    }
    if (lastWaveReqIdx != SIZE_MAX) {
        const QueueEntry& e = m_commitScratch[lastWaveReqIdx]->entry;
        m_batchLastReqFile = e.SourceBasename();
    }
    if (lastWaveNonBcPackIdx != SIZE_MAX) {
        const QueueEntry& e = m_commitScratch[lastWaveNonBcPackIdx]->entry;
        m_batchLastNonBcPackFile = e.SourceBasename();
    }
    for (auto& slotPtr : m_commitScratch) {
        slotPtr->entry.ReleaseRefs();
    }

    lock.lock();
    for (auto& slotPtr : m_commitScratch) {
        RecycleSlotLocked(std::move(slotPtr));
    }
    m_commitScratch.clear();
    m_committingCount = 0u;
    m_activeCount = m_inFlight.size();
    m_slotCv.notify_all();
    if (m_submitted.empty() && m_inFlight.empty()) {
        m_drainCv.notify_all();
    }
}

void StorageQueue::CommitBarrierLocked(std::unique_lock<std::mutex>& lock) noexcept {
    if (m_inFlight.empty() || m_inFlight.front()->entry.kind == EntryKind::Request) {
        return;
    }
    std::unique_ptr<InFlightSlot> barrierSlot = std::move(m_inFlight.front());
    m_inFlight.pop_front();
    m_committingCount = 1u;
    m_activeCount = m_inFlight.size() + 1u;
    lock.unlock();

    QueueEntry& entry = barrierSlot->entry;
    switch (entry.kind) {
    case EntryKind::Status: {
        if (FAILED(entry.preError)) {
            if (entry.statusArray && entry.preError == E_DSTORAGE_QUEUE_CLOSED) {
                entry.statusArray->Complete(entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
            }
            RecordStatusFailure(entry.rawStatusPtr, entry.statusIndex, entry.preError);
        } else if (entry.statusArray) {
            const HRESULT statusHr = m_batchFirstFailure;
            const UINT32 reqs = m_batchReqCount;
            const UINT32 bcFails = m_batchBcPackFailCount;
            const UINT32 otherFails = m_batchOtherFailCount;
            const UINT32 nonBcPackReqs = m_batchNonBcPackReqCount;
            const std::wstring firstFailFile = std::move(m_batchFirstFailFile);
            const std::wstring lastNonBcPackFile = std::move(m_batchLastNonBcPackFile);
            const std::wstring lastReqFile = std::move(m_batchLastReqFile);
            m_batchFirstFailure = S_OK;
            m_batchReqCount = 0u;
            m_batchBcPackFailCount = 0u;
            m_batchOtherFailCount = 0u;
            m_batchNonBcPackReqCount = 0u;
            m_batchFirstFailFile.clear();
            m_batchLastNonBcPackFile.clear();
            m_batchLastReqFile.clear();
            if (FAILED(statusHr)) {
                static std::atomic<UINT64> s_statusFailCount{0};
                const UINT64 sfIdx = s_statusFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (sfIdx <= 32u || (sfIdx & (sfIdx - 1u)) == 0u || (bcFails > 0u && nonBcPackReqs > 0u)) {
                    pc_compat::Trace(
                        "[pc_compat][xcrdapi] status_fail #%llu q=%p idx=%u hr=0x%08lX reqs=%u bcFails=%u otherFails=%u nonBcPackReqs=%u firstFail=%ls lastNonBcPack=%ls lastReq=%ls",
                        static_cast<unsigned long long>(sfIdx), static_cast<const void*>(this),
                        entry.statusIndex, static_cast<unsigned long>(statusHr),
                        reqs, bcFails, otherFails, nonBcPackReqs,
                        firstFailFile.empty() ? L"<none>" : firstFailFile.c_str(),
                        lastNonBcPackFile.empty() ? L"<none>" : lastNonBcPackFile.c_str(),
                        lastReqFile.empty() ? L"<none>" : lastReqFile.c_str());
                }
            }
            if (!entry.statusArray->Complete(entry.statusIndex, statusHr)) {
                RecordStatusFailure(entry.rawStatusPtr, entry.statusIndex, E_DSTORAGE_INDEX_BOUND);
            } else if (m_factory) {
                m_factory->OnStatusCompleted(m_desc.Priority);
            }
        }
        break;
    }
    case EntryKind::Signal: {
        if (FAILED(entry.preError)) {
            RecordSignalFailure(entry.fence, entry.fenceValue, entry.preError);
            if (SUCCEEDED(m_batchFirstFailure)) {
                m_batchFirstFailure = entry.preError;
            }
        } else if (entry.fence) {
            const HRESULT hr = entry.fence->Signal(entry.fenceValue);
            if (FAILED(hr)) {
                RecordSignalFailure(entry.fence, entry.fenceValue, hr);
                if (SUCCEEDED(m_batchFirstFailure)) {
                    m_batchFirstFailure = hr;
                }
            } else if (m_factory) {
                m_factory->OnFenceSignaled(m_desc.Priority);
            }
        }
        break;
    }
    case EntryKind::SetEvent: {
        if (SUCCEEDED(entry.preError) && entry.eventHandle) {
            SetEvent(entry.eventHandle);
        }
        break;
    }
    case EntryKind::Request:
        break;
    }
    entry.ReleaseRefs();

    lock.lock();
    RecycleSlotLocked(std::move(barrierSlot));
    m_committingCount = 0u;
    m_activeCount = m_inFlight.size();
    m_slotCv.notify_all();
    if (m_submitted.empty() && m_inFlight.empty()) {
        m_drainCv.notify_all();
    }
}

void StorageQueue::WorkerLoop() {
    SetThreadPriority(GetCurrentThread(), xcrdapi_internal::ResolveWorkerThreadPriority());
    if (m_factory) {
        const UINT64 affinity = m_factory->CpuAffinity();
        if (affinity != 0ULL) {
            SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(affinity));
        }
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        if (m_inFlight.empty() && TryRunInlineSmallBatchLocked(lock)) {
            continue;
        }

        DispatchPendingLocked(/*fromPoolWorker=*/false);

        if (!m_inFlight.empty()) {
            InFlightSlot* head = m_inFlight.front().get();
            if (head->entry.kind != EntryKind::Request) {
                CommitBarrierLocked(lock);
                continue;
            }
            if (head->state == SlotState::Done) {
                CommitDoneRequestsLocked(lock);
                continue;
            }
            if (head->state == SlotState::Pending) {
                auto it = std::find(m_unfinishedReqs.begin(), m_unfinishedReqs.end(), head);
                if (it != m_unfinishedReqs.end()) {
                    m_unfinishedReqs.erase(it);
                    if (m_pendingReqCount > 0u) {
                        --m_pendingReqCount;
                    }
                }
                head->state = SlotState::Running;
                lock.unlock();
                if (head->cancelFlag.load(std::memory_order_acquire)) {
                    head->skippedCancelled = true;
                    head->cancelledTraced = true;
                    TraceRead(head->entry, "cancelled", nullptr, 0, S_OK);
                } else {
                    ExecuteRequest(head->entry, GetThreadLocalScratch(), head->cancelFlag, head->outcome);
                }
                lock.lock();
                head->state = SlotState::Done;
                continue;
            }
        }

        if (m_submitted.empty() && m_inFlight.empty() && m_committingCount == 0u) {
            m_drainCv.notify_all();
        }

        m_workCv.wait(lock, [this]() {
            return m_stopWorker ||
                   CanDispatchFromSubmittedLocked() ||
                   (!m_inFlight.empty() &&
                    (m_inFlight.front()->entry.kind != EntryKind::Request ||
                     m_inFlight.front()->state == SlotState::Done ||
                     m_inFlight.front()->state == SlotState::Pending));
        });

        if (m_stopWorker && m_submitted.empty() && m_inFlight.empty()) {
            break;
        }
    }
}

} // namespace xcrdapi_internal
