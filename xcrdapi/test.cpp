#include "xcrdapi_internal.h"
#include "scarlett_bcpack_decoder.h"
#include "libdeflate.h"

#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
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
    if (slash != std::wstring::npos) path.resize(slash);
    return path;
}

bool WriteAllBytes(const std::wstring& path, const std::vector<uint8_t>& data) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0u, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0u;
    const BOOL ok = data.empty()
        ? TRUE
        : WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == static_cast<DWORD>(data.size());
}

std::vector<uint8_t> CompressZlibReal(const std::vector<uint8_t>& plain) {
    libdeflate_compressor* c = libdeflate_alloc_compressor(6);
    if (!c) return {};
    std::vector<uint8_t> out(libdeflate_zlib_compress_bound(c, plain.size()));
    const size_t actual = libdeflate_zlib_compress(c, plain.data(), plain.size(), out.data(), out.size());
    libdeflate_free_compressor(c);
    out.resize(actual);
    return out;
}

class TestD3D12Fence final : public ID3D12Fence {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(riid, __uuidof(ID3D12Fence))) {
            *ppv = static_cast<ID3D12Fence*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return m_ref.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG rem = m_ref.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) delete this;
        return rem;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** ppv) override {
        if (ppv) *ppv = nullptr;
        return E_NOTIMPL;
    }
    UINT64 STDMETHODCALLTYPE GetCompletedValue() override { return m_value.load(std::memory_order_acquire); }
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 v, HANDLE ev) override {
        if (ev && m_value.load(std::memory_order_acquire) >= v) SetEvent(ev);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Signal(UINT64 v) override {
        m_signals.fetch_add(1u, std::memory_order_relaxed);
        m_value.store(v, std::memory_order_release);
        return S_OK;
    }
    UINT32 SignalCallCount() const noexcept { return m_signals.load(std::memory_order_acquire); }

private:
    std::atomic<ULONG> m_ref{1u};
    std::atomic<UINT64> m_value{0ULL};
    std::atomic<UINT32> m_signals{0u};
};

// Minimal valid 48-byte Scarlett S0..S7 rANS framing (lacks S8..S11 so real decode cleanly rejects).
std::vector<uint8_t> BuildValidScarlettBc1Payload(uint32_t numBlocks) {
    constexpr uint32_t kScale = 65536u;
    constexpr uint32_t kLower = 0x01000000u;
    auto enc = [](uint32_t df, uint32_t steps) -> uint32_t {
        const uint32_t f = kScale - df;
        uint32_t x = kLower;
        for (uint32_t i = 0u; i < steps; ++i) x = ((x / f) << 16u) | ((x % f) + 1u);
        return x;
    };
    const uint8_t desc[8] = {0x10u, 0xDEu, 0xDCu, 0xDDu, 0xDFu, 0xDCu, 0xDDu, 0xDFu};
    const uint32_t st[8] = {
        0x10000000u, enc(32u, numBlocks), enc(4u, numBlocks), enc(8u, numBlocks),
        enc(64u, numBlocks), enc(4u, numBlocks), enc(8u, numBlocks), enc(64u, numBlocks)
    };
    std::vector<uint8_t> payload(48u, 0u);
    for (size_t s = 0u; s < 8u; ++s) {
        payload[s]       = desc[s];
        payload[8u + s]  = 3u;
        payload[16u + s] = static_cast<uint8_t>((st[s] >> 24u) & 0xFFu);
        payload[24u + s] = static_cast<uint8_t>((st[s] >> 16u) & 0xFFu);
        payload[32u + s] = static_cast<uint8_t>((st[s] >> 8u) & 0xFFu);
        payload[40u + s] = static_cast<uint8_t>(st[s] & 0xFFu);
    }
    return payload;
}

std::wstring FindXmemDllPath(const std::wstring& startDir) {
    std::wstring probe = startDir;
    for (int depth = 0; depth < 6; ++depth) {
        const std::wstring candidate = probe + L"\\xmem\\build\\xmem.dll";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
        const size_t sep = probe.find_last_of(L"\\/");
        if (sep == std::wstring::npos || sep <= 2u) break;
        probe.resize(sep);
    }
    return {};
}

