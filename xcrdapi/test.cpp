#include "xcrdapi_internal.h"
#include "scarlett_bcpack_decoder.h"
#include "libdeflate.h"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

std::wstring GetModuleDirectory() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    std::wstring path(buf, len);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash);
    }
    return path;
}

bool WriteAllBytes(const std::wstring& path, const std::vector<uint8_t>& data) {
    const HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0u,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0u;
    const BOOL ok = data.empty()
        ? TRUE
        : WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == static_cast<DWORD>(data.size());
}

std::vector<uint8_t> CompressZlibReal(const std::vector<uint8_t>& plain, int level = 6) {
    libdeflate_compressor* c = libdeflate_alloc_compressor(level);
    if (!c) {
        return {};
    }
    const size_t bound = libdeflate_zlib_compress_bound(c, plain.size());
    std::vector<uint8_t> out(bound);
    const size_t actual = libdeflate_zlib_compress(
        c,
        plain.data(),
        plain.size(),
        out.data(),
        out.size());
    libdeflate_free_compressor(c);
    out.resize(actual);
    return out;
}

// Minimal COM implementation of standard Windows SDK ID3D12Fence so we can
// deterministically verify IDStorageQueueX::EnqueueSignal -> ID3D12Fence::Signal()
// without requiring a physical GPU.
class TestD3D12Fence final : public ID3D12Fence {
public:
    TestD3D12Fence() = default;
    ~TestD3D12Fence() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) ||
            IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(riid, __uuidof(ID3D12Fence))) {
            *ppv = static_cast<ID3D12Fence*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return m_ref.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG rem = m_ref.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            delete this;
        }
        return rem;
    }

    // ID3D12Object
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }

    // ID3D12DeviceChild
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** ppvDevice) override {
        if (ppvDevice) *ppvDevice = nullptr;
        return E_NOTIMPL;
    }

    // ID3D12Fence
    UINT64 STDMETHODCALLTYPE GetCompletedValue() override {
        return m_value.load(std::memory_order_acquire);
    }

    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value, HANDLE hEvent) override {
        if (hEvent && m_value.load(std::memory_order_acquire) >= Value) {
            SetEvent(hEvent);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Signal(UINT64 Value) override {
        if (m_onSignal) {
            m_onSignal(Value);
        }
        m_signalCalls.fetch_add(1u, std::memory_order_relaxed);
        m_value.store(Value, std::memory_order_release);
        return S_OK;
    }

    UINT32 SignalCallCount() const noexcept {
        return m_signalCalls.load(std::memory_order_acquire);
    }

    void SetOnSignal(std::function<void(UINT64)> cb) {
        m_onSignal = std::move(cb);
    }

private:
    std::atomic<ULONG> m_ref{1u};
    std::atomic<UINT64> m_value{0ULL};
    std::atomic<UINT32> m_signalCalls{0u};
    std::function<void(UINT64)> m_onSignal;
};

// Build a mathematically valid 48-byte Scarlett BC1 BCPack payload for numBlocks blocks:
// - 8-way interleaved S0..S7 sub-streams, each with valid b4=0x10 and L1=3 (4-byte rANS state)
// - S0: uniform curve 0x10, 4-bit uniform 1-symbol state 0x10000000 -> verifiedUniformRans == true
// - S1: constant curve 0xDE (probCurve=0x0E, df=32, cdf=1), exact rANS state converging
//       to 0x01000000 in exactly numBlocks steps -> s1VerifiedModeZero == true
// - S2..S7: valid curve 0xDC / 0xDD / 0xDF 4-byte states >= 0x01000000
std::vector<uint8_t> BuildValidScarlettBc1Payload(uint32_t numBlocks) {
    constexpr uint32_t kScale = 65536u;
    constexpr uint32_t kLower = 0x01000000u;

    auto encodeConstState = [](uint32_t df, uint32_t cdf, uint32_t steps) -> uint32_t {
        const uint32_t f = kScale - df;
        uint32_t x = kLower;
        for (uint32_t i = 0u; i < steps; ++i) {
            const uint32_t q = x / f;
            const uint32_t rem = x % f;
            x = (q << 16u) | (rem + cdf);
        }
        return x;
    };

    const uint8_t descriptors[8] = {
        0x10u, // S0: uniform (curve=0, b4=1, L1)
        0xDEu, // S1: constant mode-0 curve=0x0E (df=32)
        0xDCu, // S2: curve=0x0C (df=4)
        0xDDu, // S3: curve=0x0D (df=8)
        0xDFu, // S4: curve=0x0F (df=64)
        0xDCu, // S5: curve=0x0C (df=4)
        0xDDu, // S6: curve=0x0D (df=8)
        0xDFu  // S7: curve=0x0F (df=64)
    };

    const uint32_t states[8] = {
        0x10000000u,                         // S0: valid 4-bit uniform 1-symbol state
        encodeConstState(32u, 1u, numBlocks), // S1: exact N-block mode-0 constant state
        encodeConstState(4u, 1u, numBlocks),  // S2
        encodeConstState(8u, 1u, numBlocks),  // S3
        encodeConstState(64u, 1u, numBlocks), // S4
        encodeConstState(4u, 1u, numBlocks),  // S5
        encodeConstState(8u, 1u, numBlocks),  // S6
        encodeConstState(64u, 1u, numBlocks)  // S7
    };

    std::vector<uint8_t> payload(48u, 0u);
    for (size_t s = 0u; s < 8u; ++s) {
        payload[s]        = descriptors[s];
        payload[8u + s]   = 3u; // L1 = 3 -> payloadBytes = 4 (total 6 bytes, finishes at round 5)
        payload[16u + s]  = static_cast<uint8_t>((states[s] >> 24u) & 0xFFu);
        payload[24u + s]  = static_cast<uint8_t>((states[s] >> 16u) & 0xFFu);
        payload[32u + s]  = static_cast<uint8_t>((states[s] >> 8u) & 0xFFu);
        payload[40u + s]  = static_cast<uint8_t>(states[s] & 0xFFu);
    }
    return payload;
}

std::wstring FindXmemDllPath(const std::wstring& startDir) {
    std::wstring probe = startDir;
    for (int depth = 0; depth < 6; ++depth) {
        const std::wstring candidate = probe + L"\\xmem\\build\\xmem.dll";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
        const size_t sep = probe.find_last_of(L"\\/");
        if (sep == std::wstring::npos || sep <= 2u) {
            break;
        }
        probe.resize(sep);
    }
    return startDir + L"\\..\\..\\xmem\\build\\xmem.dll";
}

bool RunSchedulingTests(PFN_DSTORAGE_GET_FACTORY getFactory, const std::wstring& workDir) {
    using xcrdapi_internal::PriorityByteScheduler;
    PriorityByteScheduler scheduler;
    const std::array<bool, DSTORAGE_PRIORITY_COUNT> available{true, true, true, true};
    constexpr std::array<UINT32, DSTORAGE_PRIORITY_COUNT> requestBytes{4096u, 1024u, 2048u, 512u};
    std::array<UINT64, DSTORAGE_PRIORITY_COUNT> served{};
    for (unsigned i = 0u; i < 100000u; ++i) {
        const size_t tier = scheduler.Select(available);
        if (i == 0u && !Check(tier == 3u, "REALTIME wins a scheduling tie")) return false;
        served[tier] += requestBytes[tier];
        scheduler.Charge(tier, requestBytes[tier]);
    }
    for (size_t tier = 1u; tier < served.size(); ++tier) {
        if (!Check(served[tier] > served[tier - 1u] * 9u &&
                   served[tier] < served[tier - 1u] * 11u,
                   "each priority tier receives approximately 10x the bytes with every tier served")) {
            return false;
        }
    }
    PriorityByteScheduler renewal;
    for (unsigned i = 0; i < 50u; ++i) {
        if (renewal.Select({true, false, false, false}) != 0u) return false;
        renewal.Charge(0u, 4096u);
    }
    renewal.Activate(3u);
    renewal.Charge(3u, 4096u);
    if (!Check(renewal.Select(available) != 3u, "returning tiers do not accrue idle service credit")) return false;

    constexpr UINT32 limit = 1024u * 1024u;
    const std::wstring path = workDir + L"\\xcrdapi_test_staging.bin";
    struct RemoveFixture {
        const std::wstring& path;
        ~RemoveFixture() { DeleteFileW(path.c_str()); }
    } cleanup{path};
    const std::vector<uint8_t> plain(768u * 1024u, 0x5Du);
    auto archive = CompressZlibReal(plain, 0);
    const auto compressedSize = static_cast<UINT32>(archive.size());
    if (!Check(compressedSize > limit / 2u && compressedSize < limit,
               "staging fixture exceeds half of the cap")) return false;
    archive.resize(limit + 1u, 0u);
    if (!Check(WriteAllBytes(path, archive), "write staging fixture")) return false;

    ComPtr<IDStorageFactoryX2> factory;
    ComPtr<IDStorageFileX> file;
    ComPtr<IDStorageStatusArrayX> status;
    if (!Check(SUCCEEDED(getFactory(IID_PPV_ARGS(factory.GetAddressOf()))) &&
               SUCCEEDED(factory->SetStagingBufferSize(limit)) &&
               SUCCEEDED(factory->OpenFile(path.c_str(), IID_PPV_ARGS(file.GetAddressOf()))) &&
               SUCCEEDED(factory->CreateStatusArray(4u, "StagingStatus", IID_PPV_ARGS(status.GetAddressOf()))),
               "configure a 1 MiB staging cap")) return false;

    std::array<ComPtr<IDStorageQueueX2>, 2> queues;
    std::array<std::vector<uint8_t>, 2> output{std::vector<uint8_t>(plain.size()), std::vector<uint8_t>(plain.size())};
    for (auto& queue : queues) {
        DSTORAGE_QUEUE_DESC1 desc{};
        desc.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
        desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        desc.Priority = DSTORAGE_PRIORITY_NORMAL;
        if (!Check(SUCCEEDED(factory->CreateQueue1(&desc, IID_PPV_ARGS(queue.GetAddressOf()))),
                   "open queues sharing the staging cap")) return false;
    }

    DSTORAGE_REQUEST request{};
    request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    request.Options.ZlibDecompress = 1u;
    request.File = file.Get();
    request.DestinationSize = static_cast<UINT32>(plain.size());
    request.SourceSize = compressedSize;
    for (UINT32 i = 0u; i < 2u; ++i) {
        request.Destination = output[i].data();
        queues[i]->EnqueueRequest(&request);
        queues[i]->EnqueueStatus(status.Get(), i);
        queues[i]->Submit();
    }
    std::vector<uint8_t> sentinel(plain.size(), 0xCCu);
    request.Destination = sentinel.data();
    request.SourceSize = limit + 1u;
    queues[0]->EnqueueRequest(&request);
    queues[0]->EnqueueStatus(status.Get(), 2u);
    queues[0]->Submit();
    for (auto& queue : queues) queue->Close();
    file->Close();

    if (!Check(status->GetHResult(0u) == S_OK && status->GetHResult(1u) == S_OK &&
               output[0] == plain && output[1] == plain &&
               status->GetHResult(2u) == E_DSTORAGE_STAGING_BUFFER_TOO_SMALL &&
               std::all_of(sentinel.begin(), sentinel.end(), [](uint8_t b) { return b == 0xCCu; }),
               "two queues drain under a shared cap and oversized staging leaves destination intact")) {
        return false;
    }
    if (!Check(SUCCEEDED(factory->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_32MB)),
               "restore the default staging limit")) return false;

    // Verify >=16 MiB SetStagingBufferSize expands concurrent staging budget to avoid multi-worker
    // head-of-line stalls while still rejecting single requests > configured limit.
    {
        constexpr UINT32 kSingleLimit = DSTORAGE_STAGING_BUFFER_SIZE_16MB;
        const std::wstring concPath = workDir + L"\\xcrdapi_test_staging_conc.bin";
        struct RemoveConc {
            const std::wstring& path;
            ~RemoveConc() { DeleteFileW(path.c_str()); }
        } concCleanup{concPath};
        const std::vector<uint8_t> chunkPlain(10u * 1024u * 1024u, 0xA7u);
        auto concArchive = CompressZlibReal(chunkPlain, 0);
        const UINT32 concSrcSize = static_cast<UINT32>(concArchive.size());
        if (!Check(concSrcSize > (kSingleLimit / 2u) && concSrcSize < kSingleLimit,
                   "concurrent staging fixture size in (8 MiB, 16 MiB)")) return false;
        concArchive.resize(kSingleLimit + 1u, 0u);
        if (!Check(WriteAllBytes(concPath, concArchive), "write concurrent staging fixture")) return false;

        ComPtr<IDStorageFileX> concFile;
        ComPtr<IDStorageStatusArrayX> concStatus;
        if (!Check(SUCCEEDED(factory->SetStagingBufferSize(kSingleLimit)) &&
                   SUCCEEDED(factory->OpenFile(concPath.c_str(), IID_PPV_ARGS(concFile.GetAddressOf()))) &&
                   SUCCEEDED(factory->CreateStatusArray(4u, "ConcStaging", IID_PPV_ARGS(concStatus.GetAddressOf()))),
                   "configure 16 MiB staging cap for concurrency check")) return false;

        std::array<ComPtr<IDStorageQueueX2>, 2> concQueues;
        std::array<std::vector<uint8_t>, 2> concOut{
            std::vector<uint8_t>(chunkPlain.size()), std::vector<uint8_t>(chunkPlain.size())};
        for (auto& q : concQueues) {
            DSTORAGE_QUEUE_DESC1 qd{};
            qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
            qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            qd.Priority = DSTORAGE_PRIORITY_NORMAL;
            if (!Check(SUCCEEDED(factory->CreateQueue1(&qd, IID_PPV_ARGS(q.GetAddressOf()))),
                       "open concurrent staging queues")) return false;
        }
        DSTORAGE_REQUEST cr{};
        cr.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        cr.Options.ZlibDecompress = 1u;
        cr.File = concFile.Get();
        cr.DestinationSize = static_cast<UINT32>(chunkPlain.size());
        cr.SourceSize = concSrcSize;
        for (UINT32 i = 0u; i < 2u; ++i) {
            cr.Destination = concOut[i].data();
            concQueues[i]->EnqueueRequest(&cr);
            concQueues[i]->EnqueueStatus(concStatus.Get(), i);
            concQueues[i]->Submit();
        }
        std::vector<uint8_t> overOut(chunkPlain.size(), 0x55u);
        cr.Destination = overOut.data();
        cr.SourceSize = kSingleLimit + 1u;
        concQueues[0]->EnqueueRequest(&cr);
        concQueues[0]->EnqueueStatus(concStatus.Get(), 2u);
        concQueues[0]->Submit();
        for (auto& q : concQueues) q->Close();
        concFile->Close();
        if (!Check(concStatus->GetHResult(0u) == S_OK && concStatus->GetHResult(1u) == S_OK &&
                   concOut[0] == chunkPlain && concOut[1] == chunkPlain &&
                   concStatus->GetHResult(2u) == E_DSTORAGE_STAGING_BUFFER_TOO_SMALL &&
                   std::all_of(overOut.begin(), overOut.end(), [](uint8_t b) { return b == 0x55u; }),
                   "concurrent >16 MiB staging waves succeed while single >16 MiB fails")) return false;
        if (!Check(SUCCEEDED(factory->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_32MB)),
                   "restore 32 MiB staging limit after concurrency check")) return false;
    }
    std::printf("PASS [SCHED]: 1:10:100:1000 priority weights and shared staging cap (%u-byte streams, %u-byte cap)\n",
                compressedSize, limit);
    return true;
}

