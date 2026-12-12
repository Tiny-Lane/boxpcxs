#include "xcrdapi_bcpack_cache.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {

using xcrdapi_internal::BcPackCacheKey;
using xcrdapi_internal::BcPackDiskCache;

constexpr uint32_t kPayloadBytes = 64;
constexpr size_t kRecordBytes = kPayloadBytes + BcPackDiskCache::kDataHeaderBytes;
using Payload = std::array<uint8_t, kPayloadBytes>;

bool Check(bool condition, const char* detail) {
    if (!condition) std::fprintf(stderr, "FAIL: BCPack cache %s\n", detail);
    return condition;
}

struct CacheDirectory {
    std::wstring path;
    bool Create() {
        wchar_t temp[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(temp), temp);
        if (!length || length >= ARRAYSIZE(temp)) return false;
        auto candidate = std::wstring(temp, length) + L"boxpcxs-bcpack-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        if (!CreateDirectoryW(candidate.c_str(), nullptr)) return false;
        path.swap(candidate);
        return SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", path.c_str()) &&
            SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", L"1") &&
            SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB", L"1");
    }
    ~CacheDirectory() {
        if (path.empty()) return;
        // Only exact fixture names in a directory this process created.
        DeleteFileW((path + L"\\data.bin").c_str());
        DeleteFileW((path + L"\\index.bin").c_str());
        RemoveDirectoryW(path.c_str());
    }
};

struct CacheSession {
    BcPackDiskCache& cache = BcPackDiskCache::Get();
    CacheSession() { cache.OnPoolAcquire(); }
    ~CacheSession() { cache.OnPoolRelease(); }
};

struct ScopedHandle {
    HANDLE handle;
    ~ScopedHandle() { if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

struct Scratch {
    std::array<uint8_t, kRecordBytes> bytes{};
    HANDLE atSnapshot = nullptr;
    HANDLE resumeRead = nullptr;

    static uint8_t* Acquire(void* context, UINT32 size) noexcept {
        auto& scratch = *static_cast<Scratch*>(context);
        if (size > scratch.bytes.size()) return nullptr;
        if (scratch.atSnapshot &&
            (!SetEvent(scratch.atSnapshot) ||
             WaitForSingleObject(scratch.resumeRead, 10000) != WAIT_OBJECT_0)) return nullptr;
        return scratch.bytes.data();
    }

    uint8_t* Read(BcPackDiskCache& cache, const BcPackCacheKey& key) {
        return cache.TryReadHit(key, nullptr, &Acquire, this);
    }

    bool Matches(BcPackDiskCache& cache, const BcPackCacheKey& key, const Payload& expected) {
        const auto* value = Read(cache, key);
        return value && std::memcmp(value, expected.data(), expected.size()) == 0;
    }
};

bool Seek(HANDLE file, LONGLONG offset) {
    LARGE_INTEGER pos{};
    pos.QuadPart = offset;
    return SetFilePointerEx(file, pos, nullptr, FILE_BEGIN) != FALSE;
}

bool PutByte(HANDLE file, LONGLONG offset, uint8_t byte) {
    DWORD written = 0;
    return Seek(file, offset) && WriteFile(file, &byte, 1, &written, nullptr) && written == 1;
}

} // namespace

bool RunBcPackCacheRepairTest() {
    CacheDirectory dir;
    if (!Check(dir.Create(), "create isolated directory")) return false;

    BcPackCacheKey a{};
    a.archiveFileId = 1;
    a.fileSize = 1024;
    a.srcSize = 8;
    a.dstSize = kPayloadBytes;
    a.decoderVersion = BcPackDiskCache::kDecoderVersion;
    a.bcpackMode = 1;
    BcPackCacheKey b = a;
    b.fileOffset = 32;

    Payload aBytes{}, bBytes{};
    aBytes.fill(0x11);
    bBytes.fill(0x22);
    {
        CacheSession session;
        if (!Check(session.cache.CanUseCodec(a.bcpackMode, true), "open for synthetic reference writes")) return false;
        session.cache.EnqueueWrite(b, bBytes.data(), 100);
        session.cache.EnqueueWrite(a, aBytes.data(), 100);
    } // The last reference drains the writer.

    {
        CacheSession session;
        Scratch scratch;
        if (!Check(scratch.Matches(session.cache, a, aBytes) && scratch.Matches(session.cache, b, bBytes),
                   "both keys hit before perturbation")) return false;

        ScopedHandle data{CreateFileW((dir.path + L"\\data.bin").c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)};
        LARGE_INTEGER length{};
        constexpr auto tailByte = static_cast<LONGLONG>(2 * kRecordBytes - 1);
        if (!Check(data.handle != INVALID_HANDLE_VALUE && GetFileSizeEx(data.handle, &length) &&
                   length.QuadPart == tailByte + 1, "B and A are the only records")) return false;
        if (!Check(Seek(data.handle, tailByte) && SetEndOfFile(data.handle),
                   "temporarily shorten only A")) return false;
        const bool shortWasMiss = !scratch.Read(session.cache, a);
        if (!Check(PutByte(data.handle, tailByte, aBytes.back()), "restore original tail byte") ||
            !Check(shortWasMiss && scratch.Matches(session.cache, a, aBytes),
                   "incomplete read misses without losing index entry") ||
            !Check(PutByte(data.handle, tailByte, 0xff), "damage A payload with full length intact")) return false;

        ScopedHandle sampled{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ScopedHandle resume{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (!Check(sampled.handle && resume.handle, "create reader rendezvous")) return false;
        bool lateReaderMiss = false;
        std::thread late([&] {
            Scratch stale{};
            stale.atSnapshot = sampled.handle;
            stale.resumeRead = resume.handle;
            lateReaderMiss = !stale.Read(session.cache, a);
        });

        const bool staleSnapshot = WaitForSingleObject(sampled.handle, 3000) == WAIT_OBJECT_0;
        const bool corruptMiss = staleSnapshot && !scratch.Read(session.cache, a);
        const bool unrelatedHit = corruptMiss && scratch.Matches(session.cache, b, bBytes);
        const bool unchangedBeforeWrite = GetFileSizeEx(data.handle, &length) && length.QuadPart == tailByte + 1;
        bool repaired = false;
        if (unrelatedHit) {
            session.cache.EnqueueWrite(a, aBytes.data(), 200);
            const ULONGLONG deadline = GetTickCount64() + 3000;
            do {
                if ((repaired = scratch.Matches(session.cache, a, aBytes))) break;
                Sleep(5);
            } while (GetTickCount64() < deadline);
        }
        const bool resumed = SetEvent(resume.handle) != FALSE;
        late.join();

        if (!Check(staleSnapshot, "second reader obtained old index location") ||
            !Check(corruptMiss && unrelatedHit, "CRC mismatch is a miss and B still hits") ||
            !Check(unchangedBeforeWrite, "read-side invalidation does not mutate cache on disk") ||
            !Check(repaired, "bad A location no longer blocks re-append") ||
            !Check(resumed && lateReaderMiss && scratch.Matches(session.cache, a, aBytes),
                   "late corrupt snapshot cannot evict the repaired record")) return false;
    }

    CacheSession reopened;
    Scratch scratch;
    if (!Check(scratch.Matches(reopened.cache, a, aBytes) &&
               scratch.Matches(reopened.cache, b, bBytes), "A and B survive close/reopen")) return false;
    std::puts("PASS: BCPack cache corruption repair, transient short read and concurrent replacement");
    return true;
}