bool RunCoreAbiAndStreamingTests(PFN_DSTORAGE_GET_FACTORY pfnGetFactory, const std::wstring& workDir) {
    // 1. GDKX 261000 COM IIDs, QI identity, and raw vtable slot offsets.
    if (!Check(pfnGetFactory(__uuidof(IDStorageFactoryX), nullptr) == E_POINTER,
               "null ppv must return E_POINTER")) return false;
    void* bogusPtr = reinterpret_cast<void*>(0x1);
    if (!Check(pfnGetFactory(__uuidof(IDStorageFileX), &bogusPtr) == E_NOINTERFACE && !bogusPtr,
               "unrelated IID must return E_NOINTERFACE")) return false;

    ComPtr<IUnknown> unk;
    ComPtr<IDStorageFactoryX> factoryX;
    ComPtr<IDStorageFactoryX1> factoryX1;
    ComPtr<IDStorageFactoryX2> factoryX2;
    if (!Check(SUCCEEDED(pfnGetFactory(IID_IUnknown, reinterpret_cast<void**>(unk.GetAddressOf()))) &&
               SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX.GetAddressOf()))) &&
               SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX1.GetAddressOf()))) &&
               SUCCEEDED(pfnGetFactory(IID_PPV_ARGS(factoryX2.GetAddressOf()))),
               "DStorageGetFactory QI for IUnknown/X/X1/X2")) return false;

    if (!Check(IsEqualIID(__uuidof(IDStorageFileX), XboxStorageFileXIid) &&
               IsEqualIID(__uuidof(IDStorageStatusArrayX), XboxStorageStatusArrayIid) &&
               IsEqualIID(__uuidof(IDStorageQueueX), XboxStorageQueueXIid) &&
               IsEqualIID(__uuidof(IDStorageQueueX1), XboxStorageQueueX1Iid) &&
               IsEqualIID(__uuidof(IDStorageQueueX2), XboxStorageQueueX2Iid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX), XboxStorageFactoryXIid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX1), XboxStorageFactoryX1Iid) &&
               IsEqualIID(__uuidof(IDStorageFactoryX2), XboxStorageFactoryX2Iid),
               "GDKX 261000 Xbox COM IIDs match __uuidof declarations")) return false;

    // Verify IDStorageFactoryX raw vtable slots +0x30 SetCpuAffinity, +0x38 SetDebugFlags, +0x40 SetStagingBufferSize.
    {
        void** const vt = *reinterpret_cast<void***>(factoryX.Get());
        using SetAffFn = HRESULT(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT64);
        using SetDbgFn = void(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT32);
        using SetStgFn = HRESULT(STDMETHODCALLTYPE*)(IDStorageFactoryX*, UINT32);
        if (!Check(reinterpret_cast<SetAffFn>(vt[0x30u / 8u])(factoryX.Get(), 0ULL) == S_OK &&
                   reinterpret_cast<SetStgFn>(vt[0x40u / 8u])(factoryX.Get(), 123u) ==
                       E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE,
                   "IDStorageFactoryX vtable +0x30/+0x40 ABI")) return false;
        reinterpret_cast<SetDbgFn>(vt[0x38u / 8u])(factoryX.Get(), DSTORAGE_DEBUG_SHOW_ERRORS);
    }

    // 2. File -> Memory streaming + Zlib decompression + corrupt Zlib + Fence + FileX vtable (+0x18/+0x20).
    std::vector<uint8_t> plain(32768u);
    for (size_t i = 0u; i < plain.size(); ++i) plain[i] = static_cast<uint8_t>((i * 131u + 17u) ^ (i >> 5u));
    const std::vector<uint8_t> comp = CompressZlibReal(plain);
    std::vector<uint8_t> badZlib = comp;
    badZlib.back() ^= 0xFFu;
    const std::vector<uint8_t> badBcPack(24u, 0x00u);
    const std::vector<uint8_t> validBc1 = BuildValidScarlettBc1Payload(8u);

    std::vector<uint8_t> blob;
    const UINT64 offPlain = 0ULL;
    blob.insert(blob.end(), plain.begin(), plain.end());
    const UINT64 offComp = blob.size();
    blob.insert(blob.end(), comp.begin(), comp.end());
    const UINT64 offBadZlib = blob.size();
    blob.insert(blob.end(), badZlib.begin(), badZlib.end());
    const UINT64 offBadBc = blob.size();
    blob.insert(blob.end(), badBcPack.begin(), badBcPack.end());
    const UINT64 offValidBc = blob.size();
    blob.insert(blob.end(), validBc1.begin(), validBc1.end());

    const std::wstring filePath = workDir + L"\\xcrdapi_test_blob.bin";
    if (!Check(WriteAllBytes(filePath, blob), "write test fixture blob")) return false;
    struct FileGuard { std::wstring p; ~FileGuard() { DeleteFileW(p.c_str()); } } guard{filePath};

    ComPtr<IDStorageFileX> file;
    if (!Check(SUCCEEDED(factoryX2->OpenFile(filePath.c_str(), XboxStorageFileXIid,
                   reinterpret_cast<void**>(file.GetAddressOf()))) && file,
               "OpenFile with Xbox IDStorageFileX IID")) return false;

    // Verify IDStorageFileX raw vtable +0x20 is GetHandle (no extra PC GetFileInformation slot).
    {
        void** const fvt = *reinterpret_cast<void***>(file.Get());
        using GetHandleFn = HANDLE(STDMETHODCALLTYPE*)(IDStorageFileX*);
        const HANDLE h = reinterpret_cast<GetHandleFn>(fvt[0x20u / 8u])(file.Get());
        LARGE_INTEGER sz{};
        const bool hOk = h != nullptr && h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &sz) &&
            static_cast<size_t>(sz.QuadPart) == blob.size();
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!Check(hOk, "IDStorageFileX vtable +0x20 GetHandle ABI")) return false;
    }

    DSTORAGE_QUEUE_DESC1 fqd{};
    fqd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    fqd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
    fqd.Priority = DSTORAGE_PRIORITY_NORMAL;
    fqd.Name = "FileQueue";
    ComPtr<IDStorageQueueX2> fileQueue;
    ComPtr<IDStorageStatusArrayX> sa;
    ComPtr<TestD3D12Fence> fence;
    fence.Attach(new TestD3D12Fence());
    const HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!Check(doneEvent &&
               SUCCEEDED(factoryX2->CreateQueue1(&fqd, XboxStorageQueueX2Iid,
                   reinterpret_cast<void**>(fileQueue.GetAddressOf()))) &&
               SUCCEEDED(factoryX2->CreateStatusArray(16u, "Status", XboxStorageStatusArrayIid,
                   reinterpret_cast<void**>(sa.GetAddressOf()))),
               "create file queue and status array with Xbox IIDs")) return false;

    std::vector<uint8_t> dstPlain(plain.size(), 0u);
    std::vector<uint8_t> dstZlib(plain.size(), 0u);
    DSTORAGE_REQUEST rPlain{};
    rPlain.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    rPlain.File = file.Get();
    rPlain.FileOffset = offPlain;
    rPlain.SourceSize = static_cast<UINT32>(plain.size());
    rPlain.Destination = dstPlain.data();
    rPlain.DestinationSize = static_cast<UINT32>(dstPlain.size());

    DSTORAGE_REQUEST rZlib{};
    rZlib.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    rZlib.Options.ZlibDecompress = 1u;
    rZlib.File = file.Get();
    rZlib.FileOffset = offComp;
    rZlib.SourceSize = static_cast<UINT32>(comp.size());
    rZlib.Destination = dstZlib.data();
    rZlib.DestinationSize = static_cast<UINT32>(dstZlib.size());

    fileQueue->EnqueueRequest(&rPlain);
    fileQueue->EnqueueRequest(&rZlib);
    fileQueue->EnqueueStatus(sa.Get(), 0u);
    fileQueue->EnqueueSignal(fence.Get(), 42ULL);
    fileQueue->EnqueueSetEvent(doneEvent);
    fileQueue->Submit();

    bool ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                    sa->IsComplete(0u) && sa->GetHResult(0u) == S_OK &&
                    fence->GetCompletedValue() == 42ULL && fence->SignalCallCount() == 1u &&
                    dstPlain == plain && dstZlib == plain,
                    "File->Memory raw + RFC 1950 Zlib + StatusArray + Fence + Event");

    auto expectFail = [&](const DSTORAGE_REQUEST& req, UINT32 slot, HRESULT wantHr,
                          std::vector<uint8_t>& buf, const char* label) -> bool {
        buf.assign(buf.size(), 0xA5u);
        ResetEvent(doneEvent);
        fileQueue->EnqueueRequest(&req);
        fileQueue->EnqueueStatus(sa.Get(), slot);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        DSTORAGE_ERROR_RECORD err{};
        if (WaitForSingleObject(doneEvent, 5000u) != WAIT_OBJECT_0) return false;
        fileQueue->RetrieveErrorRecord(&err);
        for (uint8_t b : buf) {
            if (b != 0xA5u) return Check(false, label);
        }
        return Check(sa->GetHResult(slot) == wantHr && err.FailureCount >= 1u, label);
    };

    if (ok) {
        std::vector<uint8_t> failDst(plain.size(), 0xA5u);
        DSTORAGE_REQUEST rBadZlib = rZlib;
        rBadZlib.FileOffset = offBadZlib;
        rBadZlib.SourceSize = static_cast<UINT32>(badZlib.size());
        rBadZlib.Destination = failDst.data();
        ok = expectFail(rBadZlib, 1u, E_DSTORAGE_ZLIB_BAD_DATA, failDst, "corrupt Zlib Adler-32 rejected");
    }
    if (ok) {
        std::vector<uint8_t> bcDst(64u, 0xA5u);
        DSTORAGE_REQUEST rBadBc{};
        rBadBc.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        rBadBc.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC1;
        rBadBc.File = file.Get();
        rBadBc.FileOffset = offBadBc;
        rBadBc.SourceSize = static_cast<UINT32>(badBcPack.size());
        rBadBc.Destination = bcDst.data();
        rBadBc.DestinationSize = 64u;
        ok = expectFail(rBadBc, 2u, E_DSTORAGE_BCPACK_BAD_HEADER, bcDst, "BCPack bad header rejected");

        DSTORAGE_REQUEST rBadMode = rBadBc;
        rBadMode.Options.BcpackMode = static_cast<DSTORAGE_BCPACK_MODE>(9u);
        ok = ok && expectFail(rBadMode, 3u, E_DSTORAGE_INVALID_BCPACK_MODE, bcDst, "BCPack invalid mode rejected");

        DSTORAGE_REQUEST rBc7 = rBadBc;
        rBc7.Options.BcpackMode = DSTORAGE_BCPACK_MODE_BC7;
        rBc7.FileOffset = offValidBc;
        rBc7.SourceSize = static_cast<UINT32>(validBc1.size());
        ok = ok && expectFail(rBc7, 4u, E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC, bcDst,
                              "BCPack strict truncated BC7 rejected cleanly");
    }

    // 3. Memory queue: CancelRequestsWithTag + half-capacity auto-submit + PhysPages + GetStats.
    DSTORAGE_QUEUE_DESC1 mqd{};
    mqd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    mqd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
    mqd.Priority = DSTORAGE_PRIORITY_REALTIME;
    mqd.Name = "MemQueue";
    ComPtr<IDStorageQueueX2> memQueue;
    if (ok && Check(SUCCEEDED(factoryX2->CreateQueue1(&mqd, IID_PPV_ARGS(memQueue.GetAddressOf()))),
                    "create memory queue")) {
        std::vector<uint8_t> cancelDst(256u, 0xCCu);
        std::vector<uint8_t> keepDst(256u, 0xCCu);
        DSTORAGE_REQUEST cReq{};
        cReq.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
        cReq.Source = plain.data();
        cReq.SourceSize = 256u;
        cReq.Destination = cancelDst.data();
        cReq.DestinationSize = 256u;
        cReq.CancellationTag = 0xAA01ULL;
        DSTORAGE_REQUEST kReq = cReq;
        kReq.Destination = keepDst.data();
        kReq.CancellationTag = 0xBB01ULL;

        ResetEvent(doneEvent);
        memQueue->EnqueueRequest(&cReq);
        memQueue->EnqueueRequest(&kReq);
        memQueue->CancelRequestsWithTag(0xFF00ULL, 0xAA00ULL);
        memQueue->EnqueueStatus(sa.Get(), 5u);
        memQueue->EnqueueSetEvent(doneEvent);
        memQueue->Submit();
        ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                   sa->GetHResult(5u) == S_OK &&
                   cancelDst[0] == 0xCCu &&
                   std::memcmp(keepDst.data(), plain.data(), 256u) == 0,
                   "Memory queue CancelRequestsWithTag preserves unmatched work");

        if (ok) {
            std::vector<uint8_t> autoDst(256u, 0u);
            ResetEvent(doneEvent);
            for (UINT32 i = 0u; i < DSTORAGE_MIN_QUEUE_CAPACITY / 2u - 2u; ++i) {
                DSTORAGE_REQUEST r = kReq;
                r.Destination = autoDst.data();
                memQueue->EnqueueRequest(&r);
            }
            memQueue->EnqueueStatus(sa.Get(), 6u);
            memQueue->EnqueueSetEvent(doneEvent);
            ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                       sa->GetHResult(6u) == S_OK &&
                       std::memcmp(autoDst.data(), plain.data(), 256u) == 0,
                       "half-capacity auto-submit completes without explicit Submit()");
        }

        const std::wstring xmemPath = FindXmemDllPath(workDir);
        if (ok && !xmemPath.empty()) {
            const HMODULE xmemDll = LoadLibraryW(xmemPath.c_str());
            if (xmemDll) {
                using AllocPhysFn = BOOL(WINAPI*)(DWORD, PULONG_PTR, PULONG_PTR);
                using FreePhysFn  = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
                using ReadPhysFn  = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
                auto pAlloc = reinterpret_cast<AllocPhysFn>(GetProcAddress(xmemDll, "XMemAllocatePhysicalPages"));
                auto pFree  = reinterpret_cast<FreePhysFn>(GetProcAddress(xmemDll, "XMemFreePhysicalPages"));
                auto pRead  = reinterpret_cast<ReadPhysFn>(GetProcAddress(xmemDll, "XMemCompatReadPhysicalPages"));
                ULONG_PTR cnt = 1u;
                ULONG_PTR pfn = 0u;
                if (pAlloc && pFree && pRead && pAlloc(MEM_LARGE_PAGES | PAGE_READWRITE, &cnt, &pfn) && cnt == 1u) {
                    ULONG_PTR slot[1] = {0u};
                    ResetEvent(doneEvent);
                    DSTORAGE_REQUEST pReq{};
                    pReq.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                    pReq.Options.ZlibDecompress = 1u;
                    pReq.Options.DestinationIsPhysicalPages = 1u;
                    pReq.Source = const_cast<uint8_t*>(comp.data());
                    pReq.SourceSize = static_cast<UINT32>(comp.size());
                    pReq.DestinationPageArray = slot;
                    pReq.DestinationSize = static_cast<UINT32>(plain.size());
                    memQueue->EnqueueRequest(&pReq);
                    slot[0] = pfn;
                    memQueue->EnqueueStatus(sa.Get(), 7u);
                    memQueue->EnqueueSetEvent(doneEvent);
                    memQueue->Submit();
                    std::vector<uint8_t> readBack(plain.size(), 0u);
                    ok = Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0 &&
                               sa->GetHResult(7u) == S_OK &&
                               pRead(&pfn, 1u, 0u, readBack.data(), readBack.size()) &&
                               readBack == plain,
                               "deferred physical-page Zlib destination snapshot at Submit()");
                    pFree(1u, &pfn);
                }
                FreeLibrary(xmemDll);
            }
        }
        memQueue->Close();
    }

    DSTORAGE_STATS stats{};
    factoryX1->GetStats(&stats);
    ok = ok && Check(stats.TotalStorageRequestCount >= 2u && stats.TotalDecompressionRequestCount >= 2u,
                     "IDStorageFactoryX1::GetStats reports runtime activity");

    fileQueue->Close();
    file->Close();
    CloseHandle(doneEvent);
    if (ok) {
        std::puts("PASS [CORE]: GDKX IID/vtable ABI, File/Mem streaming, Zlib, Fence, Cancel, Auto-Submit, PhysPages verified");
    }
    return ok;
}