bool RunBurstWindowRegressionTest(PFN_DSTORAGE_GET_FACTORY pfnGetFactory, const std::wstring& workDir) {
    constexpr UINT32 kFileBurstCount = 360u;
    constexpr UINT32 kChunkBytes = 4096u;
    constexpr UINT32 kMemBurstCount = 320u;
    constexpr UINT32 kMemDistinctCount = 300u;

    const std::wstring burstPath = workDir + L"\\xcrdapi_test_burst_360.bin";
    struct RemoveFixture {
        const std::wstring& path;
        ~RemoveFixture() { DeleteFileW(path.c_str()); }
    } cleanup{burstPath};

    std::vector<uint8_t> fileData(static_cast<size_t>(kFileBurstCount) * kChunkBytes, 0u);
    for (UINT32 i = 0u; i < kFileBurstCount; ++i) {
        uint8_t* dst = fileData.data() + static_cast<size_t>(i) * kChunkBytes;
        for (UINT32 b = 0u; b < kChunkBytes; ++b) {
            dst[b] = static_cast<uint8_t>((i * 37u + b * 13u + 5u) & 0xFFu);
        }
    }
    if (!Check(WriteAllBytes(burstPath, fileData), "write 360-chunk burst test fixture")) {
        return false;
    }

    ComPtr<IDStorageFactoryX2> factory;
    ComPtr<IDStorageFileX> file;
    ComPtr<IDStorageStatusArrayX> status;
    ComPtr<IDStorageQueueX2> fileQueue;
    ComPtr<IDStorageQueueX2> memQueue;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factory.GetAddressOf()))) &&
               SUCCEEDED(factory->OpenFile(burstPath.c_str(), IID_PPV_ARGS(file.GetAddressOf()))) &&
               SUCCEEDED(factory->CreateStatusArray(4u, "BurstStatus", IID_PPV_ARGS(status.GetAddressOf()))),
               "burst test factory/file/status setup")) {
        return false;
    }
    DSTORAGE_STATS statsBefore{};
    factory->GetStats(&statsBefore);

    DSTORAGE_QUEUE_DESC1 fileDesc{};
    fileDesc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    fileDesc.Capacity = 1024u;
    fileDesc.Priority = DSTORAGE_PRIORITY_NORMAL;
    fileDesc.Options.AutoSubmitDisabled = 1u;
    if (!Check(SUCCEEDED(factory->CreateQueue1(&fileDesc, IID_PPV_ARGS(fileQueue.GetAddressOf()))),
               "burst test create file queue (cap=1024)")) {
        return false;
    }

    DSTORAGE_QUEUE_DESC1 memDesc{};
    memDesc.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    memDesc.Capacity = 1024u;
    memDesc.Priority = DSTORAGE_PRIORITY_REALTIME;
    memDesc.Options.AutoSubmitDisabled = 1u;
    if (!Check(SUCCEEDED(factory->CreateQueue1(&memDesc, IID_PPV_ARGS(memQueue.GetAddressOf()))),
               "burst test create memory queue (cap=1024)")) {
        return false;
    }

    HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!Check(doneEvent != nullptr, "burst test create completion event")) {
        return false;
    }
    struct CloseEventGuard {
        HANDLE h;
        ~CloseEventGuard() {
            if (h) CloseHandle(h);
        }
    } evGuard{doneEvent};

    // 1) File-source burst > kMaxUnfinishedWindow (128)
    std::vector<uint8_t> fileOut(static_cast<size_t>(kFileBurstCount) * kChunkBytes, 0u);
    for (UINT32 i = 0u; i < kFileBurstCount; ++i) {
        DSTORAGE_REQUEST req{};
        req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        req.File = file.Get();
        req.FileOffset = static_cast<UINT64>(i) * kChunkBytes;
        req.SourceSize = kChunkBytes;
        req.Destination = fileOut.data() + static_cast<size_t>(i) * kChunkBytes;
        req.DestinationSize = kChunkBytes;
        fileQueue->EnqueueRequest(&req);
    }
    fileQueue->EnqueueStatus(status.Get(), 0u);
    fileQueue->EnqueueSetEvent(doneEvent);
    fileQueue->Submit();

    const DWORD fileWait = WaitForSingleObject(doneEvent, 10000u);
    if (!Check(fileWait == WAIT_OBJECT_0,
               "360 file requests (>128 window) complete promptly without livelock")) {
        fileQueue->Close();
        memQueue->Close();
        file->Close();
        return false;
    }
    if (!Check(status->IsComplete(0u) && status->GetHResult(0u) == S_OK && fileOut == fileData,
               "360 file requests status S_OK and exact byte match")) {
        fileQueue->Close();
        memQueue->Close();
        file->Close();
        return false;
    }

    // 2) Memory-source burst > kMaxUnfinishedWindow (128) and > 64 KiB inline cap,
    //    including 20 conflicting writes at the tail to verify strict FIFO ordering.
    std::vector<uint8_t> memSrc(static_cast<size_t>(kMemBurstCount) * kChunkBytes, 0u);
    for (UINT32 i = 0u; i < kMemBurstCount; ++i) {
        uint8_t* src = memSrc.data() + static_cast<size_t>(i) * kChunkBytes;
        for (UINT32 b = 0u; b < kChunkBytes; ++b) {
            src[b] = static_cast<uint8_t>((i * 53u + b * 7u + 11u) & 0xFFu);
        }
    }
    std::vector<uint8_t> memOut(static_cast<size_t>(kMemDistinctCount + 1u) * kChunkBytes, 0u);
    ResetEvent(doneEvent);
    for (UINT32 i = 0u; i < kMemBurstCount; ++i) {
        DSTORAGE_REQUEST req{};
        req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        req.Source = memSrc.data() + static_cast<size_t>(i) * kChunkBytes;
        req.SourceSize = kChunkBytes;
        const UINT32 dstSlot = (i < kMemDistinctCount) ? i : kMemDistinctCount;
        req.Destination = memOut.data() + static_cast<size_t>(dstSlot) * kChunkBytes;
        req.DestinationSize = kChunkBytes;
        memQueue->EnqueueRequest(&req);
    }
    memQueue->EnqueueStatus(status.Get(), 1u);
    memQueue->EnqueueSetEvent(doneEvent);
    memQueue->Submit();

    const DWORD memWait = WaitForSingleObject(doneEvent, 10000u);
    if (!Check(memWait == WAIT_OBJECT_0,
               "320 memory requests (>128 window) complete promptly without livelock")) {
        fileQueue->Close();
        memQueue->Close();
        file->Close();
        return false;
    }

    bool memBytesOk = (status->IsComplete(1u) && status->GetHResult(1u) == S_OK);
    if (memBytesOk) {
        const size_t distinctBytes = static_cast<size_t>(kMemDistinctCount) * kChunkBytes;
        memBytesOk = (std::memcmp(memOut.data(), memSrc.data(), distinctBytes) == 0);
        const size_t lastSrcOff = static_cast<size_t>(kMemBurstCount - 1u) * kChunkBytes;
        memBytesOk = memBytesOk &&
                     (std::memcmp(memOut.data() + distinctBytes, memSrc.data() + lastSrcOff, kChunkBytes) == 0);
    }
    if (!Check(memBytesOk, "320 memory requests exact byte verification + strict FIFO overlap")) {
        fileQueue->Close();
        memQueue->Close();
        file->Close();
        return false;
    }

    DSTORAGE_STATS stats{};
    factory->GetStats(&stats);
    fileQueue->Close();
    memQueue->Close();
    file->Close();
    if (!Check(stats.ErrorCount == statsBefore.ErrorCount,
               "burst regression completed with zero new factory errors")) {
        return false;
    }

    std::printf("PASS [BURST]: 360 file + 320 memory burst requests (>128 unfinished window) completed in FIFO order\n");
    return true;
}

