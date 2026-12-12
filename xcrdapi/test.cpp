#include "xcrdapi_internal.h"
#include "../common/xcrdapi_write_notify_abi.h"
#include "scarlett_bcpack_decoder.h"
#include "libdeflate.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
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
                       E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE &&
                   reinterpret_cast<SetStgFn>(vt[0x40u / 8u])(
                       factoryX.Get(), DSTORAGE_STAGING_BUFFER_SIZE_32MB) == S_OK,
                   "IDStorageFactoryX vtable +0x30/+0x40 ABI & 32 MiB staging size")) return false;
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

    using DrainFn = decltype(&XcrdapiDrainCompletedWriteRanges);
    using RegisterCbFn = decltype(&XcrdapiRegisterWriteNotifyCallback);
    const auto drain = reinterpret_cast<DrainFn>(
        GetProcAddress(GetModuleHandleW(L"XCRDAPI.dll"), "XcrdapiDrainCompletedWriteRanges"));
    const auto registerCb = reinterpret_cast<RegisterCbFn>(
        GetProcAddress(GetModuleHandleW(L"XCRDAPI.dll"), "XcrdapiRegisterWriteNotifyCallback"));
    if (!Check(drain != nullptr && registerCb != nullptr, "write notification exports")) return false;
    struct PushCapture {
        std::atomic<uint32_t> plainHits{0u};
        std::atomic<uint32_t> zlibHits{0u};
        void* plainPtr = nullptr;
        void* zlibPtr = nullptr;
        uint64_t expectedBytes = 0ull;
        static void WINAPI OnWrite(void* destVa, uint64_t byteSize, void* ctx) noexcept {
            auto* self = static_cast<PushCapture*>(ctx);
            if (!self || byteSize != self->expectedBytes) return;
            if (destVa == self->plainPtr) self->plainHits.fetch_add(1u, std::memory_order_relaxed);
            if (destVa == self->zlibPtr) self->zlibHits.fetch_add(1u, std::memory_order_relaxed);
        }
    } pushCapture;
    pushCapture.plainPtr = dstPlain.data();
    pushCapture.zlibPtr = dstZlib.data();
    pushCapture.expectedBytes = plain.size();
    if (!Check(registerCb(&PushCapture::OnWrite, &pushCapture) != FALSE, "register write notify callback")) return false;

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
    registerCb(nullptr, nullptr);
    if (ok) {
        ok = Check(pushCapture.plainHits.load(std::memory_order_relaxed) == 1u &&
                   pushCapture.zlibHits.load(std::memory_order_relaxed) == 1u,
                   "completed storage writes delivered to push notify callback");
    }

    if (ok) {
        XcrdapiWriteRange first[16]{}, second[16]{};
        uint64_t firstCursor = 0ull;
        ok = Check(drain(first, ARRAYSIZE(first), &firstCursor) == 0u,
                   "push registration does not activate pull ring publication");
        uint64_t secondCursor = firstCursor;
        ResetEvent(doneEvent);
        fileQueue->EnqueueRequest(&rPlain);
        fileQueue->EnqueueRequest(&rZlib);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        ok = ok && Check(WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0,
                         "pull notification fixture completes");
        const auto n1 = drain(first, ARRAYSIZE(first), &firstCursor);
        const auto n2 = drain(second, ARRAYSIZE(second), &secondCursor);
        bool sawPlain = false, sawZlib = false;
        bool same = n1 == n2 && firstCursor == secondCursor;
        for (uint32_t i = 0; i < n1; ++i) {
            sawPlain |= first[i].destVa == dstPlain.data() && first[i].byteSize == dstPlain.size();
            sawZlib |= first[i].destVa == dstZlib.data() && first[i].byteSize == dstZlib.size();
            same &= first[i].destVa == second[i].destVa && first[i].byteSize == second[i].byteSize;
        }
        ok = ok && Check(sawPlain && sawZlib && same &&
                   drain(first, ARRAYSIZE(first), &firstCursor) == 0u,
                   "completed storage writes visible to independent ring consumers");
    }

    if (ok) {
        // A request can still own a destination after cancellation. Hold it
        // inside the real write callback while a second write targets its prefix.
        struct CancelledWriterGate {
            void* destination = nullptr;
            HANDLE entered = nullptr;
            HANDLE release = nullptr;
            HANDLE nextWrite = nullptr;
            static void WINAPI OnWrite(void* destVa, uint64_t byteSize, void* context) noexcept {
                auto& gate = *static_cast<CancelledWriterGate*>(context);
                if (destVa != gate.destination) return;
                if (byteSize == 32u) {
                    SetEvent(gate.nextWrite);
                } else {
                    SetEvent(gate.entered);
                    WaitForSingleObject(gate.release, 5000u);
                }
            }
        } gate{dstPlain.data(), CreateEventW(nullptr, TRUE, FALSE, nullptr),
            CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const bool registered = gate.entered && gate.release && gate.nextWrite &&
            registerCb(&CancelledWriterGate::OnWrite, &gate);
        ok = Check(registered, "register in-flight cancellation test gate");
        if (registered) {
            DSTORAGE_REQUEST first = rPlain;
            first.CancellationTag = 0xA11u;
            ResetEvent(doneEvent);
            fileQueue->EnqueueRequest(&first);
            fileQueue->Submit();
            const bool entered = WaitForSingleObject(gate.entered, 5000u) == WAIT_OBJECT_0;
            bool held = false;
            if (entered) {
                fileQueue->CancelRequestsWithTag(UINT64_MAX, first.CancellationTag);
                DSTORAGE_REQUEST next = rPlain;
                next.FileOffset += 1u;
                next.SourceSize = next.DestinationSize = 32u;
                fileQueue->EnqueueRequest(&next);
                fileQueue->Submit();
                held = WaitForSingleObject(gate.nextWrite, 100u) == WAIT_TIMEOUT;
            }
            SetEvent(gate.release);
            fileQueue->EnqueueSetEvent(doneEvent);
            fileQueue->Submit();
            const bool drained = WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0;
            registerCb(nullptr, nullptr);
            ok = Check(entered && held && drained &&
                     WaitForSingleObject(gate.nextWrite, 0u) == WAIT_OBJECT_0 &&
                     std::memcmp(dstPlain.data(), plain.data() + 1u, 32u) == 0,
                     "cancelled in-flight writer protects overlapping destination until completion");
        }
        if (gate.entered) CloseHandle(gate.entered);
        if (gate.release) CloseHandle(gate.release);
        if (gate.nextWrite) CloseHandle(gate.nextWrite);
    }

    if (ok) {
        // Vary offsets within one file and give each request an independent destination.
        // The completion event must cover the entire batch regardless of worker order.
        constexpr UINT32 kReadBytes = 64u;
        constexpr size_t kBatchSize = 32u;
        std::array<std::array<uint8_t, kReadBytes>, kBatchSize> chunks{};
        std::array<size_t, kBatchSize> offsets{};
        ResetEvent(doneEvent);
        for (size_t i = 0; i < chunks.size(); ++i) {
            offsets[i] = (i * 19u + 7u) % (blob.size() - kReadBytes + 1u);
            DSTORAGE_REQUEST request = rPlain;
            request.FileOffset = offsets[i];
            request.SourceSize = kReadBytes;
            request.Destination = chunks[i].data();
            request.DestinationSize = kReadBytes;
            fileQueue->EnqueueRequest(&request);
        }
        fileQueue->EnqueueStatus(sa.Get(), 9u);
        fileQueue->EnqueueSetEvent(doneEvent);
        fileQueue->Submit();
        const bool completed = WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0;
        if (!completed) fileQueue->Close(); // Drain before the destination arrays leave scope.
        bool matches = completed && sa->GetHResult(9u) == S_OK;
        for (size_t i = 0; matches && i < chunks.size(); ++i) {
            matches = std::equal(chunks[i].begin(), chunks[i].end(), blob.data() + offsets[i]);
        }
        ok = Check(matches, "same-file positioned reads preserve independent offsets and batch completion");
    }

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
        DSTORAGE_REQUEST pastEnd = rPlain;
        pastEnd.FileOffset = blob.size() - 1u;
        pastEnd.Destination = failDst.data();
        ok = ok && expectFail(pastEnd, 10u, E_DSTORAGE_END_OF_FILE, failDst,
                              "file read past EOF leaves destination unchanged");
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
                using AllocPhysFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
                using FreePhysFn  = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
                using ReadPhysFn  = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
                auto pAlloc = reinterpret_cast<AllocPhysFn>(GetProcAddress(xmemDll, "XMemAllocatePhysicalPages"));
                auto pFree  = reinterpret_cast<FreePhysFn>(GetProcAddress(xmemDll, "XMemFreePhysicalPages"));
                auto pRead  = reinterpret_cast<ReadPhysFn>(GetProcAddress(xmemDll, "XMemCompatReadPhysicalPages"));
                ULONG_PTR cnt = 1u;
                ULONG_PTR pfn = 0u;
                if (pAlloc && pFree && pRead && pAlloc(0x20000180ull, &cnt, &pfn) && cnt == 1u) {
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
                using ReserveFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
                using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
                const auto reserve = reinterpret_cast<ReserveFn>(GetProcAddress(xmemDll, "XMemVirtualAlloc"));
                const auto map = reinterpret_cast<MapFn>(GetProcAddress(xmemDll, "XMemMapPhysicalPages"));
                constexpr size_t kPage = 64u * 1024u;
                constexpr DWORD kReserve64K = MEM_RESERVE | 0x20400000u;
                auto* poolA = reserve ? static_cast<uint8_t*>(
                    reserve(nullptr, 2u * kPage, kReserve64K, 0x21u, PAGE_READWRITE)) : nullptr;
                auto* poolB = reserve ? static_cast<uint8_t*>(
                    reserve(nullptr, 2u * kPage, kReserve64K, 0x03u, PAGE_READWRITE)) : nullptr;
                ULONG_PTR pfns[3]{};
                ULONG_PTR count = ARRAYSIZE(pfns);
                // Ordinary 64 KiB physical pages, matching the virtual reserve size.
                const bool allocated = pAlloc && pFree && pAlloc(0x180ull, &count, pfns);
                const bool mappedB = allocated && count == ARRAYSIZE(pfns) && poolA && poolB && map &&
                    map(poolB, 2u, pfns) == poolB;
                const bool mapped = mappedB && map(poolA + kPage, 1u, pfns + 2) == poolA + kPage;
                if (!mapped) {
                    std::fprintf(stderr, "mixed VA fixture: poolA=%p poolB=%p pfnCount=%llu allocated=%d mappedB=%d error=%lu\n",
                        static_cast<void*>(poolA), static_cast<void*>(poolB), static_cast<unsigned long long>(count),
                        allocated, mappedB, GetLastError());
                }
                ok = ok && Check(mapped, "mixed direct/alias placement fixture");
                if (mapped) {
                    // Pool A's first page aliases B; its direct second page must
                    // win over the contiguous but unrelated second page of B.
                    std::memset(poolB + kPage, 0x6A, kPage);
                    std::vector<uint8_t> mixedData(2u * kPage, 0x43u);
                    std::memset(mixedData.data() + kPage, 0x91, kPage);
                    DSTORAGE_REQUEST mixed{};
                    mixed.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
                    mixed.Source = mixedData.data();
                    mixed.SourceSize = static_cast<UINT32>(mixedData.size());
                    mixed.Destination = poolA;
                    mixed.DestinationSize = mixed.SourceSize;
                    pushCapture.plainPtr = poolA;
                    pushCapture.zlibPtr = poolB;
                    pushCapture.expectedBytes = mixedData.size();
                    pushCapture.plainHits.store(0u, std::memory_order_relaxed);
                    pushCapture.zlibHits.store(0u, std::memory_order_relaxed);
                    ok = ok && Check(registerCb(&PushCapture::OnWrite, &pushCapture) != FALSE,
                                     "register mixed range notification callback");
                    ResetEvent(doneEvent);
                    memQueue->EnqueueRequest(&mixed);
                    memQueue->EnqueueStatus(sa.Get(), 8u);
                    memQueue->EnqueueSetEvent(doneEvent);
                    memQueue->Submit();
                    const bool done = WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0;
                    registerCb(nullptr, nullptr);
                    ok = ok && Check(done && sa->GetHResult(8u) == S_OK &&
                        std::memcmp(poolB, mixedData.data(), kPage) == 0 &&
                        std::memcmp(poolA + kPage, mixedData.data() + kPage, kPage) == 0 &&
                        std::all_of(poolB + kPage, poolB + 2u * kPage, [](uint8_t byte) { return byte == 0x6Au; }) &&
                        pushCapture.plainHits.load(std::memory_order_relaxed) == 1u &&
                        pushCapture.zlibHits.load(std::memory_order_relaxed) == 0u,
                        "split virtual destination writes exact direct/alias spans with one logical notification");
                }
                if (poolA && map) map(poolA, 2u, nullptr);
                if (poolB && map) map(poolB, 2u, nullptr);
                if (poolA) VirtualFree(poolA, 0u, MEM_RELEASE);
                if (poolB) VirtualFree(poolB, 0u, MEM_RELEASE);
                if (allocated) pFree(count, pfns);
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
    if (!Check(pc_compat::CanDecodeBcPackCodec(0x04u) && pc_compat::CanDecodeBcPackCodec(0x08u) &&
               pc_compat::CanDecodeBcPackCodec(0x0Cu) && pc_compat::CanDecodeBcPackCodec(0x10u) &&
               pc_compat::CanDecodeBcPackCodec(0x14u) && pc_compat::CanDecodeBcPackCodec(0x18u) &&
               pc_compat::CanDecodeBcPackCodec(0x1Cu) && !pc_compat::CanDecodeBcPackCodec(0x00u),
               "CanDecodeBcPackCodec reports all 7 Scarlett codecs")) return false;

    std::vector<uint8_t> initBuf(64u, 0xA5u);
    const std::vector<uint8_t> hdrOnly = BuildValidScarlettBc1Payload(8u);
    bool touched = true;
    const bool dec = pc_compat::DecodeScarlettBcPackChunkInto(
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

using SdkBcPackDecompress = HRESULT (__cdecl*)(size_t, void*, size_t, const void*, size_t);

static HMODULE LoadBcPackSdk() {

    wchar_t root[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"GameDKXboxLatest", root, 32768);
    if (!length || length >= 32768) return nullptr;
    std::wstring path(root, length);
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"xbox\\bin\\devpctools\\gen9\\BCPack.dll";
    return LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

// Optional differential validation against the locally installed SDK.
static int ProbeBcPackSdk() {
    const HMODULE sdk = LoadBcPackSdk();
    if (!sdk) { std::fprintf(stderr, "SDK BCPack load failed: %lu\n", GetLastError()); return 1; }
    using Compress = HRESULT (__cdecl*)(size_t, size_t*, void*, size_t, const void*, size_t);
    const auto compress = reinterpret_cast<Compress>(GetProcAddress(sdk, "BCPackCompress"));
    const auto decompress = reinterpret_cast<SdkBcPackDecompress>(GetProcAddress(sdk, "BCPackDecompress"));
    if (!compress || !decompress) { FreeLibrary(sdk); return 1; }
    bool allOk = true;
    for (const size_t mode : {1u, 2u, 3u, 4u, 5u, 6u, 7u}) {
        const auto codec = static_cast<uint8_t>(mode * 4u);
        const size_t block = pc_compat::BcPackBlockBytes(codec);
        for (const size_t size : {4096u, 65536u, 1048576u}) {
            std::vector<uint8_t> raw(size), packed(size * 2u + 65536u), ref(size), actual(size);
            for (size_t i = 0; i < size; i += block) {
                // Use valid BC6H/BC7 mode encodings and varying data in the other bytes.
                for (size_t b = 0; b < block; ++b)
                    raw[i+b] = static_cast<uint8_t>((i / block / 16u + b * 17u) & 255u);
                if (mode == 3u) {
                    const uint8_t q = static_cast<uint8_t>(i / block);
                    const uint8_t t = static_cast<uint8_t>(q + 47u);
                    raw[i+12] = static_cast<uint8_t>((q & 15u) | (t << 4u));
                    raw[i+13] = static_cast<uint8_t>((q >> 4u) | (t & 240u));
                    raw[i+14] = raw[i+12];
                    raw[i+15] = raw[i+13];
                }
                if (mode == 6u) raw[i] = static_cast<uint8_t>(raw[i] & 0xE0u);
                if (mode == 7u) raw[i] = 0x40u;
            }
            size_t packedSize = 0;
            const HRESULT ch = compress(mode, &packedSize, packed.data(), packed.size(), raw.data(), raw.size());
            if (FAILED(ch) || packedSize > packed.size()) {
                std::printf("BC%zu size=%zu SDK compression failed %08lX\n", mode, size, static_cast<DWORD>(ch));
                allOk = false;
                continue;
            }
            const HRESULT dh = decompress(mode, ref.data(), size, packed.data(), packedSize);
            pc_compat::BcPackDecodeResult info;
            const bool decoded = pc_compat::DecodeScarlettBcPackChunkInto(
                packed.data(), packedSize, codec, actual.data(), size, &info);
            const bool equal = SUCCEEDED(dh) && decoded && ref == actual;
            std::printf("BC%zu size=%zu packed=%zu SDK=%08lX local=%s parity=%s\n",
                        mode, size, packedSize, static_cast<DWORD>(dh), info.diag.c_str(), equal ? "PASS" : "FAIL");
            if (!equal && decoded && SUCCEEDED(dh) && size == 4096u) {
                size_t differences = 0;
                for (size_t i = 0; i < size; ++i) differences += ref[i] != actual[i];
                std::printf("  differences=%zu ref_raw=%u actual_raw=%u\n", differences,
                            static_cast<unsigned>(ref == raw), static_cast<unsigned>(actual == raw));
                for (size_t i = 0, printed = 0; i < size && printed < 4; i += block) {
                    if (std::memcmp(ref.data()+i, actual.data()+i, block) == 0) continue;
                    std::printf("  block=%zu ref=", i / block);
                    for (size_t b = 0; b < block; ++b) std::printf("%02X", static_cast<unsigned>(ref[i+b]));
                    std::printf(" actual=");
                    for (size_t b = 0; b < block; ++b) std::printf("%02X", static_cast<unsigned>(actual[i+b]));
                    std::puts("");
                    ++printed;
                }
            }
            allOk = allOk && equal;
        }
    }
    // Exercise every valid BC6H/BC7 mode individually and mixed in a single
    // stream, including predictor references across mode boundaries.
    constexpr uint8_t bc6Modes[] = {0,1,2,6,10,14,18,22,26,30,3,7,11,15};
    struct AdvancedSample {
        uint8_t codec;
        std::vector<uint8_t> encoded;
        std::vector<uint8_t> reference;
    };
    std::vector<AdvancedSample> advancedSamples;
    for (const size_t mode : {6u, 7u}) {
        const unsigned count = mode == 6u ? 14u : 8u;
        constexpr size_t size = 65536u;
        for (unsigned variant = 0; variant <= count; ++variant) {
            std::vector<uint8_t> raw(size), packed(size * 2u + 65536u), ref(size), actual(size);
            uint32_t state = 0xBCA17u;
            for (size_t i = 0; i < size; i += 16u) {
                // Repeat deterministic blocks so the SDK compressor accepts
                // the corpus instead of rejecting incompressible noise.
                state = 0xBCA17u + static_cast<uint32_t>((i / 256u) % 16u);
                for (size_t j = 0; j < 16u; ++j) {
                    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                    raw[i+j] = static_cast<uint8_t>(state);
                }
                const unsigned m = variant == count ? static_cast<unsigned>((i / 16u) % count) : variant;
                if (mode == 6u) {
                    const uint8_t mask = m < 2u ? 3u : 31u;
                    raw[i] = static_cast<uint8_t>((raw[i] & ~mask) | bc6Modes[m]);
                } else {
                    const uint8_t mask = static_cast<uint8_t>((2u << m) - 1u);
                    raw[i] = static_cast<uint8_t>((raw[i] & ~mask) | (1u << m));
                }
            }
            size_t packedSize = 0;
            const HRESULT ch = compress(mode, &packedSize, packed.data(), packed.size(), raw.data(), size);
            const bool sdkOk = SUCCEEDED(ch) && packedSize <= packed.size() &&
                SUCCEEDED(decompress(mode, ref.data(), size, packed.data(), packedSize));
            pc_compat::BcPackDecodeResult info;
            const bool decoded = sdkOk && pc_compat::DecodeScarlettBcPackChunkInto(packed.data(), packedSize,
                static_cast<uint8_t>(mode * 4u), actual.data(), size, &info);
            const bool equal = decoded && actual == ref;
            std::printf("BC%zu mode=%u%s parity=%s (%s)\n", mode, variant, variant == count ? " mixed" : "",
                equal ? "PASS" : "FAIL", sdkOk ? info.diag.c_str() : "SDK rejected input");
            allOk = allOk && equal;
            if (sdkOk) {
                packed.resize(packedSize);
                advancedSamples.push_back({static_cast<uint8_t>(mode * 4u), std::move(packed), std::move(ref)});
            }
        }
    }
    FreeLibrary(sdk);
    // Share immutable inputs and the single-thread reference bytes while each
    // worker decodes to its own output. Keep SDK calls outside the worker pool.
    std::atomic<size_t> failures{0u};
    std::array<std::jthread, 8> workers;
    for (size_t i = 0u; i < workers.size(); ++i) {
        workers[i] = std::jthread([&, i] {
            std::vector<uint8_t> output;
            for (size_t offset = 0u; offset < advancedSamples.size(); ++offset) {
                const auto& sample = advancedSamples[(offset + i) % advancedSamples.size()];
                output.assign(sample.reference.size(), 0xA5u);
                if (!pc_compat::DecodeScarlettBcPackChunkInto(sample.encoded.data(), sample.encoded.size(),
                        sample.codec, output.data(), output.size(), nullptr) || output != sample.reference) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    const size_t failed = failures.load(std::memory_order_relaxed);
    const size_t total = advancedSamples.size() * workers.size();
    std::printf("BC6H/BC7 concurrent native parity: %zu/%zu byte-exact across %zu workers\n",
        total - failed, total, workers.size());
    allOk = allOk && failed == 0u;
    return allOk ? 0 : 1;
}

enum class BcPackReplayMode {
    SdkRecache, AutoRecache, CacheOnly, NativeCacheParity, NativeQueueParity, AutoQueueParity,
};

// The TSV describes real file requests. Cache-only verification hides the SDK.
// Queue verification independently decodes the same bytes with the SDK after
// each measured wave, with SDK and disk-cache policy applied only to the DLL.
static int ReplayBcPackCache(const char* manifest, BcPackReplayMode replayMode) {
    const bool nativeQueue = replayMode == BcPackReplayMode::NativeQueueParity;
    const bool autoQueue = replayMode == BcPackReplayMode::AutoQueueParity;
    const bool verifyQueue = nativeQueue || autoQueue;
    const bool nativeParity = replayMode == BcPackReplayMode::NativeCacheParity;
    const bool cacheOnly = replayMode == BcPackReplayMode::CacheOnly || nativeParity;
    const bool automatic = replayMode == BcPackReplayMode::AutoRecache || autoQueue;
    std::ifstream input(manifest);
    if (!input) { std::fprintf(stderr, "Cannot open replay manifest\n"); return 1; }
    wchar_t cacheDir[32768]{};
    const DWORD dirLen = GetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", cacheDir, ARRAYSIZE(cacheDir));
    if (!verifyQueue && (!dirLen || dirLen >= ARRAYSIZE(cacheDir))) {
        std::fprintf(stderr, "Set an explicit cache directory before replay\n"); return 1;
    }
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", verifyQueue ? L"0" : L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_DECODE", L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_NEUTRAL_OK", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_SDK", nativeQueue ? L"0" : (automatic ? L"2" : L"1"));
    if (cacheOnly) SetEnvironmentVariableW(L"GameDKXboxLatest", nullptr);
    const HMODULE sdk = verifyQueue ? LoadBcPackSdk() : nullptr;
    const auto sdkDecode = sdk ? reinterpret_cast<SdkBcPackDecompress>(GetProcAddress(sdk, "BCPackDecompress")) : nullptr;
    if (verifyQueue && !sdkDecode) {
        if (sdk) FreeLibrary(sdk);
        std::fprintf(stderr, "SDK oracle unavailable for queue parity\n");
        return 1;
    }
    const auto dllPath = GetModuleDirectory() + L"\\XCRDAPI.dll";
    const HMODULE dll = LoadLibraryW(dllPath.c_str());
    if (!dll) { if (sdk) FreeLibrary(sdk); return 1; }
    const auto getFac = reinterpret_cast<PFN_DSTORAGE_GET_FACTORY>(GetProcAddress(dll, "DStorageGetFactory"));
    size_t ok = 0, failed = 0;
    size_t nativeOk[8]{}, nativeFailed[8]{};
    std::vector<double> queueWaveMs;
    uint64_t queueOutputBytes = 0;
    double queueElapsedMs = 0.0;
    {
        ComPtr<IDStorageFactoryX2> factory;
        ComPtr<IDStorageQueueX2> queue;
        ComPtr<IDStorageStatusArrayX> status;
        DSTORAGE_QUEUE_DESC1 qd{};
        qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
        qd.Priority = DSTORAGE_PRIORITY_NORMAL;
        qd.Options.AutoSubmitDisabled = 1u;
        // Each request has its own ordered status. Multiple independent
        // requests reach the worker pool before the single completion event.
        constexpr UINT kWaveRequests = 32u;
        static_assert(2u * kWaveRequests + 1u <= DSTORAGE_MIN_QUEUE_CAPACITY);
        const UINT waveLimit = verifyQueue ? kWaveRequests : 1u;
        const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event || !getFac || FAILED(getFac(IID_PPV_ARGS(factory.GetAddressOf()))) ||
            FAILED(factory->CreateQueue1(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(factory->CreateStatusArray(waveLimit, "BcPackReplay", IID_PPV_ARGS(status.GetAddressOf())))) {
            if (event) CloseHandle(event);
            return 1;
        }
        std::string line, currentPath;
        ComPtr<IDStorageFileX> file;
        std::vector<uint8_t> compressed, intermediate, actual;
        std::ifstream archive;
        struct ReplayRequest {
            DSTORAGE_REQUEST desc{};
            std::vector<uint8_t> output;
        };
        std::array<ReplayRequest, kWaveRequests> wave;
        UINT waveCount = 0;
        const auto submitWave = [&]() {
            if (!waveCount) return true;
            ResetEvent(event);
            for (UINT i = 0; i < waveCount; ++i) {
                queue->EnqueueRequest(&wave[i].desc);
                queue->EnqueueStatus(status.Get(), i);
            }
            queue->EnqueueSetEvent(event);
            const auto started = std::chrono::steady_clock::now();
            queue->Submit();
            if (WaitForSingleObject(event, 30000u) != WAIT_OBJECT_0) {
                std::fprintf(stderr, "Replay timed out after %zu requests\n", ok + failed);
                ++failed;
                return false;
            }
            if (verifyQueue) {
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started).count();
                queueWaveMs.push_back(elapsed);
                queueElapsedMs += elapsed;
            }
            for (UINT i = 0; i < waveCount; ++i) {
                const auto& [req, output] = wave[i];
                const UINT mode = static_cast<UINT>(req.Options.BcpackMode);
                const UINT64 offset = req.FileOffset;
                const UINT source = req.SourceSize;
                const UINT dest = req.DestinationSize;
                const UINT mid = req.IntermediateSize;
                const HRESULT hr = status->GetHResult(i);
                if (hr != S_OK) {
                    ++failed;
                    if (failed <= 20u) std::fprintf(stderr, "Replay mode=%u offset=%llu hr=%08lX\n",
                        mode, static_cast<unsigned long long>(offset), static_cast<DWORD>(hr));
                    DSTORAGE_ERROR_RECORD err{};
                    queue->RetrieveErrorRecord(&err);
                    continue;
                }
                ++ok;
                if (verifyQueue) queueOutputBytes += dest;
                if (nativeParity || verifyQueue) {
                    compressed.resize(source);
                    actual.resize(dest);
                    archive.clear();
                    archive.seekg(static_cast<std::streamoff>(offset));
                    bool same = false;
                    bool decoded = false;
                    pc_compat::BcPackDecodeResult decodeInfo;
                    if (archive.read(reinterpret_cast<char*>(compressed.data()), source)) {
                        const uint8_t* payload = compressed.data();
                        size_t payloadSize = source;
                        if (req.Options.ZlibDecompress) {
                            intermediate.resize(mid);
                            auto* inflater = libdeflate_alloc_decompressor();
                            size_t actualMid = 0;
                            const bool inflated = inflater &&
                                libdeflate_zlib_decompress(inflater, payload, payloadSize,
                                    intermediate.data(), mid, &actualMid) == LIBDEFLATE_SUCCESS &&
                                actualMid == mid;
                            if (inflater) libdeflate_free_decompressor(inflater);
                            payload = inflated ? intermediate.data() : nullptr;
                            payloadSize = mid;
                        }
                        decoded = payload && (verifyQueue
                            ? sdkDecode(mode, actual.data(), dest, payload, payloadSize) == S_OK
                            : pc_compat::DecodeScarlettBcPackChunkInto(payload, payloadSize,
                                static_cast<uint8_t>(mode * 4u), actual.data(), dest, &decodeInfo));
                        same = decoded && actual == output;
                    }
                    if (!decoded && nativeFailed[mode] < 8u) {
                        std::printf("Native BC%u decode failed offset=%llu (%s)\n", mode,
                            static_cast<unsigned long long>(offset), decodeInfo.diag.c_str());
                    } else if (!same && nativeFailed[mode] < 8u) {
                        const size_t block = pc_compat::BcPackBlockBytes(static_cast<uint8_t>(mode * 4u));
                        size_t first = 0, differences = 0;
                        for (size_t pos = 0; pos + block <= dest; pos += block) {
                            if (std::memcmp(output.data() + pos, actual.data() + pos, block) == 0) continue;
                            if (differences++ == 0) first = pos;
                        }
                        std::printf("Native BC%u mismatch offset=%llu blocks=%zu first=%zu queue=", mode,
                            static_cast<unsigned long long>(offset), differences, first / block);
                        for (size_t j = 0; j < block; ++j) std::printf("%02X", output[first+j]);
                        std::printf(" comparison=");
                        for (size_t j = 0; j < block; ++j) std::printf("%02X", actual[first+j]);
                        std::puts("");
                    }
                    ++(same ? nativeOk[mode] : nativeFailed[mode]);
                }
            }
            waveCount = 0;
            return true;
        };

        bool replayOk = true;
        while (std::getline(input, line)) {
            std::istringstream row(line);
            std::string path;
            UINT mode = 0, source = 0, dest = 0, mid = 0, zlib = 0;
            UINT64 offset = 0;
            if (!std::getline(row, path, '\t') ||
                !(row >> mode >> offset >> source >> dest >> mid >> zlib) ||
                !source || !dest || zlib > 1u || mode < 1u || mode > 7u || mode == 2u) {
                ++failed;
                continue;
            }
            if (path != currentPath || !file) {
                if (!submitWave()) { replayOk = false; break; }
                file.Reset();
                const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                                  static_cast<int>(path.size()), nullptr, 0);
                if (n <= 0) { ++failed; continue; }
                std::wstring wide(static_cast<size_t>(n), L'\0');
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                    static_cast<int>(path.size()), wide.data(), n);
                if (FAILED(factory->OpenFile(wide.c_str(), IID_PPV_ARGS(file.GetAddressOf())))) {
                    ++failed; continue;
                }
                if (nativeParity || verifyQueue) {
                    archive.close();
                    archive.clear();
                    archive.open(std::filesystem::path(wide), std::ios::binary);
                    if (!archive) { file.Reset(); ++failed; continue; }
                }
                currentPath = path;
            }
            auto& [req, output] = wave[waveCount++];
            output.assign(dest, 0xA5u);
            req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            req.Options.BcpackMode = static_cast<DSTORAGE_BCPACK_MODE>(mode);
            req.Options.ZlibDecompress = zlib;
            req.File = file.Get();
            req.FileOffset = offset;
            req.SourceSize = source;
            req.DestinationSize = dest;
            req.IntermediateSize = mid;
            req.Destination = output.data();
            if (waveCount == waveLimit && !submitWave()) { replayOk = false; break; }
        }
        if (replayOk) (void)submitWave();
        queue->Close();
        queue.Reset(); // drains the bounded cache writer
        file.Reset();
        CloseHandle(event);
    }
    FreeLibrary(dll);
    if (sdk) FreeLibrary(sdk);
    const char* queueMode = nativeQueue ? "native queue verification" : "automatic queue verification";
    std::printf("BCPack %s: success=%zu failed=%zu\n",
        verifyQueue ? queueMode : (cacheOnly ? "cache-only verification" : "replay"), ok, failed);
    if (!queueWaveMs.empty()) {
        std::sort(queueWaveMs.begin(), queueWaveMs.end());
        const double mib = static_cast<double>(queueOutputBytes) / (1024.0 * 1024.0);
        std::printf("BCPack %s submit-to-event: waves=%zu elapsed_ms=%.2f p50_ms=%.2f p95_ms=%.2f output_mib_s=%.2f\n",
            nativeQueue ? "native" : "automatic", queueWaveMs.size(), queueElapsedMs,
            queueWaveMs[(queueWaveMs.size() - 1u) / 2u],
            queueWaveMs[(queueWaveMs.size() * 95u + 99u) / 100u - 1u], mib * 1000.0 / queueElapsedMs);
    }
    if (nativeParity || verifyQueue) {
        size_t mismatches = 0;
        for (unsigned mode = 1; mode <= 7; ++mode) {
            if (nativeOk[mode] || nativeFailed[mode])
                std::printf("%s BC%u parity: %zu passed, %zu failed\n", autoQueue ? "Automatic" : "Native",
                    mode, nativeOk[mode], nativeFailed[mode]);
            mismatches += nativeFailed[mode];
        }
        if (mismatches) return 1;
    }
    return failed || !ok ? 1 : 0;
}

bool RunBcPackCacheRepairTest();

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--sdk-bcpack") == 0) return ProbeBcPackSdk();
    if (argc == 2 && std::strcmp(argv[1], "--bcpack-cache-repair") == 0) return RunBcPackCacheRepairTest() ? 0 : 1;
    if (argc == 3 && std::strcmp(argv[1], "--recache") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::SdkRecache);
    if (argc == 3 && std::strcmp(argv[1], "--recache-auto") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::AutoRecache);
    if (argc == 3 && std::strcmp(argv[1], "--verify-cache") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::CacheOnly);
    if (argc == 3 && std::strcmp(argv[1], "--verify-native-cache") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::NativeCacheParity);
    if (argc == 3 && std::strcmp(argv[1], "--verify-native-queue") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::NativeQueueParity);
    if (argc == 3 && std::strcmp(argv[1], "--verify-auto-queue") == 0) return ReplayBcPackCache(argv[2], BcPackReplayMode::AutoQueueParity);
    if (!RunBcPackCacheRepairTest()) return 1;
    const std::wstring dir = GetModuleDirectory();
    const std::wstring dllPath = dir + L"\\XCRDAPI.dll";

    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", L"0");
    // The ordinary regression suite deliberately exercises the standalone
    // decoder, independent of whether a local reference SDK is installed.
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_SDK", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB", nullptr);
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