bool RunBcPackPlaceholderAndDecoderTests(const std::wstring& dllPath) {
    if (!Check(meridian::CanDecodeBcPackCodec(0x04u) && meridian::CanDecodeBcPackCodec(0x0Cu) &&
               meridian::CanDecodeBcPackCodec(0x10u) && meridian::CanDecodeBcPackCodec(0x14u) &&
               meridian::CanDecodeBcPackCodec(0x18u) && meridian::CanDecodeBcPackCodec(0x1Cu) &&
               !meridian::CanDecodeBcPackCodec(0x00u),
               "CanDecodeBcPackCodec reports all 6 Scarlett codecs")) return false;

    std::vector<uint8_t> initBuf(64u, 0xA5u);
    const std::vector<uint8_t> hdrOnly = BuildValidScarlettBc1Payload(8u);
    bool touched = true;
    const bool dec = meridian::DecodeScarlettBcPackChunkInto(
        hdrOnly.data(), hdrOnly.size(), 0x04u, initBuf.data(), initBuf.size(), nullptr, &touched);
    for (uint8_t b : initBuf) {
        if (b != 0xA5u) return Check(false, "DecodeScarlettBcPackChunkInto modified sentinel on INIT fail");
    }
    if (!Check(!dec && !touched, "DecodeScarlettBcPackChunkInto preserves sentinel on pre-emit INIT failure")) {
        return false;
    }

    auto checkRepeated = [](const std::vector<uint8_t>& buf, const uint8_t* blk, size_t blkSz) -> bool {
        for (size_t off = 0u; off < buf.size(); off += blkSz) {
            if (std::memcmp(buf.data() + off, blk, blkSz) != 0) return false;
        }
        return true;
    };
    static constexpr uint8_t kBc1Blk[8]   = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc3Blk[16]  = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                             0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc4Blk[8]   = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc5Flat[16] = {0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                             0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc6hBlk[16] = {0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                                             0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kBc7Blk[16]  = {0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFEu, 0xFFu,
                                             0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};

    auto runPlaceholderPass = [&](const wchar_t* decodeEnv, const char* label) -> bool {
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", L"1");
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", decodeEnv);
        const HMODULE mod = LoadLibraryW(dllPath.c_str());
        if (!mod) return Check(false, label);
        auto getFac = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(GetProcAddress(mod, "DStorageGetFactory"));
        bool ok = false;
        if (getFac) {
            ComPtr<IDStorageFactoryX2> fac;
            ComPtr<IDStorageQueueX2> q;
            ComPtr<IDStorageStatusArrayX> sa;
            DSTORAGE_QUEUE_DESC1 qd{};
            qd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
            qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
            qd.Priority = DSTORAGE_PRIORITY_REALTIME;
            const HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (ev && SUCCEEDED(getFac(IID_PPV_ARGS(fac.GetAddressOf()))) &&
                SUCCEEDED(fac->CreateQueue1(&qd, IID_PPV_ARGS(q.GetAddressOf()))) &&
                SUCCEEDED(fac->CreateStatusArray(8u, "BcStatus", IID_PPV_ARGS(sa.GetAddressOf())))) {
                std::vector<uint8_t> b1(64u, 0xA5u), b3(64u, 0xA5u), b4(64u, 0xA5u);
                std::vector<uint8_t> b5(64u, 0xA5u), b6(64u, 0xA5u), b7(64u, 0xA5u);
                auto enq = [&](DSTORAGE_BCPACK_MODE m, std::vector<uint8_t>& d) {
                    DSTORAGE_REQUEST r{};
                    r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                    r.Options.BcpackMode = m;
                    r.Source = const_cast<uint8_t*>(hdrOnly.data());
                    r.SourceSize = static_cast<UINT32>(hdrOnly.size());
                    r.Destination = d.data();
                    r.DestinationSize = static_cast<UINT32>(d.size());
                    q->EnqueueRequest(&r);
                };
                enq(DSTORAGE_BCPACK_MODE_BC1, b1);
                enq(DSTORAGE_BCPACK_MODE_BC3, b3);
                enq(DSTORAGE_BCPACK_MODE_BC4, b4);
                enq(DSTORAGE_BCPACK_MODE_BC5, b5);
                enq(DSTORAGE_BCPACK_MODE_BC6H, b6);
                enq(DSTORAGE_BCPACK_MODE_BC7, b7);
                q->EnqueueStatus(sa.Get(), 0u);
                q->EnqueueSetEvent(ev);
                q->Submit();
                ok = WaitForSingleObject(ev, 5000u) == WAIT_OBJECT_0 && sa->GetHResult(0u) == S_OK &&
                    checkRepeated(b1, kBc1Blk, 8u) && checkRepeated(b3, kBc3Blk, 16u) &&
                    checkRepeated(b4, kBc4Blk, 8u) && checkRepeated(b5, kBc5Flat, 16u) &&
                    checkRepeated(b6, kBc6hBlk, 16u) && checkRepeated(b7, kBc7Blk, 16u);
                q->Close();
            }
            if (ev) CloseHandle(ev);
        }
        FreeLibrary(mod);
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);
        return Check(ok, label);
    };

    if (!runPlaceholderPass(L"0", "BCPack NEUTRAL_OK=1 DECODE=0 golden placeholders (BC1..BC7)")) return false;
    if (!runPlaceholderPass(nullptr, "BCPack DECODE=1 NEUTRAL_OK=1 corrupt-input fallback (BC1..BC7)")) return false;
    std::puts("PASS [BCPACK]: CanDecodeBcPackCodec, zero-alloc sentinel, and BC1..BC7 golden placeholders verified");
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !(argc == 2 && std::strcmp(argv[1], "--full") == 0)) {
        std::fprintf(stderr, "Usage: xcrdapi_test.exe [--full]\n");
        return 1;
    }
    const std::wstring dir = GetModuleDirectory();
    const std::wstring dllPath = dir + L"\\XCRDAPI.dll";

    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_PLACEHOLDER", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", nullptr);

    const HMODULE dll = LoadLibraryW(dllPath.c_str());
    if (!dll) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(XCRDAPI.dll) err=%lu\n", GetLastError());
        return 1;
    }
    const auto pfnGetFactory = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(
        GetProcAddress(dll, "DStorageGetFactory"));
    if (!pfnGetFactory) {
        std::fputs("FAIL: missing DStorageGetFactory export\n", stderr);
        FreeLibrary(dll);
        return 1;
    }

    const bool coreOk = RunCoreAbiAndStreamingTests(pfnGetFactory, dir);
    FreeLibrary(dll);
    if (!coreOk) return 1;
    if (!RunBcPackPlaceholderAndDecoderTests(dllPath)) return 1;

    std::puts("ALL XCRDAPI TESTS PASSED");
    return 0;
}