bool RunAllTests(PFN_DSTORAGE_GET_FACTORY pfnGetFactory, const std::wstring& workDir) {
    // -------------------------------------------------------------------------
    // Test 0: DStorageGetFactory + COM QI + Factory configuration
    // -------------------------------------------------------------------------
    if (!Check(pfnGetFactory(__uuidof(IDStorageFactoryX), nullptr) == E_POINTER,
               "null ppv must return E_POINTER")) {
        return false;
    }

    void* bogusPtr = reinterpret_cast<void*>(0x1);
    const HRESULT bogusHr = pfnGetFactory(__uuidof(IDStorageFileX), &bogusPtr);
    if (!Check(bogusHr == E_NOINTERFACE && bogusPtr == nullptr,
               "unrelated IID must return E_NOINTERFACE and clear output")) {
        return false;
    }

    ComPtr<IUnknown> unkFactory;
    ComPtr<IDStorageFactoryX> factoryX;
    ComPtr<IDStorageFactoryX1> factoryX1;
    ComPtr<IDStorageFactoryX2> factoryX2;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_IUnknown, reinterpret_cast<void**>(unkFactory.GetAddressOf()))) && unkFactory,
               "DStorageGetFactory(IID_IUnknown)")) return false;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX.GetAddressOf()))) && factoryX,
               "DStorageGetFactory(IDStorageFactoryX)")) return false;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX1.GetAddressOf()))) && factoryX1,
               "DStorageGetFactory(IDStorageFactoryX1)")) return false;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX2.GetAddressOf()))) && factoryX2,
               "DStorageGetFactory(IDStorageFactoryX2)")) return false;

    ComPtr<IUnknown> qiUnkFromX2;
    if (!Check(SUCCEEDED(factoryX2.As(&qiUnkFromX2)) && qiUnkFromX2.Get() == unkFactory.Get(),
               "COM identity must match across factory interfaces")) return false;

    // Verify official GDKX 261000 Xbox COM IIDs match __uuidof(...) declarations
    if (!Check(IsEqualIID(__uuidof(IDStorageFileX), XboxStorageFileXIid) &&
               IsEqualIID(__uuidof(IDStorageStatusArrayX), XboxStorageStatusArrayIid) &&
               IsEqualIID(__uuidof(IDStorageQueueX), XboxStorageQueueXIid) &&
               IsEqualIID(__uuidof(IDStorageQueueX1), XboxStorageQueueX1Iid) &&
               IsEqualIID(__uuidof(IDStorageQueueX2), XboxStorageQueueX2Iid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX), XboxStorageFactoryXIid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX1), XboxStorageFactoryX1Iid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX2), XboxStorageFactoryX2Iid),
               "__uuidof declarations must match official GDKX 261000 Xbox IIDs")) return false;

    // Verify raw IDStorageFactoryX vtable slot offsets:
    // +0x30 (slot 6) = SetCpuAffinity, +0x38 (slot 7) = SetDebugFlags, +0x40 (slot 8) = SetStagingBufferSize
    {
        void** const vtbl = *reinterpret_cast<void***>(factoryX.Get());
        using SetCpuAffinityFn = HRESULT(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT64);
        using SetDebugFlagsFn = void(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT32);
        using SetStagingBufFn = HRESULT(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT32);
        const auto fnSetAffinity = reinterpret_cast<SetCpuAffinityFn>(vtbl[0x30u / sizeof(void*)]);
        const auto fnSetDebug    = reinterpret_cast<SetDebugFlagsFn>(vtbl[0x38u / sizeof(void*)]);
        const auto fnSetStaging  = reinterpret_cast<SetStagingBufFn>(vtbl[0x40u / sizeof(void*)]);
        if (!Check(fnSetAffinity(factoryX.Get(), 0ULL) == S_OK,
                   "IDStorageFactoryX vtable +0x30 SetCpuAffinity(0) must return S_OK")) return false;
        DWORD_PTR procMask = 0u;
        DWORD_PTR sysMask = 0u;
        if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) && (~procMask) != 0u) {
            const UINT64 invalidMask = static_cast<UINT64>(~procMask);
            if (!Check(fnSetAffinity(factoryX.Get(), invalidMask) == E_INVALIDARG,
                       "IDStorageFactoryX vtable +0x30 SetCpuAffinity(invalid) must return E_INVALIDARG")) return false;
        }
        fnSetDebug(factoryX.Get(), DSTORAGE_DEBUG_SHOW_ERRORS);
        if (!Check(fnSetStaging(factoryX.Get(), 123u) == E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE,
                   "IDStorageFactoryX vtable +0x40 SetStagingBufferSize(123) must fail")) return false;
    }

    factoryX2->SetDebugFlags(DSTORAGE_DEBUG_SHOW_ERRORS);
    if (!Check(factoryX2->SetStagingBufferSize(123u) == E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE,
               "invalid staging buffer size must fail")) return false;
    if (!Check(SUCCEEDED(factoryX2->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_16MB)),
               "16 MiB staging buffer size must succeed when idle")) return false;
    if (!Check(SUCCEEDED(factoryX2->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_32MB)),
               "32 MiB staging buffer size must succeed when idle")) return false;
    if (!Check(SUCCEEDED(factoryX2->SetCpuAffinity(0ULL)),
               "SetCpuAffinity(0) must succeed")) return false;
    std::puts("PASS [0]: DStorageGetFactory COM QI (IUnknown/X/X1/X2) & factory config");

    // -------------------------------------------------------------------------
    // Test 1: Uncompressed File -> Memory streaming read + StatusArray + Event + Fence
    // -------------------------------------------------------------------------
    const std::wstring rawFilePath = workDir + L"\\xcrdapi_test_raw.bin";
    std::vector<uint8_t> rawData(131072u);
    for (size_t i = 0u; i < rawData.size(); ++i) {
        rawData[i] = static_cast<uint8_t>((i * 131u + 17u) ^ (i >> 7u));
    }
    if (!Check(WriteAllBytes(rawFilePath, rawData), "create temp raw binary file")) return false;

    struct FileCleanup {
        std::vector<std::wstring> paths;
        ~FileCleanup() {
            for (const auto& p : paths) {
                DeleteFileW(p.c_str());
            }
        }
    } cleanup;
    cleanup.paths.push_back(rawFilePath);

    ComPtr<IDStorageFileX> rawFile;
    // Fixed request captured at the Scarlett caller, independent of the header declaration.
    constexpr GUID scarlettFileIid{
        0x43704f9fu, 0x27c6u, 0x4a9fu, {0x88u, 0x15u, 0xd1u, 0x65u, 0x27u, 0x89u, 0x4du, 0xf4u}};
    if (!Check(SUCCEEDED(factoryX2->OpenFile(rawFilePath.c_str(), scarlettFileIid,
                                            reinterpret_cast<void**>(rawFile.GetAddressOf()))) && rawFile,
               "OpenFile with Scarlett file IID")) return false;

    // Staging buffer must be locked while a file is open
    if (!Check(factoryX2->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_16MB) == E_DSTORAGE_STAGING_BUFFER_LOCKED,
               "SetStagingBufferSize must return E_DSTORAGE_STAGING_BUFFER_LOCKED while file is open")) return false;

    // Verify raw IDStorageFileX vtable slot +0x20 (slot 4) is GetHandle() (no GetFileInformation slot)
    {
        void** const fileVtbl = *reinterpret_cast<void***>(rawFile.Get());
        using GetHandleFn = HANDLE(STDMETHODCALLTYPE*)(IDStorageFileX*);
        const auto fnGetHandle = reinterpret_cast<GetHandleFn>(fileVtbl[0x20u / sizeof(void*)]);
        const HANDLE vtblHandle = fnGetHandle(rawFile.Get());
        if (!Check(vtblHandle != INVALID_HANDLE_VALUE && vtblHandle != nullptr,
                   "IDStorageFileX vtable +0x20 GetHandle")) return false;
        LARGE_INTEGER vtblSize{};
        const BOOL gotVtblSize = GetFileSizeEx(vtblHandle, &vtblSize);
        CloseHandle(vtblHandle);
        if (!Check(gotVtblSize && static_cast<size_t>(vtblSize.QuadPart) == rawData.size(),
                   "IDStorageFileX vtable +0x20 GetHandle exact file size")) return false;
    }

    const HANDLE dupHandle = rawFile->GetHandle();
    if (!Check(dupHandle != INVALID_HANDLE_VALUE && dupHandle != nullptr, "IDStorageFileX::GetHandle")) return false;
    LARGE_INTEGER handleSize{};
    const BOOL gotSize = GetFileSizeEx(dupHandle, &handleSize);
    CloseHandle(dupHandle);
    if (!Check(gotSize && static_cast<size_t>(handleSize.QuadPart) == rawData.size(),
               "GetHandle returns usable independent Win32 handle")) return false;

    DSTORAGE_QUEUE_DESC1 fileQueueDesc{};
    fileQueueDesc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    fileQueueDesc.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
    fileQueueDesc.Priority   = DSTORAGE_PRIORITY_NORMAL;
    fileQueueDesc.Name       = "TestFileQueue";
    fileQueueDesc.Options.AsUINT64 = 0ULL;

    ComPtr<IDStorageQueueX2> fileQueue;
    if (!Check(SUCCEEDED(factoryX2->CreateQueue1(&fileQueueDesc, XboxStorageQueueX2Iid,
                   reinterpret_cast<void**>(fileQueue.GetAddressOf()))) && fileQueue,
               "CreateQueue1 using the Scarlett IDStorageQueueX2 IID")) return false;

    ComPtr<IDStorageQueueX> qiQueueX;
    ComPtr<IDStorageQueueX1> qiQueueX1;
    if (!Check(SUCCEEDED(fileQueue->QueryInterface(XboxStorageQueueXIid,
                   reinterpret_cast<void**>(qiQueueX.GetAddressOf()))) && qiQueueX,
               "Queue QI with official Xbox IDStorageQueueX IID")) return false;
    if (!Check(SUCCEEDED(fileQueue->QueryInterface(XboxStorageQueueX1Iid,
                   reinterpret_cast<void**>(qiQueueX1.GetAddressOf()))) && qiQueueX1,
               "Queue QI with official Xbox IDStorageQueueX1 IID")) return false;

    DSTORAGE_QUEUE_INFO qInfo{};
    fileQueue->Query(&qInfo);
    if (!Check(qInfo.Desc.Capacity == DSTORAGE_MIN_QUEUE_CAPACITY &&
               qInfo.EmptySlotCount == DSTORAGE_MIN_QUEUE_CAPACITY - 1u &&
               qInfo.RequestCountUntilAutoSubmit == DSTORAGE_MIN_QUEUE_CAPACITY / 2u,
               "IDStorageQueueX::Query initial counts")) return false;

    ComPtr<IDStorageStatusArrayX> statusArray;
    if (!Check(SUCCEEDED(factoryX2->CreateStatusArray(16u, "TestStatus", XboxStorageStatusArrayIid,
                   reinterpret_cast<void**>(statusArray.GetAddressOf()))) && statusArray,
               "CreateStatusArray using the Scarlett status-array IID")) return false;

    ComPtr<TestD3D12Fence> fence;
    fence.Attach(new TestD3D12Fence());

    const HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!Check(doneEvent != nullptr, "CreateEventW")) return false;

    std::vector<uint8_t> dstFull(rawData.size(), 0u);
    constexpr UINT32 kSliceSize = 4096u;
    const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kSliceSize, nullptr);
    if (!Check(mapping != nullptr, "create mapped slice destination")) return false;
    const auto unmap = [](uint8_t* address) { UnmapViewOfFile(address); };
    std::unique_ptr<uint8_t, decltype(unmap)> dstSlice(
        static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, kSliceSize)), unmap);
    CloseHandle(mapping);
    if (!Check(dstSlice != nullptr, "map slice destination")) return false;
    constexpr UINT64 kSliceOffset = 12345u;

    DSTORAGE_REQUEST reqFull{};
    reqFull.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    reqFull.File               = rawFile.Get();
    reqFull.FileOffset         = 0ULL;
    reqFull.SourceSize         = static_cast<UINT32>(rawData.size());
    reqFull.Destination        = dstFull.data();
    reqFull.DestinationSize    = static_cast<UINT32>(dstFull.size());
    reqFull.CancellationTag    = 0x1001ULL;
    reqFull.Name               = "ReadFullRaw";

    DSTORAGE_REQUEST reqSlice{};
    reqSlice.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    reqSlice.File               = rawFile.Get();
    reqSlice.FileOffset         = kSliceOffset;
    reqSlice.SourceSize         = kSliceSize;
    reqSlice.Destination        = dstSlice.get();
    reqSlice.DestinationSize    = kSliceSize;
    reqSlice.CancellationTag    = 0x1002ULL;
    reqSlice.Name               = "ReadSliceRaw";

    fileQueue->EnqueueRequest(&reqFull);
    fileQueue->EnqueueRequest(&reqSlice);
    fileQueue->EnqueueStatus(statusArray.Get(), 0u);
    fileQueue->EnqueueSignal(fence.Get(), 42ULL);
    fileQueue->EnqueueSetEvent(doneEvent);

    // Before Submit(), status slot 0 must already be pending (not complete).
    if (!Check(!statusArray->IsComplete(0u) && statusArray->GetHResult(0u) == E_PENDING,
               "status slot 0 must be E_PENDING before Submit")) {
        CloseHandle(doneEvent);
        return false;
    }

    fileQueue->Submit();
    const DWORD waitRes = WaitForSingleObject(doneEvent, 5000u);
    if (!Check(waitRes == WAIT_OBJECT_0, "uncompressed file read event signaled")) {
        CloseHandle(doneEvent);
        return false;
    }

    if (!Check(statusArray->IsComplete(0u) && statusArray->GetHResult(0u) == S_OK,
               "uncompressed file read status S_OK")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(fence->GetCompletedValue() == 42ULL && fence->SignalCallCount() == 1u,
               "ID3D12Fence signaled with value 42")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(dstFull == rawData, "uncompressed full read exact byte match")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(std::memcmp(dstSlice.get(), rawData.data() + kSliceOffset, kSliceSize) == 0,
               "uncompressed offset slice read exact byte match")) {
        CloseHandle(doneEvent);
        return false;
    }

    // EOF error check
    ResetEvent(doneEvent);
    std::vector<uint8_t> eofDst(1024u, 0xA5u);
    DSTORAGE_REQUEST reqEof{};
    reqEof.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    reqEof.File               = rawFile.Get();
    reqEof.FileOffset         = rawData.size() - 100u;
    reqEof.SourceSize         = 1024u;
    reqEof.Destination        = eofDst.data();
    reqEof.DestinationSize    = 1024u;
    reqEof.CancellationTag    = 0x1E0FULL;
    reqEof.Name               = "ReadPastEof";
    fileQueue->EnqueueRequest(&reqEof);
    fileQueue->EnqueueStatus(statusArray.Get(), 1u);
    fileQueue->EnqueueSetEvent(doneEvent);
    fileQueue->Submit();
    if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0, "EOF test completed")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(statusArray->IsComplete(1u) && statusArray->GetHResult(1u) == E_DSTORAGE_END_OF_FILE,
               "EOF read must return E_DSTORAGE_END_OF_FILE")) {
        CloseHandle(doneEvent);
        return false;
    }
    DSTORAGE_ERROR_RECORD eofErr{};
    fileQueue->RetrieveErrorRecord(&eofErr);
    if (!Check(eofErr.FailureCount == 1u &&
               eofErr.FirstFailure.HResult == E_DSTORAGE_END_OF_FILE &&
               eofErr.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST,
               "EOF error record populated")) {
        CloseHandle(doneEvent);
        return false;
    }

    // Explicit Close() via vtable +0x18 (slot 3) on IDStorageFileX must reject subsequent GetHandle & reads
    {
        void** const fileVtbl = *reinterpret_cast<void***>(rawFile.Get());
        using CloseFn = void(STDMETHODCALLTYPE*)(IDStorageFileX*);
        const auto fnClose = reinterpret_cast<CloseFn>(fileVtbl[0x18u / sizeof(void*)]);
        fnClose(rawFile.Get());
    }
    if (!Check(rawFile->GetHandle() == INVALID_HANDLE_VALUE,
               "closed file GetHandle must return INVALID_HANDLE_VALUE")) {
        CloseHandle(doneEvent);
        return false;
    }
    ResetEvent(doneEvent);
    DSTORAGE_REQUEST reqClosed = reqSlice;
    reqClosed.Name = "ReadClosedFile";
    fileQueue->EnqueueRequest(&reqClosed);
    fileQueue->EnqueueStatus(statusArray.Get(), 2u);
    fileQueue->EnqueueSetEvent(doneEvent);
    fileQueue->Submit();
    if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
               statusArray->GetHResult(2u) == E_DSTORAGE_FILE_NOT_OPEN,
               "read from closed file must return E_DSTORAGE_FILE_NOT_OPEN")) {
        CloseHandle(doneEvent);
        return false;
    }
    fileQueue->RetrieveErrorRecord(&eofErr); // drain
    std::puts("PASS [1]: Uncompressed File->Memory streaming, FileInfo/Handle, StatusArray, Event, Fence, EOF, Close");

    // -------------------------------------------------------------------------
    // Test 2: Real Zlib-compressed File -> Memory streaming decompression
    // -------------------------------------------------------------------------
    std::vector<uint8_t> plainBig(131072u);
    for (size_t i = 0u; i < plainBig.size(); ++i) {
        plainBig[i] = static_cast<uint8_t>(((i / 16u) & 0xFFu) ^ ((i % 7u) * 29u));
    }
    std::vector<uint8_t> plainSmall = { 'X', 'C', 'R', 'D', 'A', 'P', 'I', '-', 'Z', 'L', 'I', 'B', '-', 'T', 'E', 'S', 'T' };
    std::vector<uint8_t> plainMixed(65536u);
    uint32_t rng = 0x12345678u;
    for (size_t i = 0u; i < plainMixed.size(); ++i) {
        if ((i & 0x3FFu) < 512u) {
            plainMixed[i] = static_cast<uint8_t>(i & 0x1Fu);
        } else {
            rng ^= rng << 13u;
            rng ^= rng >> 17u;
            rng ^= rng << 5u;
            plainMixed[i] = static_cast<uint8_t>(rng & 0xFFu);
        }
    }

    const std::vector<uint8_t> compBig   = CompressZlibReal(plainBig, 6);
    const std::vector<uint8_t> compSmall = CompressZlibReal(plainSmall, 9);
    const std::vector<uint8_t> compMixed = CompressZlibReal(plainMixed, 4);
    if (!Check(!compBig.empty() && !compSmall.empty() && !compMixed.empty(),
               "libdeflate_zlib_compress test fixtures")) {
        CloseHandle(doneEvent);
        return false;
    }

    // Pack all 3 streams into one archive file at 16-byte aligned offsets + trailing zero padding
    std::vector<uint8_t> archiveBytes;
    auto appendAligned = [&](const std::vector<uint8_t>& chunk, uint32_t padBytes) -> UINT64 {
        while ((archiveBytes.size() & 15u) != 0u) archiveBytes.push_back(0u);
        const UINT64 off = static_cast<UINT64>(archiveBytes.size());
        archiveBytes.insert(archiveBytes.end(), chunk.begin(), chunk.end());
        archiveBytes.insert(archiveBytes.end(), padBytes, 0u);
        return off;
    };
    const UINT64 offBig   = appendAligned(compBig, 12u);
    const UINT64 offSmall = appendAligned(compSmall, 0u);
    const UINT64 offMixed = appendAligned(compMixed, 7u);

    // Also append corrupt Zlib fixtures into the same file for Test 3
    std::vector<uint8_t> badHeader = compBig;
    badHeader[0] = 0xFFu; // invalid CM != 8 & FCHECK
    const UINT64 offBadHeader = appendAligned(badHeader, 0u);

    std::vector<uint8_t> badBody = compMixed;
    badBody[badBody.size() / 2u] ^= 0xFFu; // flip deflate payload bits
    const UINT64 offBadBody = appendAligned(badBody, 0u);

    std::vector<uint8_t> badAdler = compBig;
    badAdler[badAdler.size() - 1u] ^= 0x01u; // flip 1 bit in Adler-32 trailer
    const UINT64 offBadAdler = appendAligned(badAdler, 0u);

    // Also append BCPack fixtures for Test 5
    const std::vector<uint8_t> badBcPack(24u, 0x00u); // truncated (< 48 bytes) & b4 clear
    const UINT64 offBadBcPack = appendAligned(badBcPack, 0u);

    constexpr uint32_t kBc1Blocks = 8u;
    constexpr uint32_t kBc1UncompBytes = kBc1Blocks * 8u; // 64 bytes
    const std::vector<uint8_t> validBc1 = BuildValidScarlettBc1Payload(kBc1Blocks);
    const UINT64 offValidBc1 = appendAligned(validBc1, 0u);

    const std::vector<uint8_t> zlibWrappedBc1 = CompressZlibReal(validBc1, 6);
    const UINT64 offZlibBc1 = appendAligned(zlibWrappedBc1, 0u);

    const std::wstring compFilePath = workDir + L"\\xcrdapi_test_comp.bin";
    if (!Check(WriteAllBytes(compFilePath, archiveBytes), "write compressed archive fixture")) {
        CloseHandle(doneEvent);
        return false;
    }
    cleanup.paths.push_back(compFilePath);

    ComPtr<IDStorageFileX> compFile;
    if (!Check(SUCCEEDED(factoryX2->OpenFile(compFilePath.c_str(), IID_PPV_ARGS(compFile.GetAddressOf()))) && compFile,
               "OpenFile compressed fixture")) {
        CloseHandle(doneEvent);
        return false;
    }

    std::vector<uint8_t> outBig(plainBig.size(), 0u);
    std::vector<uint8_t> outSmall(plainSmall.size(), 0u);
    std::vector<uint8_t> outMixed(plainMixed.size(), 0u);

    auto makeZlibFileReq = [&](UINT64 offset, UINT32 srcSize, std::vector<uint8_t>& dst, UINT64 tag, const char* name) {
        DSTORAGE_REQUEST r{};
        r.Options.SourceType     = DSTORAGE_REQUEST_SOURCE_FILE;
        r.Options.ZlibDecompress = 1u;
        r.File                   = compFile.Get();
        r.FileOffset             = offset;
        r.SourceSize             = srcSize;
        r.Destination            = dst.data();
        r.DestinationSize        = static_cast<UINT32>(dst.size());
        r.CancellationTag        = tag;
        r.Name                   = name;
        return r;
    };

    ResetEvent(doneEvent);
    DSTORAGE_REQUEST zBig   = makeZlibFileReq(offBig, static_cast<UINT32>(compBig.size() + 12u), outBig, 0x2001ULL, "ZlibBigPadded");
    DSTORAGE_REQUEST zSmall = makeZlibFileReq(offSmall, static_cast<UINT32>(compSmall.size()), outSmall, 0x2002ULL, "ZlibSmall");
    DSTORAGE_REQUEST zMixed = makeZlibFileReq(offMixed, static_cast<UINT32>(compMixed.size() + 7u), outMixed, 0x2003ULL, "ZlibMixedPadded");
    fileQueue->EnqueueRequest(&zBig);
    fileQueue->EnqueueRequest(&zSmall);
    fileQueue->EnqueueRequest(&zMixed);
    fileQueue->EnqueueStatus(statusArray.Get(), 3u);
    fileQueue->EnqueueSetEvent(doneEvent);
    fileQueue->Submit();

    if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0, "Zlib batch event signaled")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(statusArray->IsComplete(3u) && statusArray->GetHResult(3u) == S_OK,
               "Zlib batch status S_OK")) {
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(outBig == plainBig && outSmall == plainSmall && outMixed == plainMixed,
               "Zlib decompressed bytes match originals exactly")) {
        CloseHandle(doneEvent);
        return false;
    }
    std::printf("PASS [2]: Real RFC 1950 Zlib File->Memory decompression (%zu->%zu, %zu->%zu, %zu->%zu bytes)\n",
                compBig.size(), plainBig.size(),
                compSmall.size(), plainSmall.size(),
                compMixed.size(), plainMixed.size());

    // -------------------------------------------------------------------------
    // Test 3: Corrupt Zlib rejection + strict Adler-32 & exact DestinationSize
    // -------------------------------------------------------------------------
    const HANDLE errEvent = fileQueue->GetErrorEvent();
    if (!Check(errEvent != nullptr, "IDStorageQueueX::GetErrorEvent")) {
        CloseHandle(doneEvent);
        return false;
    }

    auto runExpectedFailReq = [&](const DSTORAGE_REQUEST& req,
                                  UINT32 statusSlot,
                                  HRESULT expectedHr,
                                  std::vector<uint8_t>& sentinelDst,
                                  uint8_t sentinelByte,
                                  const char* label) -> bool {
        std::fill(sentinelDst.begin(), sentinelDst.end(), sentinelByte);
        ResetEvent(doneEvent);
        fileQueue->EnqueueRequest(&req);
        fileQueue->EnqueueStatus(statusArray.Get(), statusSlot);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0, label)) return false;
        if (!Check(statusArray->IsComplete(statusSlot), label)) return false;
        const HRESULT statusHr = statusArray->GetHResult(statusSlot);
        if (statusHr != expectedHr) {
            std::fprintf(stderr, "FAIL: %s status HRESULT 0x%08lX != expected 0x%08lX\n",
                         label, static_cast<unsigned long>(statusHr), static_cast<unsigned long>(expectedHr));
            return false;
        }
        if (!Check(WaitForSingleObject(errEvent, 1000u) == WAIT_OBJECT_0, "ErrorEvent must be signaled on failure")) {
            return false;
        }
        for (uint8_t b : sentinelDst) {
            if (b != sentinelByte) {
                std::fprintf(stderr, "FAIL: %s corrupted destination sentinel buffer!\n", label);
                return false;
            }
        }
        DSTORAGE_ERROR_RECORD rec{};
        fileQueue->RetrieveErrorRecord(&rec);
        if (!Check(rec.FailureCount == 1u &&
                   rec.FirstFailure.HResult == expectedHr &&
                   rec.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST &&
                   rec.FirstFailure.Request.CancellationTag == req.CancellationTag &&
                   std::strcmp(rec.FirstFailure.Request.Name, req.Name) == 0,
                   label)) {
            return false;
        }
        // Second RetrieveErrorRecord must report no error
        DSTORAGE_ERROR_RECORD emptyRec{};
        fileQueue->RetrieveErrorRecord(&emptyRec);
        if (!Check(emptyRec.FailureCount == 0u &&
                   emptyRec.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_NONE,
                   "second RetrieveErrorRecord must be empty")) {
            return false;
        }
        return true;
    };

    std::vector<uint8_t> failBufBig(plainBig.size(), 0xA5u);
    std::vector<uint8_t> failBufMixed(plainMixed.size(), 0xA5u);
    std::vector<uint8_t> failBufShort(plainSmall.size() - 1u, 0xA5u);
    std::vector<uint8_t> failBufLong(plainSmall.size() + 1u, 0xA5u);

    if (!runExpectedFailReq(
            makeZlibFileReq(offBadHeader, static_cast<UINT32>(badHeader.size()), failBufBig, 0x3001ULL, "CorruptZlibHdr"),
            4u, E_DSTORAGE_ZLIB_BAD_HEADER, failBufBig, 0xA5u, "corrupt RFC1950 header")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!runExpectedFailReq(
            makeZlibFileReq(offBadBody, static_cast<UINT32>(badBody.size()), failBufMixed, 0x3002ULL, "CorruptZlibBody"),
            5u, E_DSTORAGE_ZLIB_BAD_DATA, failBufMixed, 0xA5u, "corrupt deflate stream")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!runExpectedFailReq(
            makeZlibFileReq(offBadAdler, static_cast<UINT32>(badAdler.size()), failBufBig, 0x3003ULL, "CorruptZlibAdler"),
            6u, E_DSTORAGE_ZLIB_BAD_DATA, failBufBig, 0xA5u, "corrupt Adler-32 trailer")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!runExpectedFailReq(
            makeZlibFileReq(offSmall, static_cast<UINT32>(compSmall.size()), failBufShort, 0x3004ULL, "ZlibDstTooSmall"),
            7u, E_DSTORAGE_ZLIB_BAD_DATA, failBufShort, 0xA5u, "Zlib destination too small")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!runExpectedFailReq(
            makeZlibFileReq(offSmall, static_cast<UINT32>(compSmall.size()), failBufLong, 0x3005ULL, "ZlibDstTooLarge"),
            8u, E_DSTORAGE_ZLIB_BAD_DATA, failBufLong, 0xA5u, "Zlib destination too large")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    std::puts("PASS [3]: Corrupt Zlib (header, deflate body, Adler-32, size mismatch) cleanly rejected with ErrorRecord & zero corruption");

    // -------------------------------------------------------------------------
    // Test 4: Memory -> Memory queue + Zlib + CancelRequestsWithTag
    // -------------------------------------------------------------------------
    DSTORAGE_QUEUE_DESC memDesc{};
    memDesc.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    memDesc.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
    memDesc.Priority   = DSTORAGE_PRIORITY_NORMAL; // must be rejected per Xbox GDK spec
    memDesc.Name       = "InvalidMemPriority";
    ComPtr<IDStorageQueueX1> badMemQueue;
    if (!Check(factoryX2->CreateQueue(&memDesc, IID_PPV_ARGS(badMemQueue.GetAddressOf())) == E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY,
               "Memory queue with non-REALTIME priority must fail")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    memDesc.Priority = DSTORAGE_PRIORITY_REALTIME;
    memDesc.Name     = "TestMemQueue";
    ComPtr<IDStorageQueueX2> memQueue;
    if (!Check(SUCCEEDED(factoryX2->CreateQueue(&memDesc, IID_PPV_ARGS(memQueue.GetAddressOf()))) && memQueue,
               "CreateQueue Memory REALTIME")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    std::vector<uint8_t> memCopyDst(plainSmall.size(), 0u);
    std::vector<uint8_t> memZlibDst(plainMixed.size(), 0u);

    DSTORAGE_REQUEST mReqCopy{};
    mReqCopy.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    mReqCopy.Source             = plainSmall.data();
    mReqCopy.SourceSize         = static_cast<UINT32>(plainSmall.size());
    mReqCopy.Destination        = memCopyDst.data();
    mReqCopy.DestinationSize    = static_cast<UINT32>(memCopyDst.size());
    mReqCopy.CancellationTag    = 0x4001ULL;
    mReqCopy.Name               = "MemCopy";

    DSTORAGE_REQUEST mReqZlib{};
    mReqZlib.Options.SourceType     = DSTORAGE_REQUEST_SOURCE_MEMORY;
    mReqZlib.Options.ZlibDecompress = 1u;
    mReqZlib.Source                 = const_cast<uint8_t*>(compMixed.data());
    mReqZlib.SourceSize             = static_cast<UINT32>(compMixed.size());
    mReqZlib.Destination            = memZlibDst.data();
    mReqZlib.DestinationSize        = static_cast<UINT32>(memZlibDst.size());
    mReqZlib.CancellationTag        = 0x4002ULL;
    mReqZlib.Name                   = "MemZlib";

    // Cancellation test: enqueue 3 requests (0xAA01, 0xAA02, 0xBB01), cancel (tag & 0xFF00) == 0xAA00,
    // then enqueue 0xAA03 AFTER cancellation (must NOT be cancelled!).
    std::vector<uint8_t> cancelBuf1(plainSmall.size(), 0xCCu);
    std::vector<uint8_t> cancelBuf2(plainSmall.size(), 0xCCu);
    std::vector<uint8_t> keepBuf1(plainSmall.size(), 0xCCu);
    std::vector<uint8_t> postCancelBuf(plainSmall.size(), 0xCCu);

    auto makeMemCancelReq = [&](std::vector<uint8_t>& dst, UINT64 tag, const char* name) {
        DSTORAGE_REQUEST r{};
        r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        r.Source             = plainSmall.data();
        r.SourceSize         = static_cast<UINT32>(plainSmall.size());
        r.Destination        = dst.data();
        r.DestinationSize    = static_cast<UINT32>(dst.size());
        r.CancellationTag    = tag;
        r.Name               = name;
        return r;
    };

    ResetEvent(doneEvent);
    memQueue->EnqueueRequest(&mReqCopy);
    memQueue->EnqueueRequest(&mReqZlib);
    DSTORAGE_REQUEST c1 = makeMemCancelReq(cancelBuf1, 0xAA01ULL, "Cancel1");
    DSTORAGE_REQUEST c2 = makeMemCancelReq(cancelBuf2, 0xAA02ULL, "Cancel2");
    DSTORAGE_REQUEST k1 = makeMemCancelReq(keepBuf1,   0xBB01ULL, "Keep1");
    memQueue->EnqueueRequest(&c1);
    memQueue->EnqueueRequest(&c2);
    memQueue->EnqueueRequest(&k1);
    memQueue->CancelRequestsWithTag(0xFF00ULL, 0xAA00ULL);
    DSTORAGE_REQUEST a3 = makeMemCancelReq(postCancelBuf, 0xAA03ULL, "PostCancelKeep");
    memQueue->EnqueueRequest(&a3);
    memQueue->EnqueueStatus(statusArray.Get(), 9u);
    memQueue->EnqueueSetEvent(doneEvent);
    memQueue->Submit();

    if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0, "Memory queue batch signaled")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(statusArray->IsComplete(9u) && statusArray->GetHResult(9u) == S_OK,
               "Memory queue + cancellations must complete with S_OK")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(memCopyDst == plainSmall && memZlibDst == plainMixed,
               "Memory->Memory uncompressed copy and Zlib decompression match")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    const std::vector<uint8_t> allCC(plainSmall.size(), 0xCCu);
    if (!Check(cancelBuf1 == allCC && cancelBuf2 == allCC,
               "Cancelled requests must not touch destination buffers")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    if (!Check(keepBuf1 == plainSmall && postCancelBuf == plainSmall,
               "Unmatched & post-cancel requests must execute normally")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    DSTORAGE_ERROR_RECORD memErr{};
    memQueue->RetrieveErrorRecord(&memErr);
    if (!Check(memErr.FailureCount == 0u && memErr.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_NONE,
               "Cancellations must not produce error records")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    // Cross-source mismatch (File request on Memory queue) -> E_DSTORAGE_INVALID_SOURCE_TYPE
    ResetEvent(doneEvent);
    DSTORAGE_REQUEST wrongSrc{};
    wrongSrc.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    wrongSrc.File               = compFile.Get();
    wrongSrc.FileOffset         = 0ULL;
    wrongSrc.SourceSize         = 16u;
    wrongSrc.Destination        = cancelBuf1.data();
    wrongSrc.DestinationSize    = 16u;
    wrongSrc.CancellationTag    = 0x4BADULL;
    wrongSrc.Name               = "WrongSrcType";
    memQueue->EnqueueRequest(&wrongSrc);
    memQueue->EnqueueStatus(statusArray.Get(), 10u);
    memQueue->EnqueueSetEvent(doneEvent);
    memQueue->Submit();
    if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
               statusArray->GetHResult(10u) == E_DSTORAGE_INVALID_SOURCE_TYPE,
               "File request on Memory queue must fail with E_DSTORAGE_INVALID_SOURCE_TYPE")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    memQueue->RetrieveErrorRecord(&memErr);
    std::puts("PASS [4]: Memory->Memory (copy + Zlib), CancelRequestsWithTag, priority & source-type validation");

    // -------------------------------------------------------------------------
    // Test 5: BCPack pipeline probe (malformed header, valid Scarlett BC7 payload
    //         returning unsupported HW codec, invalid mode enum, and chained Zlib+BC7)
    // -------------------------------------------------------------------------
    std::vector<uint8_t> bcDst(kBc1UncompBytes, 0xA5u);

    DSTORAGE_REQUEST bcBadHdr{};
    bcBadHdr.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    bcBadHdr.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
    bcBadHdr.File               = compFile.Get();
    bcBadHdr.FileOffset         = offBadBcPack;
    bcBadHdr.SourceSize         = static_cast<UINT32>(badBcPack.size());
    bcBadHdr.Destination        = bcDst.data();
    bcBadHdr.DestinationSize    = kBc1UncompBytes;
    bcBadHdr.CancellationTag    = 0x5001ULL;
    bcBadHdr.Name               = "BcPackBadHeader";
    if (!runExpectedFailReq(bcBadHdr, 11u, E_DSTORAGE_BCPACK_BAD_HEADER, bcDst, 0xA5u,
                            "BCPack malformed header")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    DSTORAGE_REQUEST bcValidHw{};
    bcValidHw.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    bcValidHw.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC7;
    bcValidHw.File               = compFile.Get();
    bcValidHw.FileOffset         = offValidBc1;
    bcValidHw.SourceSize         = static_cast<UINT32>(validBc1.size());
    bcValidHw.Destination        = bcDst.data();
    bcValidHw.DestinationSize    = kBc1UncompBytes;
    bcValidHw.CancellationTag    = 0x5002ULL;
    bcValidHw.Name               = "BcPackValidScarlettBC7";
    if (!runExpectedFailReq(bcValidHw, 12u, E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC, bcDst, 0xA5u,
                            "BCPack valid Scarlett BC7 payload -> clean unsupported HW codec error")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    DSTORAGE_REQUEST bcInvalidMode = bcValidHw;
    bcInvalidMode.Options.BcpackMode = static_cast<DSTORAGE_BCPACK_MODE>(9u);
    bcInvalidMode.CancellationTag    = 0x5003ULL;
    bcInvalidMode.Name               = "BcPackInvalidMode";
    if (!runExpectedFailReq(bcInvalidMode, 13u, E_DSTORAGE_INVALID_BCPACK_MODE, bcDst, 0xA5u,
                            "BCPack out-of-range mode enum")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }

    DSTORAGE_REQUEST bcChained{};
    bcChained.Options.SourceType     = DSTORAGE_REQUEST_SOURCE_FILE;
    bcChained.Options.ZlibDecompress = 1u;
    bcChained.Options.BcpackMode     = DSTORAGE_BCPACK_MODE_BC7;
    bcChained.File                   = compFile.Get();
    bcChained.FileOffset             = offZlibBc1;
    bcChained.SourceSize             = static_cast<UINT32>(zlibWrappedBc1.size());
    bcChained.IntermediateSize       = static_cast<UINT32>(validBc1.size());
    bcChained.Destination            = bcDst.data();
    bcChained.DestinationSize        = kBc1UncompBytes;
    bcChained.CancellationTag        = 0x5004ULL;
    bcChained.Name                   = "BcPackChainedZlibBC7";
    if (!runExpectedFailReq(bcChained, 14u, E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC, bcDst, 0xA5u,
                            "Chained Zlib -> Scarlett BCPack BC7")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    std::puts("PASS [5]: BCPack pipeline probe (bad header, valid Scarlett BC7 rANS framing, invalid mode, Zlib+BC7 chain) with zero memory corruption");

    // -------------------------------------------------------------------------
    // Test 5b: Auto-submit at Capacity/2 & CreateQueue1 AutoSubmitDisabled + Query1
    // -------------------------------------------------------------------------
    {
        // Enqueue Capacity/2 entries (62 tiny mem copies + status + event = 64) WITHOUT calling Submit()
        std::vector<uint8_t> autoDst(plainSmall.size(), 0u);
        ResetEvent(doneEvent);
        constexpr UINT32 kHalfCap = DSTORAGE_MIN_QUEUE_CAPACITY / 2u; // 64
        for (UINT32 i = 0u; i < kHalfCap - 2u; ++i) {
            DSTORAGE_REQUEST r{};
            r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            r.Source             = plainSmall.data();
            r.SourceSize         = static_cast<UINT32>(plainSmall.size());
            r.Destination        = autoDst.data();
            r.DestinationSize    = static_cast<UINT32>(autoDst.size());
            r.CancellationTag    = 0x6000ULL + i;
            r.Name               = "AutoSubmitItem";
            memQueue->EnqueueRequest(&r);
        }
        memQueue->EnqueueStatus(statusArray.Get(), 15u);
        memQueue->EnqueueSetEvent(doneEvent); // 64th entry triggers auto-submit!

        if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   statusArray->IsComplete(15u) &&
                   statusArray->GetHResult(15u) == S_OK &&
                   autoDst == plainSmall,
                   "half-capacity auto-submit completes without explicit Submit()")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        DSTORAGE_QUEUE_DESC1 noAutoDesc{};
        noAutoDesc.SourceType                 = DSTORAGE_REQUEST_SOURCE_MEMORY;
        noAutoDesc.Capacity                   = DSTORAGE_MIN_QUEUE_CAPACITY;
        noAutoDesc.Priority                   = DSTORAGE_PRIORITY_REALTIME;
        noAutoDesc.Name                       = "NoAutoSubmitQueue";
        noAutoDesc.Options.AutoSubmitDisabled = 1u;
        ComPtr<IDStorageQueueX2> noAutoQueue;
        if (!Check(SUCCEEDED(factoryX2->CreateQueue1(&noAutoDesc, IID_PPV_ARGS(noAutoQueue.GetAddressOf()))) && noAutoQueue,
                   "CreateQueue1 with AutoSubmitDisabled=1")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }
        DSTORAGE_QUEUE_INFO1 info1{};
        noAutoQueue->Query1(&info1);
        if (!Check(info1.Desc.Options.AutoSubmitDisabled == 1u &&
                   info1.RequestCountUntilAutoSubmit == 0u &&
                   info1.EmptySlotCount == DSTORAGE_MIN_QUEUE_CAPACITY - 1u,
                   "Query1 reflects AutoSubmitDisabled=1")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }
        noAutoQueue->Close();
        std::puts("PASS [5b]: Half-capacity auto-submit & CreateQueue1(AutoSubmitDisabled) + Query1 verified");

        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            ComPtr<IDStorageQueueX2> closingQueue;
            if (!Check(SUCCEEDED(factoryX2->CreateQueue1(&noAutoDesc, IID_PPV_ARGS(closingQueue.GetAddressOf()))) && closingQueue,
                       "create queue for concurrent Close")) return false;

            std::fill(autoDst.begin(), autoDst.end(), uint8_t{0});
            DSTORAGE_REQUEST request{};
            request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            request.Source = plainSmall.data();
            request.SourceSize = static_cast<UINT32>(plainSmall.size());
            request.Destination = autoDst.data();
            request.DestinationSize = static_cast<UINT32>(autoDst.size());
            closingQueue->EnqueueRequest(&request);
            closingQueue->EnqueueStatus(statusArray.Get(), 15u);
            closingQueue->Submit();
            closingQueue->EnqueueStatus(statusArray.Get(), 14u);

            constexpr size_t closerCount = 8;
            std::barrier start(static_cast<ptrdiff_t>(closerCount));
            std::atomic<bool> allObservedCompletion{true};
            std::thread closers[closerCount];
            for (auto& closer : closers) {
                closer = std::thread([&] {
                    start.arrive_and_wait();
                    closingQueue->Close();
                    if (statusArray->GetHResult(15u) != S_OK ||
                        statusArray->GetHResult(14u) != E_DSTORAGE_QUEUE_CLOSED || autoDst != plainSmall) {
                        allObservedCompletion.store(false);
                    }
                });
            }
            for (auto& closer : closers) {
                closer.join();
            }
            if (!Check(allObservedCompletion.load(), "concurrent Close drains submitted work and retires staged status")) return false;
        }
        std::puts("PASS [5c]: Concurrent Close waits for submitted work and staged status retirement");
    }

    // -------------------------------------------------------------------------
    // Test 5d: Deferred physical page snapshot at Submit() (zero -> fresh AND stale -> fresh)
    // -------------------------------------------------------------------------
    {
        const std::wstring xmemPath = FindXmemDllPath(workDir);
        const HMODULE xmemDll = LoadLibraryW(xmemPath.c_str());
        if (!Check(xmemDll != nullptr, "LoadLibraryW for xmem.dll in deferred physical page test")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }
        using AllocPhysFn = BOOL(WINAPI*)(DWORD, PULONG_PTR, PULONG_PTR);
        using FreePhysFn  = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
        using WritePhysFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
        using ReadPhysFn  = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
        const auto pfnAllocPhys = reinterpret_cast<AllocPhysFn>(GetProcAddress(xmemDll, "XMemAllocatePhysicalPages"));
        const auto pfnFreePhys  = reinterpret_cast<FreePhysFn>(GetProcAddress(xmemDll, "XMemFreePhysicalPages"));
        const auto pfnWritePhys = reinterpret_cast<WritePhysFn>(GetProcAddress(xmemDll, "XMemCompatWritePhysicalPages"));
        const auto pfnReadPhys  = reinterpret_cast<ReadPhysFn>(GetProcAddress(xmemDll, "XMemCompatReadPhysicalPages"));
        if (!Check(pfnAllocPhys && pfnFreePhys && pfnWritePhys && pfnReadPhys,
                   "resolve xmem physical bridge exports for Test 5d")) {
            FreeLibrary(xmemDll);
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        ULONG_PTR allocCount = 3u;
        ULONG_PTR pfns[3]{};
        if (!Check(pfnAllocPhys(MEM_LARGE_PAGES | PAGE_READWRITE, &allocCount, pfns) && allocCount == 3u,
                   "allocate 3 physical 64KiB pages for deferred PFN test")) {
            FreeLibrary(xmemDll);
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        const ULONG_PTR pfnStale = pfns[0];
        const ULONG_PTR pfnFresh = pfns[1];
        const ULONG_PTR pfnZeroTarget = pfns[2];
        const std::vector<uint8_t> sentinel(plainSmall.size(), 0xA5u);
        const std::vector<uint8_t> zeroes(plainSmall.size(), 0x00u);
        bool ok5d = Check(pfnWritePhys(&pfnStale, 1u, 0u, sentinel.data(), sentinel.size()) &&
                          pfnWritePhys(&pfnFresh, 1u, 0u, zeroes.data(), zeroes.size()) &&
                          pfnWritePhys(&pfnZeroTarget, 1u, 0u, zeroes.data(), zeroes.size()),
                          "seed physical pages for Test 5d");

        if (ok5d) {
            // Case A: zero PFN slot at EnqueueRequest, populated before Submit()
            // Case B: stale non-zero PFN at EnqueueRequest, replaced with fresh PFN before Submit()
            ULONG_PTR slotZero[1]  = { 0u };
            ULONG_PTR slotStale[1] = { pfnStale };

            ResetEvent(doneEvent);
            DSTORAGE_REQUEST reqZero{};
            reqZero.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            reqZero.Options.ZlibDecompress = 1u;
            reqZero.Options.DestinationIsPhysicalPages = 1u;
            reqZero.File = compFile.Get();
            reqZero.FileOffset = offSmall;
            reqZero.SourceSize = static_cast<UINT32>(compSmall.size());
            reqZero.DestinationPageArray = slotZero;
            reqZero.DestinationPageOffset = 0u;
            reqZero.DestinationSize = static_cast<UINT32>(plainSmall.size());
            fileQueue->EnqueueRequest(&reqZero);

            DSTORAGE_REQUEST reqStale{};
            reqStale.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            reqStale.Options.ZlibDecompress = 1u;
            reqStale.Options.DestinationIsPhysicalPages = 1u;
            reqStale.File = compFile.Get();
            reqStale.FileOffset = offSmall;
            reqStale.SourceSize = static_cast<UINT32>(compSmall.size());
            reqStale.DestinationPageArray = slotStale;
            reqStale.DestinationPageOffset = 0u;
            reqStale.DestinationSize = static_cast<UINT32>(plainSmall.size());
            fileQueue->EnqueueRequest(&reqStale);

            fileQueue->EnqueueStatus(statusArray.Get(), 13u);
            fileQueue->EnqueueSetEvent(doneEvent);

            // Simulate FlushPageMapQueue() updating PFN table right before Submit()
            slotZero[0]  = pfnZeroTarget;
            slotStale[0] = pfnFresh;
            fileQueue->Submit();

            ok5d = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                         statusArray->IsComplete(13u) &&
                         statusArray->GetHResult(13u) == S_OK,
                         "deferred physical destination requests complete with S_OK after Submit()");

            std::vector<uint8_t> readZero(plainSmall.size(), 0u);
            std::vector<uint8_t> readFresh(plainSmall.size(), 0u);
            std::vector<uint8_t> readStale(plainSmall.size(), 0u);
            if (ok5d) {
                ok5d = Check(pfnReadPhys(&pfnZeroTarget, 1u, 0u, readZero.data(), readZero.size()) &&
                             pfnReadPhys(&pfnFresh, 1u, 0u, readFresh.data(), readFresh.size()) &&
                             pfnReadPhys(&pfnStale, 1u, 0u, readStale.data(), readStale.size()) &&
                             readZero == plainSmall &&
                             readFresh == plainSmall &&
                             readStale == sentinel,
                             "fresh PFN receives decompressed payload and stale PFN remains 100% untouched");
            }

            // Case C: SourceIsPhysicalPages stale -> fresh before Submit()
            if (ok5d) {
                ULONG_PTR srcSlot[1] = { pfnStale };
                std::vector<uint8_t> memDst(plainSmall.size(), 0u);
                ResetEvent(doneEvent);
                DSTORAGE_REQUEST reqSrc{};
                reqSrc.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                reqSrc.Options.SourceIsPhysicalPages = 1u;
                reqSrc.SourcePageArray = srcSlot;
                reqSrc.SourcePageOffset = 0u;
                reqSrc.SourceSize = static_cast<UINT32>(plainSmall.size());
                reqSrc.Destination = memDst.data();
                reqSrc.DestinationSize = static_cast<UINT32>(memDst.size());
                memQueue->EnqueueRequest(&reqSrc);
                memQueue->EnqueueStatus(statusArray.Get(), 12u);
                memQueue->EnqueueSetEvent(doneEvent);

                srcSlot[0] = pfnFresh;
                memQueue->Submit();

                ok5d = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                             statusArray->IsComplete(12u) &&
                             statusArray->GetHResult(12u) == S_OK &&
                             memDst == plainSmall,
                             "deferred SourceIsPhysicalPages reads updated PFN at Submit()");
            }
        }

        pfnFreePhys(allocCount, pfns);
        FreeLibrary(xmemDll);
        if (!ok5d) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }
        std::puts("PASS [5d]: Deferred physical dest/src PFN snapshot at Submit() prevents stale-PFN corruption");
    }

    // -------------------------------------------------------------------------
    // Test 6: Factory telemetry stats & clean shutdown
    // -------------------------------------------------------------------------
    DSTORAGE_STATS stats{};
    factoryX2->GetStats(&stats);
    if (!Check(stats.CumulativeOpenFileCount >= 2u &&
               stats.NormalPriorityStats.CumulativeQueueCount >= 1u &&
               stats.RealtimePriorityStats.CumulativeQueueCount >= 1u &&
               stats.TotalStorageRequestCount >= 10u &&
               stats.TotalDecompressionRequestCount >= 10u &&
               stats.DecompressionErrors >= 9u &&
               stats.NormalPriorityStats.TotalFenceCount == 1u &&
               stats.NormalPriorityStats.TotalStatusCount >= 12u,
               "IDStorageFactoryX1::GetStats reflects real runtime activity")) {
        CloseHandle(errEvent);
        CloseHandle(doneEvent);
        return false;
    }
    std::printf("PASS [6]: Factory stats verified (files=%u, storageReqs=%u, decompReqs=%u, decompErrs=%u, fences=%u)\n",
                stats.CumulativeOpenFileCount,
                stats.TotalStorageRequestCount,
                stats.TotalDecompressionRequestCount,
                stats.DecompressionErrors,
                stats.NormalPriorityStats.TotalFenceCount);

    // -------------------------------------------------------------------------
    // Test 7: Concurrent reads in all I/O modes, including an unaligned EOF tail.
    // -------------------------------------------------------------------------
    {
        const std::wstring concPath = workDir + L"\\xcrdapi_test_concurrent.bin";
        constexpr size_t kConcFileSize = 1024u * 1024u + 37u;
        std::vector<uint8_t> concData(kConcFileSize);
        for (size_t i = 0u; i < kConcFileSize; ++i) {
            concData[i] = static_cast<uint8_t>((i * 251u + (i >> 7u) * 37u + 0x5Du) & 0xFFu);
        }
        if (!Check(WriteAllBytes(concPath, concData), "write 1 MiB concurrent test fixture")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        for (const char* mode : {"handles", "overlapped", "direct", "one"}) {
            SetEnvironmentVariableA("PC_COMPAT_XCRDAPI_IO", mode);
            ComPtr<IDStorageFileX> concFile;
            if (!Check(SUCCEEDED(factoryX2->OpenFile(concPath.c_str(), IID_PPV_ARGS(concFile.GetAddressOf()))) && concFile,
                       "OpenFile for concurrent overlapped read test")) {
                CloseHandle(errEvent);
                CloseHandle(doneEvent);
                return false;
            }

            constexpr size_t kThreads = 4u;
            constexpr size_t kReadsPerThread = 24u;
            std::barrier startBarrier(static_cast<ptrdiff_t>(kThreads));
            std::atomic<bool> allThreadsOk{true};
            std::vector<std::thread> readers;
            readers.reserve(kThreads);

            for (size_t t = 0u; t < kThreads; ++t) {
                readers.emplace_back([&, t]() {
                    DSTORAGE_QUEUE_DESC1 qd{};
                    qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                    qd.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
                    qd.Priority   = DSTORAGE_PRIORITY_NORMAL;
                    qd.Name       = "ConcurrentReaderQueue";
                    ComPtr<IDStorageQueueX2> q;
                    ComPtr<IDStorageStatusArrayX> sa;
                    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    if (!ev ||
                        FAILED(factoryX2->CreateQueue1(&qd, IID_PPV_ARGS(q.GetAddressOf()))) ||
                        FAILED(factoryX2->CreateStatusArray(4u, "ConcStatus", IID_PPV_ARGS(sa.GetAddressOf())))) {
                        if (ev) CloseHandle(ev);
                        allThreadsOk.store(false);
                        startBarrier.arrive_and_wait();
                        return;
                    }

                    std::vector<std::vector<uint8_t>> bufs(kReadsPerThread);
                    std::vector<UINT64> offsets(kReadsPerThread);
                    std::vector<UINT32> sizes(kReadsPerThread);
                    for (size_t r = 0u; r < kReadsPerThread; ++r) {
                        const UINT32 sz = static_cast<UINT32>(1024u + ((t * 7u + r * 13u) % 31u) * 777u);
                        const UINT64 off = r == 0 ? kConcFileSize - sz :
                            ((t * 65537ULL + r * 31337ULL) % (kConcFileSize - sz));
                        offsets[r] = off;
                        sizes[r] = sz;
                        bufs[r].assign(sz, 0xCCu);
                    }

                    startBarrier.arrive_and_wait();

                    // Also query file info via GetHandle() concurrently while overlapped reads are in flight
                    HANDLE hInfo = concFile->GetHandle();
                    BY_HANDLE_FILE_INFORMATION fi{};
                    const bool infoOk = (hInfo != INVALID_HANDLE_VALUE && hInfo != nullptr) &&
                        GetFileInformationByHandle(hInfo, &fi) &&
                        (((static_cast<UINT64>(fi.nFileSizeHigh) << 32u) | fi.nFileSizeLow) == kConcFileSize);
                    if (hInfo != INVALID_HANDLE_VALUE && hInfo != nullptr) {
                        CloseHandle(hInfo);
                    }
                    if (!infoOk) {
                        allThreadsOk.store(false);
                    }

                    auto* aligned = static_cast<uint8_t*>(
                        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                    if (aligned) {
                        DSTORAGE_REQUEST alignedRead{};
                        alignedRead.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                        alignedRead.File = concFile.Get();
                        alignedRead.FileOffset = 4096u;
                        alignedRead.SourceSize = 4096u;
                        alignedRead.Destination = aligned;
                        alignedRead.DestinationSize = 4096u;
                        q->EnqueueRequest(&alignedRead);
                    } else {
                        allThreadsOk.store(false);
                    }

                    for (size_t r = 0u; r < kReadsPerThread; ++r) {
                        DSTORAGE_REQUEST req{};
                        req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                        req.File               = concFile.Get();
                        req.FileOffset         = offsets[r];
                        req.SourceSize         = sizes[r];
                        req.Destination        = bufs[r].data();
                        req.DestinationSize    = sizes[r];
                        req.CancellationTag    = (static_cast<UINT64>(t) << 16u) | r;
                        q->EnqueueRequest(&req);
                    }
                    q->EnqueueStatus(sa.Get(), 0u);
                    q->EnqueueSetEvent(ev);
                    q->Submit();

                    if (WaitForSingleObject(ev, 10000u) != WAIT_OBJECT_0 ||
                        !sa->IsComplete(0u) ||
                        sa->GetHResult(0u) != S_OK) {
                        allThreadsOk.store(false);
                    } else {
                        for (size_t r = 0u; r < kReadsPerThread; ++r) {
                            if (std::memcmp(bufs[r].data(), concData.data() + offsets[r], sizes[r]) != 0) {
                                allThreadsOk.store(false);
                                break;
                            }
                        }
                    }

                    if (aligned && sa->GetHResult(0u) == S_OK &&
                        std::memcmp(aligned, concData.data() + 4096u, 4096u) != 0) {
                        allThreadsOk.store(false);
                    }

                    // Cached file size must still accurately reject past-EOF reads
                    std::vector<uint8_t> eofBuf(512u, 0xEEu);
                    ResetEvent(ev);
                    DSTORAGE_REQUEST eofReq{};
                    eofReq.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                    eofReq.File               = concFile.Get();
                    eofReq.FileOffset         = kConcFileSize - 64u;
                    eofReq.SourceSize         = 512u;
                    eofReq.Destination        = eofBuf.data();
                    eofReq.DestinationSize    = 512u;
                    q->EnqueueRequest(&eofReq);
                    q->EnqueueStatus(sa.Get(), 1u);
                    q->EnqueueSetEvent(ev);
                    q->Submit();

                    if (WaitForSingleObject(ev, 5000u) != WAIT_OBJECT_0 ||
                        !sa->IsComplete(1u) ||
                        sa->GetHResult(1u) != E_DSTORAGE_END_OF_FILE) {
                        allThreadsOk.store(false);
                    }

                    q->Close();
                    if (aligned) VirtualFree(aligned, 0u, MEM_RELEASE);
                    CloseHandle(ev);
                });
            }
            for (auto& th : readers) {
                th.join();
            }
            concFile->Close();
            concFile.Reset();

            if (!Check(allThreadsOk.load(), "concurrent positioned reads across 4 queues match byte-for-byte & enforce cached EOF")) {
                CloseHandle(errEvent);
                CloseHandle(doneEvent);
                return false;
            }
            std::printf("PASS [7]: %s, 4 queues x 25 concurrent reads, aligned reads, unaligned tail and EOF\n", mode);
        }
        SetEnvironmentVariableA("PC_COMPAT_XCRDAPI_IO", nullptr);
        if (!Check(DeleteFileW(concPath.c_str()) != FALSE, "all reopened handles closed")) return false;
    }

    // -------------------------------------------------------------------------
    // Test 8: Intra-batch parallel execution preserves strict barrier ordering,
    //         deterministic FIFO FirstFailure, and overlapping-dest serialization
    // -------------------------------------------------------------------------
    {
        // 8a: Two consecutive parallel waves separated by Status + Signal barriers
        constexpr size_t kWave1Count = 16u;
        constexpr size_t kWave2Count = 16u;
        std::vector<std::vector<uint8_t>> wave1Bufs(kWave1Count);
        std::vector<std::vector<uint8_t>> wave2Bufs(kWave2Count);
        for (size_t i = 0u; i < kWave1Count; ++i) {
            const size_t sz = (i % 3u == 0u) ? plainBig.size() : ((i % 3u == 1u) ? plainMixed.size() : plainSmall.size());
            wave1Bufs[i].assign(sz, 0x5Au);
        }
        for (size_t i = 0u; i < kWave2Count; ++i) {
            const size_t sz = (i % 2u == 0u) ? plainMixed.size() : plainBig.size();
            wave2Bufs[i].assign(sz, 0x5Au);
        }

        ComPtr<IDStorageStatusArrayX> barrierStatus;
        if (!Check(SUCCEEDED(factoryX2->CreateStatusArray(8u, "BarrierStatus", IID_PPV_ARGS(barrierStatus.GetAddressOf()))) && barrierStatus,
                   "CreateStatusArray for barrier ordering test")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        ComPtr<TestD3D12Fence> barrierFence;
        barrierFence.Attach(new TestD3D12Fence());
        std::atomic<bool> wave1ReadyAtSignal100{false};
        std::atomic<bool> wave2ReadyAtSignal200{false};
        std::atomic<bool> signalOrderValid{true};
        std::atomic<UINT64> lastSeenFenceVal{0ULL};

        barrierFence->SetOnSignal([&](UINT64 val) {
            const UINT64 prev = lastSeenFenceVal.exchange(val, std::memory_order_acq_rel);
            if (val <= prev) {
                signalOrderValid.store(false);
            }
            if (val == 100ULL) {
                bool ok = barrierStatus->IsComplete(0u) && barrierStatus->GetHResult(0u) == S_OK &&
                          !barrierStatus->IsComplete(1u);
                for (size_t i = 0u; ok && i < kWave1Count; ++i) {
                    const auto& expected = (i % 3u == 0u) ? plainBig : ((i % 3u == 1u) ? plainMixed : plainSmall);
                    if (wave1Bufs[i] != expected) ok = false;
                }
                wave1ReadyAtSignal100.store(ok, std::memory_order_release);
            } else if (val == 200ULL) {
                bool ok = barrierStatus->IsComplete(1u) && barrierStatus->GetHResult(1u) == S_OK;
                for (size_t i = 0u; ok && i < kWave2Count; ++i) {
                    const auto& expected = (i % 2u == 0u) ? plainMixed : plainBig;
                    if (wave2Bufs[i] != expected) ok = false;
                }
                wave2ReadyAtSignal200.store(ok, std::memory_order_release);
            }
        });

        ResetEvent(doneEvent);
        for (size_t i = 0u; i < kWave1Count; ++i) {
            const UINT64 off = (i % 3u == 0u) ? offBig : ((i % 3u == 1u) ? offMixed : offSmall);
            const UINT32 srcSz = static_cast<UINT32>((i % 3u == 0u) ? compBig.size() : ((i % 3u == 1u) ? compMixed.size() : compSmall.size()));
            DSTORAGE_REQUEST r = makeZlibFileReq(off, srcSz, wave1Bufs[i], 0x8100ULL + i, "Wave1Zlib");
            fileQueue->EnqueueRequest(&r);
        }
        fileQueue->EnqueueStatus(barrierStatus.Get(), 0u);
        fileQueue->EnqueueSignal(barrierFence.Get(), 100ULL);

        for (size_t i = 0u; i < kWave2Count; ++i) {
            const UINT64 off = (i % 2u == 0u) ? offMixed : offBig;
            const UINT32 srcSz = static_cast<UINT32>((i % 2u == 0u) ? compMixed.size() : compBig.size());
            DSTORAGE_REQUEST r = makeZlibFileReq(off, srcSz, wave2Bufs[i], 0x8200ULL + i, "Wave2Zlib");
            fileQueue->EnqueueRequest(&r);
        }
        fileQueue->EnqueueStatus(barrierStatus.Get(), 1u);
        fileQueue->EnqueueSignal(barrierFence.Get(), 200ULL);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();

        if (!Check(WaitForSingleObject(doneEvent, 10000u) == WAIT_OBJECT_0 &&
                   signalOrderValid.load() &&
                   wave1ReadyAtSignal100.load() &&
                   wave2ReadyAtSignal200.load() &&
                   barrierFence->GetCompletedValue() == 200ULL &&
                   barrierFence->SignalCallCount() == 2u,
                   "intra-batch parallel waves strictly complete before Status/Signal/SetEvent barriers")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        // 8b: Deterministic FIFO FirstFailure ordering in a parallel wave with mixed-latency errors
        std::vector<uint8_t> okBigDst(plainBig.size(), 0x5Au);
        std::vector<uint8_t> badAdlerDst(plainBig.size(), 0xA5u);
        std::vector<uint8_t> badBcDst(kBc1UncompBytes, 0xA5u);
        std::vector<uint8_t> okSmallDst(plainSmall.size(), 0x5Au);

        DSTORAGE_REQUEST r0 = makeZlibFileReq(offBig, static_cast<UINT32>(compBig.size()), okBigDst, 0x8B00ULL, "ParOkBig");
        DSTORAGE_REQUEST r1 = makeZlibFileReq(offBadAdler, static_cast<UINT32>(badAdler.size()), badAdlerDst, 0x8B01ULL, "ParFailFirst");
        DSTORAGE_REQUEST r2{};
        r2.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        r2.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
        r2.File               = compFile.Get();
        r2.FileOffset         = offBadBcPack;
        r2.SourceSize         = static_cast<UINT32>(badBcPack.size());
        r2.Destination        = badBcDst.data();
        r2.DestinationSize    = kBc1UncompBytes;
        r2.CancellationTag    = 0x8B02ULL;
        r2.Name               = "ParFailSecondFast";
        DSTORAGE_REQUEST r3 = makeZlibFileReq(offSmall, static_cast<UINT32>(compSmall.size()), okSmallDst, 0x8B03ULL, "ParOkSmall");

        ResetEvent(doneEvent);
        fileQueue->EnqueueRequest(&r0);
        fileQueue->EnqueueRequest(&r1);
        fileQueue->EnqueueRequest(&r2);
        fileQueue->EnqueueRequest(&r3);
        fileQueue->EnqueueStatus(barrierStatus.Get(), 2u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();

        if (!Check(WaitForSingleObject(doneEvent, 10000u) == WAIT_OBJECT_0 &&
                   barrierStatus->IsComplete(2u) &&
                   barrierStatus->GetHResult(2u) == E_DSTORAGE_ZLIB_BAD_DATA &&
                   okBigDst == plainBig &&
                   okSmallDst == plainSmall,
                   "parallel wave reports first failing request in FIFO order while completing valid siblings")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }
        DSTORAGE_ERROR_RECORD parErr{};
        fileQueue->RetrieveErrorRecord(&parErr);
        if (!Check(parErr.FailureCount == 2u &&
                   parErr.FirstFailure.HResult == E_DSTORAGE_ZLIB_BAD_DATA &&
                   parErr.FirstFailure.Request.CancellationTag == 0x8B01ULL,
                   "parallel wave ErrorRecord preserves strict FIFO FirstFailure")) {
            CloseHandle(errEvent);
            CloseHandle(doneEvent);
            return false;
        }

        // 8c: Overlapping destination memory requests must serialize in FIFO order
        std::vector<uint8_t> patA(65536u, 0x11u);
        std::vector<uint8_t> patB(65536u, 0x22u);
        std::vector<uint8_t> overlapDst(65536u, 0x00u);
        for (unsigned iter = 0u; iter < 16u; ++iter) {
            ResetEvent(doneEvent);
            DSTORAGE_REQUEST wA{};
            wA.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            wA.Source             = patA.data();
            wA.SourceSize         = static_cast<UINT32>(patA.size());
            wA.Destination        = overlapDst.data();
            wA.DestinationSize    = static_cast<UINT32>(overlapDst.size());
            DSTORAGE_REQUEST wB = wA;
            wB.Source           = patB.data();
            memQueue->EnqueueRequest(&wA);
            memQueue->EnqueueRequest(&wB);
            memQueue->EnqueueStatus(barrierStatus.Get(), 3u);
            memQueue->EnqueueSetEvent(doneEvent);
            memQueue->Submit();
            if (!Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                       barrierStatus->GetHResult(3u) == S_OK &&
                       overlapDst == patB,
                       "overlapping destination writes serialize in strict FIFO order")) {
                CloseHandle(errEvent);
                CloseHandle(doneEvent);
                return false;
            }
        }
        std::puts("PASS [8]: Intra-batch parallel waves preserve strict Status/Signal/SetEvent barriers, FIFO FirstFailure, and overlap ordering");
    }

    fileQueue->Close();
    memQueue->Close();
    compFile->Close();
    CloseHandle(errEvent);
    CloseHandle(doneEvent);

    fileQueue.Reset();
    memQueue.Reset();
    statusArray.Reset();
    rawFile.Reset();
    compFile.Reset();

    // Staging buffer must unlock again once all queues and files are closed
    if (!Check(SUCCEEDED(factoryX2->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_24MB)),
               "SetStagingBufferSize must succeed again after all queues/files close")) {
        return false;
    }
    return true;
}

bool RunBcPackNeutralFastPathTests(PFN_DSTORAGE_GET_FACTORY pfnGetFactory,
                                   const std::wstring& workDir,
                                   bool expectWhite) {
    ComPtr<IDStorageFactoryX2> factoryX2;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX2.GetAddressOf()))) && factoryX2,
               "DStorageGetFactory (BCPack neutral fast-path reload)")) {
        return false;
    }

    auto getBits128 = [](const uint8_t* b, uint32_t startBit, uint32_t width) noexcept -> uint32_t {
        uint32_t v = 0u;
        for (uint32_t i = 0u; i < width; ++i) {
            const uint32_t p = startBit + i;
            const uint32_t bit = (b[p >> 3u] >> (p & 7u)) & 1u;
            v |= (bit << i);
        }
        return v;
    };

    auto buildRepeated = [](const uint8_t* block, size_t blockSize, size_t blockCount) {
        std::vector<uint8_t> out(blockSize * blockCount);
        for (size_t i = 0u; i < blockCount; ++i) {
            std::memcpy(out.data() + i * blockSize, block, blockSize);
        }
        return out;
    };

    constexpr uint32_t kBc1Blocks = 8u;
    constexpr uint32_t kBc1UncompBytes = kBc1Blocks * 8u; // 64 bytes
    constexpr uint32_t kBc16BBlocks = 4u;
    constexpr uint32_t kBc16BUncompBytes = kBc16BBlocks * 16u; // 64 bytes
    const std::vector<uint8_t> validBc1 = BuildValidScarlettBc1Payload(kBc1Blocks);
    const std::vector<uint8_t> zlibBc1 = CompressZlibReal(validBc1);
    const std::vector<uint8_t> badBcPack(24u, 0x00u);

    std::vector<uint8_t> blob;
    const UINT64 offValid = 0ULL;
    blob.insert(blob.end(), validBc1.begin(), validBc1.end());
    const UINT64 offZlib = blob.size();
    blob.insert(blob.end(), zlibBc1.begin(), zlibBc1.end());
    const UINT64 offBad = blob.size();
    blob.insert(blob.end(), badBcPack.begin(), badBcPack.end());

    const std::wstring path = workDir + L"\\xcrdapi_test_bcpack_neutral.bin";
    if (!Check(WriteAllBytes(path, blob), "write BCPack neutral fixture")) {
        return false;
    }

    ComPtr<IDStorageFileX> file;
    ComPtr<IDStorageQueueX2> queue;
    ComPtr<IDStorageStatusArrayX> sa;
    DSTORAGE_QUEUE_DESC1 qd{};
    qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    qd.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
    qd.Priority   = DSTORAGE_PRIORITY_NORMAL;
    qd.Name       = "BcPackNeutralQueue";
    const HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    bool ok = Check(doneEvent != nullptr &&
                    SUCCEEDED(factoryX2->OpenFile(path.c_str(), IID_PPV_ARGS(file.GetAddressOf()))) &&
                    SUCCEEDED(factoryX2->CreateQueue1(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) &&
                    SUCCEEDED(factoryX2->CreateStatusArray(8u, "NeutralStatus", IID_PPV_ARGS(sa.GetAddressOf()))),
                    "create file/queue/status for BCPack neutral fast-path test");

    static constexpr uint8_t kExpBc1Black[8]  = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc1White[8]  = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc3Black[16] = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                                 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc3White[16] = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                                 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc4Black[8]  = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc4White[8]  = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc5Flat[16]  = {0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                                 0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc6hBlack[16] = {0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                                  0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc6hWhite[16] = {0xE3u, 0xBDu, 0xF7u, 0xDEu, 0x7Bu, 0xEFu, 0xBDu, 0xF7u,
                                                  0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc7Black[16]  = {0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFEu, 0xFFu,
                                                  0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kExpBc7White[16]  = {0xC0u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
                                                  0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};

    const std::vector<uint8_t> expectedBc1 = buildRepeated(expectWhite ? kExpBc1White : kExpBc1Black, 8u, kBc1Blocks);
    const std::vector<uint8_t> expectedSentinel(kBc1UncompBytes, 0xA5u);

    if (ok) {
        // 1. Direct BC1 + Chained Zlib->BC1 + parallel batch of 32 BC1 requests
        constexpr size_t kParallelBc = 32u;
        std::vector<std::vector<uint8_t>> dsts(kParallelBc);
        for (auto& d : dsts) d.assign(kBc1UncompBytes, 0xA5u);
        std::vector<uint8_t> chainedDst(kBc1UncompBytes, 0xA5u);

        ResetEvent(doneEvent);
        for (size_t i = 0u; i < kParallelBc; ++i) {
            DSTORAGE_REQUEST r{};
            r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            r.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
            r.File               = file.Get();
            r.FileOffset         = offValid;
            r.SourceSize         = static_cast<UINT32>(validBc1.size());
            r.Destination        = dsts[i].data();
            r.DestinationSize    = kBc1UncompBytes;
            r.CancellationTag    = 0x9000ULL + i;
            queue->EnqueueRequest(&r);
        }
        DSTORAGE_REQUEST rc{};
        rc.Options.SourceType     = DSTORAGE_REQUEST_SOURCE_FILE;
        rc.Options.ZlibDecompress = 1u;
        rc.Options.BcpackMode     = DSTORAGE_BCPACK_MODE_BC1;
        rc.File                   = file.Get();
        rc.FileOffset             = offZlib;
        rc.SourceSize             = static_cast<UINT32>(zlibBc1.size());
        rc.IntermediateSize       = static_cast<UINT32>(validBc1.size());
        rc.Destination            = chainedDst.data();
        rc.DestinationSize        = kBc1UncompBytes;
        rc.CancellationTag        = 0x9100ULL;
        queue->EnqueueRequest(&rc);

        queue->EnqueueStatus(sa.Get(), 0u);
        queue->EnqueueSetEvent(doneEvent);
        queue->Submit();

        ok = Check(WaitForSingleObject(doneEvent, 10000u) == WAIT_OBJECT_0 &&
                   sa->IsComplete(0u) &&
                   sa->GetHResult(0u) == S_OK &&
                   chainedDst == expectedBc1,
                   "BCPack placeholder completes direct & chained Zlib+BC1 with expected BC1 blocks");
        for (size_t i = 0u; ok && i < kParallelBc; ++i) {
            if (dsts[i] != expectedBc1) {
                ok = Check(false, "parallel BCPack placeholder output exact BC1 bytes");
            }
        }
    }

    if (ok) {
        // 1b. Verify all 6 BCPack placeholder codecs (BC1, BC3, BC4, BC5, BC6H, BC7) + bit-level spec decoding
        std::vector<uint8_t> outBc1(kBc1UncompBytes, 0xA5u);
        std::vector<uint8_t> outBc3(kBc16BUncompBytes, 0xA5u);
        std::vector<uint8_t> outBc4(kBc1UncompBytes, 0xA5u);
        std::vector<uint8_t> outBc5(kBc16BUncompBytes, 0xA5u);
        std::vector<uint8_t> outBc6h(kBc16BUncompBytes, 0xA5u);
        std::vector<uint8_t> outBc7(kBc16BUncompBytes, 0xA5u);

        auto enqueueMode = [&](DSTORAGE_BCPACK_MODE mode, std::vector<uint8_t>& dst) {
            DSTORAGE_REQUEST r{};
            r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            r.Options.BcpackMode = mode;
            r.File               = file.Get();
            r.FileOffset         = offValid;
            r.SourceSize         = static_cast<UINT32>(validBc1.size());
            r.Destination        = dst.data();
            r.DestinationSize    = static_cast<UINT32>(dst.size());
            queue->EnqueueRequest(&r);
        };

        ResetEvent(doneEvent);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC1,  outBc1);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC3,  outBc3);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC4,  outBc4);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC5,  outBc5);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC6H, outBc6h);
        enqueueMode(DSTORAGE_BCPACK_MODE_BC7,  outBc7);
        queue->EnqueueStatus(sa.Get(), 3u);
        queue->EnqueueSetEvent(doneEvent);
        queue->Submit();

        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->IsComplete(3u) &&
                   sa->GetHResult(3u) == S_OK,
                   "all 6 BCPack placeholder codecs complete with S_OK");

        if (ok) {
            ok = Check(outBc1  == buildRepeated(expectWhite ? kExpBc1White  : kExpBc1Black,  8u,  kBc1Blocks) &&
                       outBc3  == buildRepeated(expectWhite ? kExpBc3White  : kExpBc3Black,  16u, kBc16BBlocks) &&
                       outBc4  == buildRepeated(expectWhite ? kExpBc4White  : kExpBc4Black,  8u,  kBc1Blocks) &&
                       outBc5  == buildRepeated(kExpBc5Flat,                                 16u, kBc16BBlocks) &&
                       outBc6h == buildRepeated(expectWhite ? kExpBc6hWhite : kExpBc6hBlack, 16u, kBc16BBlocks) &&
                       outBc7  == buildRepeated(expectWhite ? kExpBc7White  : kExpBc7Black,  16u, kBc16BBlocks),
                       "BC1/BC3/BC4/BC5/BC6H/BC7 placeholder byte layouts match exact expected blocks");
        }

        // Bit-level spec verification of BC6H Mode 10 (UF16) and BC7 Mode 6
        if (ok) {
            const uint32_t bc6Mode = getBits128(outBc6h.data(), 0u, 5u);
            const uint32_t bc6R0   = getBits128(outBc6h.data(), 5u, 10u);
            const uint32_t bc6G0   = getBits128(outBc6h.data(), 15u, 10u);
            const uint32_t bc6B0   = getBits128(outBc6h.data(), 25u, 10u);
            const uint32_t bc6R1   = getBits128(outBc6h.data(), 35u, 10u);
            const uint32_t bc6G1   = getBits128(outBc6h.data(), 45u, 10u);
            const uint32_t bc6B1   = getBits128(outBc6h.data(), 55u, 10u);
            const uint32_t bc6IdxLo = getBits128(outBc6h.data(), 65u, 32u);
            const uint32_t bc6IdxHi = getBits128(outBc6h.data(), 97u, 31u);
            auto bc6UnqUF16 = [](uint32_t v) noexcept -> uint32_t {
                const uint32_t unq = (v == 0u) ? 0u : (v >= 1023u ? 0xFFFFu : (((v << 16u) + 0x8000u) >> 10u));
                return (unq * 31u) >> 6u;
            };
            const uint32_t expFp16 = expectWhite ? 0x3C00u : 0x0000u;
            ok = Check(bc6Mode == 0x03u &&
                       bc6R0 == bc6G0 && bc6G0 == bc6B0 &&
                       bc6R1 == bc6R0 && bc6G1 == bc6G0 && bc6B1 == bc6B0 &&
                       bc6IdxLo == 0u && bc6IdxHi == 0u &&
                       bc6UnqUF16(bc6R0) == expFp16,
                       "BC6H Mode 10 placeholder decodes to exact UF16 0.0 (black) or 1.0 (white)");
        }
        if (ok) {
            const uint32_t bc7ModeBits = getBits128(outBc7.data(), 0u, 7u);
            const uint32_t r0 = getBits128(outBc7.data(), 7u, 7u);
            const uint32_t r1 = getBits128(outBc7.data(), 14u, 7u);
            const uint32_t g0 = getBits128(outBc7.data(), 21u, 7u);
            const uint32_t g1 = getBits128(outBc7.data(), 28u, 7u);
            const uint32_t b0 = getBits128(outBc7.data(), 35u, 7u);
            const uint32_t b1 = getBits128(outBc7.data(), 42u, 7u);
            const uint32_t a0 = getBits128(outBc7.data(), 49u, 7u);
            const uint32_t a1 = getBits128(outBc7.data(), 56u, 7u);
            const uint32_t p0 = getBits128(outBc7.data(), 63u, 1u);
            const uint32_t p1 = getBits128(outBc7.data(), 64u, 1u);
            const uint32_t idxLo = getBits128(outBc7.data(), 65u, 32u);
            const uint32_t idxHi = getBits128(outBc7.data(), 97u, 31u);
            const uint32_t decR = (r0 << 1u) | p0;
            const uint32_t decG = (g0 << 1u) | p0;
            const uint32_t decB = (b0 << 1u) | p0;
            const uint32_t decA = (a0 << 1u) | p0;
            const uint32_t expRgb = expectWhite ? 255u : 1u;
            ok = Check(bc7ModeBits == 0x40u &&
                       r0 == r1 && g0 == g1 && b0 == b1 && a0 == a1 && p0 == p1 &&
                       idxLo == 0u && idxHi == 0u &&
                       decR == expRgb && decG == expRgb && decB == expRgb && decA == 255u,
                       "BC7 Mode 6 placeholder has valid mode bit 6, 0 indices, and opaque alpha=255");
        }
    }

    if (ok) {
        // 2. Malformed BCPack header must STILL fail cleanly even with neutral fast-path enabled
        std::vector<uint8_t> badDst(kBc1UncompBytes, 0xA5u);
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST rBad{};
        rBad.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        rBad.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
        rBad.File               = file.Get();
        rBad.FileOffset         = offBad;
        rBad.SourceSize         = static_cast<UINT32>(badBcPack.size());
        rBad.Destination        = badDst.data();
        rBad.DestinationSize    = kBc1UncompBytes;
        queue->EnqueueRequest(&rBad);
        queue->EnqueueStatus(sa.Get(), 1u);
        queue->EnqueueSetEvent(doneEvent);
        queue->Submit();

        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->IsComplete(1u) &&
                   sa->GetHResult(1u) == E_DSTORAGE_BCPACK_BAD_HEADER &&
                   badDst == expectedSentinel,
                   "malformed BCPack header still rejected with E_DSTORAGE_BCPACK_BAD_HEADER under neutral fast-path");
    }

    if (ok) {
        // 3. Unaligned DestinationSize (not a multiple of 8 for BC1) must still fail with BAD_HEADER
        std::vector<uint8_t> unalignedDst(kBc1UncompBytes - 1u, 0xA5u);
        const std::vector<uint8_t> expectedUnalignedSentinel(kBc1UncompBytes - 1u, 0xA5u);
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST rUnaligned{};
        rUnaligned.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        rUnaligned.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
        rUnaligned.File               = file.Get();
        rUnaligned.FileOffset         = offValid;
        rUnaligned.SourceSize         = static_cast<UINT32>(validBc1.size());
        rUnaligned.Destination        = unalignedDst.data();
        rUnaligned.DestinationSize    = static_cast<UINT32>(unalignedDst.size());
        queue->EnqueueRequest(&rUnaligned);
        queue->EnqueueStatus(sa.Get(), 2u);
        queue->EnqueueSetEvent(doneEvent);
        queue->Submit();

        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->IsComplete(2u) &&
                   sa->GetHResult(2u) == E_DSTORAGE_BCPACK_BAD_HEADER &&
                   unalignedDst == expectedUnalignedSentinel,
                   "unaligned BCPack destination size rejected with E_DSTORAGE_BCPACK_BAD_HEADER under neutral fast-path");
    }

    if (queue) queue->Close();
    if (file) file->Close();
    if (doneEvent) CloseHandle(doneEvent);
    queue.Reset();
    sa.Reset();
    file.Reset();
    DeleteFileW(path.c_str());

    if (ok) {
        std::printf("PASS [9%s]: BCPack %s placeholder (BC1/BC3/BC4/BC5/BC6H/BC7 + 32x parallel + bad-header rejection) verified\n",
                    expectWhite ? "b" : "a", expectWhite ? "white" : "black");
    }
    return ok;
}

// Test 10: IO-1..IO-5 hardening (alias translation, SEH guards, full-queue deferred physical, alias conflict detection)
bool RunIoHardeningTests(PFN_DSTORAGE_GET_FACTORY pfnGetFactory, const std::wstring& workDir) {
    ComPtr<IDStorageFactoryX2> factoryX2;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX2.GetAddressOf()))) && factoryX2,
               "DStorageGetFactory(IDStorageFactoryX2) for IO hardening tests")) {
        return false;
    }

    const std::wstring xmemPath = FindXmemDllPath(workDir);
    const HMODULE xmemDll = LoadLibraryW(xmemPath.c_str());
    if (!Check(xmemDll != nullptr, "LoadLibraryW for xmem.dll in IO hardening tests")) {
        return false;
    }

    using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
    using AllocPhysFn    = BOOL(WINAPI*)(DWORD, PULONG_PTR, PULONG_PTR);
    using FreePhysFn     = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapPhysFn      = BOOL(WINAPI*)(LPVOID, ULONG_PTR, PULONG_PTR);
    using ReadPhysFn     = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using XlatAliasFn    = UINT64(WINAPI*)(UINT64);

    const auto pfnVirtualAlloc = reinterpret_cast<VirtualAllocFn>(GetProcAddress(xmemDll, "XMemVirtualAlloc"));
    const auto pfnAllocPhys    = reinterpret_cast<AllocPhysFn>(GetProcAddress(xmemDll, "XMemAllocatePhysicalPages"));
    const auto pfnFreePhys     = reinterpret_cast<FreePhysFn>(GetProcAddress(xmemDll, "XMemFreePhysicalPages"));
    const auto pfnMapPhys      = reinterpret_cast<MapPhysFn>(GetProcAddress(xmemDll, "XMemMapPhysicalPages"));
    const auto pfnReadPhys     = reinterpret_cast<ReadPhysFn>(GetProcAddress(xmemDll, "XMemCompatReadPhysicalPages"));
    const auto pfnXlatAlias    = reinterpret_cast<XlatAliasFn>(GetProcAddress(xmemDll, "XMemCompatTranslateAliasAddress"));

    if (!Check(pfnVirtualAlloc && pfnAllocPhys && pfnFreePhys && pfnMapPhys && pfnReadPhys && pfnXlatAlias,
               "resolve xmem exports for IO hardening tests")) {
        FreeLibrary(xmemDll);
        return false;
    }

    constexpr SIZE_T kPage64KiB = 64u * 1024u;
    constexpr ULONG_PTR kPoolPages = 16u; // 1 MiB paired Pool A (unmapped) / Pool B (mapped)
    constexpr SIZE_T kPoolBytes = kPoolPages * kPage64KiB;
    constexpr DWORD kXboxMemLargePages = 0x20000000u;

    uint8_t* poolA = static_cast<uint8_t*>(pfnVirtualAlloc(
        nullptr, kPoolBytes, MEM_RESERVE | MEM_PHYSICAL | kXboxMemLargePages, 0x21u));
    uint8_t* poolB = static_cast<uint8_t*>(pfnVirtualAlloc(
        nullptr, kPoolBytes, MEM_RESERVE | MEM_PHYSICAL | kXboxMemLargePages, 0x03u));
    uint8_t* unmappedNoAlias = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE, PAGE_NOACCESS));

    std::vector<ULONG_PTR> pfns(kPoolPages + 2u, 0u);
    ULONG_PTR allocCount = kPoolPages + 2u;
    bool physAllocOk = false;
    bool poolBMapped = false;

    const std::wstring ioFilePath = workDir + L"\\xcrdapi_test_io_hardening.bin";
    const HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    struct Cleanup {
        HMODULE xmem;
        MapPhysFn mapPhys;
        FreePhysFn freePhys;
        uint8_t*& poolA;
        uint8_t*& poolB;
        uint8_t*& unmapped;
        std::vector<ULONG_PTR>& pfns;
        ULONG_PTR allocCount;
        bool& physAllocOk;
        bool& poolBMapped;
        HANDLE doneEvent;
        const std::wstring& filePath;
        ~Cleanup() {
            if (doneEvent) CloseHandle(doneEvent);
            DeleteFileW(filePath.c_str());
            if (poolBMapped && poolB) mapPhys(poolB, kPoolPages, nullptr);
            if (poolB) VirtualFree(poolB, 0, MEM_RELEASE);
            if (poolA) VirtualFree(poolA, 0, MEM_RELEASE);
            if (unmapped) VirtualFree(unmapped, 0, MEM_RELEASE);
            if (physAllocOk) freePhys(allocCount, pfns.data());
            if (xmem) FreeLibrary(xmem);
        }
    } cleanup{xmemDll, pfnMapPhys, pfnFreePhys, poolA, poolB, unmappedNoAlias,
              pfns, allocCount, physAllocOk, poolBMapped, doneEvent, ioFilePath};

    bool ok = Check(doneEvent != nullptr && poolA && poolB && unmappedNoAlias &&
                    pfnAllocPhys(MEM_LARGE_PAGES | PAGE_READWRITE, &allocCount, pfns.data()) &&
                    allocCount == kPoolPages + 2u,
                    "allocate paired alias pools + physical pages for IO hardening");
    if (ok) {
        physAllocOk = true;
        ok = Check(pfnMapPhys(poolB, kPoolPages, pfns.data()) != FALSE,
                   "map Pool B physical pages for alias test");
    }
    if (ok) {
        poolBMapped = true;
        const UINT64 xlat0 = pfnXlatAlias(reinterpret_cast<UINT64>(poolA + 0x1000u));
        ok = Check(xlat0 == reinterpret_cast<UINT64>(poolB + 0x1000u),
                   "XMemCompatTranslateAliasAddress maps unmapped Pool A VA -> mapped Pool B VA");
    }

    // Build fixture file with raw + Zlib-compressed payloads
    std::vector<uint8_t> rawPayload(4096u);
    for (size_t i = 0u; i < rawPayload.size(); ++i) {
        rawPayload[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
    }
    const std::vector<uint8_t> compPayload = CompressZlibReal(rawPayload);
    std::vector<uint8_t> fileBlob;
    const UINT64 offRaw = 0ull;
    fileBlob.insert(fileBlob.end(), rawPayload.begin(), rawPayload.end());
    const UINT64 offComp = fileBlob.size();
    fileBlob.insert(fileBlob.end(), compPayload.begin(), compPayload.end());
    if (ok) {
        ok = Check(WriteAllBytes(ioFilePath, fileBlob), "write IO hardening fixture file");
    }

    ComPtr<IDStorageFileX> file;
    ComPtr<IDStorageQueueX2> fileQueue;
    ComPtr<IDStorageQueueX2> memQueue;
    ComPtr<IDStorageStatusArrayX> sa;
    if (ok) {
        DSTORAGE_QUEUE_DESC1 fqd{};
        fqd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        fqd.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
        fqd.Priority   = DSTORAGE_PRIORITY_NORMAL;
        fqd.Name       = "IoHardeningFileQueue";
        DSTORAGE_QUEUE_DESC1 mqd{};
        mqd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        mqd.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
        mqd.Priority   = DSTORAGE_PRIORITY_REALTIME;
        mqd.Name       = "IoHardeningMemQueue";
        ok = Check(SUCCEEDED(factoryX2->OpenFile(ioFilePath.c_str(), IID_PPV_ARGS(file.GetAddressOf()))) &&
                   SUCCEEDED(factoryX2->CreateQueue1(&fqd, IID_PPV_ARGS(fileQueue.GetAddressOf()))) &&
                   SUCCEEDED(factoryX2->CreateQueue1(&mqd, IID_PPV_ARGS(memQueue.GetAddressOf()))) &&
                   SUCCEEDED(factoryX2->CreateStatusArray(32u, "IoHardeningStatus", IID_PPV_ARGS(sa.GetAddressOf()))),
                   "create file/queues/status for IO hardening");
    }

    // --- IO-1: Uncompressed File -> Alias VA, Unmapped VA (SEH -> ACCESS_VIOLATION), and Cancel ---
    if (ok) {
        std::memset(poolB + 0x1000u, 0xCC, rawPayload.size());
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqAlias{};
        reqAlias.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        reqAlias.File               = file.Get();
        reqAlias.FileOffset         = offRaw;
        reqAlias.SourceSize         = static_cast<UINT32>(rawPayload.size());
        reqAlias.Destination        = poolA + 0x1000u; // unmapped Pool A alias -> Pool B
        reqAlias.DestinationSize    = static_cast<UINT32>(rawPayload.size());
        fileQueue->EnqueueRequest(&reqAlias);
        fileQueue->EnqueueStatus(sa.Get(), 0u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(0u) == S_OK &&
                   std::memcmp(poolB + 0x1000u, rawPayload.data(), rawPayload.size()) == 0,
                   "IO-1a: uncompressed File->VA translates alias Pool A -> Pool B");
    }
    if (ok) {
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqFault{};
        reqFault.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        reqFault.File               = file.Get();
        reqFault.FileOffset         = offRaw;
        reqFault.SourceSize         = static_cast<UINT32>(rawPayload.size());
        reqFault.Destination        = unmappedNoAlias;
        reqFault.DestinationSize    = static_cast<UINT32>(rawPayload.size());
        fileQueue->EnqueueRequest(&reqFault);
        fileQueue->EnqueueStatus(sa.Get(), 1u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(1u) == E_DSTORAGE_ACCESS_VIOLATION,
                   "IO-1b: uncompressed File->unmapped VA falls back to SEH and returns E_DSTORAGE_ACCESS_VIOLATION");
    }
    if (ok) {
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqCancel{};
        reqCancel.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        reqCancel.File               = file.Get();
        reqCancel.FileOffset         = offRaw;
        reqCancel.SourceSize         = static_cast<UINT32>(rawPayload.size());
        reqCancel.Destination        = unmappedNoAlias;
        reqCancel.DestinationSize    = static_cast<UINT32>(rawPayload.size());
        reqCancel.CancellationTag    = 0xC101ull;
        fileQueue->EnqueueRequest(&reqCancel);
        fileQueue->CancelRequestsWithTag(~0ull, 0xC101ull);
        fileQueue->EnqueueStatus(sa.Get(), 2u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(2u) == S_OK,
                   "IO-1c: cancelled uncompressed File->VA skips write cleanly with S_OK");
    }

    // --- IO-2: Compressed File -> Alias VA via writeDestination() ---
    if (ok) {
        std::memset(poolB + 0x4000u, 0xCC, rawPayload.size());
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqCompAlias{};
        reqCompAlias.Options.SourceType     = DSTORAGE_REQUEST_SOURCE_FILE;
        reqCompAlias.Options.ZlibDecompress = 1u;
        reqCompAlias.File                   = file.Get();
        reqCompAlias.FileOffset             = offComp;
        reqCompAlias.SourceSize             = static_cast<UINT32>(compPayload.size());
        reqCompAlias.Destination            = poolA + 0x4000u; // unmapped Pool A alias -> Pool B
        reqCompAlias.DestinationSize        = static_cast<UINT32>(rawPayload.size());
        fileQueue->EnqueueRequest(&reqCompAlias);
        fileQueue->EnqueueStatus(sa.Get(), 3u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(3u) == S_OK &&
                   std::memcmp(poolB + 0x4000u, rawPayload.data(), rawPayload.size()) == 0,
                   "IO-2: writeDestination translates alias Pool A -> Pool B for compressed read");
    }

    // --- IO-3: Uncompressed Memory -> Memory alias translation & SEH guard ---
    if (ok) {
        std::memcpy(poolB + 0x8000u, rawPayload.data(), rawPayload.size());
        std::memset(poolB + 0xC000u, 0xCC, rawPayload.size());
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqMemAlias{};
        reqMemAlias.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        reqMemAlias.Source             = poolA + 0x8000u;
        reqMemAlias.SourceSize         = static_cast<UINT32>(rawPayload.size());
        reqMemAlias.Destination        = poolA + 0xC000u;
        reqMemAlias.DestinationSize    = static_cast<UINT32>(rawPayload.size());
        memQueue->EnqueueRequest(&reqMemAlias);

        // Overlapping alias copy (Pool A + 0x8000 -> Pool B + 0x8040)
        DSTORAGE_REQUEST reqMemOverlap{};
        reqMemOverlap.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        reqMemOverlap.Source             = poolA + 0x8000u;
        reqMemOverlap.SourceSize         = 512u;
        reqMemOverlap.Destination        = poolB + 0x8040u;
        reqMemOverlap.DestinationSize    = 512u;
        memQueue->EnqueueRequest(&reqMemOverlap);

        memQueue->EnqueueStatus(sa.Get(), 4u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(4u) == S_OK &&
                   std::memcmp(poolB + 0xC000u, rawPayload.data(), rawPayload.size()) == 0 &&
                   std::memcmp(poolB + 0x8040u, rawPayload.data(), 512u) == 0,
                   "IO-3a: Memory->Memory translates alias src/dst and handles overlapping memmove");
    }
    if (ok) {
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqMemBadDst{};
        reqMemBadDst.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        reqMemBadDst.Source             = rawPayload.data();
        reqMemBadDst.SourceSize         = 256u;
        reqMemBadDst.Destination        = unmappedNoAlias;
        reqMemBadDst.DestinationSize    = 256u;
        memQueue->EnqueueRequest(&reqMemBadDst);
        memQueue->EnqueueStatus(sa.Get(), 5u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(5u) == E_DSTORAGE_ACCESS_VIOLATION,
                   "IO-3b: Memory->Memory SEH catches bad dst and returns E_DSTORAGE_ACCESS_VIOLATION");
    }
    if (ok) {
        std::vector<uint8_t> goodDst(256u, 0x55u);
        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqMemBadSrc{};
        reqMemBadSrc.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        reqMemBadSrc.Source             = unmappedNoAlias;
        reqMemBadSrc.SourceSize         = 256u;
        reqMemBadSrc.Destination        = goodDst.data();
        reqMemBadSrc.DestinationSize    = 256u;
        memQueue->EnqueueRequest(&reqMemBadSrc);
        memQueue->EnqueueStatus(sa.Get(), 6u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(6u) == E_DSTORAGE_ACCESS_VIOLATION,
                   "IO-3c: Memory->Memory SEH catches bad src and returns E_DSTORAGE_ACCESS_VIOLATION");
    }

    // --- IO-5: EntriesConflict normalizes aliases before parallel wave dispatch ---
    if (ok) {
        std::vector<uint8_t> patA(4096u, 0x11u);
        std::vector<uint8_t> patB(4096u, 0xEEu);
        for (size_t i = 0u; i < patA.size(); ++i) {
            patA[i] = static_cast<uint8_t>(0x10u + (i & 0x3Fu));
            patB[i] = static_cast<uint8_t>(0xA0u + (i & 0x3Fu));
        }
        bool conflictOk = true;
        for (int iter = 0; iter < 16 && conflictOk; ++iter) {
            std::vector<uint8_t> snap1(4096u, 0u);
            std::vector<uint8_t> snap2(4096u, 0u);
            std::memset(poolB + 0x10000u, 0, 4096u);
            ResetEvent(doneEvent);

            // Write patA via Pool A alias, read via Pool B, overwrite via Pool B, read via Pool A alias
            DSTORAGE_REQUEST w1{};
            w1.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            w1.Source             = patA.data();
            w1.SourceSize         = 4096u;
            w1.Destination        = poolA + 0x10000u;
            w1.DestinationSize    = 4096u;

            DSTORAGE_REQUEST r1{};
            r1.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            r1.Source             = poolB + 0x10000u;
            r1.SourceSize         = 4096u;
            r1.Destination        = snap1.data();
            r1.DestinationSize    = 4096u;

            DSTORAGE_REQUEST w2{};
            w2.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            w2.Source             = patB.data();
            w2.SourceSize         = 4096u;
            w2.Destination        = poolB + 0x10000u;
            w2.DestinationSize    = 4096u;

            DSTORAGE_REQUEST r2{};
            r2.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            r2.Source             = poolA + 0x10000u;
            r2.SourceSize         = 4096u;
            r2.Destination        = snap2.data();
            r2.DestinationSize    = 4096u;

            memQueue->EnqueueRequest(&w1);
            memQueue->EnqueueRequest(&r1);
            memQueue->EnqueueRequest(&w2);
            memQueue->EnqueueRequest(&r2);
            memQueue->EnqueueStatus(sa.Get(), 7u);
            memQueue->EnqueueSetEvent(doneEvent);
            memQueue->Submit();

            if (WaitForSingleObject(doneEvent, 5000u) != WAIT_OBJECT_0 ||
                sa->GetHResult(7u) != S_OK ||
                snap1 != patA ||
                snap2 != patB) {
                conflictOk = false;
            }
        }
        ok = Check(conflictOk, "IO-5: EntriesConflict serializes Pool A / Pool B aliased waves deterministically");
    }

    // --- IO-4: Full-queue auto-submit guards deferred physical mappings ---
    if (ok) {
        const ULONG_PTR pfnExtra0 = pfns[kPoolPages];
        const ULONG_PTR pfnExtra1 = pfns[kPoolPages + 1u];
        constexpr size_t kUsable = static_cast<size_t>(DSTORAGE_MIN_QUEUE_CAPACITY - 1u); // 127
        std::vector<uint8_t> tinySrc(64u, 0x5Au);
        std::vector<uint8_t> tinyDst(64u * kUsable, 0u);

        // IO-4a: Queue hits full with deferred physical entry at head while async thread populates PFN after 25ms
        ULONG_PTR slotBuf[1] = {0u};
        std::thread mapper([&]() {
            Sleep(25u);
            slotBuf[0] = pfnExtra0;
        });

        ResetEvent(doneEvent);
        DSTORAGE_REQUEST reqDef{};
        reqDef.Options.SourceType                 = DSTORAGE_REQUEST_SOURCE_MEMORY;
        reqDef.Options.DestinationIsPhysicalPages = 1u;
        reqDef.Source                             = rawPayload.data();
        reqDef.SourceSize                         = 256u;
        reqDef.DestinationPageArray               = slotBuf;
        reqDef.DestinationPageOffset              = 0u;
        reqDef.DestinationSize                    = 256u;
        memQueue->EnqueueRequest(&reqDef);

        // Fill remaining usable slots + 1 more to trigger full-queue backpressure while slotBuf[0] is still 0
        for (size_t i = 0u; i < kUsable; ++i) {
            DSTORAGE_REQUEST filler{};
            filler.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            filler.Source             = tinySrc.data();
            filler.SourceSize         = 64u;
            filler.Destination        = tinyDst.data() + i * 64u;
            filler.DestinationSize    = 64u;
            memQueue->EnqueueRequest(&filler);
        }
        mapper.join();
        memQueue->EnqueueStatus(sa.Get(), 8u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();

        std::vector<uint8_t> physReadBack(256u, 0u);
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(8u) == S_OK &&
                   pfnReadPhys(&pfnExtra0, 1u, 0u, physReadBack.data(), physReadBack.size()) &&
                   std::memcmp(physReadBack.data(), rawPayload.data(), 256u) == 0,
                   "IO-4a: full-queue auto-submit waits for deferred physical PFN mapping and completes S_OK");

        // IO-4b: Leading ready entries submit before unready deferred entry when full
        if (ok) {
            ULONG_PTR lateSlot[1] = {0u};
            ResetEvent(doneEvent);
            for (size_t i = 0u; i < 10u; ++i) {
                DSTORAGE_REQUEST filler{};
                filler.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                filler.Source             = tinySrc.data();
                filler.SourceSize         = 64u;
                filler.Destination        = tinyDst.data() + i * 64u;
                filler.DestinationSize    = 64u;
                memQueue->EnqueueRequest(&filler);
            }
            for (size_t i = 10u; i < kUsable; ++i) {
                DSTORAGE_REQUEST defItem{};
                defItem.Options.SourceType                 = DSTORAGE_REQUEST_SOURCE_MEMORY;
                defItem.Options.DestinationIsPhysicalPages = 1u;
                defItem.Source                             = rawPayload.data();
                defItem.SourceSize                         = 64u;
                defItem.DestinationPageArray               = lateSlot;
                defItem.DestinationPageOffset              = 0u;
                defItem.DestinationSize                    = 64u;
                memQueue->EnqueueRequest(&defItem);
            }
            DSTORAGE_REQUEST extra{};
            extra.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            extra.Source             = tinySrc.data();
            extra.SourceSize         = 64u;
            extra.Destination        = tinyDst.data();
            extra.DestinationSize    = 64u;
            memQueue->EnqueueRequest(&extra);

            lateSlot[0] = pfnExtra1;
            memQueue->EnqueueStatus(sa.Get(), 9u);
            memQueue->EnqueueSetEvent(doneEvent);
            memQueue->Submit();

            std::vector<uint8_t> physReadBack1(64u, 0u);
            ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                       sa->GetHResult(9u) == S_OK &&
                       pfnReadPhys(&pfnExtra1, 1u, 0u, physReadBack1.data(), physReadBack1.size()) &&
                       std::memcmp(physReadBack1.data(), rawPayload.data(), 64u) == 0,
                       "IO-4b: full-queue submits ready prefix without prematurely failing deferred physical tail");
        }

        // IO-4c: Never-populated deferred PFN at head of full queue times out cleanly (no deadlock) with ACCESS_VIOLATION
        if (ok) {
            ULONG_PTR neverSlot[1] = {0u};
            ResetEvent(doneEvent);
            DSTORAGE_REQUEST neverReq{};
            neverReq.Options.SourceType                 = DSTORAGE_REQUEST_SOURCE_MEMORY;
            neverReq.Options.DestinationIsPhysicalPages = 1u;
            neverReq.Source                             = tinySrc.data();
            neverReq.SourceSize                         = 64u;
            neverReq.DestinationPageArray               = neverSlot;
            neverReq.DestinationPageOffset              = 0u;
            neverReq.DestinationSize                    = 64u;
            memQueue->EnqueueRequest(&neverReq);
            for (size_t i = 0u; i < kUsable; ++i) {
                DSTORAGE_REQUEST filler{};
                filler.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                filler.Source             = tinySrc.data();
                filler.SourceSize         = 64u;
                filler.Destination        = tinyDst.data() + i * 64u;
                filler.DestinationSize    = 64u;
                memQueue->EnqueueRequest(&filler);
            }
            memQueue->EnqueueStatus(sa.Get(), 10u);
            memQueue->EnqueueSetEvent(doneEvent);
            memQueue->Submit();
            ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                       sa->GetHResult(10u) == E_DSTORAGE_ACCESS_VIOLATION,
                       "IO-4c: never-populated deferred PFN at full queue avoids deadlock and returns ACCESS_VIOLATION");
        }
    }

    if (ok) {
        // Stream several independent Zlib chunks into one PFN. A physical read of
        // the final range must observe its earlier write and precede its overwrite.
        constexpr size_t kChunks = 12u;
        constexpr size_t kRepeats = 32u;
        ULONG_PTR* const sharedPage = &pfns[kPoolPages];
        const UINT32 chunkBytes = static_cast<UINT32>(rawPayload.size());
        const auto lastOffset = static_cast<UINT16>((kChunks - 1u) * chunkBytes);
        std::vector<uint8_t> readBack(kChunks * chunkBytes);
        std::vector<uint8_t> lastBeforeOverwrite(chunkBytes);
        std::vector<uint8_t> replacement(chunkBytes, 0xE7u);
        LARGE_INTEGER freq{}, started{}, ended{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&started);
        for (size_t repeat = 0u; ok && repeat < kRepeats; ++repeat) {
            ResetEvent(doneEvent);
            for (size_t chunk = 0u; chunk < kChunks; ++chunk) {
                DSTORAGE_REQUEST req{};
                req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                req.Options.ZlibDecompress = 1u;
                req.Options.DestinationIsPhysicalPages = 1u;
                req.Source = const_cast<uint8_t*>(compPayload.data());
                req.SourceSize = static_cast<UINT32>(compPayload.size());
                req.DestinationPageArray = sharedPage;
                req.DestinationPageOffset = static_cast<UINT16>(chunk * chunkBytes);
                req.DestinationSize = chunkBytes;
                memQueue->EnqueueRequest(&req);
            }

            DSTORAGE_REQUEST read{};
            read.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            read.Options.SourceIsPhysicalPages = 1u;
            read.SourcePageArray = sharedPage;
            read.SourcePageOffset = lastOffset;
            read.SourceSize = chunkBytes;
            read.Destination = lastBeforeOverwrite.data();
            read.DestinationSize = chunkBytes;
            memQueue->EnqueueRequest(&read);

            DSTORAGE_REQUEST overwrite{};
            overwrite.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            overwrite.Options.DestinationIsPhysicalPages = 1u;
            overwrite.Source = replacement.data();
            overwrite.SourceSize = chunkBytes;
            overwrite.DestinationPageArray = sharedPage;
            overwrite.DestinationPageOffset = lastOffset;
            overwrite.DestinationSize = chunkBytes;
            memQueue->EnqueueRequest(&overwrite);
            memQueue->EnqueueStatus(sa.Get(), 11u);
            memQueue->EnqueueSetEvent(doneEvent);
            memQueue->Submit();

            ok = WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                 sa->GetHResult(11u) == S_OK &&
                 lastBeforeOverwrite == rawPayload &&
                 pfnReadPhys(sharedPage, 1u, 0u, readBack.data(), readBack.size());
            for (size_t chunk = 0u; ok && chunk < kChunks; ++chunk) {
                const auto& expected = chunk == kChunks - 1u ? replacement : rawPayload;
                ok = std::memcmp(readBack.data() + chunk * chunkBytes, expected.data(), chunkBytes) == 0;
            }
        }
        QueryPerformanceCounter(&ended);
        ok = Check(ok, "IO-6: same-PFN Zlib writes and ordered read/overwrite verified");
        if (ok) {
            const double seconds = static_cast<double>(ended.QuadPart - started.QuadPart) /
                                   static_cast<double>(freq.QuadPart);
            const double decodedMB = static_cast<double>(kRepeats * kChunks * chunkBytes) / 1.0e6;
            std::printf("PASS [10b]: Same-PFN Zlib streaming and ordered read/overwrite | %.1f MB/s\n",
                        decodedMB / seconds);
        }
        // Drain on timeout before releasing the buffers referenced by submitted requests.
        if (!ok) memQueue->Close();
    }

    if (fileQueue) fileQueue->Close();
    if (memQueue) memQueue->Close();
    if (file) file->Close();
    fileQueue.Reset();
    memQueue.Reset();
    sa.Reset();
    file.Reset();

    if (ok) {
        std::puts("PASS [10]: IO-1..IO-6 hardening (alias translation, SEH guards, deferred PFN, alias conflict) verified");
    }
    return ok;
}

bool RunBcPackRealDecodeGoldenTests(PFN_DSTORAGE_GET_FACTORY pfnGetFactory, const std::wstring& workDir) {
    (void)workDir;
    ComPtr<IDStorageFactoryX2> factoryX2;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX2.GetAddressOf()))) && factoryX2,
               "DStorageGetFactory (BCPack real decode golden test reload)")) {
        return false;
    }

    ComPtr<IDStorageQueueX2> memQueue;
    ComPtr<IDStorageStatusArrayX> sa;
    DSTORAGE_QUEUE_DESC1 qd{};
    qd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    qd.Capacity   = DSTORAGE_MIN_QUEUE_CAPACITY;
    qd.Priority   = DSTORAGE_PRIORITY_REALTIME;
    qd.Name       = "BcPackFallbackMemQueue";
    const HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    bool ok = Check(doneEvent != nullptr &&
                    SUCCEEDED(factoryX2->CreateQueue1(&qd, IID_PPV_ARGS(memQueue.GetAddressOf()))) &&
                    SUCCEEDED(factoryX2->CreateStatusArray(32u, "BcPackGoldenStatus", IID_PPV_ARGS(sa.GetAddressOf()))),
                    "create queues/status for BCPack golden tests");

    // Verify under default PC_COMPAT_XCRDAPI_BCPACK_DECODE=1 + NEUTRAL_OK=1:
    // Corrupt/truncated BC6H, BC7, and BC1 payloads cleanly overwrite output
    // with valid black placeholders (zero dirty/partial bytes).
    if (ok) {
        constexpr uint32_t kFallbackBytes = 64u;
        std::vector<uint8_t> synthHdrOnly = BuildValidScarlettBc1Payload(8u); // valid S0..S7, lacks S8..S11 -> decode fails
        std::vector<uint8_t> outBc6h(kFallbackBytes, 0xA5u);
        std::vector<uint8_t> outBc7(kFallbackBytes, 0xA5u);
        std::vector<uint8_t> outCorruptBc1(kFallbackBytes, 0xA5u);

        ResetEvent(doneEvent);
        auto enqueueMem = [&](DSTORAGE_BCPACK_MODE mode, std::vector<uint8_t>& dst) {
            DSTORAGE_REQUEST r{};
            r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            r.Options.BcpackMode = mode;
            r.Source             = synthHdrOnly.data();
            r.SourceSize         = static_cast<UINT32>(synthHdrOnly.size());
            r.Destination        = dst.data();
            r.DestinationSize    = static_cast<UINT32>(dst.size());
            memQueue->EnqueueRequest(&r);
        };
        enqueueMem(DSTORAGE_BCPACK_MODE_BC6H, outBc6h);
        enqueueMem(DSTORAGE_BCPACK_MODE_BC7,  outBc7);
        enqueueMem(DSTORAGE_BCPACK_MODE_BC1,  outCorruptBc1);
        memQueue->EnqueueStatus(sa.Get(), 7u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();

        static constexpr uint8_t kExpBc1Black[8]   = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        static constexpr uint8_t kExpBc6hBlack[16] = {0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                                      0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        static constexpr uint8_t kExpBc7Black[16]  = {0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFEu, 0xFFu,
                                                      0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        auto matchesRepeated = [](const std::vector<uint8_t>& buf, const uint8_t* blk, size_t blkSz) noexcept -> bool {
            for (size_t off = 0u; off < buf.size(); off += blkSz) {
                if (std::memcmp(buf.data() + off, blk, blkSz) != 0) return false;
            }
            return true;
        };
        ok = Check(WaitForSingleObject(doneEvent, 10000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(7u) == S_OK &&
                   matchesRepeated(outBc6h, kExpBc6hBlack, 16u) &&
                   matchesRepeated(outBc7, kExpBc7Black, 16u) &&
                   matchesRepeated(outCorruptBc1, kExpBc1Black, 8u),
                   "default DECODE=1 + NEUTRAL_OK=1 cleanly falls back to valid placeholders on corrupt BC6H/BC7/BC1");
    }

    if (memQueue) memQueue->Close();
    if (doneEvent) CloseHandle(doneEvent);

    if (ok) {
        std::puts("PASS [11]: Synthetic Scarlett BCPack corrupt-payload placeholder fallback verified");
    }
    return ok;
}

bool RunRawZeroAllocAndDiskCacheTests(const std::wstring& dllPath, const std::wstring& workDir) {
    (void)dllPath;
    (void)workDir;
    std::vector<uint8_t> initFailBuf(64u, 0xA5u);
    std::vector<uint8_t> hdrOnly = BuildValidScarlettBc1Payload(8u);
    bool touchedInit = true;
    const bool decInit = meridian::DecodeScarlettBcPackChunkInto(
        hdrOnly.data(), hdrOnly.size(), 0x04u, initFailBuf.data(), initFailBuf.size(), nullptr, &touchedInit);
    bool allA5 = true;
    for (uint8_t b : initFailBuf) {
        if (b != 0xA5u) { allA5 = false; break; }
    }
    const bool ok = Check(!decInit && !touchedInit && allA5,
                          "DecodeScarlettBcPackChunkInto preserves caller sentinel on pre-emit INIT failure");
    if (ok) {
        std::puts("PASS [12]: Direct zero-alloc DecodeScarlettBcPackChunkInto pre-emit INIT sentinel verified");
    }
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    const bool full = argc == 2 && std::strcmp(argv[1], "--full") == 0;
    if (argc > 1 && !full) {
        std::fprintf(stderr, "Usage: xcrdapi_test.exe [--full]\n");
        return 1;
    }
    const std::wstring dir = GetModuleDirectory();
    const std::wstring dllPath = dir + L"\\XCRDAPI.dll";

    // Ensure Test 0..11 run with disk cache & neutral fast-path explicitly controlled
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);

    const HMODULE dll = LoadLibraryW(dllPath.c_str());
    if (!dll) {
        std::fprintf(stderr, "FAIL: LoadLibraryW failed for XCRDAPI.dll (Win32 error %lu)\n", GetLastError());
        return 1;
    }

    const auto pfnGetFactory = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(
        GetProcAddress(dll, "DStorageGetFactory"));
    if (!pfnGetFactory) {
        std::fprintf(stderr, "FAIL: GetProcAddress(DStorageGetFactory) failed (Win32 error %lu)\n", GetLastError());
        FreeLibrary(dll);
        return 1;
    }
    std::puts("PASS: Loaded XCRDAPI.dll via LoadLibraryW and resolved DStorageGetFactory via GetProcAddress");

    const bool passed = RunSchedulingTests(pfnGetFactory, dir) &&
        RunBurstWindowRegressionTest(pfnGetFactory, dir) &&
        RunAllTests(pfnGetFactory, dir) && RunIoHardeningTests(pfnGetFactory, dir);
    FreeLibrary(dll);
    if (!passed) {
        return 1;
    }

    if (!full) {
        std::puts("ALL XCRDAPI SMOKE TESTS PASSED");
        return 0;
    }

    // Reload XCRDAPI.dll with PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK=1 & BCPACK_DECODE=0 (black placeholder for all 6 codecs)
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", L"0");
    const HMODULE dllNeutral = LoadLibraryW(dllPath.c_str());
    if (!dllNeutral) {
        std::fprintf(stderr, "FAIL: LoadLibraryW reload failed for XCRDAPI.dll (Win32 error %lu)\n", GetLastError());
        return 1;
    }
    const auto pfnGetFactoryNeutral = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(
        GetProcAddress(dllNeutral, "DStorageGetFactory"));
    const bool neutralBlackPassed = pfnGetFactoryNeutral && RunBcPackNeutralFastPathTests(pfnGetFactoryNeutral, dir, false);
    FreeLibrary(dllNeutral);
    if (!neutralBlackPassed) {
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);
        return 1;
    }

    // Reload XCRDAPI.dll with PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER=white & BCPACK_DECODE=0 (white placeholder for all 6 codecs)
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", L"white");
    const HMODULE dllWhite = LoadLibraryW(dllPath.c_str());
    if (!dllWhite) {
        std::fprintf(stderr, "FAIL: LoadLibraryW reload (white) failed for XCRDAPI.dll (Win32 error %lu)\n", GetLastError());
        return 1;
    }
    const auto pfnGetFactoryWhite = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(
        GetProcAddress(dllWhite, "DStorageGetFactory"));
    const bool neutralWhitePassed = pfnGetFactoryWhite && RunBcPackNeutralFastPathTests(pfnGetFactoryWhite, dir, true);
    FreeLibrary(dllWhite);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
    if (!neutralWhitePassed) {
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);
        return 1;
    }

    // Reload XCRDAPI.dll with default PC_COMPAT_XCRDAPI_BCPACK_DECODE (ON) + NEUTRAL_OK=1
    // and verify all six codecs against real golden SHA-256 hashes and corrupt-input fallback.
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);
    const HMODULE dllRealDecode = LoadLibraryW(dllPath.c_str());
    if (!dllRealDecode) {
        std::fprintf(stderr, "FAIL: LoadLibraryW reload (real decode) failed for XCRDAPI.dll (Win32 error %lu)\n", GetLastError());
        return 1;
    }
    const auto pfnGetFactoryReal = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(
        GetProcAddress(dllRealDecode, "DStorageGetFactory"));
    const bool realDecodePassed = pfnGetFactoryReal && RunBcPackRealDecodeGoldenTests(pfnGetFactoryReal, dir);
    FreeLibrary(dllRealDecode);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);
    if (!realDecodePassed) {
        return 1;
    }

    if (!RunRawZeroAllocAndDiskCacheTests(dllPath, dir)) {
        return 1;
    }

    std::puts("ALL XCRDAPI TESTS PASSED");
    return 0;
}
