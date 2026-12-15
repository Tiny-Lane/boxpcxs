#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "scarlett_pipeline_binding.h"
#include "scarlett_translated_shader_cache.h"
#include "test_common_runner.h"
#include "tests/fixtures/environment_process_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"
#include "translated/translated_pipeline_library.h"
#include "translated/translated_pso_internal.h"
#include "translated/startup_prewarm.h"
#include "translated/translated_root_signature_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace pso_alloc_injection_detail {

// Allocation-failure injection scoped to this test executable. The build
// links translated_pso_scheduler.obj directly into this executable with
// the static CRT (/MT), so the replacement allocation functions below are
// the definitions resolved for the scheduler object. Injection is disabled
// by default, is armed on one exact thread from inside a phase callback,
// fails exactly one counted allocation on that thread, and restores the
// disabled state before the bad_alloc exception unwinds.
struct PsoAllocInjectionState {
    std::atomic<uint64_t> failAtOrdinal{0ull};
    std::atomic<uint64_t> ordinalSeen{0ull};
    std::atomic<uint64_t> firedCount{0ull};
    std::atomic<uint64_t> firedOrdinal{0ull};
    std::atomic<uint64_t> firedSize{0ull};
    std::atomic<DWORD> targetThreadId{0u};
    std::atomic<DWORD> firedThreadId{0u};
    std::atomic<bool> armed{false};
};

PsoAllocInjectionState g_psoAllocInjection{};

void ArmPsoAllocFailureOnCurrentThread(uint64_t failAtOrdinal)
{
    auto& state = g_psoAllocInjection;
    state.ordinalSeen.store(0ull, std::memory_order_release);
    state.firedCount.store(0ull, std::memory_order_release);
    state.firedOrdinal.store(0ull, std::memory_order_release);
    state.firedSize.store(0ull, std::memory_order_release);
    state.firedThreadId.store(0u, std::memory_order_release);
    state.failAtOrdinal.store(failAtOrdinal, std::memory_order_release);
    state.targetThreadId.store(::GetCurrentThreadId(), std::memory_order_release);
    state.armed.store(true, std::memory_order_release);
}

void DisarmPsoAllocFailure() noexcept
{
    auto& state = g_psoAllocInjection;
    state.armed.store(false, std::memory_order_release);
    state.targetThreadId.store(0u, std::memory_order_release);
    state.failAtOrdinal.store(0ull, std::memory_order_release);
}

struct ScopedPsoAllocInjectionRestore final {
    ~ScopedPsoAllocInjectionRestore() noexcept { DisarmPsoAllocFailure(); }
};

bool IsArmed() noexcept { return g_psoAllocInjection.armed.load(std::memory_order_acquire); }
uint64_t OrdinalSeen() noexcept { return g_psoAllocInjection.ordinalSeen.load(std::memory_order_acquire); }
uint64_t FiredCount() noexcept { return g_psoAllocInjection.firedCount.load(std::memory_order_acquire); }
uint64_t FiredOrdinal() noexcept { return g_psoAllocInjection.firedOrdinal.load(std::memory_order_acquire); }
uint64_t FiredSize() noexcept { return g_psoAllocInjection.firedSize.load(std::memory_order_acquire); }
DWORD TargetThreadId() noexcept { return g_psoAllocInjection.targetThreadId.load(std::memory_order_acquire); }
DWORD FiredThreadId() noexcept { return g_psoAllocInjection.firedThreadId.load(std::memory_order_acquire); }

// Counted path used by the scalar/array allocation functions and therefore
// by std::allocator allocations in the scheduler (wstring storage, vector
// storage, and list nodes). Aligned allocations bypass the ordinal counter
// so an unrelated over-aligned allocation cannot consume the armed ordinal.
void* AllocateCounted(std::size_t size)
{
    const std::size_t requested = size == 0u ? 1u : size;
    auto& state = g_psoAllocInjection;
    if (state.armed.load(std::memory_order_acquire) &&
        state.targetThreadId.load(std::memory_order_acquire) == ::GetCurrentThreadId()) {
        const uint64_t ordinal = state.ordinalSeen.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        const uint64_t failAt = state.failAtOrdinal.load(std::memory_order_acquire);
        if (failAt != 0ull && ordinal == failAt) {
            state.firedOrdinal.store(ordinal, std::memory_order_release);
            state.firedSize.store(static_cast<uint64_t>(size), std::memory_order_release);
            state.firedThreadId.store(::GetCurrentThreadId(), std::memory_order_release);
            (void)state.firedCount.fetch_add(1ull, std::memory_order_acq_rel);
            state.armed.store(false, std::memory_order_release);
            throw std::bad_alloc{};
        }
    }
    for (;;) {
        if (void* ptr = std::malloc(requested)) {
            return ptr;
        }
        const std::new_handler handler = std::get_new_handler();
        if (!handler) {
            throw std::bad_alloc{};
        }
        handler();
    }
}

void* AllocateAlignedUncounted(std::size_t size, std::align_val_t alignment)
{
    const std::size_t requested = size == 0u ? 1u : size;
    const std::size_t align = static_cast<std::size_t>(alignment);
    for (;;) {
        if (void* ptr = _aligned_malloc(requested, align)) {
            return ptr;
        }
        const std::new_handler handler = std::get_new_handler();
        if (!handler) {
            throw std::bad_alloc{};
        }
        handler();
    }
}

} // namespace pso_alloc_injection_detail

void* operator new(std::size_t size)
{
    return pso_alloc_injection_detail::AllocateCounted(size);
}

void* operator new[](std::size_t size)
{
    return pso_alloc_injection_detail::AllocateCounted(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try {
        return pso_alloc_injection_detail::AllocateCounted(size);
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    try {
        return pso_alloc_injection_detail::AllocateCounted(size);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

#if defined(__cpp_aligned_new)
void* operator new(std::size_t size, std::align_val_t alignment)
{
    return pso_alloc_injection_detail::AllocateAlignedUncounted(size, alignment);
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return pso_alloc_injection_detail::AllocateAlignedUncounted(size, alignment);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    try {
        return pso_alloc_injection_detail::AllocateAlignedUncounted(size, alignment);
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    try {
        return pso_alloc_injection_detail::AllocateAlignedUncounted(size, alignment);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* ptr, std::align_val_t) noexcept
{
    _aligned_free(ptr);
}

void operator delete[](void* ptr, std::align_val_t) noexcept
{
    _aligned_free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept
{
    _aligned_free(ptr);
}

void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept
{
    _aligned_free(ptr);
}
#endif

namespace {

using Microsoft::WRL::ComPtr;
using namespace pc_compat::translated_shader_cache;

struct TempDirGuard {
    std::filesystem::path path;
    TempDirGuard()
    {
        static std::atomic<uint64_t> s_seq{0ull};
        wchar_t tempRoot[MAX_PATH]{};
        const DWORD len = GetTempPathW(MAX_PATH, tempRoot);
        if (len > 0u && len < MAX_PATH) {
            std::wstring name = L"d3d12_xs_pso_test_" +
                std::to_wstring(GetCurrentProcessId()) + L"_" +
                std::to_wstring(GetTickCount64()) + L"_" +
                std::to_wstring(s_seq.fetch_add(1ull, std::memory_order_relaxed));
            path = std::filesystem::path(tempRoot) / name;
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
        }
    }
    ~TempDirGuard()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

bool CreateWarpDevice(ComPtr<ID3D12Device>& outDevice)
{
    return pc_compat::test_fixtures::CreateWarpD3D12Device(outDevice, D3D_FEATURE_LEVEL_12_0);
}

bool CompileMinimalHlsl(
    const char* src,
    size_t srcBytes,
    const char* fileName,
    const char* target,
    std::vector<uint8_t>& outBytecode)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return false;
    }
    const auto fnCompile = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!fnCompile) {
        return false;
    }
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        src, srcBytes, fileName, nullptr, nullptr,
        "main", target, 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

bool CompileMinimalCs50(std::vector<uint8_t>& outBytecode)
{
    static constexpr char kSrc[] = "[numthreads(1,1,1)] void main() {}";
    return CompileMinimalHlsl(kSrc, sizeof(kSrc) - 1u, "minimal_cs.hlsl", "cs_5_0", outBytecode);
}

bool CompileMinimalVs50(std::vector<uint8_t>& outBytecode)
{
    static constexpr char kSrc[] = "float4 main() : SV_Position { return float4(0.0f, 0.0f, 0.0f, 1.0f); }";
    return CompileMinimalHlsl(kSrc, sizeof(kSrc) - 1u, "minimal_vs.hlsl", "vs_5_0", outBytecode);
}

bool CompileMinimalPs50(std::vector<uint8_t>& outBytecode)
{
    static constexpr char kSrc[] = "float4 main() : SV_Target { return float4(1.0f, 1.0f, 1.0f, 1.0f); }";
    return CompileMinimalHlsl(kSrc, sizeof(kSrc) - 1u, "minimal_ps.hlsl", "ps_5_0", outBytecode);
}

bool CheckStaticSamplerAndKeyDeterminism(ID3D12Device* device)
{
    D3D12_STATIC_SAMPLER_DESC sPos{};
    sPos.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sPos.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.MipLODBias = +0.0f;
    sPos.MaxAnisotropy = 1u;
    sPos.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sPos.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    sPos.MinLOD = +0.0f;
    sPos.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_STATIC_SAMPLER_DESC sNeg = sPos;
    sNeg.MipLODBias = -0.0f;
    sNeg.MinLOD = -0.0f;

    const StaticSamplerWords wPos = EncodeStaticSamplerWords(sPos);
    const StaticSamplerWords wNeg = EncodeStaticSamplerWords(sNeg);
    if (wPos != wNeg) {
        std::fprintf(stderr, "FAIL: -0.0f static sampler float did not canonicalize to +0.0f\n");
        return false;
    }

    D3D12_STATIC_SAMPLER_DESC sOther = sPos;
    sOther.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;

    // Record primed order on this device and verify deterministic place lookup.
    const std::array<StaticSamplerWords, 1> primed = {wPos};
    RecordPrimedStaticSamplersForDevice(device, primed);
    if (!AreDeviceStaticSamplersPrimed(device)) {
        std::fprintf(stderr, "FAIL: device static sampler priming state not recorded\n");
        return false;
    }
    std::vector<uint32_t> places;
    const std::array<D3D12_STATIC_SAMPLER_DESC, 1> primedQuery = {sNeg};
    if (!QueryPrimedStaticSamplerPlaces(device, primedQuery, &places) ||
        places.size() != 1u || places[0] != 0u) {
        std::fprintf(stderr, "FAIL: primed static sampler place lookup failed\n");
        return false;
    }
    const std::array<D3D12_STATIC_SAMPLER_DESC, 1> unprimedQuery = {sOther};
    if (QueryPrimedStaticSamplerPlaces(device, unprimedQuery, &places)) {
        std::fprintf(stderr, "FAIL: unprimed static sampler was falsely accepted\n");
        return false;
    }

    // Input-layout APPEND offsets accumulate in 64-bit and saturate at UINT_MAX
    // instead of wrapping past a near-maximum explicit aligned offset.
    {
        D3D12_INPUT_ELEMENT_DESC elems[2]{};
        elems[0] = {"TEXCOORD", 0u, DXGI_FORMAT_R32G32B32A32_FLOAT, 0u, 0xFFFFFFF0u,
                    D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u};
        elems[1] = {"TEXCOORD", 1u, DXGI_FORMAT_R32_FLOAT, 0u, D3D12_APPEND_ALIGNED_ELEMENT,
                    D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u};
        D3D12_INPUT_LAYOUT_DESC layout{};
        layout.pInputElementDescs = elems;
        layout.NumElements = 2u;
        std::vector<TranslatedGraphicsPlan::InputElement> planElems;
        pc_compat::translated_shader_cache::detail::PopulatePlanInputElements(layout, planElems);
        if (planElems.size() != 2u || planElems[0].alignedByteOffset != 0xFFFFFFF0u ||
            planElems[1].alignedByteOffset != (std::numeric_limits<UINT>::max)()) {
            std::fprintf(stderr, "FAIL: APPEND input offset wrapped instead of saturating\n");
            return false;
        }
    }

    // Order digest mixes the generation marker and the primed place: the same
    // sampler at a different place yields a different digest, and the digest
    // equals the manual domain+generation+words+place replication (not legacy).
    {
        const std::array<D3D12_STATIC_SAMPLER_DESC, 1> oneSampler = {sNeg};
        const std::array<uint32_t, 1> place0 = {0u};
        const std::array<uint32_t, 1> place1 = {1u};
        const uint64_t digest0 = ComputeStaticSamplerOrderDigest(oneSampler, place0);
        const uint64_t digest1 = ComputeStaticSamplerOrderDigest(oneSampler, place1);
        uint64_t manual = pc_compat::hash::kFnv1a64OffsetBasis;
        static constexpr char kDomain[] = "PCPL-PRIMED-SAMPLER-ORDER-V1";
        manual = pc_compat::hash::Fnv1a64Update(manual, kDomain, sizeof(kDomain) - 1u);
        manual = pc_compat::hash::Fnv1a64Update(
            manual, &kStaticSamplerOrderGeneration, sizeof(kStaticSamplerOrderGeneration));
        const auto words = EncodeStaticSamplerWords(sNeg);
        manual = pc_compat::hash::Fnv1a64Update(manual, words.data(), sizeof(words));
        const uint32_t p0 = 0u;
        manual = pc_compat::hash::Fnv1a64Update(manual, &p0, sizeof(p0));
        uint64_t legacy = pc_compat::hash::kFnv1a64OffsetBasis;
        legacy = pc_compat::hash::Fnv1a64Update(legacy, kDomain, sizeof(kDomain) - 1u);
        legacy = pc_compat::hash::Fnv1a64Update(legacy, words.data(), sizeof(words));
        legacy = pc_compat::hash::Fnv1a64Update(legacy, &p0, sizeof(p0));
        if (digest0 == digest1 || digest0 != manual || digest0 == legacy) {
            std::fprintf(stderr, "FAIL: static sampler order digest generation/place mixing mismatch\n");
            return false;
        }
    }

    // Verify unified key generation for deterministic vs root-scoped static-sampler keys.
    std::array<uint8_t, 32> id{};
    id[0] = 0xABu;
    id[31] = 0xCDu;
    const auto* fakeRoot = reinterpret_cast<const ID3D12RootSignature*>(uintptr_t{0x12345678ull});

    const std::wstring csDet = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, true);
    const std::wstring csScoped = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, false);
    if (!IsStaticSamplerPsoCacheKeyForTest(csDet) || HasProcessScopedRootPsoCacheTagForTest(csDet) ||
        !CanUseDiskLibraryForPsoCacheKey(csDet, true)) {
        std::fprintf(stderr, "FAIL: deterministic compute _ss key rejected\n");
        return false;
    }
    if (!IsStaticSamplerPsoCacheKeyForTest(csScoped) || !HasProcessScopedRootPsoCacheTagForTest(csScoped) ||
        CanUseDiskLibraryForPsoCacheKey(csScoped, true)) {
        std::fprintf(stderr, "FAIL: unprimed root-scoped compute key leaked to disk library\n");
        return false;
    }

    // Order-digest keys: different digests must not collide, and the key
    // predicates must recognize the "_ss<16 hex>" form like the legacy form.
    const std::wstring csDigestA = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, true, 0x0123456789ABCDEFull);
    const std::wstring csDigestB = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, true, 0xFEDCBA9876543210ull);
    const std::wstring csDigestScoped = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, false, 0x0123456789ABCDEFull);
    if (csDigestA == csDigestB || csDigestA == csDet || !IsStaticSamplerPsoCacheKeyForTest(csDigestA) ||
        HasProcessScopedRootPsoCacheTagForTest(csDigestA) || !CanUseDiskLibraryForPsoCacheKey(csDigestA, true)) {
        std::fprintf(stderr, "FAIL: deterministic static-sampler digest key malformed or colliding\n");
        return false;
    }
    if (!IsStaticSamplerPsoCacheKeyForTest(csDigestScoped) || !HasProcessScopedRootPsoCacheTagForTest(csDigestScoped) ||
        CanUseDiskLibraryForPsoCacheKey(csDigestScoped, true)) {
        std::fprintf(stderr, "FAIL: root-scoped static-sampler digest key leaked to disk library\n");
        return false;
    }

    const std::wstring gfxBase = BuildUnifiedGraphicsPsoCacheKey(
        L'G', id, 0x1122334455667788ull, false, 0ull, true, fakeRoot, true);
    const std::wstring gfxRect = BuildUnifiedGraphicsPsoCacheKey(
        L'G', id, 0x1122334455667788ull, true, 0x99AABBCCDDEEFF00ull, true, fakeRoot, true);
    if (gfxBase == gfxRect || !IsStaticSamplerPsoCacheKeyForTest(gfxRect) ||
        !CanUseDiskLibraryForPsoCacheKey(gfxRect, true)) {
        std::fprintf(stderr, "FAIL: unified graphics/rectlist cache keys collided or malformed\n");
        return false;
    }
    return true;
}

bool CheckRootSigIntern(ID3D12Device* device)
{
    D3D12_STATIC_SAMPLER_DESC samplerA{};
    samplerA.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplerA.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.MipLODBias = +0.0f;
    samplerA.MaxAnisotropy = 1u;
    samplerA.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samplerA.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    samplerA.MinLOD = +0.0f;
    samplerA.MaxLOD = D3D12_FLOAT32_MAX;
    samplerA.ShaderRegister = 0u;
    samplerA.RegisterSpace = 0u;
    samplerA.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplerB = samplerA;
    samplerB.MipLODBias = -0.0f;
    samplerB.MinLOD = -0.0f;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descA{};
    descA.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    descA.Desc_1_1.NumStaticSamplers = 1u;
    descA.Desc_1_1.pStaticSamplers = &samplerA;
    descA.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descB = descA;
    descB.Desc_1_1.pStaticSamplers = &samplerB;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descDiff{};
    descDiff.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    descDiff.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3D12RootSignature> rs1, rs2, rsDiff;
    std::shared_ptr<const std::vector<uint8_t>> blob1, blob2, blobDiff;

    if (FAILED(InternTranslatedRootSignature(device, descA, rs1, blob1)) ||
        !rs1 || !blob1) {
        std::fprintf(stderr, "FAIL: first RootSignature intern failed\n");
        return false;
    }
    if (FAILED(InternTranslatedRootSignature(device, descB, rs2, blob2)) ||
        !rs2 || !blob2 || rs1.Get() != rs2.Get() || blob1.get() != blob2.get()) {
        std::fprintf(stderr, "FAIL: identical canonicalized RootSignature did not intern-hit\n");
        return false;
    }
    if (FAILED(InternTranslatedRootSignature(device, descDiff, rsDiff, blobDiff)) ||
        !rsDiff || rsDiff.Get() == rs1.Get()) {
        std::fprintf(stderr, "FAIL: distinct RootSignature falsely collided in intern cache\n");
        return false;
    }

    // Primed sampler places are not part of root-signature bytes or the intern
    // key: re-recording primed order must not change intern hits.
    {
        const std::array<StaticSamplerWords, 2> reordered = {
            EncodeStaticSamplerWords(samplerB), EncodeStaticSamplerWords(samplerA)};
        RecordPrimedStaticSamplersForDevice(device, reordered);
        ComPtr<ID3D12RootSignature> rsReordered;
        std::shared_ptr<const std::vector<uint8_t>> blobReordered;
        if (FAILED(InternTranslatedRootSignature(device, descA, rsReordered, blobReordered)) ||
            !rsReordered || rsReordered.Get() != rs1.Get()) {
            std::fprintf(stderr, "FAIL: primed sampler reordering changed root signature intern hit\n");
            return false;
        }
    }

    // Clearing the cache must make the still-live prior root a cold miss.
    ReleaseDeviceTranslationCaches(device);
    ComPtr<ID3D12RootSignature> rsCold;
    std::shared_ptr<const std::vector<uint8_t>> blobCold;
    if (FAILED(InternTranslatedRootSignature(device, descA, rsCold, blobCold)) ||
        !rsCold || !blobCold || blobCold.get() == blob1.get()) {
        std::fprintf(stderr, "FAIL: RootSignature cache retained an entry after device release\n");
        return false;
    }
    return true;
}

bool CheckDecoupledSchedulerAndWarmLibrary(ID3D12Device* device, const std::vector<uint8_t>& csBytecode)
{
    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        std::fprintf(stderr, "FAIL: could not create temp directory\n");
        return false;
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> blob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, blob)) || !root) {
        std::fprintf(stderr, "FAIL: failed to create test root signature\n");
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    csDesc.pRootSignature = root.Get();
    csDesc.CS = {csBytecode.data(), csBytecode.size()};
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(csDesc);

    ComPtr<ID3D12PipelineState> realPso;
    if (FAILED(device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(realPso.GetAddressOf()))) ||
        !realPso) {
        std::fprintf(stderr, "FAIL: WARP CreateComputePipelineState failed\n");
        return false;
    }

    // A burst of long kernels may borrow two idle slots. Keep the
    // fourth worker available for demand even before the gates open.
    const auto checkCapacity = [&](const std::shared_ptr<TranslatedPipelineLibrary>& lib) {
        std::mutex mutex;
        std::condition_variable cv;
        unsigned running = 0;
        bool demand = false, release = false, expired = false;
        AsyncPsoCompiler pool(lib, 4u, true);
        auto submit = [&](unsigned id, bool urgent) {
            PsoBuildPhaseCallbacks phases{};
            phases.compileAndStore = [&, urgent](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& result) {
                std::unique_lock lock(mutex);
                if (urgent) demand = true;
                else ++running;
                cv.notify_all();
                if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return release; })) expired = true;
                result = realPso;
                return S_OK;
            };
            PsoBuildExecutionOptions options{};
            options.priority = urgent ? PsoCompilePriority::High : PsoCompilePriority::BackgroundPrewarm;
            options.isUrgentDemand = urgent;
            options.isHeavyOrSlow = true;
            options.shaderKeys.emplace_back()[0] = static_cast<uint8_t>(id);
            // Scheduling gates have no persistent driver identity.
            return SUCCEEDED(pool.SubmitPhased(std::wstring(kGraphicsPrewarmJobKeyPrefix) +
                std::to_wstring(id), std::move(phases), options));
        };
        bool ok = true;
        for (unsigned i = 0; i < 4; ++i) ok &= submit(i, false);
        std::unique_lock lock(mutex);
        ok = ok && cv.wait_for(lock, std::chrono::seconds(5), [&] { return running >= 3; });
        lock.unlock();
        ok = ok && submit(4, true);
        lock.lock();
        ok = ok && cv.wait_for(lock, std::chrono::seconds(5), [&] { return demand; }) && running == 3;
        release = true;
        lock.unlock();
        cv.notify_all();
        const auto shutdown = pool.Shutdown();
        if (FAILED(shutdown) || !ok || expired) {
            std::fprintf(stderr, "FAIL: background capacity warm=%u running=%u demand=%u expired=%u shutdown=%08lX\n",
                         unsigned(lib->IsWarmLibrary()), running, unsigned(demand), unsigned(expired), shutdown);
            return false;
        }
        return true;
    };

    // Phase A: Cold library -> save a real PSO to disk -> verify 5-stage telemetry and
    // decoupled Cache-Load vs Cold-Compile lanes + executing worker priority boost.
    {
        auto coldLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path);
        if (FAILED(coldLib->Status()) || coldLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: fresh library status invalid or falsely marked warm\n");
            return false;
        }
        if (!checkCapacity(coldLib)) return false;
        auto compiler = std::make_shared<AsyncPsoCompiler>(coldLib, 4u);
        if (!compiler->WorkerPoolTelemetry().slowThrottleActive) {
            std::fprintf(stderr, "FAIL: cold library should keep slow-PSO throttle active by default\n");
            return false;
        }

        // Block ColdCompile lane on a controllable gate, verify CacheLoad lane finishes
        // 8 fast Phase-1 jobs immediately without waiting for ColdCompile.
        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool coldStarted = false;
        bool releaseCold = false;
        std::atomic<int> boostedPriority{THREAD_PRIORITY_IDLE};

        const std::wstring coldKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"blocking_job";
        PsoBuildPhaseCallbacks coldPhases{};
        coldPhases.prepare = [](TranslatedPipelineLibrary*) -> HRESULT {
            return S_OK;
        };
        coldPhases.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&,
                                bool&) -> HRESULT {
            return S_FALSE;
        };
        coldPhases.compileAndStore = [&](TranslatedPipelineLibrary*,
                                         ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            {
                const std::lock_guard lock(gateMutex);
                coldStarted = true;
            }
            gateCv.notify_all();
            std::unique_lock lock(gateMutex);
            gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseCold; });
            boostedPriority.store(GetThreadPriority(GetCurrentThread()), std::memory_order_relaxed);
            outPso = realPso;
            return S_OK;
        };
        PsoBuildExecutionOptions coldOpts{};
        coldOpts.priority = PsoCompilePriority::BackgroundPrewarm;
        const HRESULT coldSubmitHr = compiler->SubmitPhased(coldKey, std::move(coldPhases), coldOpts);
        if (FAILED(coldSubmitHr)) {
            std::fprintf(stderr, "FAIL: failed to submit cold phased job\n");
            return false;
        }

        {
            std::unique_lock lock(gateMutex);
            if (!gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return coldStarted; })) {
                std::fprintf(stderr, "FAIL: cold compile job never started\n");
                return false;
            }
        }

        // Only a consumer promotion should affect the next prewarm.
        if (coldLib->WasDemanded(coldKey) ||
            !compiler->PriorityPromoteAtLeast(coldKey, PsoCompilePriority::High) ||
            !coldLib->WasDemanded(coldKey)) return false;
        // Boost the executing ColdCompile worker and verify thread priority rises to NORMAL.
        compiler->BoostExecutingWorker(coldKey, true);

        // Now dispatch 8 Phase-1 cache-load jobs while ColdCompile is blocked.
        std::atomic<int> fastDone{0};
        std::mutex fastMutex;
        std::condition_variable fastCv;
        const auto fastBegin = std::chrono::steady_clock::now();
        for (int i = 0; i < 8; ++i) {
            const std::wstring fastKey = L"C_test_fast_phase1_" + std::to_wstring(i);
            PsoBuildPhaseCallbacks fastPhases{};
            fastPhases.tryLoad = [realPso](TranslatedPipelineLibrary*,
                                           ComPtr<ID3D12PipelineState>& outPso,
                                           bool& outFromDedup) -> HRESULT {
                outPso = realPso;
                outFromDedup = false;
                return S_OK;
            };
            fastPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> pso,
                                     bool fromCache, bool) {
                if (SUCCEEDED(hr) && pso && fromCache) {
                    if (fastDone.fetch_add(1, std::memory_order_acq_rel) + 1 == 8) {
                        const std::lock_guard lock(fastMutex);
                        fastCv.notify_all();
                    }
                }
            };
            PsoBuildExecutionOptions fastOpts{};
            fastOpts.priority = PsoCompilePriority::BackgroundPrewarm;
            const HRESULT fastHr = compiler->SubmitPhased(fastKey, std::move(fastPhases), fastOpts);
            if (FAILED(fastHr)) {
                std::fprintf(stderr, "FAIL: fast Phase-1 submit failed\n");
                return false;
            }
        }
        {
            std::unique_lock lock(fastMutex);
            if (!fastCv.wait_for(lock, std::chrono::seconds(2), [&] { return fastDone.load() == 8; })) {
                std::fprintf(stderr, "FAIL: Phase-1 CacheLoad lane was blocked by ColdCompile\n");
                return false;
            }
        }
        const auto fastMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - fastBegin).count();
        if (fastMs > 1500) {
            std::fprintf(stderr, "FAIL: Phase-1 CacheLoad lane took too long (%lld ms)\n",
                         static_cast<long long>(fastMs));
            return false;
        }

        // Release ColdCompile gate and finish cleanly.
        {
            const std::lock_guard lock(gateMutex);
            releaseCold = true;
        }
        gateCv.notify_all();

        const HRESULT storeHr = coldLib->StorePipelineWithFingerprint(
            L"C_00112233445566778899aabbccddeeff_0000000000000000", realPso.Get(), fp);
        if (FAILED(storeHr)) {
            std::fprintf(stderr, "FAIL: StorePipelineWithFingerprint failed (0x%08lX)\n",
                         static_cast<unsigned long>(storeHr));
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: AsyncPsoCompiler::Shutdown failed\n");
            return false;
        }
        if (boostedPriority.load() != THREAD_PRIORITY_NORMAL) {
            std::fprintf(stderr, "FAIL: worker priority boost did not apply (prio=%d)\n",
                         boostedPriority.load());
            return false;
        }
        if (FAILED(coldLib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true))) {
            std::fprintf(stderr, "FAIL: SaveIfDirty failed to publish .psolib\n");
            return false;
        }
    }

    // Phase B: Reopen warm .psolib with 2 read-only shards -> verify warm cache serving
    // lifts slow throttle automatically, disk load hits, and 128-shard dedup hits on 2nd load.
    struct ScopedShardsEnvRestore {
        bool hadPrior = false;
        std::wstring prior;
        explicit ScopedShardsEnvRestore(const wchar_t* val)
        {
            wchar_t buf[32]{};
            const DWORD len = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PSOLIB_SHARDS", buf, static_cast<DWORD>(std::size(buf)));
            if (len > 0u && len < std::size(buf)) {
                hadPrior = true;
                prior.assign(buf, len);
            }
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PSOLIB_SHARDS", val);
        }
        ~ScopedShardsEnvRestore()
        {
            SetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PSOLIB_SHARDS", hadPrior ? prior.c_str() : nullptr);
        }
    } shardsEnv(L"2");
    // The gate jobs deliberately miss. Use a separate reopen so their
    // miss counters cannot change the serving-ratio test below.
    {
        auto reopened = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (!reopened->IsWarmCacheServing() || !checkCapacity(reopened)) return false;
    }

    {
        auto warmLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        const std::wstring demandedKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"blocking_job";
        if (!warmLib->WasDemanded(demandedKey) ||
            warmLib->WasDemanded(L"C_test_fast_phase1_0")) return false;
        if (FAILED(warmLib->Status()) || !warmLib->IsWarmLibrary() ||
            !warmLib->IsWarmCacheServing() || warmLib->LibraryShardCount() != 2u) {
            std::fprintf(stderr, "FAIL: warm .psolib reopen failed (hr=0x%08lX warm=%u serving=%u shards=%u)\n",
                         static_cast<unsigned long>(warmLib->Status()),
                         warmLib->IsWarmLibrary() ? 1u : 0u,
                         warmLib->IsWarmCacheServing() ? 1u : 0u,
                         warmLib->LibraryShardCount());
            return false;
        }
        auto warmCompiler = std::make_shared<AsyncPsoCompiler>(warmLib, 0u);
        if (warmCompiler->WorkerPoolTelemetry().slowThrottleActive) {
            std::fprintf(stderr, "FAIL: warm cache serving did not lift slow-PSO throttle\n");
            return false;
        }

        ComPtr<ID3D12PipelineState> loaded1, loaded2;
        bool dedup1 = true, dedup2 = false;
        const wchar_t* kKey = L"C_00112233445566778899aabbccddeeff_0000000000000000";
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded1.GetAddressOf()), &dedup1)) ||
            !loaded1 || dedup1) {
            std::fprintf(stderr, "FAIL: warm .psolib disk load failed or falsely reported dedup\n");
            return false;
        }
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded2.GetAddressOf()), &dedup2)) ||
            !loaded2 || !dedup2 || loaded1.Get() != loaded2.Get()) {
            std::fprintf(stderr, "FAIL: second TryLoadCompute did not hit 128-shard dedup table\n");
            return false;
        }

        // Phase B2: Idle trim releases the primary ID3D12PipelineLibrary1 + mapped
        // .psolib snapshot while keeping active dedup hits warm without reopening,
        // then transparently reopens on demand after dedup entries are pruned.
        warmLib->TrimIdleState(/*force=*/true);
        if (warmLib->Telemetry().materializedLibraryShardCount != 0u) {
            std::fprintf(stderr, "FAIL: TrimIdleState(true) did not transition primary library dormant (shards=%u)\n",
                         warmLib->Telemetry().materializedLibraryShardCount);
            return false;
        }
        ComPtr<ID3D12PipelineState> loaded3;
        bool dedup3 = false;
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded3.GetAddressOf()), &dedup3)) ||
            !loaded3 || !dedup3) {
            std::fprintf(stderr, "FAIL: dormant dedup hit failed or reopened primary library unnecessarily\n");
            return false;
        }
        loaded1.Reset();
        loaded2.Reset();
        loaded3.Reset();
        warmLib->TrimIdleState(/*force=*/true);
        if (warmLib->Telemetry().activeDedupEntries != 0ull) {
            std::fprintf(stderr, "FAIL: TrimIdleState(true) did not prune unreferenced dedup entry while dormant (entries=%llu)\n",
                         static_cast<unsigned long long>(warmLib->Telemetry().activeDedupEntries));
            return false;
        }
        ComPtr<ID3D12PipelineState> loaded4;
        bool dedup4 = true;
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded4.GetAddressOf()), &dedup4)) ||
            !loaded4 || dedup4 ||
            warmLib->Telemetry().materializedLibraryShardCount != 1u) {
            std::fprintf(stderr, "FAIL: transparent primary library reopen on TryLoadCompute failed (dedup=%u shards=%u)\n",
                         dedup4 ? 1u : 0u,
                         warmLib->Telemetry().materializedLibraryShardCount);
            return false;
        }
        warmLib->TrimIdleState(/*force=*/true);
        if (warmLib->SaveIfDirty(/*force=*/false) != S_FALSE) {
            std::fprintf(stderr, "FAIL: clean dormant SaveIfDirty(false) unexpectedly failed\n");
            return false;
        }
        (void)warmCompiler->Shutdown();
        // Run after the warm-load assertions. These callbacks really enter
        // the cold path and must make the library stop serving as warm.
        // A previous demand leads even the smallest speculative compile.
        // Seven short jobs may then pass the oldest native source before
        // it runs. Equal sizes retain submission order.
        {
            std::mutex mutex;
            std::condition_variable cv;
            bool release = false, entered = false;
            std::vector<unsigned> order;
            AsyncPsoCompiler pool(warmLib, 1u, true);
            auto submit = [&](const wchar_t* key, unsigned id, size_t sourceBytes = 0) {
                PsoBuildPhaseCallbacks phases{};
                phases.compileAndStore = [&, id](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& result) {
                    std::unique_lock lock(mutex);
                    if (!id) {
                        entered = true;
                        cv.notify_all();
                        if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return release; })) return E_FAIL;
                    }
                    order.push_back(id);
                    cv.notify_all();
                    result = realPso;
                    return S_OK;
                };
                PsoBuildExecutionOptions options{};
                options.priority = PsoCompilePriority::BackgroundPrewarm;
                options.nativeSourceBytes = sourceBytes;
                return SUCCEEDED(pool.SubmitPhased(key, std::move(phases), options));
            };
            bool ok = submit(L"C_warm_gate", 0);
            std::unique_lock lock(mutex);
            ok = ok && cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; });
            lock.unlock();
            ok = ok && submit(L"C_test_fast_phase1_0", 1, 400000) && submit(demandedKey.c_str(), 2, 450000);
            for (unsigned i = 3; ok && i <= 11; ++i) {
                const auto key = L"C_warm_short_" + std::to_wstring(i);
                ok = submit(key.c_str(), i, i == 3 ? 8192 : 4096);
            }
            lock.lock();
            release = true;
            cv.notify_all();
            ok = ok && cv.wait_for(lock, std::chrono::seconds(5), [&] { return order.size() == 12; });
            lock.unlock();
            if (FAILED(pool.Shutdown()) || !ok ||
                order != std::vector<unsigned>{0, 2, 4, 5, 6, 7, 8, 9, 10, 1, 11, 3}) {
                std::fprintf(stderr, "FAIL: prewarm demand, short-source order or starvation bound\n");
                return false;
            }
        }
        if (warmLib->IsWarmCacheServing() || warmLib->Telemetry().compileMissCount != 12u)
            return false;
    }

    // Phase C: Reopen with openExisting = false (--force) starts a clean empty library.
    {
        auto freshLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(freshLib->Status()) || freshLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: openExisting=false unexpectedly marked library warm\n");
            return false;
        }
    }
    return true;
}

bool CreateMinimalComputeFixture(
    ID3D12Device* device,
    const std::vector<uint8_t>& csBytecode,
    ComPtr<ID3D12RootSignature>& outRoot,
    ComPtr<ID3D12PipelineState>& outPso,
    D3D12_COMPUTE_PIPELINE_STATE_DESC& outDesc)
{
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    std::shared_ptr<const std::vector<uint8_t>> blob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, outRoot, blob)) || !outRoot) {
        return false;
    }
    outDesc = {};
    outDesc.pRootSignature = outRoot.Get();
    outDesc.CS = {csBytecode.data(), csBytecode.size()};
    return SUCCEEDED(device->CreateComputePipelineState(&outDesc, IID_PPV_ARGS(outPso.GetAddressOf()))) &&
           outPso != nullptr;
}

constexpr size_t AlignUpTest(size_t value, size_t alignment) noexcept
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

template <typename T>
void AppendStreamSubobjectRaw(
    std::vector<uint8_t>& buf,
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type,
    const T& payload)
{
    const size_t base = buf.size();
    const size_t payloadOff = AlignUpTest(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T));
    const size_t step = AlignUpTest(payloadOff + sizeof(T), alignof(void*));
    buf.resize(base + step, 0u);
    std::memcpy(buf.data() + base, &type, sizeof(type));
    std::memcpy(buf.data() + base + payloadOff, &payload, sizeof(payload));
}

bool CheckFourPhaseContract(ID3D12Device* device, const std::vector<uint8_t>& csBytecode)
{
    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        std::fprintf(stderr, "FAIL: CheckFourPhaseContract temp dir creation failed\n");
        return false;
    }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> realPso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    if (!CreateMinimalComputeFixture(device, csBytecode, root, realPso, csDesc)) {
        std::fprintf(stderr, "FAIL: CheckFourPhaseContract compute fixture failed\n");
        return false;
    }

    auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
    if (FAILED(lib->Status())) {
        std::fprintf(stderr, "FAIL: CheckFourPhaseContract library open failed\n");
        return false;
    }
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(csDesc);
    const std::wstring cacheKey = L"C_phase4_contract_test_0000000000000001";

    // 1. Sync cold miss: Prepare -> TryLoad -> CompileAndStore -> Publish.
    {
        std::vector<PsoBuildStage> trace;
        HRESULT pubHr = E_FAIL;
        bool pubCache = true;
        bool pubDedup = true;
        ComPtr<ID3D12PipelineState> pubPso;

        PsoBuildPhaseCallbacks phases{};
        phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
            trace.push_back(PsoBuildStage::Prepare);
            return S_OK;
        };
        phases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                             ComPtr<ID3D12PipelineState>& outPso,
                             bool& outDedup) -> HRESULT {
            trace.push_back(PsoBuildStage::TryLoad);
            if (activeLib && SUCCEEDED(activeLib->TryLoadCompute(
                    cacheKey.c_str(), csDesc, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                outPso) {
                return S_OK;
            }
            return S_FALSE;
        };
        phases.compileAndStore = [&](TranslatedPipelineLibrary* activeLib,
                                     ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            trace.push_back(PsoBuildStage::CompileAndStore);
            outPso = realPso;
            if (activeLib) {
                (void)activeLib->StorePipelineWithFingerprint(cacheKey.c_str(), outPso.Get(), fp);
            }
            return S_OK;
        };
        phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool fromCache, bool fromDedup) {
            trace.push_back(PsoBuildStage::Publish);
            pubHr = hr;
            pubPso = std::move(built);
            pubCache = fromCache;
            pubDedup = fromDedup;
        };

        const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/false);
        const std::vector<PsoBuildStage> expected = {
            PsoBuildStage::Prepare, PsoBuildStage::TryLoad,
            PsoBuildStage::CompileAndStore, PsoBuildStage::Publish};
        if (hr != S_OK || trace != expected || pubHr != S_OK || !pubPso || pubCache || pubDedup) {
            std::fprintf(stderr, "FAIL: sync cold miss 4-phase contract violated\n");
            return false;
        }
    }

    // 2. Sync warm hit: Prepare -> TryLoad -> Publish (skips CompileAndStore).
    {
        std::vector<PsoBuildStage> trace;
        bool pubCache = false;
        bool pubDedup = false;
        PsoBuildPhaseCallbacks phases{};
        phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
            trace.push_back(PsoBuildStage::Prepare);
            return S_OK;
        };
        phases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                             ComPtr<ID3D12PipelineState>& outPso,
                             bool& outDedup) -> HRESULT {
            trace.push_back(PsoBuildStage::TryLoad);
            if (activeLib && SUCCEEDED(activeLib->TryLoadCompute(
                    cacheKey.c_str(), csDesc, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                outPso) {
                return S_OK;
            }
            return S_FALSE;
        };
        phases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&) -> HRESULT {
            trace.push_back(PsoBuildStage::CompileAndStore);
            return E_UNEXPECTED;
        };
        phases.publish = [&](HRESULT, ComPtr<ID3D12PipelineState>, bool fromCache, bool fromDedup) {
            trace.push_back(PsoBuildStage::Publish);
            pubCache = fromCache;
            pubDedup = fromDedup;
        };

        const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/false);
        const std::vector<PsoBuildStage> expected = {
            PsoBuildStage::Prepare, PsoBuildStage::TryLoad, PsoBuildStage::Publish};
        if (hr != S_OK || trace != expected || !pubCache || !pubDedup) {
            std::fprintf(stderr, "FAIL: sync warm hit did not skip CompileAndStore or missed dedup\n");
            return false;
        }
    }

    // 3. Sync inspectOnly miss skips CompileAndStore and publishes S_FALSE.
    {
        std::vector<PsoBuildStage> trace;
        HRESULT pubHr = E_FAIL;
        PsoBuildPhaseCallbacks phases{};
        phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
            trace.push_back(PsoBuildStage::Prepare);
            return S_OK;
        };
        phases.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
            trace.push_back(PsoBuildStage::TryLoad);
            return S_FALSE;
        };
        phases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&) -> HRESULT {
            trace.push_back(PsoBuildStage::CompileAndStore);
            return E_UNEXPECTED;
        };
        phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
            trace.push_back(PsoBuildStage::Publish);
            pubHr = hr;
        };

        const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/true);
        const std::vector<PsoBuildStage> expected = {
            PsoBuildStage::Prepare, PsoBuildStage::TryLoad, PsoBuildStage::Publish};
        if (hr != S_FALSE || pubHr != S_FALSE || trace != expected) {
            std::fprintf(stderr, "FAIL: inspectOnly miss violated 4-phase contract\n");
            return false;
        }
    }

    // 4. Sync Prepare failure aborts before TryLoad and CompileAndStore.
    {
        std::vector<PsoBuildStage> trace;
        HRESULT pubHr = S_OK;
        PsoBuildPhaseCallbacks phases{};
        phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
            trace.push_back(PsoBuildStage::Prepare);
            return E_ACCESSDENIED;
        };
        phases.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
            trace.push_back(PsoBuildStage::TryLoad);
            return S_FALSE;
        };
        phases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&) -> HRESULT {
            trace.push_back(PsoBuildStage::CompileAndStore);
            return S_OK;
        };
        phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
            trace.push_back(PsoBuildStage::Publish);
            pubHr = hr;
        };

        const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, false);
        const std::vector<PsoBuildStage> expected = {PsoBuildStage::Prepare, PsoBuildStage::Publish};
        if (hr != E_ACCESSDENIED || pubHr != E_ACCESSDENIED || trace != expected) {
            std::fprintf(stderr, "FAIL: Prepare failure did not short-circuit cleanly\n");
            return false;
        }
    }

    // 5. Async SubmitPhased: Phase-2 recheck hit skips CompileAndStore.
    auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
    {
        std::atomic<int> tryLoadCalls{0};
        std::atomic<int> compileCalls{0};
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        HRESULT pubHr = E_FAIL;
        bool pubCache = false;
        bool pubDedup = false;

        PsoBuildPhaseCallbacks phases{};
        phases.prepare = [](TranslatedPipelineLibrary*) -> HRESULT { return S_OK; };
        phases.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso,
                             bool& outDedup) -> HRESULT {
            const int attempt = tryLoadCalls.fetch_add(1, std::memory_order_acq_rel);
            if (attempt == 0) {
                return S_FALSE; // Phase 1 miss -> move to ColdCompile lane.
            }
            outPso = realPso;
            outDedup = true;
            return S_OK; // Phase 2 recheck hit!
        };
        phases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&) -> HRESULT {
            compileCalls.fetch_add(1, std::memory_order_relaxed);
            return E_UNEXPECTED;
        };
        phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool fromCache, bool fromDedup) {
            {
                const std::lock_guard lock(m);
                pubHr = hr;
                pubCache = fromCache;
                pubDedup = fromDedup;
                done = true;
            }
            cv.notify_all();
        };

        PsoBuildExecutionOptions opts{};
        opts.priority = PsoCompilePriority::Normal;
        if (FAILED(compiler->SubmitPhased(L"C_test_recheck_hit", std::move(phases), opts))) {
            std::fprintf(stderr, "FAIL: SubmitPhased recheck submission failed\n");
            return false;
        }
        {
            std::unique_lock lock(m);
            if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })) {
                std::fprintf(stderr, "FAIL: SubmitPhased recheck job timed out\n");
                return false;
            }
        }
        if (pubHr != S_OK || !pubCache || !pubDedup ||
            tryLoadCalls.load() != 2 || compileCalls.load() != 0) {
            std::fprintf(stderr, "FAIL: Phase-2 recheck hit failed (try=%d comp=%d cache=%u dedup=%u)\n",
                         tryLoadCalls.load(), compileCalls.load(), pubCache ? 1u : 0u, pubDedup ? 1u : 0u);
            return false;
        }
    }

    // 6. Async + Sync coalescing on the same key invokes Prepare and CompileAndStore once,
    //    and delivers Publish to all waiters.
    {
        const uint64_t coalescedBefore = lib->Telemetry().inFlightCoalescedCount;
        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool inCompile = false;
        bool releaseGate = false;
        std::atomic<int> prepCount{0};
        std::atomic<int> compileCount{0};
        std::atomic<int> publishCount{0};
        std::mutex doneMutex;
        std::condition_variable doneCv;

        auto makePhases = [&]() {
            PsoBuildPhaseCallbacks p{};
            p.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
                prepCount.fetch_add(1, std::memory_order_relaxed);
                return S_OK;
            };
            p.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                return S_FALSE;
            };
            p.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCount.fetch_add(1, std::memory_order_relaxed);
                {
                    const std::lock_guard lock(gateMutex);
                    inCompile = true;
                }
                gateCv.notify_all();
                std::unique_lock lock(gateMutex);
                gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseGate; });
                outPso = realPso;
                return S_OK;
            };
            p.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                if (hr == S_OK && built) {
                    if (publishCount.fetch_add(1, std::memory_order_acq_rel) + 1 == 3) {
                        const std::lock_guard lock(doneMutex);
                        doneCv.notify_all();
                    }
                }
            };
            return p;
        };

        const std::wstring sharedKey = L"C_test_coalesce_async_and_sync";
        PsoBuildExecutionOptions asyncOpts{};
        asyncOpts.priority = PsoCompilePriority::Normal;
        if (FAILED(compiler->SubmitPhased(sharedKey, makePhases(), asyncOpts))) {
            std::fprintf(stderr, "FAIL: primary coalesce SubmitPhased failed\n");
            return false;
        }
        {
            std::unique_lock lock(gateMutex);
            if (!gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return inCompile; })) {
                std::fprintf(stderr, "FAIL: coalesce primary job never entered compile\n");
                return false;
            }
        }
        // Coalesce a second async submission onto the in-flight job.
        if (compiler->SubmitPhased(sharedKey, makePhases(), asyncOpts) != S_FALSE) {
            std::fprintf(stderr, "FAIL: second async coalesce submission did not join in-flight job\n");
            return false;
        }
        // Coalesce a sync=true submission from another thread onto the same in-flight job.
        std::atomic<HRESULT> syncHr{E_FAIL};
        std::thread syncWaiter([&] {
            PsoBuildExecutionOptions syncOpts{};
            syncOpts.sync = true;
            syncHr.store(compiler->SubmitPhased(sharedKey, makePhases(), syncOpts), std::memory_order_release);
        });
        const auto pollDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (lib->Telemetry().inFlightCoalescedCount < coalescedBefore + 2ull &&
               std::chrono::steady_clock::now() < pollDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        {
            const std::lock_guard lock(gateMutex);
            releaseGate = true;
        }
        gateCv.notify_all();
        syncWaiter.join();
        {
            std::unique_lock lock(doneMutex);
            if (!doneCv.wait_for(lock, std::chrono::seconds(5), [&] { return publishCount.load() == 3; })) {
                std::fprintf(stderr, "FAIL: coalesced publish callbacks incomplete (%d/3)\n", publishCount.load());
                return false;
            }
        }
        if (syncHr.load(std::memory_order_acquire) != S_OK ||
            prepCount.load() != 1 || compileCount.load() != 1 ||
            lib->Telemetry().inFlightCoalescedCount < coalescedBefore + 2ull) {
            std::fprintf(stderr, "FAIL: coalescing invariant violated (prep=%d comp=%d coalesced=%llu)\n",
                         prepCount.load(), compileCount.load(),
                         static_cast<unsigned long long>(lib->Telemetry().inFlightCoalescedCount - coalescedBefore));
            return false;
        }
    }

    (void)compiler->Shutdown();
    return true;
}

bool CheckFingerprintAndKeyParity()
{
    // 1. All synthetic scheduler job key prefixes must be rejected from disk .psolib.
    if (CanUseDiskLibraryForPsoCacheKey(std::wstring(kLazyComputeJobKeyPrefix) + L"1", true) ||
        CanUseDiskLibraryForPsoCacheKey(std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"a", true) ||
        CanUseDiskLibraryForPsoCacheKey(std::wstring(kHostGraphicsPrewarmJobKeyPrefix) + L"b", true)) {
        std::fprintf(stderr, "FAIL: synthetic scheduler job key prefix was allowed into disk .psolib\n");
        return false;
    }

    // 2. Graphics VS+PS vs depth-only vs rectlist GS vs Mesh keys and fingerprints.
    std::array<uint8_t, 32> idVsPs{}, idDepthOnly{}, idMesh{};
    idVsPs[0] = 0x11u;
    idDepthOnly[0] = 0x22u;
    idMesh[0] = 0x33u;
    const auto* fakeRoot = reinterpret_cast<const ID3D12RootSignature*>(uintptr_t{0x8000ull});

    const std::wstring kVsPs = BuildUnifiedGraphicsPsoCacheKey(L'G', idVsPs, 0x1234ull, false, 0ull, false, fakeRoot, true);
    const std::wstring kDepth = BuildUnifiedGraphicsPsoCacheKey(L'G', idDepthOnly, 0x1234ull, false, 0ull, false, fakeRoot, true);
    const std::wstring kRect = BuildUnifiedGraphicsPsoCacheKey(L'G', idVsPs, 0x1234ull, true, 0x5678ull, false, fakeRoot, true);
    const std::wstring kMesh = BuildUnifiedGraphicsPsoCacheKey(L'M', idMesh, 0x1234ull, false, 0ull, false, fakeRoot, true);
    if (kVsPs == kDepth || kVsPs == kRect || kVsPs == kMesh || kDepth == kMesh || kRect == kMesh) {
        std::fprintf(stderr, "FAIL: graphics/depth-only/rectlist/mesh cache keys collided\n");
        return false;
    }

    const uint8_t vsBytes[4] = {1u, 2u, 3u, 4u};
    const uint8_t psBytes[4] = {5u, 6u, 7u, 8u};
    const uint8_t gsBytes[4] = {9u, 10u, 11u, 12u};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gDesc{};
    gDesc.VS = {vsBytes, sizeof(vsBytes)};
    gDesc.PS = {psBytes, sizeof(psBytes)};
    const uint64_t fpVsPs = TranslatedPipelineLibrary::FingerprintGraphicsDesc(gDesc);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gDepthOnly = gDesc;
    gDepthOnly.PS = {};
    const uint64_t fpDepthOnly = TranslatedPipelineLibrary::FingerprintGraphicsDesc(gDepthOnly);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gRectList = gDesc;
    gRectList.GS = {gsBytes, sizeof(gsBytes)};
    const uint64_t fpRectList = TranslatedPipelineLibrary::FingerprintGraphicsDesc(gRectList);
    if (fpVsPs == fpDepthOnly || fpVsPs == fpRectList || fpDepthOnly == fpRectList) {
        std::fprintf(stderr, "FAIL: graphics VS+PS / depth-only / rectlist GS fingerprints collided\n");
        return false;
    }

    // 3. Stream descriptor fingerprinting: Mesh MS+PS vs depth-only MS, DEPTH_STENCIL1/2, RASTERIZER1/2.
    auto makeMeshStream = [&](bool includePs, bool depthBounds, uint8_t backReadMask, bool useRs2,
                              D3D12_LINE_RASTERIZATION_MODE lineMode) {
        std::vector<uint8_t> buf;
        const D3D12_SHADER_BYTECODE msBc{vsBytes, sizeof(vsBytes)};
        AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
        if (includePs) {
            const D3D12_SHADER_BYTECODE psBc{psBytes, sizeof(psBytes)};
            AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
        }
        D3D12_DEPTH_STENCIL_DESC2 ds2{};
        ds2.DepthEnable = TRUE;
        ds2.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        ds2.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        ds2.StencilEnable = TRUE;
        ds2.FrontFace.StencilReadMask = 0xFFu;
        ds2.FrontFace.StencilWriteMask = 0xFFu;
        ds2.BackFace.StencilReadMask = backReadMask;
        ds2.BackFace.StencilWriteMask = 0xFFu;
        ds2.DepthBoundsTestEnable = depthBounds ? TRUE : FALSE;
        AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, ds2);
        if (useRs2) {
            D3D12_RASTERIZER_DESC2 rs2{};
            rs2.FillMode = D3D12_FILL_MODE_SOLID;
            rs2.CullMode = D3D12_CULL_MODE_BACK;
            rs2.LineRasterizationMode = lineMode;
            AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2, rs2);
        } else {
            D3D12_RASTERIZER_DESC1 rs1{};
            rs1.FillMode = D3D12_FILL_MODE_SOLID;
            rs1.CullMode = D3D12_CULL_MODE_BACK;
            rs1.DepthBias = 1.5f;
            AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1, rs1);
        }
        return buf;
    };
    const auto fpStream = [](const std::vector<uint8_t>& bytes) {
        D3D12_PIPELINE_STATE_STREAM_DESC d{bytes.size(), const_cast<uint8_t*>(bytes.data())};
        return TranslatedPipelineLibrary::FingerprintStreamDesc(d);
    };
    const uint64_t fpMsPs = fpStream(makeMeshStream(true, false, 0xFFu, false, D3D12_LINE_RASTERIZATION_MODE_ALIASED));
    const uint64_t fpMsDepth = fpStream(makeMeshStream(false, false, 0xFFu, false, D3D12_LINE_RASTERIZATION_MODE_ALIASED));
    const uint64_t fpMsDbt = fpStream(makeMeshStream(true, true, 0xFFu, false, D3D12_LINE_RASTERIZATION_MODE_ALIASED));
    const uint64_t fpMsBackMask = fpStream(makeMeshStream(true, false, 0x0Fu, false, D3D12_LINE_RASTERIZATION_MODE_ALIASED));
    const uint64_t fpMsRs2A = fpStream(makeMeshStream(true, false, 0xFFu, true, D3D12_LINE_RASTERIZATION_MODE_ALIASED));
    const uint64_t fpMsRs2B = fpStream(makeMeshStream(true, false, 0xFFu, true, D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED));
    if (fpMsPs == fpMsDepth || fpMsPs == fpMsDbt || fpMsPs == fpMsBackMask ||
        fpMsPs == fpMsRs2A || fpMsRs2A == fpMsRs2B) {
        std::fprintf(stderr, "FAIL: stream descriptor fingerprints failed to distinguish MS/DS2/RS1/RS2 variants\n");
        return false;
    }
    // Portable names follow content across allocations. The in-process
    // fingerprint still protects the live root object passed to the driver.
    const auto streamKey = [&](uintptr_t address, uint8_t rootByte, uint8_t asByte, UINT8 mask,
                               bool samplers = false, bool truncate = false) {
        auto stream = makeMeshStream(true, false, mask, true, D3D12_LINE_RASTERIZATION_MODE_ALIASED);
        auto* root = reinterpret_cast<ID3D12RootSignature*>(address);
        AppendStreamSubobjectRaw(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
        AppendStreamSubobjectRaw(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS,
                                 D3D12_SHADER_BYTECODE{&asByte, sizeof(asByte)});
        if (truncate) stream.pop_back();
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{stream.size(), stream.data()};
        uint64_t fp = 0;
        auto key = TranslatedPipelineLibrary::GraphicsStreamKey(desc, root, {&rootByte, 1}, samplers, fp);
        if (!key.empty() && fp != fpStream(stream)) return std::wstring{};
        return key;
    };
    const auto stable = streamKey(0x8000, 1, 2, 3);
    if (stable.empty() || stable != streamKey(0x9000, 1, 2, 3) ||
        stable == streamKey(0x8000, 4, 2, 3) || stable == streamKey(0x8000, 1, 4, 3) ||
        stable == streamKey(0x8000, 1, 2, 4) ||
        CanUseDiskLibraryForPsoCacheKey(streamKey(0x8000, 1, 2, 3, true), true) ||
        !streamKey(0x8000, 1, 2, 3, false, true).empty()) return false;

    // 4. Padding-bytes immunity in FingerprintStreamDesc for BLEND, DEPTH_STENCIL1, and DEPTH_STENCIL2.
    auto buildPaddedStream = [&](uint8_t padFill) {
        std::vector<uint8_t> buf;
        D3D12_BLEND_DESC blend{};
        std::memset(&blend, padFill, sizeof(blend));
        blend.AlphaToCoverageEnable = FALSE;
        blend.IndependentBlendEnable = TRUE;
        for (auto& rt : blend.RenderTarget) {
            rt.BlendEnable = TRUE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend);

        D3D12_DEPTH_STENCIL_DESC1 ds1{};
        std::memset(&ds1, padFill, sizeof(ds1));
        ds1.DepthEnable = TRUE;
        ds1.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        ds1.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        ds1.StencilEnable = TRUE;
        ds1.StencilReadMask = 0xAAu;
        ds1.StencilWriteMask = 0x55u;
        ds1.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        ds1.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        ds1.FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
        ds1.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds1.BackFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        ds1.BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        ds1.BackFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
        ds1.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds1.DepthBoundsTestEnable = TRUE;
        AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, ds1);

        D3D12_DEPTH_STENCIL_DESC2 ds2{};
        std::memset(&ds2, padFill, sizeof(ds2));
        ds2.DepthEnable = TRUE;
        ds2.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        ds2.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        ds2.StencilEnable = TRUE;
        // Assign members individually so trailing padding bytes after
        // StencilWriteMask retain padFill in both FrontFace and BackFace.
        ds2.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        ds2.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        ds2.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        ds2.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds2.FrontFace.StencilReadMask = 0xFFu;
        ds2.FrontFace.StencilWriteMask = 0xFFu;
        ds2.BackFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        ds2.BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        ds2.BackFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        ds2.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds2.BackFace.StencilReadMask = 0x0Fu;
        ds2.BackFace.StencilWriteMask = 0xF0u;
        ds2.DepthBoundsTestEnable = FALSE;
        AppendStreamSubobjectRaw(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, ds2);
        return buf;
    };
    const uint64_t fpPadZero = fpStream(buildPaddedStream(0x00u));
    const uint64_t fpPadA5 = fpStream(buildPaddedStream(0xA5u));
    if (fpPadZero != fpPadA5) {
        std::fprintf(stderr, "FAIL: FingerprintStreamDesc depended on uninitialized struct padding bytes\n");
        return false;
    }
    return true;
}

inline constexpr wchar_t kWriterLeaseProbeDirectory[] = L"BOXPCXS_TEST_WRITER_LEASE_DIRECTORY";

bool CheckCacheWriterLeaseChild(bool expectWriter)
{
    wchar_t directory[32768]{};
    const DWORD len = GetEnvironmentVariableW(
        kWriterLeaseProbeDirectory, directory, static_cast<DWORD>(std::size(directory)));
    ComPtr<ID3D12Device> device;
    if (len == 0u || len >= std::size(directory) || !CreateWarpDevice(device)) {
        return false;
    }
    TranslatedPipelineLibrary lib(device.Get(), directory);
    return lib.Status() == S_OK && !lib.Path().empty() &&
        (expectWriter ? lib.CanPersistToDisk() :
            (!lib.CanPersistToDisk() && FAILED(lib.SaveIfDirty(/*force=*/true, /*forceRewrite=*/true))));
}

bool CheckPublishRetryAndPersistenceEdgeCases(ID3D12Device* device, const std::vector<uint8_t>& csBytecode)
{
    // 1. Retryable HR classifier.
    if (!IsRetryablePsoCompileFailure(E_OUTOFMEMORY) ||
        !IsRetryablePsoCompileFailure(E_ABORT) ||
        !IsRetryablePsoCompileFailure(HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS)) ||
        IsRetryablePsoCompileFailure(E_FAIL) ||
        IsRetryablePsoCompileFailure(E_INVALIDARG) ||
        IsRetryablePsoCompileFailure(S_OK)) {
        std::fprintf(stderr, "FAIL: IsRetryablePsoCompileFailure classified HRESULT incorrectly\n");
        return false;
    }

    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        return false;
    }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> realPso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    if (!CreateMinimalComputeFixture(device, csBytecode, root, realPso, csDesc)) {
        return false;
    }
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(csDesc);

    // A standalone runtime still loads and stores native pipelines without a disk destination.
    {
        TranslatedPipelineLibrary memoryLib(device, {});
        ComPtr<ID3D12PipelineState> loaded;
        constexpr wchar_t kMemoryKey[] = L"C_test_in_memory_library";
        if (FAILED(memoryLib.Status()) || !memoryLib.Path().empty() ||
            memoryLib.IsWarmLibrary() ||
            memoryLib.StorePipeline(kMemoryKey, realPso.Get()) != S_OK ||
            memoryLib.SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != S_FALSE ||
            memoryLib.TryLoadCompute(kMemoryKey, csDesc, IID_PPV_ARGS(loaded.GetAddressOf())) != S_OK ||
            !loaded) {
            std::fprintf(stderr, "FAIL: memory-only pipeline library lost caching or tried to persist\n");
            return false;
        }
    }

    // 2. Transient E_OUTOFMEMORY must not poison a later retry.
    {
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        const std::wstring oomKey = L"C_test_retryable_oom_0001";

        unsigned creations = 0, reclaims = 0;
        auto runOne = [&](HRESULT compileHr, bool canReclaim, HRESULT secondHr = E_UNEXPECTED) -> HRESULT {
            creations = reclaims = 0;
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
            HRESULT pubHr = E_UNEXPECTED;
            PsoBuildPhaseCallbacks phases{};
            phases.prepare = [](TranslatedPipelineLibrary*) -> HRESULT { return S_OK; };
            phases.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                return S_FALSE;
            };
            phases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                return pso_internal::CreateAsyncPipeline([&] {
                    const auto hr = (++creations == 1) ? compileHr : secondHr;
                    if (SUCCEEDED(hr)) outPso = realPso;
                    return hr;
                }, [&] { ++reclaims; return canReclaim; });
            };
            phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
                {
                    const std::lock_guard lock(m);
                    pubHr = hr;
                    done = true;
                }
                cv.notify_all();
            };
            PsoBuildExecutionOptions opts{};
            opts.priority = PsoCompilePriority::Normal;
            if (FAILED(compiler->SubmitPhased(oomKey, std::move(phases), opts))) {
                return E_FAIL;
            }
            std::unique_lock lock(m);
            if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })) {
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            }
            return pubHr;
        };

        const auto priorOom = compiler->WorkerPoolTelemetry().coldOomCount;
        const HRESULT firstHr = runOne(E_OUTOFMEMORY, false);
        if (firstHr != E_OUTOFMEMORY || creations != 1 || reclaims != 1 ||
            compiler->WorkerPoolTelemetry().coldOomCount != priorOom + 1) {
            std::fprintf(stderr, "FAIL: transient OOM not propagated (hr=0x%08lX)\n",
                         static_cast<unsigned long>(firstHr));
            return false;
        }
        if (runOne(E_OUTOFMEMORY, true, E_OUTOFMEMORY) != E_OUTOFMEMORY ||
            creations != 2 || reclaims != 1 || compiler->WorkerPoolTelemetry().coldOomCount != priorOom + 2) {
            std::fprintf(stderr, "FAIL: repeated driver OOM not bounded to one retry\n");
            return false;
        }
        const HRESULT retryHr = runOne(E_OUTOFMEMORY, true, S_OK);
        if (retryHr != S_OK || creations != 2 || reclaims != 1 ||
            compiler->WorkerPoolTelemetry().coldOomCount != priorOom + 3) {
            std::fprintf(stderr, "FAIL: retry after transient OOM failed (hr=0x%08lX)\n",
                         static_cast<unsigned long>(retryHr));
            return false;
        }
        (void)compiler->Shutdown();
        if (FAILED(lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false))) {
            std::fprintf(stderr, "FAIL: initial SaveIfDirty failed\n");
            return false;
        }
    }

    // A second process and a second in-process device library can read the
    // snapshot, but only one owner may publish into a cache directory.
    {
        TempDirGuard directory;
        if (directory.path.empty()) {
            return false;
        }
        constexpr wchar_t firstKey[] = L"C_writer_lease_first";
        constexpr wchar_t localKey[] = L"C_writer_lease_local";
        constexpr wchar_t lastKey[] = L"C_writer_lease_last";
        auto writer = std::make_unique<TranslatedPipelineLibrary>(device, directory.path);
        if (FAILED(writer->Status()) || !writer->CanPersistToDisk() ||
            writer->StorePipeline(firstKey, realPso.Get()) != S_OK ||
            writer->SaveIfDirty(/*force=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: cache writer did not publish its original snapshot\n");
            return false;
        }
        TranslatedPipelineLibrary reader(device, directory.path);
        ComPtr<ID3D12PipelineState> loaded;
        if (FAILED(reader.Status()) || reader.CanPersistToDisk() || !reader.IsWarmLibrary() ||
            reader.TryLoadCompute(firstKey, csDesc, IID_PPV_ARGS(loaded.GetAddressOf())) != S_OK ||
            reader.StorePipeline(localKey, realPso.Get()) != S_OK ||
            !FAILED(reader.SaveIfDirty(/*force=*/true, /*forceRewrite=*/true)) ||
            !pc_compat::test_fixtures::RunSelfWithEnvironment(kWriterLeaseProbeDirectory, directory.path.c_str(),
                L"--pso-writer-lease-blocked", 15000u)) {
            std::fprintf(stderr, "FAIL: competing PSO instance could not read or acquired write access\n");
            return false;
        }
        if (writer->StorePipeline(lastKey, realPso.Get()) != S_OK ||
            writer->SaveIfDirty(/*force=*/true) != S_OK) {
            return false;
        }
        writer.reset();
        if (!pc_compat::test_fixtures::RunSelfWithEnvironment(kWriterLeaseProbeDirectory, directory.path.c_str(),
                L"--pso-writer-lease-available", 15000u)) {
            std::fprintf(stderr, "FAIL: cache writer lease survived release\n");
            return false;
        }
        TranslatedPipelineLibrary successor(device, directory.path);
        loaded.Reset();
        if (FAILED(successor.Status()) || !successor.CanPersistToDisk() ||
            successor.TryLoadCompute(lastKey, csDesc, IID_PPV_ARGS(loaded.GetAddressOf())) != S_OK ||
            !loaded || SUCCEEDED(successor.TryLoadCompute(
                localKey, csDesc, IID_PPV_ARGS(loaded.ReleaseAndGetAddressOf())))) {
            std::fprintf(stderr, "FAIL: competing instance changed the published PSO snapshot\n");
            return false;
        }
    }

    // 3. forceRewrite=true actually rewrites an unchanged warm library.
    {
        auto warmLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (FAILED(warmLib->Status()) || !warmLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: warm reopen for forceRewrite test failed\n");
            return false;
        }
        if (warmLib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false) != S_FALSE) {
            std::fprintf(stderr, "FAIL: unchanged warm library unexpectedly saved without forceRewrite\n");
            return false;
        }
        if (warmLib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: SaveIfDirty(force=true, forceRewrite=true) failed to rewrite\n");
            return false;
        }
        // Store new key (including under concurrent readers), verify S_OK on first insert,
        // S_FALSE on duplicate, immediate dedup hit, and persistence on SaveIfDirty.
        const wchar_t* storeKey = L"C_test_store_and_dedup_0002";
        const HRESULT s1 = warmLib->StorePipelineWithFingerprint(storeKey, realPso.Get(), fp);
        const HRESULT s2 = warmLib->StorePipelineWithFingerprint(storeKey, realPso.Get(), fp);
        ComPtr<ID3D12PipelineState> loaded;
        bool fromDedup = false;
        if (s1 != S_OK || s2 != S_FALSE ||
            FAILED(warmLib->TryLoadCompute(storeKey, csDesc, IID_PPV_ARGS(loaded.GetAddressOf()), &fromDedup)) ||
            !loaded || !fromDedup) {
            std::fprintf(stderr, "FAIL: StorePipelineWithFingerprint return/dedup contract failed (s1=0x%08lX s2=0x%08lX dedup=%u)\n",
                         static_cast<unsigned long>(s1), static_cast<unsigned long>(s2), fromDedup ? 1u : 0u);
            return false;
        }
        std::atomic<bool> stopReaders{false};
        std::thread readerA([&] {
            while (!stopReaders.load(std::memory_order_relaxed)) {
                ComPtr<ID3D12PipelineState> p;
                (void)warmLib->TryLoadCompute(L"C_test_retryable_oom_0001", csDesc, IID_PPV_ARGS(p.GetAddressOf()));
            }
        });
        std::thread readerB([&] {
            while (!stopReaders.load(std::memory_order_relaxed)) {
                ComPtr<ID3D12PipelineState> p;
                (void)warmLib->TryLoadCompute(L"C_test_missing_probe_key", csDesc, IID_PPV_ARGS(p.GetAddressOf()));
            }
        });
        for (int i = 0; i < 8; ++i) {
            const std::wstring ck = L"C_test_contended_store_" + std::to_wstring(i);
            const HRESULT csHr = warmLib->StorePipelineWithFingerprint(ck.c_str(), realPso.Get(), fp);
            ComPtr<ID3D12PipelineState> dedupPso;
            bool hitDedup = false;
            if (csHr != S_OK ||
                FAILED(warmLib->TryLoadCompute(ck.c_str(), csDesc, IID_PPV_ARGS(dedupPso.GetAddressOf()), &hitDedup)) ||
                !dedupPso || !hitDedup) {
                stopReaders.store(true, std::memory_order_relaxed);
                readerA.join();
                readerB.join();
                std::fprintf(stderr, "FAIL: contended StorePipelineWithFingerprint failed on key %d (hr=0x%08lX dedup=%u)\n",
                             i, static_cast<unsigned long>(csHr), hitDedup ? 1u : 0u);
                return false;
            }
        }
        stopReaders.store(true, std::memory_order_relaxed);
        readerA.join();
        readerB.join();
        if (warmLib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false) != S_OK) {
            std::fprintf(stderr, "FAIL: SaveIfDirty after new store failed\n");
            return false;
        }
    }

    {
        TempDirGuard directory;
        if (directory.path.empty()) return false;
        using DiskMode = TranslatedPipelineLibrary::DiskMode;
        constexpr wchar_t previousKey[] = L"C_previous_prewarm_snapshot";
        constexpr wchar_t replacementKey[] = L"C_replacement_prewarm_snapshot";
        const auto absent = directory.path / L"readonly-absent";
        {
            TranslatedPipelineLibrary inspector(device, absent, 0u, 0u, true, DiskMode::ReadOnly);
            if (FAILED(inspector.Status()) || inspector.CanPersistToDisk() ||
                inspector.SaveIfDirty(true, true) != S_FALSE || std::filesystem::exists(absent)) {
                std::fprintf(stderr, "FAIL: read-only prewarm created a cache directory\n");
                return false;
            }
        }
        {
            TranslatedPipelineLibrary original(device, directory.path);
            if (FAILED(original.Status()) || original.StorePipeline(previousKey, realPso.Get()) != S_OK ||
                original.SaveIfDirty(true, true) != S_OK) return false;
        }
        auto canRead = [&](const wchar_t* key) {
            TranslatedPipelineLibrary inspector(device, directory.path, 0u, 0u, true, DiskMode::ReadOnly);
            ComPtr<ID3D12PipelineState> pso;
            return inspector.TryLoadCompute(key, csDesc, IID_PPV_ARGS(pso.GetAddressOf())) == S_OK && pso;
        };
        for (const bool commit : {false, true}) {
            TranslatedPipelineLibrary replacement(device, directory.path, 0u, 0u, false, DiskMode::DeferredPublish);
            if (FAILED(replacement.Status()) || replacement.StorePipeline(replacementKey, realPso.Get()) != S_OK ||
                replacement.SaveIfDirty(true, true) != S_FALSE || !canRead(previousKey) || canRead(replacementKey) ||
                (commit && replacement.PublishPrewarmSnapshot() != S_OK)) {
                std::fprintf(stderr, "FAIL: forced prewarm did not preserve the previous snapshot until commit\n");
                return false;
            }
        }
        if (canRead(previousKey) || !canRead(replacementKey)) {
            std::fprintf(stderr, "FAIL: explicit prewarm publish did not atomically replace the snapshot\n");
            return false;
        }
    }

    // Verify persisted contended stores load cleanly from disk after reopen.
    {
        auto verifyLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (FAILED(verifyLib->Status()) || !verifyLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: verifyLib reopen after contended store failed\n");
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            const std::wstring ck = L"C_test_contended_store_" + std::to_wstring(i);
            ComPtr<ID3D12PipelineState> diskPso;
            bool fromDedup = true;
            if (FAILED(verifyLib->TryLoadCompute(ck.c_str(), csDesc, IID_PPV_ARGS(diskPso.GetAddressOf()), &fromDedup)) ||
                !diskPso || fromDedup) {
                std::fprintf(stderr, "FAIL: persisted contended store %d missing on reopen\n", i);
                return false;
            }
        }
    }

    // 4. Shutdown cancels queued background prewarm while draining queued foreground work.
    {
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        // workerCount=1 -> single ColdCompile worker servicing both Phase 1 & Phase 2 sequentially.
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 1u);
        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool fgGateStarted = false;
        bool releaseFgGate = false;

        std::atomic<HRESULT> fgGateHr{E_UNEXPECTED};
        std::atomic<HRESULT> fgDrainHr{E_UNEXPECTED};
        std::atomic<HRESULT> bgCancelHr{E_UNEXPECTED};
        std::atomic<int> bgCompileCalls{0};
        std::mutex bgDoneMutex;
        std::condition_variable bgDoneCv;
        bool bgDone = false;

        PsoBuildPhaseCallbacks gatePhases{};
        gatePhases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            {
                const std::lock_guard lock(gateMutex);
                fgGateStarted = true;
            }
            gateCv.notify_all();
            std::unique_lock lock(gateMutex);
            gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseFgGate; });
            outPso = realPso;
            return S_OK;
        };
        gatePhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
            fgGateHr.store(hr, std::memory_order_release);
        };
        PsoBuildExecutionOptions highOpts{};
        highOpts.priority = PsoCompilePriority::High;
        if (FAILED(compiler->SubmitPhased(L"C_shutdown_fg_gate", std::move(gatePhases), highOpts))) {
            return false;
        }
        {
            std::unique_lock lock(gateMutex);
            if (!gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return fgGateStarted; })) {
                std::fprintf(stderr, "FAIL: shutdown fg gate never started\n");
                return false;
            }
        }

        PsoBuildPhaseCallbacks drainPhases{};
        drainPhases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            outPso = realPso;
            return S_OK;
        };
        drainPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
            fgDrainHr.store(hr, std::memory_order_release);
        };
        PsoBuildExecutionOptions normOpts{};
        normOpts.priority = PsoCompilePriority::Normal;
        if (FAILED(compiler->SubmitPhased(L"C_shutdown_fg_drain", std::move(drainPhases), normOpts))) {
            return false;
        }

        PsoBuildPhaseCallbacks bgPhases{};
        bgPhases.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            bgCompileCalls.fetch_add(1, std::memory_order_relaxed);
            outPso = realPso;
            return S_OK;
        };
        bgPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
            bgCancelHr.store(hr, std::memory_order_release);
            {
                const std::lock_guard lock(bgDoneMutex);
                bgDone = true;
            }
            bgDoneCv.notify_all();
        };
        PsoBuildExecutionOptions bgOpts{};
        bgOpts.priority = PsoCompilePriority::BackgroundPrewarm;
        if (FAILED(compiler->SubmitPhased(L"C_shutdown_bg_cancel", std::move(bgPhases), bgOpts))) {
            return false;
        }

        std::thread shutdownThread([&] { (void)compiler->Shutdown(); });
        {
            std::unique_lock lock(bgDoneMutex);
            if (!bgDoneCv.wait_for(lock, std::chrono::seconds(5), [&] { return bgDone; })) {
                std::fprintf(stderr, "FAIL: Shutdown did not cancel queued background job\n");
                {
                    const std::lock_guard gLock(gateMutex);
                    releaseFgGate = true;
                }
                gateCv.notify_all();
                shutdownThread.join();
                return false;
            }
        }
        {
            const std::lock_guard lock(gateMutex);
            releaseFgGate = true;
        }
        gateCv.notify_all();
        shutdownThread.join();

        if (bgCancelHr.load(std::memory_order_acquire) != HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) ||
            bgCompileCalls.load() != 0 ||
            fgGateHr.load(std::memory_order_acquire) != S_OK ||
            fgDrainHr.load(std::memory_order_acquire) != S_OK) {
            std::fprintf(stderr, "FAIL: Shutdown cancel/drain invariant failed (bg=0x%08lX bgCalls=%d gate=0x%08lX drain=0x%08lX)\n",
                         static_cast<unsigned long>(bgCancelHr.load()),
                         bgCompileCalls.load(),
                         static_cast<unsigned long>(fgGateHr.load()),
                         static_cast<unsigned long>(fgDrainHr.load()));
            return false;
        }
    }
    return true;
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC MakeMinimalGraphicsDesc(
    ID3D12RootSignature* root,
    const std::vector<uint8_t>& vsBytecode,
    const std::vector<uint8_t>& psBytecode,
    DXGI_FORMAT rtvFormat) noexcept
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = {vsBytecode.data(), vsBytecode.size()};
    desc.PS = {psBytecode.data(), psBytecode.size()};
    desc.BlendState.AlphaToCoverageEnable = FALSE;
    desc.BlendState.IndependentBlendEnable = FALSE;
    for (auto& rt : desc.BlendState.RenderTarget) {
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    desc.RasterizerState.FrontCounterClockwise = FALSE;
    desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.MultisampleEnable = FALSE;
    desc.RasterizerState.AntialiasedLineEnable = FALSE;
    desc.RasterizerState.ForcedSampleCount = 0u;
    desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    desc.DepthStencilState.DepthEnable = FALSE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.StencilEnable = FALSE;
    desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    const D3D12_DEPTH_STENCILOP_DESC keepOp{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    desc.DepthStencilState.FrontFace = keepOp;
    desc.DepthStencilState.BackFace = keepOp;
    desc.InputLayout = {nullptr, 0u};
    desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1u;
    desc.RTVFormats[0] = rtvFormat;
    desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1u, 0u};
    desc.NodeMask = 0u;
    desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    return desc;
}

bool CheckGraphicsFixedStatePadding()
{
    auto clean = MakeMinimalGraphicsDesc(nullptr, {}, {}, DXGI_FORMAT_R8G8B8A8_UNORM);
    clean.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    clean.DepthStencilState.DepthEnable = TRUE;
    auto dirty = clean;
    const auto writePadding = [](auto& value, size_t start, size_t end) {
        auto* bytes = reinterpret_cast<uint8_t*>(&value);
        std::fill(bytes + start, bytes + end, uint8_t{0xa5});
    };
    using Target = D3D12_RENDER_TARGET_BLEND_DESC;
    for (auto& target : dirty.BlendState.RenderTarget) {
        writePadding(target, offsetof(Target, RenderTargetWriteMask) + sizeof(UINT8), sizeof(Target));
    }
    using Depth = D3D12_DEPTH_STENCIL_DESC;
    writePadding(dirty.DepthStencilState,
        offsetof(Depth, StencilWriteMask) + sizeof(UINT8), offsetof(Depth, FrontFace));

    const auto key = [](const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, bool depthBounds) {
        const std::array<uint8_t, 32> hostIdentity{};
        const uint64_t hash = detail::HashGraphicsFixedState(desc, depthBounds);
        return BuildUnifiedGraphicsPsoCacheKey(L'G', hostIdentity, hash, false, 0u, false, nullptr, true);
    };
    const auto cleanKey = key(clean, true);
    for (UINT type : {0u,17u,19u,32u,UINT_MAX}) {
        auto guest=clean;
        guest.PrimitiveTopologyType=static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(type);
        if (key(guest,true)==cleanKey) {
            std::fprintf(stderr,"FAIL: topology %u aliases TRIANGLE before PSO lowering\n",type);
            return false;
        }
    }
    if (key(dirty, true) != cleanKey) {
        std::fprintf(stderr, "FAIL: graphics fixed-state padding changed the PSO key\n");
        return false;
    }
    if (key(clean, false) == cleanKey) {
        std::fprintf(stderr, "FAIL: changing depth bounds preserved the PSO key\n");
        return false;
    }
    dirty.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
    if (key(dirty, true) == cleanKey) {
        std::fprintf(stderr, "FAIL: changing the render target write mask preserved the PSO key\n");
        return false;
    }
    return true;
}

bool CheckGraphicsFourPhasePipeline(ID3D12Device* device)
{
    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> psBytecode;
    if (!CompileMinimalVs50(vsBytecode) || !CompileMinimalPs50(psBytecode)) {
        std::fprintf(stderr, "FAIL: could not compile minimal vs_5_0/ps_5_0 shaders\n");
        return false;
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> rootBlob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, rootBlob)) || !root) {
        std::fprintf(stderr, "FAIL: graphics 4-phase root signature intern failed\n");
        return false;
    }

    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        std::fprintf(stderr, "FAIL: CheckGraphicsFourPhasePipeline temp dir creation failed\n");
        return false;
    }

    const D3D12_GRAPHICS_PIPELINE_STATE_DESC descUnorm =
        MakeMinimalGraphicsDesc(root.Get(), vsBytecode, psBytecode, DXGI_FORMAT_R8G8B8A8_UNORM);
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC descFp16 =
        MakeMinimalGraphicsDesc(root.Get(), vsBytecode, psBytecode, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC descSrgb =
        MakeMinimalGraphicsDesc(root.Get(), vsBytecode, psBytecode, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);

    {
        // Exercise the same stream load/create/store path as the runtime,
        // including a second library instance for an actual disk load.
        TempDirGuard streams;
        ComPtr<ID3D12Device2> dev2;
        if (streams.path.empty() || !rootBlob || FAILED(device->QueryInterface(IID_PPV_ARGS(&dev2)))) return false;
        std::vector<uint8_t> bytes;
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root.Get());
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, descUnorm.VS);
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, descUnorm.PS);
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, descUnorm.DepthStencilState);
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, descUnorm.PrimitiveTopologyType);
        D3D12_RT_FORMAT_ARRAY targets{};
        targets.NumRenderTargets = 1;
        targets.RTFormats[0] = descUnorm.RTVFormats[0];
        AppendStreamSubobjectRaw(bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets);
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(), bytes.data()};
        uint64_t fingerprint = 0;
        const auto key = TranslatedPipelineLibrary::GraphicsStreamKey(stream, root.Get(), *rootBlob, false, fingerprint);
        if (key.empty()) return false;
        for (bool warm : {false, true}) {
            TranslatedPipelineLibrary library(device, streams.path);
            ComPtr<ID3D12PipelineState> first, second;
            if (library.IsWarmLibrary() != warm ||
                FAILED(library.CreateGraphicsStream(dev2.Get(), stream, key, fingerprint, first)) ||
                library.Telemetry().loadedCount != (warm ? 1u : 0u) ||
                FAILED(library.CreateGraphicsStream(dev2.Get(), stream, key, fingerprint, second)) ||
                !first || first.Get() != second.Get() || library.Telemetry().lazyDedupHitCount != 1u ||
                FAILED(library.SaveIfDirty(true))) {
                std::fprintf(stderr, "FAIL: graphics stream %s lookup or dedup\n", warm ? "warm" : "cold");
                return false;
            }
            pc_compat::scarlett_pipeline::GraphicsPipelineRegistry registry;
            ComPtr<ID3D12PipelineState> views[2];
            for (auto& view : views) {
                if (FAILED(pc_compat::scarlett_pipeline::GraphicsPipelineView::Create(
                        registry, first.Get(), root.Get(), root.Get(), IID_PPV_ARGS(&view), 0,
                        std::make_shared<TranslatedGraphicsPlan>()))) return false;
            }
            const GUID marker{0x4dc8163f, 0x2d4b, 0x4518, {0x84,0x54,0xce,0x8e,0x66,0x1c,0x56,0x88}};
            UINT size = 0;
            if (FAILED(views[0]->SetPrivateData(marker, sizeof(fingerprint), &fingerprint)) ||
                FAILED(views[0]->GetPrivateData(marker, &size, nullptr)) || size != sizeof(fingerprint) ||
                views[1]->GetPrivateData(marker, &size, nullptr) != DXGI_ERROR_NOT_FOUND ||
                first->GetPrivateData(marker, &size, nullptr) != DXGI_ERROR_NOT_FOUND) return false;
        }
    }

    const uint64_t fpUnorm = TranslatedPipelineLibrary::FingerprintGraphicsDesc(descUnorm);
    const uint64_t fpFp16 = TranslatedPipelineLibrary::FingerprintGraphicsDesc(descFp16);
    const uint64_t fpSrgb = TranslatedPipelineLibrary::FingerprintGraphicsDesc(descSrgb);
    if (fpUnorm == fpFp16 || fpUnorm == fpSrgb || fpFp16 == fpSrgb) {
        std::fprintf(stderr, "FAIL: graphics variant descriptors produced colliding fingerprints\n");
        return false;
    }

    std::array<uint8_t, 32> hostId{};
    hostId[0] = 0x5Au;
    hostId[31] = 0xA5u;
    const std::wstring keyUnorm = BuildUnifiedGraphicsPsoCacheKey(
        L'G', hostId, detail::HashGraphicsFixedState(descUnorm, false),
        false, 0ull, false, root.Get(), true);
    const std::wstring keyFp16 = BuildUnifiedGraphicsPsoCacheKey(
        L'G', hostId, detail::HashGraphicsFixedState(descFp16, false),
        false, 0ull, false, root.Get(), true);
    const std::wstring keySrgb = BuildUnifiedGraphicsPsoCacheKey(
        L'G', hostId, detail::HashGraphicsFixedState(descSrgb, false),
        false, 0ull, false, root.Get(), true);

    // Ensure deterministic frame wait budget for bounded lazy-wait checks.
    struct ScopedEnvRestore {
        const wchar_t* name = nullptr;
        bool hadValue = false;
        std::wstring prior;
        explicit ScopedEnvRestore(const wchar_t* envName, const wchar_t* newValue) : name(envName)
        {
            wchar_t buf[64]{};
            const DWORD len = GetEnvironmentVariableW(envName, buf, static_cast<DWORD>(std::size(buf)));
            if (len > 0u && len < std::size(buf)) {
                hadValue = true;
                prior.assign(buf, len);
            }
            SetEnvironmentVariableW(envName, newValue);
        }
        ~ScopedEnvRestore()
        {
            SetEnvironmentVariableW(name, hadValue ? prior.c_str() : nullptr);
        }
    } budgetEnv(L"PC_COMPAT_D3D12_PSO_WAIT_BUDGET_MS", L"500");
    NotifyPresentFrameEnd();
    {
        const uint64_t normalRem = RemainingFramePsoWaitBudgetUs(false);
        const uint64_t screenRem = RemainingFramePsoWaitBudgetUs(true);
        if (normalRem == 0ull || screenRem < normalRem) {
            std::fprintf(stderr, "FAIL: frame graphics PSO wait budget invalid (norm=%llu screen=%llu)\n",
                         static_cast<unsigned long long>(normalRem),
                         static_cast<unsigned long long>(screenRem));
            return false;
        }
        const uint64_t grantedUs = pso_internal::BeginBucketWaitSlice(
            pso_internal::PsoBudgetBucket::ScreenPassGraphics, 10000ull);
        if (grantedUs == 0ull) {
            std::fprintf(stderr, "FAIL: screen-pass graphics PSO wait slice granted zero wait window\n");
            return false;
        }
        pso_internal::EndBucketWaitSlice(pso_internal::PsoBudgetBucket::ScreenPassGraphics);
    }

    // 1. Sync 4-phase graphics execution (cold compile -> warm dedup hit -> inspectOnly miss)
    //    plus lazy async SubmitPhased with bounded wait, retryable OOM recovery, and sync dedup.
    {
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(lib->Status())) {
            std::fprintf(stderr, "FAIL: graphics 4-phase cold library open failed\n");
            return false;
        }

        ComPtr<ID3D12PipelineState> syncBuiltPso;
        {
            std::vector<PsoBuildStage> trace;
            HRESULT pubHr = E_FAIL;
            bool pubCache = true;
            bool pubDedup = true;
            PsoBuildPhaseCallbacks phases{};
            phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
                trace.push_back(PsoBuildStage::Prepare);
                return S_OK;
            };
            phases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso,
                                 bool& outDedup) -> HRESULT {
                trace.push_back(PsoBuildStage::TryLoad);
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyUnorm.c_str(), descUnorm, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                outPso.Reset();
                outDedup = false;
                return S_FALSE;
            };
            phases.compileAndStore = [&](TranslatedPipelineLibrary* activeLib,
                                         ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                trace.push_back(PsoBuildStage::CompileAndStore);
                const HRESULT createHr = device->CreateGraphicsPipelineState(
                    &descUnorm, IID_PPV_ARGS(outPso.GetAddressOf()));
                if (FAILED(createHr) || !outPso) {
                    return FAILED(createHr) ? createHr : E_FAIL;
                }
                if (activeLib) {
                    (void)activeLib->StorePipelineWithFingerprint(
                        keyUnorm.c_str(), outPso.Get(), fpUnorm);
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->storedLibrary = activeLib;
                    }
                }
                return S_OK;
            };
            phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                 bool fromCache, bool fromDedup) {
                trace.push_back(PsoBuildStage::Publish);
                pubHr = hr;
                syncBuiltPso = std::move(built);
                pubCache = fromCache;
                pubDedup = fromDedup;
            };
            const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/false);
            const std::vector<PsoBuildStage> expected = {
                PsoBuildStage::Prepare, PsoBuildStage::TryLoad,
                PsoBuildStage::CompileAndStore, PsoBuildStage::Publish};
            if (hr != S_OK || pubHr != S_OK || !syncBuiltPso ||
                trace != expected || pubCache || pubDedup) {
                std::fprintf(stderr, "FAIL: graphics sync cold miss violated 4-phase contract\n");
                return false;
            }
        }

        // Warm dedup hit via ExecutePsoBuildPhasesSync skips CompileAndStore.
        {
            std::vector<PsoBuildStage> trace;
            ComPtr<ID3D12PipelineState> hitPso;
            bool pubCache = false;
            bool pubDedup = false;
            PsoBuildPhaseCallbacks phases{};
            phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
                trace.push_back(PsoBuildStage::Prepare);
                return S_OK;
            };
            phases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso,
                                 bool& outDedup) -> HRESULT {
                trace.push_back(PsoBuildStage::TryLoad);
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyUnorm.c_str(), descUnorm, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                outPso.Reset();
                outDedup = false;
                return S_FALSE;
            };
            phases.compileAndStore = [&](TranslatedPipelineLibrary*,
                                         ComPtr<ID3D12PipelineState>&) -> HRESULT {
                trace.push_back(PsoBuildStage::CompileAndStore);
                return E_UNEXPECTED;
            };
            phases.publish = [&](HRESULT, ComPtr<ID3D12PipelineState> built,
                                 bool fromCache, bool fromDedup) {
                trace.push_back(PsoBuildStage::Publish);
                hitPso = std::move(built);
                pubCache = fromCache;
                pubDedup = fromDedup;
            };
            const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/false);
            const std::vector<PsoBuildStage> expected = {
                PsoBuildStage::Prepare, PsoBuildStage::TryLoad, PsoBuildStage::Publish};
            if (hr != S_OK || trace != expected || !pubCache || !pubDedup ||
                hitPso.Get() != syncBuiltPso.Get()) {
                std::fprintf(stderr, "FAIL: graphics sync warm dedup hit failed\n");
                return false;
            }
        }

        // Inline inspectOnly probe on uncached fp16 variant returns S_FALSE without compiling.
        {
            std::vector<PsoBuildStage> trace;
            HRESULT pubHr = E_FAIL;
            PsoBuildPhaseCallbacks phases{};
            phases.prepare = [&](TranslatedPipelineLibrary*) -> HRESULT {
                trace.push_back(PsoBuildStage::Prepare);
                return S_OK;
            };
            phases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso,
                                 bool& outDedup) -> HRESULT {
                trace.push_back(PsoBuildStage::TryLoad);
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyFp16.c_str(), descFp16, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            phases.compileAndStore = [&](TranslatedPipelineLibrary*,
                                         ComPtr<ID3D12PipelineState>&) -> HRESULT {
                trace.push_back(PsoBuildStage::CompileAndStore);
                return E_UNEXPECTED;
            };
            phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
                trace.push_back(PsoBuildStage::Publish);
                pubHr = hr;
            };
            const HRESULT hr = ExecutePsoBuildPhasesSync(lib.get(), phases, /*inspectOnly=*/true);
            const std::vector<PsoBuildStage> expected = {
                PsoBuildStage::Prepare, PsoBuildStage::TryLoad, PsoBuildStage::Publish};
            if (hr != S_FALSE || pubHr != S_FALSE || trace != expected) {
                std::fprintf(stderr, "FAIL: graphics inspectOnly warm probe violated contract\n");
                return false;
            }
        }

        // Lazy async SubmitPhased on fp16 variant: transient OOM -> clean recovery -> sync dedup.
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        {
            std::atomic<int> oomPublishCount{0};
            HRESULT oomPubHr = S_OK;
            PsoBuildPhaseCallbacks oomPhases{};
            oomPhases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                    ComPtr<ID3D12PipelineState>& outPso,
                                    bool& outDedup) -> HRESULT {
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyFp16.c_str(), descFp16, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            oomPhases.compileAndStore = [](TranslatedPipelineLibrary*,
                                           ComPtr<ID3D12PipelineState>&) -> HRESULT {
                return E_OUTOFMEMORY;
            };
            oomPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState>, bool, bool) {
                oomPubHr = hr;
                oomPublishCount.fetch_add(1, std::memory_order_acq_rel);
            };
            PsoBuildExecutionOptions lazyOpts{};
            lazyOpts.priority = PsoCompilePriority::High;
            lazyOpts.isScreenPass = true;
            lazyOpts.waitTimeoutMs = 2000u;
            const HRESULT subOomHr = compiler->SubmitPhased(keyFp16, std::move(oomPhases), lazyOpts);
            if (subOomHr != S_OK || oomPublishCount.load() != 1 ||
                oomPubHr != E_OUTOFMEMORY || !IsRetryablePsoCompileFailure(oomPubHr)) {
                std::fprintf(stderr, "FAIL: lazy graphics OOM retryable semantics failed (sub=0x%08lX pub=0x%08lX)\n",
                             static_cast<unsigned long>(subOomHr), static_cast<unsigned long>(oomPubHr));
                (void)compiler->Shutdown();
                return false;
            }

            // Retry succeeds within bounded wait and publishes exactly once before returning S_OK.
            std::atomic<int> okPublishCount{0};
            HRESULT okPubHr = E_FAIL;
            bool okFromCache = true;
            ComPtr<ID3D12PipelineState> lazyBuiltPso;
            PsoBuildPhaseCallbacks retryPhases{};
            retryPhases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                      ComPtr<ID3D12PipelineState>& outPso,
                                      bool& outDedup) -> HRESULT {
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyFp16.c_str(), descFp16, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            retryPhases.compileAndStore = [&](TranslatedPipelineLibrary* activeLib,
                                              ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                const HRESULT createHr = device->CreateGraphicsPipelineState(
                    &descFp16, IID_PPV_ARGS(outPso.GetAddressOf()));
                if (FAILED(createHr) || !outPso) {
                    return FAILED(createHr) ? createHr : E_FAIL;
                }
                if (activeLib) {
                    (void)activeLib->StorePipelineWithFingerprint(
                        keyFp16.c_str(), outPso.Get(), fpFp16);
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->storedLibrary = activeLib;
                    }
                }
                return S_OK;
            };
            retryPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                      bool fromCache, bool) {
                okPubHr = hr;
                okFromCache = fromCache;
                lazyBuiltPso = std::move(built);
                okPublishCount.fetch_add(1, std::memory_order_acq_rel);
            };
            const HRESULT subOkHr = compiler->SubmitPhased(keyFp16, std::move(retryPhases), lazyOpts);
            if (subOkHr != S_OK || okPublishCount.load() != 1 || okPubHr != S_OK ||
                !lazyBuiltPso || okFromCache) {
                std::fprintf(stderr, "FAIL: lazy graphics retry after OOM failed (sub=0x%08lX pub=0x%08lX)\n",
                             static_cast<unsigned long>(subOkHr), static_cast<unsigned long>(okPubHr));
                (void)compiler->Shutdown();
                return false;
            }

            // Follow-up sync=true SubmitPhased hits 128-shard dedup without recompiling.
            bool syncDedupCache = false;
            bool syncDedupHit = false;
            int syncCompileCalls = 0;
            ComPtr<ID3D12PipelineState> syncDedupPso;
            PsoBuildPhaseCallbacks syncPhases{};
            syncPhases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                     ComPtr<ID3D12PipelineState>& outPso,
                                     bool& outDedup) -> HRESULT {
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyFp16.c_str(), descFp16, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            syncPhases.compileAndStore = [&](TranslatedPipelineLibrary*,
                                             ComPtr<ID3D12PipelineState>&) -> HRESULT {
                ++syncCompileCalls;
                return E_UNEXPECTED;
            };
            syncPhases.publish = [&](HRESULT, ComPtr<ID3D12PipelineState> built,
                                     bool fromCache, bool fromDedup) {
                syncDedupPso = std::move(built);
                syncDedupCache = fromCache;
                syncDedupHit = fromDedup;
            };
            PsoBuildExecutionOptions syncOpts{};
            syncOpts.sync = true;
            syncOpts.priority = PsoCompilePriority::High;
            if (compiler->SubmitPhased(keyFp16, std::move(syncPhases), syncOpts) != S_OK ||
                syncCompileCalls != 0 || !syncDedupCache || !syncDedupHit ||
                syncDedupPso.Get() != lazyBuiltPso.Get()) {
                std::fprintf(stderr, "FAIL: lazy graphics sync=true dedup hit failed\n");
                (void)compiler->Shutdown();
                return false;
            }
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: graphics phase-1 compiler Shutdown failed\n");
            return false;
        }
    }

    // 2. Reopen warm .psolib: verify BackgroundPrewarm disk hit with kGraphicsPrewarmJobKeyPrefix
    //    and Host Normal prewarm cold compile with kHostGraphicsPrewarmJobKeyPrefix exclusion.
    const std::wstring bgPrewarmJobKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"test_disk_hit";
    const std::wstring hostPrewarmJobKey = std::wstring(kHostGraphicsPrewarmJobKeyPrefix) + L"0_test_srgb";
    {
        auto warmLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (FAILED(warmLib->Status()) || !warmLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: warm graphics .psolib reopen failed\n");
            return false;
        }
        auto compiler = std::make_shared<AsyncPsoCompiler>(warmLib, 2u);

        // BackgroundPrewarm disk hit on keyUnorm skips CompileAndStore and reports fromCache=true, fromDedup=false.
        {
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
            HRESULT pubHr = E_FAIL;
            bool pubCache = false;
            bool pubDedup = true;
            std::atomic<int> compileCalls{0};
            ComPtr<ID3D12PipelineState> diskPso;

            PsoBuildPhaseCallbacks bgPhases{};
            bgPhases.prepare = [](TranslatedPipelineLibrary*) -> HRESULT { return S_OK; };
            bgPhases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                   ComPtr<ID3D12PipelineState>& outPso,
                                   bool& outDedup) -> HRESULT {
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keyUnorm.c_str(), descUnorm, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            bgPhases.compileAndStore = [&](TranslatedPipelineLibrary*,
                                           ComPtr<ID3D12PipelineState>&) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_relaxed);
                return E_UNEXPECTED;
            };
            bgPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                   bool fromCache, bool fromDedup) {
                {
                    const std::lock_guard lock(m);
                    pubHr = hr;
                    pubCache = fromCache;
                    pubDedup = fromDedup;
                    diskPso = std::move(built);
                    done = true;
                }
                cv.notify_all();
            };
            PsoBuildExecutionOptions bgOpts{};
            bgOpts.priority = PsoCompilePriority::BackgroundPrewarm;
            if (FAILED(compiler->SubmitPhased(bgPrewarmJobKey, std::move(bgPhases), bgOpts))) {
                std::fprintf(stderr, "FAIL: graphics BackgroundPrewarm SubmitPhased failed\n");
                (void)compiler->Shutdown();
                return false;
            }
            {
                std::unique_lock lock(m);
                if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })) {
                    lock.unlock();
                    std::fprintf(stderr, "FAIL: graphics BackgroundPrewarm timed out\n");
                    (void)compiler->Shutdown();
                    return false;
                }
            }
            if (pubHr != S_OK || !diskPso || !pubCache || pubDedup || compileCalls.load() != 0) {
                std::fprintf(stderr, "FAIL: graphics BackgroundPrewarm disk hit failed (hr=0x%08lX cache=%u dedup=%u comp=%d)\n",
                             static_cast<unsigned long>(pubHr), pubCache ? 1u : 0u,
                             pubDedup ? 1u : 0u, compileCalls.load());
                (void)compiler->Shutdown();
                return false;
            }
        }

        // Host Normal prewarm cold compile stores under keySrgb (not hostPrewarmJobKey)
        // and marks ActiveCompileOutcome::storedLibrary to prevent synthetic-key fallback store.
        {
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
            HRESULT pubHr = E_FAIL;
            bool pubCache = true;
            ComPtr<ID3D12PipelineState> hostPso;

            PsoBuildPhaseCallbacks hostPhases{};
            hostPhases.prepare = [](TranslatedPipelineLibrary*) -> HRESULT { return S_OK; };
            hostPhases.tryLoad = [&](TranslatedPipelineLibrary* activeLib,
                                     ComPtr<ID3D12PipelineState>& outPso,
                                     bool& outDedup) -> HRESULT {
                if (activeLib && SUCCEEDED(activeLib->TryLoadGraphics(
                        keySrgb.c_str(), descSrgb, IID_PPV_ARGS(outPso.GetAddressOf()), &outDedup)) &&
                    outPso) {
                    return S_OK;
                }
                return S_FALSE;
            };
            hostPhases.compileAndStore = [&](TranslatedPipelineLibrary* activeLib,
                                             ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                const HRESULT createHr = device->CreateGraphicsPipelineState(
                    &descSrgb, IID_PPV_ARGS(outPso.GetAddressOf()));
                if (FAILED(createHr) || !outPso) {
                    return FAILED(createHr) ? createHr : E_FAIL;
                }
                if (activeLib) {
                    (void)activeLib->StorePipelineWithFingerprint(
                        keySrgb.c_str(), outPso.Get(), fpSrgb);
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->storedLibrary = activeLib;
                    }
                }
                return S_OK;
            };
            hostPhases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                     bool fromCache, bool) {
                {
                    const std::lock_guard lock(m);
                    pubHr = hr;
                    pubCache = fromCache;
                    hostPso = std::move(built);
                    done = true;
                }
                cv.notify_all();
            };
            PsoBuildExecutionOptions hostOpts{};
            hostOpts.priority = PsoCompilePriority::Normal;
            if (FAILED(compiler->SubmitPhased(hostPrewarmJobKey, std::move(hostPhases), hostOpts))) {
                std::fprintf(stderr, "FAIL: graphics host prewarm SubmitPhased failed\n");
                (void)compiler->Shutdown();
                return false;
            }
            {
                std::unique_lock lock(m);
                if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })) {
                    lock.unlock();
                    std::fprintf(stderr, "FAIL: graphics host prewarm timed out\n");
                    (void)compiler->Shutdown();
                    return false;
                }
            }
            if (pubHr != S_OK || !hostPso || pubCache) {
                std::fprintf(stderr, "FAIL: graphics host prewarm cold compile failed (hr=0x%08lX cache=%u)\n",
                             static_cast<unsigned long>(pubHr), pubCache ? 1u : 0u);
                (void)compiler->Shutdown();
                return false;
            }
        }

        // Verify real keySrgb hits dedup while synthetic job keys never enter dedup or disk cache.
        ComPtr<ID3D12PipelineState> dedupSrgb;
        bool srgbFromDedup = false;
        ComPtr<ID3D12PipelineState> bogusHost;
        if (FAILED(warmLib->TryLoadGraphics(
                keySrgb.c_str(), descSrgb, IID_PPV_ARGS(dedupSrgb.GetAddressOf()), &srgbFromDedup)) ||
            !dedupSrgb || !srgbFromDedup ||
            SUCCEEDED(warmLib->TryLoadGraphics(
                hostPrewarmJobKey.c_str(), descSrgb, IID_PPV_ARGS(bogusHost.GetAddressOf())))) {
            std::fprintf(stderr, "FAIL: host graphics prewarm key storage/exclusion violated\n");
            (void)compiler->Shutdown();
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: warm graphics compiler Shutdown failed\n");
            return false;
        }
    }

    // 3. Reopen persisted library and confirm real keySrgb loads from disk while synthetic keys stay absent.
    {
        auto verifyLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (FAILED(verifyLib->Status()) || !verifyLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: verify graphics .psolib reopen failed\n");
            return false;
        }
        ComPtr<ID3D12PipelineState> persistedSrgb;
        bool fromDedup = true;
        ComPtr<ID3D12PipelineState> leakedJob;
        if (FAILED(verifyLib->TryLoadGraphics(
                keySrgb.c_str(), descSrgb, IID_PPV_ARGS(persistedSrgb.GetAddressOf()), &fromDedup)) ||
            !persistedSrgb || fromDedup ||
            SUCCEEDED(verifyLib->TryLoadGraphics(
                hostPrewarmJobKey.c_str(), descSrgb, IID_PPV_ARGS(leakedJob.GetAddressOf()))) ||
            SUCCEEDED(verifyLib->TryLoadGraphics(
                bgPrewarmJobKey.c_str(), descUnorm, IID_PPV_ARGS(leakedJob.GetAddressOf())))) {
            std::fprintf(stderr, "FAIL: persisted graphics .psolib verification failed\n");
            return false;
        }
    }
    return true;
}

bool CheckSharedDemandOrder()
{
    using namespace pc_compat::translated_shader_cache;
    static_assert(pso_internal::NativeWorkerBudget(16, 0, false) == 8);
    static_assert(pso_internal::NativeWorkerBudget(16, 6, false) == 6);
    static_assert(pso_internal::NativeWorkerBudget(32, 64, false) == 8);
    static_assert(pso_internal::NativeWorkerBudget(16, 8, true) == 4);
    static_assert(pso_internal::NativeWorkerBudget(7, 0, false) == 3);
    static_assert(pso_internal::NativeWorkerBudget(0, 0, false) == 1);
    // A popped job is still outstanding, a cache hit counts exactly once,
    // and a second burst during the quiet interval resets the deadline.
    StartupPrewarm progress;
    // Include a driver hit and failures on either side of the lookup.
    const auto t = std::chrono::steady_clock::now();
    const auto us = std::chrono::microseconds(1);
    progress.RecordBuild(t, t+2*us, t+7*us, S_OK);
    progress.RecordBuild(t, {}, t+3*us, E_OUTOFMEMORY);
    progress.RecordBuild(t, t+4*us, t+5*us, E_FAIL);
    const auto costs = progress.Read();
    if (costs.stageUs != 9 || costs.pipelineUs != 6 || costs.stageFailures != 1 ||
        costs.pipelineFailures != 1 || costs.finished || costs.total || costs.failed) return false;
    if (progress.Read(20).held || !progress.Admit(100) || !progress.Admit(101)) return false;
    progress.OnPresent(110);
    {
        StartupPrewarm::WorkerScope cold(&progress);
        {
            StartupPrewarm::WorkerScope lookup(&progress);
            StartupPrewarm::WorkerScope unrelated(nullptr);
            const auto busy=progress.Read(115);
            if (busy.running!=2 || busy.Waiting()!=0 || busy.finished) return false;
        }
        // A requeued cache miss remains pending without occupying a worker.
        const auto queued=progress.Read(120);
        if (queued.running!=1 || queued.Waiting()!=1) return false;
    }
    progress.Finish(150,true,true);
    const auto pending=progress.Read(4000);
    if (!pending.held || pending.running || pending.Waiting()!=1) return false;
    progress.Finish(4100,true,false);
    if (!progress.Admit(7099)) return false;
    progress.Finish(7200,false,false);
    if (!progress.Read(10199).held) return false;
    progress.OnPresent(10200);
    const auto done=progress.Read(10200);
    if (done.held || done.total!=3 || done.finished!=3 || done.hits!=1 || done.failed!=1 ||
        done.pausedMs!=10100 || progress.Admit(10300) || progress.Read(10400).pausedMs!=10100)
        return false;
    // Initial empty gaps must not retire a batch before the first frame.
    StartupPrewarm bootstrap;
    if (!bootstrap.Admit(50)) return false;
    bootstrap.Finish(60,true,false);
    if (!bootstrap.Read(5000).held || !bootstrap.Admit(6000)) return false;
    bootstrap.Finish(7000,true,true);
    bootstrap.OnPresent(13000);
    bootstrap.OnPresent(14500);
    if (!bootstrap.Read(15999).held || !bootstrap.Read(23000).held) return false;
    {
        StartupPrewarm::StreamScope producer(bootstrap);
        bootstrap.OnPresent(23001);
        if (!bootstrap.Read(23001).held || !bootstrap.Admit(23002)) return false;
    }
    bootstrap.Finish(23003,true,false);
    bootstrap.OnPresent(26002);
    if (!bootstrap.Read(26002).held) return false;
    bootstrap.OnPresent(26003);
    if (bootstrap.Read(28000).held || bootstrap.Read(28000).pausedMs!=25953) return false;
    pc_compat::scarlett_pipeline::GraphicsPipelineRegistry registry;
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(pc_compat::scarlett_pipeline::GraphicsPipelineView::CreatePending(
            registry, nullptr, nullptr, IID_PPV_ARGS(pipeline.GetAddressOf())))) return false;

    // Native consumers must see the exact driver error, even after the
    // worker retires. A failed build cannot become an empty pageable.
    using View=pc_compat::scarlett_pipeline::GraphicsPipelineView;
    using Slot=pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::TranslatedOverlaySlot;
    ComPtr<ID3D12PipelineState> proxy;
    std::shared_ptr<Slot> slot;
    if (FAILED(View::CreatePending(registry,nullptr,nullptr,IID_PPV_ARGS(&proxy),0,{},&slot)) ||
        !slot) return false;
    const auto attempt=slot->BeginPrewarm({});
    if (!attempt || slot->BeginPrewarm({}) || slot->DemandStatus()!=E_PENDING) return false;
    slot->FinishLazyCompileFailure(attempt,DXGI_ERROR_UNSUPPORTED,true);
    ID3D12Pageable* native=nullptr;
    HRESULT status=S_OK;
    ComPtr<ID3DBlob> blob;
    if (!View::TryUnwrapPageable(proxy.Get(),native,&status) || native ||
        status!=DXGI_ERROR_UNSUPPORTED || proxy->GetCachedBlob(&blob)!=status || blob) return false;
    proxy.Reset();
    if (FAILED(View::CreatePending(registry,nullptr,nullptr,IID_PPV_ARGS(&proxy),0,{},&slot))) return false;
    slot->PublishLazyOverlay(slot->BeginPrewarm({}),{pipeline,{},{}});
    if (!View::TryUnwrapPageable(proxy.Get(),native,&status) || native!=pipeline.Get() || status!=S_OK)
        return false;

    // Pin the sole shared worker in a real lookup while both queues fill.
    // Only that worker writes the order, read after Shutdown has joined it.
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false, release = false, timedOut = false;
    std::array<unsigned, 4> order{};
    size_t count = 0;
    AsyncPsoCompiler compiler(nullptr, 1u, true);
    PsoBuildPhaseCallbacks gate{};
    gate.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
        std::unique_lock lock(mutex);
        entered = true;
        cv.notify_all();
        if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return release; })) {
            timedOut = true;
            return E_FAIL;
        }
        out = pipeline;
        return S_OK;
    };
    if (compiler.SubmitPhased(L"C_shared_gate", std::move(gate)) != S_FALSE) return false;
    struct ReleaseWorker {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release;
        void Open() const {
            const std::lock_guard lock(mutex);
            release = true;
            cv.notify_all();
        }
        ~ReleaseWorker() { Open(); }
    } worker{mutex, cv, release};
    {
        std::unique_lock lock(mutex);
        if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; })) return false;
    }
    const auto submit = [&](const wchar_t* key, unsigned id, bool load) {
        PsoBuildPhaseCallbacks phases{};
        auto execute = [&, id](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
            if (count < order.size()) order[count] = id;
            ++count;
            out = pipeline;
            return S_OK;
        };
        if (load) {
            phases.tryLoad = [execute](TranslatedPipelineLibrary* lib,
                                       ComPtr<ID3D12PipelineState>& out, bool&) { return execute(lib, out); };
        } else {
            phases.compileAndStore = execute;
        }
        return compiler.SubmitPhased(key, std::move(phases)) == S_FALSE;
    };
    if (!submit(L"C_load_first", 1u, true) || !submit(L"C_load_second", 3u, true) ||
        !submit(L"C_cold_first", 2u, false) || !submit(L"C_cold_second", 0u, false) ||
        !compiler.PriorityPromoteAtLeast(L"C_cold_first", PsoCompilePriority::High) ||
        !compiler.PriorityPromoteAtLeast(L"C_cold_second", PsoCompilePriority::High)) return false;
    const auto pool = compiler.WorkerPoolTelemetry();
    if (pool.cacheQueueDepth != 2u || pool.coldQueueDepth != 2u ||
        pool.cacheLoadWorkers || pool.screenWorkers || pool.coldCompileWorkers != 1u) return false;
    worker.Open();
    return SUCCEEDED(compiler.Shutdown()) && !timedOut && count == order.size() &&
        order == std::array<unsigned, 4>{0u, 1u, 2u, 3u};
}

bool CheckCoalescedFollowerPromotesOwner()
{
    using namespace pc_compat::translated_shader_cache;
    using pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;
    using pc_compat::scarlett_pipeline::GraphicsPipelineView;
    GraphicsPipelineRegistry registry;
    ComPtr<ID3D12PipelineState> pending;
    if (FAILED(GraphicsPipelineView::CreatePending(registry, nullptr, nullptr,
            IID_PPV_ARGS(pending.GetAddressOf())))) {
        return false;
    }

    std::mutex lock;
    std::condition_variable changed;
    std::array<bool, 2> entered{};
    std::array<bool, 2> release{};
    std::array<unsigned, 3> published{};
    std::array<unsigned, 3> ran{};
    std::array<unsigned, 2> order{};
    unsigned orderSize = 0u;
    bool markerPublished = false;
    bool good = true;
    AsyncPsoCompiler compiler(nullptr, 2u);
    struct ReleaseGates {
        std::mutex& lock;
        std::condition_variable& changed;
        std::array<bool, 2>& release;
        ~ReleaseGates()
        {
            {
                const std::lock_guard guard(lock);
                release.fill(true);
            }
            changed.notify_all();
        }
    } releaseGates{lock, changed, release};

    const auto miss = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) {
        return S_FALSE;
    };
    PsoBuildExecutionOptions normal{};
    for (size_t i = 0; i < entered.size(); ++i) {
        PsoBuildPhaseCallbacks phase{};
        phase.tryLoad = miss;
        phase.compileAndStore = [&, i](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
            std::unique_lock guard(lock);
            // A compiler waiting for a DXC slot must observe late promotion
            // through the same job, even after it left the scheduler queue.
            const auto* context = pso_internal::g_activeCompileOutcome;
            const auto* priority = context ? context->priority : nullptr;
            good = good && priority && priority->load() == PsoCompilePriority::Normal;
            entered[i] = true;
            changed.notify_all();
            changed.wait(guard, [&] { return release[i]; });
            good = good && priority &&
                priority->load() == (i == 0 ? PsoCompilePriority::High : PsoCompilePriority::Normal);
            out = pending;
            return S_OK;
        };
        if (FAILED(compiler.SubmitPhased(L"test_cold_gate_" + std::to_wstring(i), std::move(phase), normal))) {
            return false;
        }
    }

    const auto wait = [&](const auto& predicate) {
        std::unique_lock guard(lock);
        return changed.wait_for(guard, std::chrono::seconds(5), predicate);
    };
    if (!wait([&] { return entered[0] && entered[1]; })) return false;
    if (!compiler.PriorityPromoteAtLeast(L"test_cold_gate_0", PsoCompilePriority::High)) return false;

    constexpr unsigned kEarlierNormal = 0u, kOwner = 1u, kFollower = 2u;
    const std::wstring canon = L"C_test_canonical_after_coalescence";
    const std::wstring follower = L"lazy_compute_job_test_after_coalescence";
    const auto submit = [&](unsigned id, const std::wstring& key) {
        PsoBuildPhaseCallbacks phase{};
        phase.tryLoad = miss;
        if (id == kFollower) phase.resolveColdKey = [canon] { return canon; };
        phase.compileAndStore = [&, id](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
            const std::lock_guard guard(lock);
            ++ran[id];
            if (orderSize < order.size()) order[orderSize++] = id;
            out = pending;
            return S_OK;
        };
        phase.publish = [&, id](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
            {
                const std::lock_guard guard(lock);
                good = good && hr == S_OK && built.Get() == pending.Get();
                ++published[id];
            }
            changed.notify_all();
        };
        return SUCCEEDED(compiler.SubmitPhased(key, std::move(phase), normal));
    };
    if (!submit(kEarlierNormal, L"C_test_earlier_normal") ||
        !submit(kOwner, canon) || !submit(kFollower, follower)) {
        return false;
    }

    // One FIFO cache worker, with both cold workers occupied, can reach this
    // marker only after the owner's cold admission and the follower's rekey.
    PsoBuildPhaseCallbacks marker{};
    marker.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
        out = pending;
        return S_OK;
    };
    marker.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
        {
            const std::lock_guard guard(lock);
            markerPublished = hr == S_OK && built.Get() == pending.Get();
        }
        changed.notify_all();
    };
    if (FAILED(compiler.SubmitPhased(L"C_test_after_follower_rekey", std::move(marker), normal)) ||
        !wait([&] { return markerPublished; }) ||
        !compiler.PriorityPromoteAtLeast(follower, PsoCompilePriority::High)) {
        return false;
    }

    // Release only one cold worker so recorded start order is unambiguous.
    {
        const std::lock_guard guard(lock);
        release[0] = true;
    }
    changed.notify_all();
    if (!wait([&] { return published[0] && published[1] && published[2]; })) return false;
    {
        const std::lock_guard guard(lock);
        release[1] = true;
    }
    changed.notify_all();
    if (compiler.PriorityPromoteAtLeast(follower, PsoCompilePriority::High) ||
        FAILED(compiler.Shutdown())) {
        return false;
    }
    return good && orderSize == 2u && order[0] == kOwner && order[1] == kEarlierNormal &&
        ran == std::array<unsigned, 3>{1u, 1u, 0u} &&
        published == std::array<unsigned, 3>{1u, 1u, 1u};
}

bool CheckCoalescedPublishWaitsForPriorCallback()
{
    pc_compat::scarlett_pipeline::GraphicsPipelineRegistry registry;
    ComPtr<ID3D12PipelineState> pending;
    if (FAILED(pc_compat::scarlett_pipeline::GraphicsPipelineView::CreatePending(
            registry, nullptr, nullptr, IID_PPV_ARGS(pending.GetAddressOf())))) {
        return false;
    }

    enum Stage : size_t { Cold, FirstPublish };
    std::mutex lock;
    std::condition_variable changed;
    std::array<unsigned, 2> entered{};
    std::array<bool, 2> released{};
    std::array<unsigned, 2> delivered{};
    unsigned duplicatePrepares = 0u;
    bool exact = true;
    const auto gate = [&](Stage stage) {
        std::unique_lock guard(lock);
        ++entered[stage];
        changed.notify_all();
        changed.wait(guard, [&] { return released[stage]; });
    };
    const auto release = [&](Stage stage) {
        const std::lock_guard guard(lock);
        released[stage] = true;
        changed.notify_all();
    };
    const auto wait = [&](const auto& predicate) {
        std::unique_lock guard(lock);
        return changed.wait_for(guard, std::chrono::seconds(5), predicate);
    };
    const auto deliver = [&](unsigned caller, HRESULT hr, ID3D12PipelineState* built, bool fromCache, bool fromDedup) {
        const std::lock_guard guard(lock);
        exact = exact && hr == S_OK && built == pending.Get() && !fromCache && !fromDedup;
        exact = exact && (caller == 0u || delivered[0] == 1u);
        ++delivered[caller];
        changed.notify_all();
    };

    AsyncPsoCompiler compiler(nullptr, 1u);
    struct ReleaseGates {
        std::mutex& lock;
        std::condition_variable& changed;
        std::array<bool, 2>& released;
        ~ReleaseGates()
        {
            const std::lock_guard guard(lock);
            released.fill(true);
            changed.notify_all();
        }
    } cleanup{lock, changed, released};

    const std::wstring key = L"C_test_coalesced_publish_gate";
    PsoBuildExecutionOptions options{};
    // An ordinary queued background job can be cancelled on teardown if the
    // machine never has room to start cold work.
    options.priority = PsoCompilePriority::BackgroundPrewarm;
    PsoBuildPhaseCallbacks owner{};
    owner.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) { return S_FALSE; };
    owner.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
        gate(Cold);
        out = pending;
        return S_OK;
    };
    owner.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool fromCache, bool fromDedup) {
        gate(FirstPublish);
        deliver(0u, hr, built.Get(), fromCache, fromDedup);
    };
    if (compiler.SubmitPhased(key, std::move(owner), options) != S_FALSE ||
        !wait([&] { return entered[Cold] != 0u; })) {
        return false;
    }

    PsoBuildPhaseCallbacks follower{};
    follower.prepare = [&](TranslatedPipelineLibrary*) {
        const std::lock_guard guard(lock);
        ++duplicatePrepares;
        return S_OK;
    };
    follower.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
        out = pending;
        return S_OK;
    };
    follower.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool fromCache, bool fromDedup) {
        deliver(1u, hr, built.Get(), fromCache, fromDedup);
    };
    if (compiler.SubmitPhased(key, std::move(follower), options) != S_FALSE) return false;
    {
        const std::lock_guard guard(lock);
        if (entered[Cold] != 1u || entered[FirstPublish] || delivered[0] || delivered[1]) return false;
    }
    release(Cold);

    // Reaching the first publish callback proves compileAndStore has returned.
    if (!wait([&] { return entered[FirstPublish] != 0u; })) return false;
    {
        const std::lock_guard guard(lock);
        if (entered[FirstPublish] != 1u || delivered[0] || delivered[1] || duplicatePrepares) return false;
    }
    release(FirstPublish);
    if (!wait([&] { return delivered[0] && delivered[1]; }) || FAILED(compiler.Shutdown())) return false;
    return exact && !duplicatePrepares && entered[Cold] == 1u && entered[FirstPublish] == 1u &&
        delivered == std::array<unsigned, 2>{1u, 1u};
}

enum class ShutdownForegroundOutcome { Miss, Hit, Coalesced };

pc_compat::test_runner::CaseResult CheckShutdownDrainsPendingForegroundPhase1(
    ShutdownForegroundOutcome outcome = ShutdownForegroundOutcome::Miss)
{
    using pc_compat::test_runner::CaseResult;
    const bool cacheHit = outcome == ShutdownForegroundOutcome::Hit;
    const bool coalesced = outcome == ShutdownForegroundOutcome::Coalesced;
    pc_compat::scarlett_pipeline::GraphicsPipelineRegistry registry;
    ComPtr<ID3D12PipelineState> pending;
    if (FAILED(pc_compat::scarlett_pipeline::GraphicsPipelineView::CreatePending(
            registry, nullptr, nullptr, IID_PPV_ARGS(pending.GetAddressOf())))) {
        return CaseResult::Fail("could not create the CPU pipeline fixture");
    }

    struct ThreadHandle {
        HANDLE value = nullptr;
        ~ThreadHandle() { if (value) CloseHandle(value); }
    } coldThread, prepareThread;
    std::mutex lock;
    std::condition_variable changed;
    enum Caller : size_t { Seed, Foreground, Background };
    struct Reply {
        unsigned calls = 0u;
        HRESULT hr = E_UNEXPECTED;
        ID3D12PipelineState* pipeline = nullptr;
    };
    std::array<Reply, 3> replies{};
    DWORD coldTid = 0u;
    DWORD prepareTid = 0u;
    bool prepareReleased = false;
    bool prepareExpired = false;
    bool ownerReleased = false;
    unsigned ownerCompiles = 0u;
    unsigned foregroundLoads = 0u;
    unsigned foregroundResolves = 0u;
    unsigned foregroundCompiles = 0u;
    unsigned backgroundLoads = 0u;
    HRESULT shutdownHr = E_UNEXPECTED;
    const auto await = [&](const auto& predicate) {
        std::unique_lock guard(lock);
        return changed.wait_for(guard, std::chrono::seconds(4), predicate);
    };
    const auto releasePrepare = [&](bool releaseOwner = false) {
        const std::lock_guard guard(lock);
        prepareReleased = true;
        if (releaseOwner) ownerReleased = true;
        changed.notify_all();
    };
    const auto publish = [&](Caller caller) {
        return [&, caller](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
            const std::lock_guard guard(lock);
            auto& reply = replies[caller];
            ++reply.calls;
            reply.hr = hr;
            reply.pipeline = built.Get();
            changed.notify_all();
        };
    };

    // Two regular cold slots, one cache worker. The only seed creates just
    // one cold worker; the foreground Prepare gate occupies the cache worker.
    AsyncPsoCompiler compiler(nullptr, 2u);
    std::jthread shutdown;
    struct ReleaseGate {
        decltype(releasePrepare)& release;
        ~ReleaseGate() { release(true); }
    } cleanup{releasePrepare};

    constexpr auto ownerKey = L"C_test_shutdown_seed";
    PsoBuildPhaseCallbacks seed{};
    seed.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
        std::unique_lock guard(lock);
        ++ownerCompiles;
        coldTid = GetCurrentThreadId();
        if (!coldThread.value) coldThread.value = OpenThread(SYNCHRONIZE, FALSE, coldTid);
        if (coalesced) {
            changed.notify_all();
            changed.wait(guard, [&] { return ownerReleased; });
        }
        out = pending;
        return S_OK;
    };
    seed.publish = publish(Seed);
    PsoBuildExecutionOptions backgroundOptions{};
    backgroundOptions.priority = PsoCompilePriority::BackgroundPrewarm;
    if (compiler.SubmitPhased(ownerKey, std::move(seed),
            coalesced ? PsoBuildExecutionOptions{} : backgroundOptions) != S_FALSE ||
        !await([&] { return coalesced ? coldTid != 0u : replies[Seed].calls != 0u; })) {
        return CaseResult::Blocked("cold worker did not reach the selected observation point");
    }
    {
        const std::lock_guard guard(lock);
        if (!coldThread.value) return CaseResult::Blocked("could not observe the owned cold worker");
        if (!coalesced &&
            (replies[Seed].calls != 1u || replies[Seed].hr != S_OK || replies[Seed].pipeline != pending.Get())) {
            return CaseResult::Fail("cold seed did not publish the expected pipeline");
        }
    }

    PsoBuildPhaseCallbacks foreground{};
    foreground.prepare = [&](TranslatedPipelineLibrary*) {
        std::unique_lock guard(lock);
        prepareTid = GetCurrentThreadId();
        if (coalesced && !prepareThread.value) prepareThread.value = OpenThread(SYNCHRONIZE, FALSE, prepareTid);
        changed.notify_all();
        prepareExpired = !changed.wait_for(guard, std::chrono::seconds(12), [&] { return prepareReleased; });
        return S_OK;
    };
    foreground.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
        const std::lock_guard guard(lock);
        ++foregroundLoads;
        if (!cacheHit) return S_FALSE;
        out = pending;
        return S_OK;
    };
    foreground.compileAndStore = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
        const std::lock_guard guard(lock);
        ++foregroundCompiles;
        out = pending;
        return S_OK;
    };
    foreground.publish = publish(Foreground);
    if (coalesced) {
        foreground.resolveColdKey = [&, ownerKey] {
            const std::lock_guard guard(lock);
            ++foregroundResolves;
            return std::wstring(ownerKey);
        };
    }
    if (compiler.SubmitPhased(L"C_test_shutdown_foreground", std::move(foreground)) != S_FALSE ||
        !await([&] { return prepareTid != 0u; })) {
        return CaseResult::Blocked("foreground Prepare did not enter its gate");
    }
    if (prepareTid == coldTid) return CaseResult::Fail("foreground did not run on a separate cache worker");

    PsoBuildPhaseCallbacks background{};
    background.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
        const std::lock_guard guard(lock);
        ++backgroundLoads;
        out = pending;
        return S_OK;
    };
    background.publish = publish(Background);
    if (compiler.SubmitPhased(L"C_test_shutdown_background", std::move(background), backgroundOptions) != S_FALSE) {
        return CaseResult::Fail("background cancellation marker was not queued");
    }
    shutdown = std::jthread([&] { shutdownHr = compiler.Shutdown(); });
    if (!await([&] { return replies[Background].calls != 0u; })) {
        return CaseResult::Blocked("did not observe shutdown cancelling queued background work");
    }
    {
        const std::lock_guard guard(lock);
        if (replies[Background].hr != HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) ||
            backgroundLoads || foregroundLoads || prepareExpired) {
            return CaseResult::Fail("background cancellation did not precede the held foreground cache work");
        }
    }
    DWORD coldState = WAIT_TIMEOUT;
    if (coalesced) {
        // Observe the foreground cache worker leaving after the handoff,
        // while the canonical cold compile still cannot publish.
        releasePrepare();
        if (!prepareThread.value || WaitForSingleObject(prepareThread.value, 4000u) != WAIT_OBJECT_0) {
            return CaseResult::Blocked("could not observe the cache worker finish its shutdown handoff");
        }
        const auto handoffPool = compiler.WorkerPoolTelemetry();
        const std::lock_guard guard(lock);
        if (prepareExpired) return CaseResult::Blocked("foreground Prepare gate expired");
        if (foregroundLoads != 1u || foregroundResolves != 1u || foregroundCompiles ||
            replies[Seed].calls || replies[Foreground].calls || handoffPool.coldQueueDepth) {
            return CaseResult::Fail("foreground alias did not join the held canonical compile");
        }
        ownerReleased = true;
        changed.notify_all();
    } else {
        coldState = WaitForSingleObject(coldThread.value, 1500u);
        releasePrepare();
    }
    shutdown.join();
    const auto pool = compiler.WorkerPoolTelemetry();

    if (prepareExpired || (coldState != WAIT_OBJECT_0 && coldState != WAIT_TIMEOUT)) {
        return CaseResult::Blocked("could not observe the handoff while the Prepare gate was held");
    }
    if (FAILED(shutdownHr) || replies[Background].calls != 1u || replies[Background].pipeline || backgroundLoads) {
        return CaseResult::Fail("shutdown did not preserve the background cancellation contract");
    }
    if (coalesced) {
        if (ownerCompiles != 1u || foregroundLoads != 1u || foregroundResolves != 1u || foregroundCompiles ||
            replies[Seed].calls != 1u || replies[Seed].hr != S_OK || replies[Seed].pipeline != pending.Get() ||
            replies[Foreground].calls != 1u || replies[Foreground].hr != S_OK ||
            replies[Foreground].pipeline != pending.Get() || pool.cacheQueueDepth || pool.coldQueueDepth) {
            return CaseResult::Fail("coalesced foreground subscribers did not complete exactly once at shutdown");
        }
        return CaseResult::Pass("two accepted foreground keys shared one compile during shutdown");
    }
    if (cacheHit && coldState == WAIT_OBJECT_0) {
        return CaseResult::Fail("cold worker exited before the held foreground cache outcome");
    }
    if (!cacheHit && coldState == WAIT_OBJECT_0 && foregroundLoads == 1u && !foregroundCompiles &&
        !replies[Foreground].calls && pool.coldQueueDepth == 1u) {
        return CaseResult::Fail("cold worker exited while foreground Prepare was held; its cache miss remained queued");
    }
    if (!cacheHit && coldState == WAIT_TIMEOUT && !replies[Foreground].calls && !foregroundCompiles) {
        return CaseResult::Blocked("foreground was not delivered, but early cold-worker exit was not observed");
    }
    if (foregroundLoads != (cacheHit ? 1u : 2u) || foregroundCompiles != (cacheHit ? 0u : 1u) ||
        replies[Foreground].calls != 1u || replies[Foreground].hr != S_OK ||
        replies[Foreground].pipeline != pending.Get() || pool.coldQueueDepth) {
        return CaseResult::Fail("accepted foreground PSO did not complete exactly once at shutdown");
    }
    return CaseResult::Pass(cacheHit ? "foreground cache hit released shutdown waiters" :
                                     "accepted foreground cache miss completed during shutdown");
}

bool CheckUrgentDemandCoalescingAndTelemetryParity(
    ID3D12Device* device,
    const std::vector<uint8_t>& csBytecode)
{
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> blob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, blob)) || !root) {
        std::fprintf(stderr, "FAIL: urgent/coalesce test root signature creation failed\n");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    csDesc.pRootSignature = root.Get();
    csDesc.CS = {csBytecode.data(), csBytecode.size()};
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(csDesc);

    ComPtr<ID3D12PipelineState> realPso;
    if (FAILED(device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(realPso.GetAddressOf()))) ||
        !realPso) {
        std::fprintf(stderr, "FAIL: urgent/coalesce test WARP PSO creation failed\n");
        return false;
    }

    // 1. Verify 128-way dedup hit resolves through both TryLoadCompute overloads.
    {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(lib->Status())) {
            std::fprintf(stderr, "FAIL: dedup telemetry test library init failed\n");
            return false;
        }
        const std::wstring key = L"C_dedup_single_count_key";
        if (FAILED(lib->StorePipelineWithFingerprint(key.c_str(), realPso.Get(), fp))) {
            std::fprintf(stderr, "FAIL: dedup telemetry store failed\n");
            return false;
        }
        ComPtr<ID3D12PipelineState> loaded;
        bool fromDedup = false;
        if (FAILED(lib->TryLoadCompute(key.c_str(), csDesc, IID_PPV_ARGS(loaded.GetAddressOf()), &fromDedup)) ||
            !loaded || !fromDedup) {
            std::fprintf(stderr, "FAIL: dedup telemetry TryLoadCompute did not hit dedup\n");
            return false;
        }
        // A conflicting request must leave the original resident entry intact.
        ComPtr<ID3D12PipelineState> conflict;
        bool conflictHit = true;
        const auto beforeConflict = lib->Telemetry().fingerprintConflictCount;
        const auto wrongFp = fp == 1ull ? 2ull : 1ull;
        if (lib->TryLoadComputeWithFingerprint(key.c_str(), csDesc, wrongFp,
                IID_PPV_ARGS(conflict.GetAddressOf()), &conflictHit) != S_FALSE ||
            conflict || conflictHit || lib->Telemetry().fingerprintConflictCount != beforeConflict + 1) {
            std::fprintf(stderr, "FAIL: fingerprint conflict must be a single cache miss\n");
            return false;
        }
        // The fingerprint-taking overload with the preparation-time fingerprint
        // must resolve to the identical dedup entry.
        ComPtr<ID3D12PipelineState> loadedWithFp;
        bool dedupWithFp = false;
        if (FAILED(lib->TryLoadComputeWithFingerprint(key.c_str(), csDesc, fp,
                IID_PPV_ARGS(loadedWithFp.GetAddressOf()), &dedupWithFp)) ||
            !loadedWithFp || !dedupWithFp) {
            std::fprintf(stderr, "FAIL: dedup telemetry TryLoadComputeWithFingerprint did not hit dedup\n");
            return false;
        }
    }

    // 2. Verify PriorityPromoteAtLeast(key, High) upgrades an already-High heavy/slow job to ColdHighWait
    //    front and bypasses allowHeavyFg throttling ahead of an earlier non-urgent High job.
    {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        // workerCount=2 => 2 ColdCompile workers (maxColdHeavyForeground=1) + 1 CacheLoad worker.
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool heavyGateStarted = false;
        bool lightGateStarted = false;
        bool releaseHeavyGate = false;
        bool releaseLightGate = false;
        std::atomic<int> phase1Done{0};
        std::mutex orderMutex;
        std::condition_variable orderCv;
        std::vector<int> compileOrder;
        int publishedCount = 0;

        auto submitGate = [&](const std::wstring& key, bool isHeavy) -> HRESULT {
            PsoBuildPhaseCallbacks ph{};
            ph.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                return S_FALSE;
            };
            ph.compileAndStore = [&, isHeavy](TranslatedPipelineLibrary*,
                                              ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                {
                    const std::lock_guard lock(gateMutex);
                    if (isHeavy) heavyGateStarted = true;
                    else lightGateStarted = true;
                }
                gateCv.notify_all();
                std::unique_lock lock(gateMutex);
                gateCv.wait_for(lock, std::chrono::seconds(5), [&] {
                    return isHeavy ? releaseHeavyGate : releaseLightGate;
                });
                outPso = realPso;
                return S_OK;
            };
            PsoBuildExecutionOptions opt{};
            opt.priority = PsoCompilePriority::Normal;
            opt.isHeavyOrSlow = isHeavy;
            return compiler->SubmitPhased(key, std::move(ph), opt);
        };

        if (FAILED(submitGate(L"C_gate_heavy", true)) || FAILED(submitGate(L"C_gate_light", false))) {
            std::fprintf(stderr, "FAIL: urgent promote gate submit failed\n");
            (void)compiler->Shutdown();
            return false;
        }
        {
            std::unique_lock lock(gateMutex);
            if (!gateCv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return heavyGateStarted && lightGateStarted; })) {
                lock.unlock();
                std::fprintf(stderr, "FAIL: urgent promote gates did not start\n");
                (void)compiler->Shutdown();
                return false;
            }
        }

        auto submitCandidate = [&](const std::wstring& key, int id, bool isHeavy) -> HRESULT {
            PsoBuildPhaseCallbacks ph{};
            ph.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                phase1Done.fetch_add(1, std::memory_order_acq_rel);
                return S_FALSE;
            };
            ph.compileAndStore = [&, id](TranslatedPipelineLibrary*,
                                         ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                {
                    const std::lock_guard lock(orderMutex);
                    compileOrder.push_back(id);
                }
                orderCv.notify_all();
                if (id == 1) {
                    // Release the heavy gate only after the promoted heavy job starts running.
                    const std::lock_guard glock(gateMutex);
                    releaseHeavyGate = true;
                    gateCv.notify_all();
                }
                outPso = realPso;
                return S_OK;
            };
            ph.publish = [&](HRESULT, ComPtr<ID3D12PipelineState>, bool, bool) {
                {
                    const std::lock_guard lock(orderMutex);
                    ++publishedCount;
                }
                orderCv.notify_all();
            };
            PsoBuildExecutionOptions opt{};
            opt.priority = PsoCompilePriority::High;
            opt.isScreenPass = true;
            opt.isHeavyOrSlow = isHeavy;
            return compiler->SubmitPhased(key, std::move(ph), opt);
        };

        const std::wstring firstHighKey = L"C_high_non_urgent_first";
        const std::wstring promotedHeavyKey = L"C_high_heavy_promoted_second";
        if (FAILED(submitCandidate(firstHighKey, 0, false)) ||
            FAILED(submitCandidate(promotedHeavyKey, 1, true))) {
            std::fprintf(stderr, "FAIL: urgent promote candidate submit failed\n");
            {
                const std::lock_guard lock(gateMutex);
                releaseHeavyGate = true;
                releaseLightGate = true;
            }
            gateCv.notify_all();
            (void)compiler->Shutdown();
            return false;
        }

        // Wait until both candidates finish Phase 1 and sit in ColdHigh.
        const auto pollBegin = std::chrono::steady_clock::now();
        while (phase1Done.load(std::memory_order_acquire) < 2 ||
               compiler->WorkerPoolTelemetry().screenQueueDepth < 2u ||
               compiler->WorkerPoolTelemetry().cacheQueueDepth != 0u) {
            if (std::chrono::steady_clock::now() - pollBegin > std::chrono::seconds(5)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (phase1Done.load(std::memory_order_acquire) < 2 ||
            compiler->WorkerPoolTelemetry().screenQueueDepth < 2u) {
            std::fprintf(stderr, "FAIL: urgent promote candidates did not reach ColdHigh queue\n");
            {
                const std::lock_guard lock(gateMutex);
                releaseHeavyGate = true;
                releaseLightGate = true;
            }
            gateCv.notify_all();
            (void)compiler->Shutdown();
            return false;
        }

        const bool promoted = compiler->PriorityPromoteAtLeast(promotedHeavyKey, PsoCompilePriority::High);
        // Release only the light gate while heavyGate remains active (allowHeavyFg == false).
        {
            const std::lock_guard lock(gateMutex);
            releaseLightGate = true;
        }
        gateCv.notify_all();

        {
            std::unique_lock lock(orderMutex);
            if (!orderCv.wait_for(lock, std::chrono::seconds(5), [&] { return publishedCount == 2; })) {
                lock.unlock();
                {
                    const std::lock_guard glock(gateMutex);
                    releaseHeavyGate = true;
                }
                gateCv.notify_all();
                std::fprintf(stderr, "FAIL: urgent promote candidates timed out\n");
                (void)compiler->Shutdown();
                return false;
            }
        }
        if (!promoted || compileOrder.size() != 2u || compileOrder[0] != 1 || compileOrder[1] != 0) {
            std::fprintf(stderr,
                "FAIL: PriorityPromoteAtLeast(High) did not preempt ColdHigh/heavy throttle (promoted=%u order=%zu:%d,%d)\n",
                promoted ? 1u : 0u, compileOrder.size(),
                compileOrder.size() > 0u ? compileOrder[0] : -1,
                compileOrder.size() > 1u ? compileOrder[1] : -1);
            (void)compiler->Shutdown();
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: urgent promote compiler Shutdown failed\n");
            return false;
        }
    }

    // 3. Verify Phase 1->2 resolveColdKey bidirectional coalescing (prewarm->demand and demand->prewarm).
    {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);

        auto runGateBlock = [&](std::mutex& gm, std::condition_variable& gcv,
                                int& started, bool& release, const wchar_t* prefix) -> bool {
            for (int g = 0; g < 2; ++g) {
                PsoBuildPhaseCallbacks ph{};
                ph.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                    return S_FALSE;
                };
                ph.compileAndStore = [&, realPso](TranslatedPipelineLibrary*,
                                                  ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                    {
                        const std::lock_guard lock(gm);
                        ++started;
                    }
                    gcv.notify_all();
                    std::unique_lock lock(gm);
                    gcv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
                    outPso = realPso;
                    return S_OK;
                };
                PsoBuildExecutionOptions opt{};
                opt.priority = PsoCompilePriority::Normal;
                if (FAILED(compiler->SubmitPhased(std::wstring(prefix) + std::to_wstring(g),
                                                  std::move(ph), opt))) {
                    return false;
                }
            }
            std::unique_lock lock(gm);
            return gcv.wait_for(lock, std::chrono::seconds(5), [&] { return started == 2; });
        };

        // Direction A: prewarm enters Phase 1->2 first (rekeys to canonical), foreground demand arrives second.
        {
            std::mutex gm;
            std::condition_variable gcv;
            int started = 0;
            bool release = false;
            if (!runGateBlock(gm, gcv, started, release, L"C_coal_a_gate_")) {
                std::fprintf(stderr, "FAIL: coalesce A gates failed\n");
                (void)compiler->Shutdown();
                return false;
            }
            const std::wstring synthKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"synth_a";
            const std::wstring canonKey = L"G_canonical_coalesce_a";
            std::atomic<int> compileCalls{0};
            std::atomic<bool> prewarmTryLoadRan{false};
            std::mutex pubM;
            std::condition_variable pubCv;
            int pubDone = 0;
            bool pubAllOk = true;

            PsoBuildPhaseCallbacks prePh{};
            prePh.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                prewarmTryLoadRan.store(true, std::memory_order_release);
                return S_FALSE;
            };
            prePh.resolveColdKey = [canonKey]() -> std::wstring { return canonKey; };
            prePh.compileAndStore = [&](TranslatedPipelineLibrary* activeLib,
                                        ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_acq_rel);
                outPso = realPso;
                if (activeLib) {
                    (void)activeLib->StorePipelineWithFingerprint(canonKey.c_str(), outPso.Get(), fp);
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->storedLibrary = activeLib;
                    }
                }
                return S_OK;
            };
            prePh.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                {
                    const std::lock_guard lock(pubM);
                    if (FAILED(hr) || !built) pubAllOk = false;
                    ++pubDone;
                }
                pubCv.notify_all();
            };
            PsoBuildExecutionOptions preOpt{};
            preOpt.priority = PsoCompilePriority::BackgroundPrewarm;
            if (FAILED(compiler->SubmitPhased(synthKey, std::move(prePh), preOpt))) {
                std::fprintf(stderr, "FAIL: coalesce A prewarm submit failed\n");
                { const std::lock_guard lock(gm); release = true; }
                gcv.notify_all();
                (void)compiler->Shutdown();
                return false;
            }

            const auto waitBegin = std::chrono::steady_clock::now();
            while (!prewarmTryLoadRan.load(std::memory_order_acquire) ||
                   compiler->WorkerPoolTelemetry().coldQueueDepth < 1u) {
                if (std::chrono::steady_clock::now() - waitBegin > std::chrono::seconds(5)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            const uint64_t coalescedBefore = lib->Telemetry().inFlightCoalescedCount;
            PsoBuildPhaseCallbacks fgPh{};
            fgPh.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                return S_FALSE;
            };
            fgPh.compileAndStore = [&](TranslatedPipelineLibrary*,
                                       ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_acq_rel);
                outPso = realPso;
                return S_OK;
            };
            fgPh.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                {
                    const std::lock_guard lock(pubM);
                    if (FAILED(hr) || !built) pubAllOk = false;
                    ++pubDone;
                }
                pubCv.notify_all();
            };
            PsoBuildExecutionOptions fgOpt{};
            fgOpt.priority = PsoCompilePriority::High;
            fgOpt.isScreenPass = true;
            fgOpt.isUrgentDemand = true;
            const HRESULT fgHr = compiler->SubmitPhased(canonKey, std::move(fgPh), fgOpt);
            const uint64_t coalescedAfter = lib->Telemetry().inFlightCoalescedCount;
            {
                const std::lock_guard lock(gm);
                release = true;
            }
            gcv.notify_all();
            {
                std::unique_lock lock(pubM);
                if (!pubCv.wait_for(lock, std::chrono::seconds(5), [&] { return pubDone == 2; })) {
                    lock.unlock();
                    std::fprintf(stderr, "FAIL: coalesce A publish timed out\n");
                    (void)compiler->Shutdown();
                    return false;
                }
            }
            ComPtr<ID3D12PipelineState> bogusSynth;
            if (fgHr != S_FALSE || !pubAllOk || compileCalls.load() != 1 ||
                coalescedAfter != coalescedBefore + 1ull ||
                SUCCEEDED(lib->TryLoadCompute(synthKey.c_str(), csDesc, IID_PPV_ARGS(bogusSynth.GetAddressOf())))) {
                std::fprintf(stderr,
                    "FAIL: coalesce A violated (fgHr=0x%08lX ok=%u compiles=%d coal=%llu->%llu)\n",
                    static_cast<unsigned long>(fgHr), pubAllOk ? 1u : 0u, compileCalls.load(),
                    static_cast<unsigned long long>(coalescedBefore),
                    static_cast<unsigned long long>(coalescedAfter));
                (void)compiler->Shutdown();
                return false;
            }
        }

        // Direction B: foreground demand enters Phase 2 first, prewarm coalesces at Phase 1->2 via resolveColdKey.
        {
            std::mutex gm;
            std::condition_variable gcv;
            int started = 0;
            bool release = false;
            if (!runGateBlock(gm, gcv, started, release, L"C_coal_b_gate_")) {
                std::fprintf(stderr, "FAIL: coalesce B gates failed\n");
                (void)compiler->Shutdown();
                return false;
            }
            const std::wstring synthKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"synth_b";
            const std::wstring canonKey = L"G_canonical_coalesce_b";
            std::atomic<int> compileCalls{0};
            std::atomic<bool> fgTryLoadRan{false};
            std::atomic<bool> preTryLoadRan{false};
            std::mutex pubM;
            std::condition_variable pubCv;
            int pubDone = 0;
            bool pubAllOk = true;

            PsoBuildPhaseCallbacks fgPh{};
            fgPh.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                fgTryLoadRan.store(true, std::memory_order_release);
                return S_FALSE;
            };
            fgPh.compileAndStore = [&](TranslatedPipelineLibrary*,
                                       ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_acq_rel);
                outPso = realPso;
                return S_OK;
            };
            fgPh.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                {
                    const std::lock_guard lock(pubM);
                    if (FAILED(hr) || !built) pubAllOk = false;
                    ++pubDone;
                }
                pubCv.notify_all();
            };
            PsoBuildExecutionOptions fgOpt{};
            fgOpt.priority = PsoCompilePriority::Normal;
            if (FAILED(compiler->SubmitPhased(canonKey, std::move(fgPh), fgOpt))) {
                std::fprintf(stderr, "FAIL: coalesce B foreground submit failed\n");
                { const std::lock_guard lock(gm); release = true; }
                gcv.notify_all();
                (void)compiler->Shutdown();
                return false;
            }
            const auto fgWaitBegin = std::chrono::steady_clock::now();
            while (!fgTryLoadRan.load(std::memory_order_acquire) ||
                   compiler->WorkerPoolTelemetry().coldQueueDepth < 1u) {
                if (std::chrono::steady_clock::now() - fgWaitBegin > std::chrono::seconds(5)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            const uint64_t coalescedBefore = lib->Telemetry().inFlightCoalescedCount;
            PsoBuildPhaseCallbacks prePh{};
            prePh.tryLoad = [&](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                preTryLoadRan.store(true, std::memory_order_release);
                return S_FALSE;
            };
            prePh.resolveColdKey = [canonKey]() -> std::wstring { return canonKey; };
            prePh.compileAndStore = [&](TranslatedPipelineLibrary*,
                                        ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_acq_rel);
                outPso = realPso;
                return S_OK;
            };
            prePh.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                {
                    const std::lock_guard lock(pubM);
                    if (FAILED(hr) || !built) pubAllOk = false;
                    ++pubDone;
                }
                pubCv.notify_all();
            };
            PsoBuildExecutionOptions preOpt{};
            preOpt.priority = PsoCompilePriority::BackgroundPrewarm;
            if (FAILED(compiler->SubmitPhased(synthKey, std::move(prePh), preOpt))) {
                std::fprintf(stderr, "FAIL: coalesce B prewarm submit failed\n");
                { const std::lock_guard lock(gm); release = true; }
                gcv.notify_all();
                (void)compiler->Shutdown();
                return false;
            }
            const auto preWaitBegin = std::chrono::steady_clock::now();
            while (!preTryLoadRan.load(std::memory_order_acquire) ||
                   lib->Telemetry().inFlightCoalescedCount == coalescedBefore) {
                if (std::chrono::steady_clock::now() - preWaitBegin > std::chrono::seconds(5)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const uint64_t coalescedAfter = lib->Telemetry().inFlightCoalescedCount;
            {
                const std::lock_guard lock(gm);
                release = true;
            }
            gcv.notify_all();
            {
                std::unique_lock lock(pubM);
                if (!pubCv.wait_for(lock, std::chrono::seconds(5), [&] { return pubDone == 2; })) {
                    lock.unlock();
                    std::fprintf(stderr, "FAIL: coalesce B publish timed out\n");
                    (void)compiler->Shutdown();
                    return false;
                }
            }
            if (!pubAllOk || compileCalls.load() != 1 ||
                coalescedAfter != coalescedBefore + 1ull) {
                std::fprintf(stderr,
                    "FAIL: coalesce B violated (ok=%u compiles=%d coal=%llu->%llu)\n",
                    pubAllOk ? 1u : 0u, compileCalls.load(),
                    static_cast<unsigned long long>(coalescedBefore),
                    static_cast<unsigned long long>(coalescedAfter));
                (void)compiler->Shutdown();
                return false;
            }
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: coalesce compiler Shutdown failed\n");
            return false;
        }
    }

    // 4. Cold-pop shader deferral: while a Normal cold job sharing a
    //    shader digest is executing, another Normal job with the same digest is
    //    passed over in favor of a disjoint job; it runs after the first finishes.
    {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        struct DeferProbe {
            std::mutex m;
            std::condition_variable cv;
            bool started = false;
            bool release = false;
            int compiles = 0;
            int published = 0;
            bool pubOk = true;
        };
        DeferProbe probeA, probeB, probeC, hit;
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        auto submitProbe = [&](const wchar_t* key, const std::array<uint8_t, 32>& sha,
                               DeferProbe& probe) -> bool {
            PsoBuildPhaseCallbacks ph{};
            ph.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                return S_FALSE;
            };
            ph.compileAndStore = [&, realPso](TranslatedPipelineLibrary*,
                                              ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                {
                    const std::lock_guard lock(probe.m);
                    probe.started = true;
                    ++probe.compiles;
                }
                probe.cv.notify_all();
                std::unique_lock lock(probe.m);
                if (!probe.cv.wait_for(lock, std::chrono::seconds(10), [&] { return probe.release; }))
                    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                outPso = realPso;
                return S_OK;
            };
            ph.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                {
                    const std::lock_guard lock(probe.m);
                    if (FAILED(hr) || !built) probe.pubOk = false;
                    ++probe.published;
                }
                probe.cv.notify_all();
            };
            PsoBuildExecutionOptions opt{};
            opt.priority = PsoCompilePriority::Normal;
            opt.shaderKeys = {sha};
            return SUCCEEDED(compiler->SubmitPhased(std::wstring(key), std::move(ph), opt));
        };
        auto waitStarted = [&](DeferProbe& probe) -> bool {
            std::unique_lock lock(probe.m);
            return probe.cv.wait_for(lock, std::chrono::seconds(5), [&] { return probe.started; });
        };

        std::array<uint8_t, 32> shaShared{};
        shaShared[0] = 0x5Au;
        std::array<uint8_t, 32> shaDisjoint{};
        shaDisjoint[0] = 0x7Au;
        // Hold A in its cold callback and finish a cache hit sharing A's stage.
        // The hit owns no cold reservation. B must still yield to C.
        bool ok = submitProbe(L"C_defer_a", shaShared, probeA) && waitStarted(probeA);
        PsoBuildPhaseCallbacks cached{};
        cached.tryLoad = [realPso](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out, bool&) {
            out = realPso;
            return S_OK;
        };
        cached.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool fromCache, bool) {
            const std::lock_guard lock(hit.m);
            hit.pubOk = hr == S_OK && built.Get() == realPso.Get() && fromCache;
            ++hit.published;
            hit.cv.notify_all();
        };
        PsoBuildExecutionOptions hitOptions{};
        hitOptions.shaderKeys = {shaShared};
        ok = ok && compiler->SubmitPhased(L"C_defer_hit", std::move(cached), hitOptions) == S_FALSE;
        if (ok) {
            std::unique_lock lock(hit.m);
            ok = hit.cv.wait_for(lock, std::chrono::seconds(5), [&] { return hit.published == 1; }) &&
                 hit.pubOk;
        }
        ok = ok && submitProbe(L"C_defer_b", shaShared, probeB) &&
             submitProbe(L"C_defer_c", shaDisjoint, probeC) && waitStarted(probeC);
        {
            const std::lock_guard lock(probeB.m);
            ok = ok && !probeB.started;
        }
        {
            const std::lock_guard lock(probeA.m);
            probeA.release = true;
        }
        probeA.cv.notify_all();
        ok = ok && waitStarted(probeB);
        {
            const std::lock_guard lock(probeB.m);
            probeB.release = true;
        }
        probeB.cv.notify_all();
        {
            const std::lock_guard lock(probeC.m);
            probeC.release = true;
        }
        probeC.cv.notify_all();
        const auto waitPublished = [&](DeferProbe& probe) -> bool {
            std::unique_lock lock(probe.m);
            return probe.cv.wait_for(lock, std::chrono::seconds(5), [&] { return probe.published == 1; }) &&
                   probe.pubOk && probe.compiles == 1;
        };
        ok = ok && waitPublished(probeA) && waitPublished(probeB) && waitPublished(probeC);
        (void)compiler->Shutdown();
        if (!ok) {
            std::fprintf(stderr, "FAIL: cold-pop shader deferral violated\n");
            return false;
        }
    }

    return true;
}

// Thread-scope proof for the allocation injection above: while armed on
// this thread, allocations on another thread are neither counted nor
// failed, and exactly one allocation on this thread is counted.
bool CheckPsoAllocInjectionThreadScope()
{
    HANDLE readyEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE goEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE doneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent || !goEvent || !doneEvent) {
        if (readyEvent) {
            ::CloseHandle(readyEvent);
        }
        if (goEvent) {
            ::CloseHandle(goEvent);
        }
        if (doneEvent) {
            ::CloseHandle(doneEvent);
        }
        return false;
    }
    std::atomic<DWORD> otherThreadId{0u};
    std::atomic<int> otherAllocations{0};
    std::atomic<bool> otherThrew{false};
    std::thread otherThread([&]() {
        otherThreadId.store(::GetCurrentThreadId(), std::memory_order_release);
        ::SetEvent(readyEvent);
        if (::WaitForSingleObject(goEvent, 5000u) != WAIT_OBJECT_0) {
            return;
        }
        try {
            for (int i = 0; i < 3; ++i) {
                void* ptr = ::operator new(32u);
                std::memset(ptr, i + 1, 32u);
                ::operator delete(ptr);
                otherAllocations.fetch_add(1, std::memory_order_acq_rel);
            }
        } catch (...) {
            otherThrew.store(true, std::memory_order_release);
        }
        ::SetEvent(doneEvent);
    });
    const DWORD mainThreadId = ::GetCurrentThreadId();
    bool ok = ::WaitForSingleObject(readyEvent, 5000u) == WAIT_OBJECT_0;
    pso_alloc_injection_detail::ArmPsoAllocFailureOnCurrentThread(100ull);
    const DWORD armedTarget = pso_alloc_injection_detail::TargetThreadId();
    ::SetEvent(goEvent);
    ok = ok && ::WaitForSingleObject(doneEvent, 5000u) == WAIT_OBJECT_0;
    void* ptr = ::operator new(32u);
    std::memset(ptr, 7, 32u);
    ::operator delete(ptr);
    const uint64_t seen = pso_alloc_injection_detail::OrdinalSeen();
    const uint64_t fired = pso_alloc_injection_detail::FiredCount();
    pso_alloc_injection_detail::DisarmPsoAllocFailure();
    otherThread.join();
    ::CloseHandle(readyEvent);
    ::CloseHandle(goEvent);
    ::CloseHandle(doneEvent);
    return ok && !otherThrew.load(std::memory_order_acquire) &&
           otherAllocations.load(std::memory_order_acquire) == 3 &&
           seen == 1ull && fired == 0ull && armedTarget == mainThreadId &&
           otherThreadId.load(std::memory_order_acquire) != 0u &&
           otherThreadId.load(std::memory_order_acquire) != mainThreadId &&
           !pso_alloc_injection_detail::IsArmed();
}

struct ColdTransferPubRecorder final {
    std::mutex mutex;
    std::condition_variable cv;
    int count = 0;
    HRESULT hr = S_FALSE;
    bool hasPso = false;
    bool disarmOnPublish = false;

    void Record(HRESULT value, ComPtr<ID3D12PipelineState> built)
    {
        if (disarmOnPublish) {
            pso_alloc_injection_detail::DisarmPsoAllocFailure();
        }
        {
            const std::lock_guard lock(mutex);
            hr = value;
            hasPso = static_cast<bool>(built);
            ++count;
        }
        cv.notify_all();
    }
    bool WaitForCount(int expected)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(5), [&] { return count >= expected; });
    }
    int CountSnapshot()
    {
        const std::lock_guard lock(mutex);
        return count;
    }
    HRESULT HrSnapshot()
    {
        const std::lock_guard lock(mutex);
        return hr;
    }
    bool HasPsoSnapshot()
    {
        const std::lock_guard lock(mutex);
        return hasPso;
    }
};

// Occupy both cold-compile workers with gated compiles, mirroring the
// deterministic overlap gates in the coalescing cases above. The remaining
// cache-load worker then runs the target job's Phase 1 -> Phase 2 transfer
// while the canonical job (when present) stays queued in the cold lane.
bool SubmitColdTransferGateBlock(AsyncPsoCompiler& compiler,
                                 const ComPtr<ID3D12PipelineState>& realPso,
                                 std::mutex& gateMutex,
                                 std::condition_variable& gateCv,
                                 int& started,
                                 bool& release,
                                 const wchar_t* prefix)
{
    for (int g = 0; g < 2; ++g) {
        PsoBuildPhaseCallbacks ph{};
        ph.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
            return S_FALSE;
        };
        ph.compileAndStore = [&gateMutex, &gateCv, &started, &release, realPso](
                                 TranslatedPipelineLibrary*,
                                 ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            {
                const std::lock_guard lock(gateMutex);
                ++started;
            }
            gateCv.notify_all();
            std::unique_lock lock(gateMutex);
            gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
            outPso = realPso;
            return S_OK;
        };
        PsoBuildExecutionOptions opt{};
        opt.priority = PsoCompilePriority::Normal;
        if (FAILED(compiler.SubmitPhased(std::wstring(prefix) + std::to_wstring(g),
                                         std::move(ph), opt))) {
            return false;
        }
    }
    std::unique_lock lock(gateMutex);
    return gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return started == 2; });
}

// Submit a synthetic-key job whose resolveColdKey returns canonKey. When
// armOrdinal is nonzero, the resolver arms the allocation injection on the
// worker thread after constructing its return value and before returning,
// so the counted allocations are exactly the scheduler allocations that
// follow the resolver in the Phase 1 -> Phase 2 transfer.
bool SubmitResolvedColdTransferJob(AsyncPsoCompiler& compiler,
                                   const std::wstring& submitKey,
                                   const std::wstring& canonKey,
                                   const ComPtr<ID3D12PipelineState>& realPso,
                                   std::atomic<int>& compileCalls,
                                   ColdTransferPubRecorder& recorder,
                                   std::atomic<DWORD>* armedThreadId,
                                   uint64_t armOrdinal)
{
    PsoBuildPhaseCallbacks ph{};
    ph.tryLoad = [](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
        return S_FALSE;
    };
    ph.resolveColdKey = [canonKey, armedThreadId, armOrdinal]() -> std::wstring {
        std::wstring resolved = canonKey;
        if (armedThreadId != nullptr) {
            armedThreadId->store(::GetCurrentThreadId(), std::memory_order_release);
        }
        if (armOrdinal != 0ull) {
            pso_alloc_injection_detail::ArmPsoAllocFailureOnCurrentThread(armOrdinal);
        }
        return resolved;
    };
    ph.compileAndStore = [&compileCalls, &realPso](TranslatedPipelineLibrary*,
                                                   ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
        compileCalls.fetch_add(1, std::memory_order_acq_rel);
        outPso = realPso;
        return S_OK;
    };
    ph.publish = [&recorder](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
        recorder.Record(hr, std::move(built));
    };
    PsoBuildExecutionOptions opt{};
    opt.priority = PsoCompilePriority::BackgroundPrewarm;
    return SUCCEEDED(compiler.SubmitPhased(submitKey, std::move(ph), opt));
}

enum class ColdTransferAllocScenario {
    Rekey,
    Waiter,
    Enqueue,
};

// Allocation failures inside the RunWorker Phase 1 -> Phase 2 cold transfer:
// rekey wstring copy (ordinal 1, no canonical owner), waiter registration
// vector growth (ordinal 1, canonical owner present), and cold-queue list
// node allocation (ordinal 2 after a successful rekey copy). Each scenario
// asserts one E_OUTOFMEMORY publish, no cold compile, normal shutdown, and a
// successful same-key resubmission after the failure.
bool CheckPsoColdTransferAllocFailure(ID3D12Device* device,
                                      const std::vector<uint8_t>& csBytecode,
                                      ColdTransferAllocScenario scenario)
{
    const pso_alloc_injection_detail::ScopedPsoAllocInjectionRestore injectionRestore;
    if (!CheckPsoAllocInjectionThreadScope()) {
        std::fprintf(stderr, "FAIL: PSO allocation injection thread scope violated\n");
        return false;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> blob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, blob)) || !root) {
        std::fprintf(stderr, "FAIL: cold-transfer alloc test root signature creation failed\n");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    csDesc.pRootSignature = root.Get();
    csDesc.CS = {csBytecode.data(), csBytecode.size()};
    ComPtr<ID3D12PipelineState> realPso;
    if (FAILED(device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(realPso.GetAddressOf()))) ||
        !realPso) {
        std::fprintf(stderr, "FAIL: cold-transfer alloc test WARP PSO creation failed\n");
        return false;
    }

    switch (scenario) {
    case ColdTransferAllocScenario::Rekey: {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        std::mutex gateMutex;
        std::condition_variable gateCv;
        int gateStarted = 0;
        bool gateRelease = false;
        auto releaseGates = [&]() {
            {
                const std::lock_guard lock(gateMutex);
                gateRelease = true;
            }
            gateCv.notify_all();
        };
        auto failScenario = [&](const char* reason) -> bool {
            std::fprintf(stderr, "FAIL: %s\n", reason);
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        };
        if (!SubmitColdTransferGateBlock(*compiler, realPso, gateMutex, gateCv, gateStarted,
                                         gateRelease, L"C_alloc_rekey_gate_")) {
            return failScenario("rekey alloc-failure gates did not start");
        }
        const std::wstring synthKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"alloc_rekey_synth";
        const std::wstring canonKey = L"G_alloc_rekey_canonical_001_abc";
        std::atomic<int> compileCalls{0};
        std::atomic<DWORD> armedThreadId{0u};
        ColdTransferPubRecorder targetPub;
        targetPub.disarmOnPublish = true;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           targetPub, &armedThreadId, 1ull)) {
            return failScenario("rekey alloc-failure target submit failed");
        }
        if (!targetPub.WaitForCount(1)) {
            return failScenario("rekey alloc-failure publish timed out");
        }
        // The 31-character canonical keys make the MSVC string allocation
        // size equal (length + 1) characters under both exact and masked
        // capacity growth, which keeps this size expectation stable.
        const uint64_t expectedKeyBytes =
            static_cast<uint64_t>((canonKey.size() + 1u) * sizeof(wchar_t));
        const bool targetOk = targetPub.CountSnapshot() == 1 &&
            targetPub.HrSnapshot() == E_OUTOFMEMORY && !targetPub.HasPsoSnapshot() &&
            compileCalls.load(std::memory_order_acquire) == 0 &&
            pso_alloc_injection_detail::FiredCount() == 1ull &&
            pso_alloc_injection_detail::FiredOrdinal() == 1ull &&
            pso_alloc_injection_detail::FiredSize() == expectedKeyBytes &&
            pso_alloc_injection_detail::FiredThreadId() == armedThreadId.load(std::memory_order_acquire) &&
            armedThreadId.load(std::memory_order_acquire) != 0u &&
            armedThreadId.load(std::memory_order_acquire) != ::GetCurrentThreadId() &&
            !pso_alloc_injection_detail::IsArmed();
        if (!targetOk) {
            std::fprintf(stderr,
                "FAIL: rekey alloc-failure target violated (count=%d hr=0x%08lX hasPso=%u compiles=%d fired=%llu ordinal=%llu size=%llu expected=%llu armedTid=%lu firedTid=%lu)\n",
                targetPub.CountSnapshot(), static_cast<unsigned long>(targetPub.HrSnapshot()),
                targetPub.HasPsoSnapshot() ? 1u : 0u, compileCalls.load(std::memory_order_acquire),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredCount()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredOrdinal()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredSize()),
                static_cast<unsigned long long>(expectedKeyBytes),
                static_cast<unsigned long>(armedThreadId.load(std::memory_order_acquire)),
                static_cast<unsigned long>(pso_alloc_injection_detail::FiredThreadId()));
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        }
        releaseGates();
        ColdTransferPubRecorder retryPub;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           retryPub, nullptr, 0ull)) {
            return failScenario("rekey alloc-failure resubmit submit failed");
        }
        if (!retryPub.WaitForCount(1)) {
            return failScenario("rekey alloc-failure resubmit publish timed out");
        }
        if (!(retryPub.CountSnapshot() == 1 && retryPub.HrSnapshot() == S_OK &&
              retryPub.HasPsoSnapshot() && compileCalls.load(std::memory_order_acquire) == 1 &&
              pso_alloc_injection_detail::FiredCount() == 1ull &&
              !pso_alloc_injection_detail::IsArmed())) {
            std::fprintf(stderr, "FAIL: rekey alloc-failure resubmit violated\n");
            (void)compiler->Shutdown();
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: rekey alloc-failure compiler Shutdown failed\n");
            return false;
        }
        break;
    }
    case ColdTransferAllocScenario::Waiter: {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        std::mutex gateMutex;
        std::condition_variable gateCv;
        int gateStarted = 0;
        bool gateRelease = false;
        auto releaseGates = [&]() {
            {
                const std::lock_guard lock(gateMutex);
                gateRelease = true;
            }
            gateCv.notify_all();
        };
        auto failScenario = [&](const char* reason) -> bool {
            std::fprintf(stderr, "FAIL: %s\n", reason);
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        };
        if (!SubmitColdTransferGateBlock(*compiler, realPso, gateMutex, gateCv, gateStarted,
                                         gateRelease, L"C_alloc_waiter_gate_")) {
            return failScenario("waiter alloc-failure gates did not start");
        }
        const std::wstring synthKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"alloc_waiter_synth";
        const std::wstring canonKey = L"G_alloc_waiter_canonical_001";
        std::atomic<int> compileCalls{0};
        std::atomic<bool> canonicalTryLoadRan{false};
        ColdTransferPubRecorder canonicalPub;
        {
            PsoBuildPhaseCallbacks ph{};
            ph.tryLoad = [&canonicalTryLoadRan](TranslatedPipelineLibrary*,
                                                ComPtr<ID3D12PipelineState>&, bool&) -> HRESULT {
                canonicalTryLoadRan.store(true, std::memory_order_release);
                return S_FALSE;
            };
            ph.compileAndStore = [&compileCalls, &realPso](TranslatedPipelineLibrary*,
                                                           ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileCalls.fetch_add(1, std::memory_order_acq_rel);
                outPso = realPso;
                return S_OK;
            };
            ph.publish = [&canonicalPub](HRESULT hr, ComPtr<ID3D12PipelineState> built, bool, bool) {
                canonicalPub.Record(hr, std::move(built));
            };
            PsoBuildExecutionOptions opt{};
            opt.priority = PsoCompilePriority::Normal;
            if (FAILED(compiler->SubmitPhased(canonKey, std::move(ph), opt))) {
                return failScenario("waiter alloc-failure canonical submit failed");
            }
        }
        const auto canonWaitBegin = std::chrono::steady_clock::now();
        while (!canonicalTryLoadRan.load(std::memory_order_acquire) ||
               compiler->WorkerPoolTelemetry().coldQueueDepth < 1u) {
            if (std::chrono::steady_clock::now() - canonWaitBegin > std::chrono::seconds(5)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!canonicalTryLoadRan.load(std::memory_order_acquire) ||
            compiler->WorkerPoolTelemetry().coldQueueDepth < 1u) {
            return failScenario("waiter alloc-failure canonical did not reach the cold queue");
        }
        const uint64_t coalescedBefore = lib->Telemetry().inFlightCoalescedCount;
        std::atomic<DWORD> armedThreadId{0u};
        ColdTransferPubRecorder targetPub;
        targetPub.disarmOnPublish = true;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           targetPub, &armedThreadId, 1ull)) {
            return failScenario("waiter alloc-failure follower submit failed");
        }
        if (!targetPub.WaitForCount(1)) {
            return failScenario("waiter alloc-failure publish timed out");
        }
        const uint64_t coalescedAfter = lib->Telemetry().inFlightCoalescedCount;
        using CompletionFn = std::function<void(HRESULT, ComPtr<ID3D12PipelineState>, bool, bool)>;
        const uint64_t completionBytes = static_cast<uint64_t>(sizeof(CompletionFn));
        const bool targetOk = targetPub.CountSnapshot() == 1 &&
            targetPub.HrSnapshot() == E_OUTOFMEMORY && !targetPub.HasPsoSnapshot() &&
            compileCalls.load(std::memory_order_acquire) == 0 &&
            canonicalPub.CountSnapshot() == 0 &&
            coalescedAfter == coalescedBefore &&
            pso_alloc_injection_detail::FiredCount() == 1ull &&
            pso_alloc_injection_detail::FiredOrdinal() == 1ull &&
            pso_alloc_injection_detail::FiredSize() >= 2ull * completionBytes &&
            pso_alloc_injection_detail::FiredSize() % completionBytes == 0ull &&
            pso_alloc_injection_detail::FiredThreadId() == armedThreadId.load(std::memory_order_acquire) &&
            armedThreadId.load(std::memory_order_acquire) != 0u &&
            armedThreadId.load(std::memory_order_acquire) != ::GetCurrentThreadId() &&
            !pso_alloc_injection_detail::IsArmed();
        if (!targetOk) {
            std::fprintf(stderr,
                "FAIL: waiter alloc-failure target violated (count=%d hr=0x%08lX hasPso=%u compiles=%d canonPub=%d coal=%llu->%llu fired=%llu ordinal=%llu size=%llu completion=%llu armedTid=%lu firedTid=%lu)\n",
                targetPub.CountSnapshot(), static_cast<unsigned long>(targetPub.HrSnapshot()),
                targetPub.HasPsoSnapshot() ? 1u : 0u, compileCalls.load(std::memory_order_acquire),
                canonicalPub.CountSnapshot(),
                static_cast<unsigned long long>(coalescedBefore),
                static_cast<unsigned long long>(coalescedAfter),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredCount()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredOrdinal()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredSize()),
                static_cast<unsigned long long>(completionBytes),
                static_cast<unsigned long>(armedThreadId.load(std::memory_order_acquire)),
                static_cast<unsigned long>(pso_alloc_injection_detail::FiredThreadId()));
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        }
        releaseGates();
        if (!canonicalPub.WaitForCount(1)) {
            return failScenario("waiter alloc-failure canonical publish timed out");
        }
        if (!(canonicalPub.CountSnapshot() == 1 && canonicalPub.HrSnapshot() == S_OK &&
              canonicalPub.HasPsoSnapshot() &&
              compileCalls.load(std::memory_order_acquire) == 1)) {
            std::fprintf(stderr, "FAIL: waiter alloc-failure canonical outcome violated\n");
            (void)compiler->Shutdown();
            return false;
        }
        ColdTransferPubRecorder retryPub;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           retryPub, nullptr, 0ull)) {
            return failScenario("waiter alloc-failure resubmit submit failed");
        }
        if (!retryPub.WaitForCount(1)) {
            return failScenario("waiter alloc-failure resubmit publish timed out");
        }
        if (!(retryPub.CountSnapshot() == 1 && retryPub.HrSnapshot() == S_OK &&
              retryPub.HasPsoSnapshot() && compileCalls.load(std::memory_order_acquire) == 2 &&
              targetPub.CountSnapshot() == 1 &&
              pso_alloc_injection_detail::FiredCount() == 1ull &&
              !pso_alloc_injection_detail::IsArmed())) {
            std::fprintf(stderr, "FAIL: waiter alloc-failure resubmit violated\n");
            (void)compiler->Shutdown();
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: waiter alloc-failure compiler Shutdown failed\n");
            return false;
        }
        break;
    }
    case ColdTransferAllocScenario::Enqueue: {
        TempDirGuard tempDir;
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        auto compiler = std::make_shared<AsyncPsoCompiler>(lib, 2u);
        std::mutex gateMutex;
        std::condition_variable gateCv;
        int gateStarted = 0;
        bool gateRelease = false;
        auto releaseGates = [&]() {
            {
                const std::lock_guard lock(gateMutex);
                gateRelease = true;
            }
            gateCv.notify_all();
        };
        auto failScenario = [&](const char* reason) -> bool {
            std::fprintf(stderr, "FAIL: %s\n", reason);
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        };
        if (!SubmitColdTransferGateBlock(*compiler, realPso, gateMutex, gateCv, gateStarted,
                                         gateRelease, L"C_alloc_enqueue_gate_")) {
            return failScenario("enqueue alloc-failure gates did not start");
        }
        const std::wstring synthKey = std::wstring(kGraphicsPrewarmJobKeyPrefix) + L"alloc_enqueue_synth";
        const std::wstring canonKey = L"G_alloc_enqueue_canonical_01_ab";
        std::atomic<int> compileCalls{0};
        std::atomic<DWORD> armedThreadId{0u};
        ColdTransferPubRecorder targetPub;
        targetPub.disarmOnPublish = true;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           targetPub, &armedThreadId, 2ull)) {
            return failScenario("enqueue alloc-failure target submit failed");
        }
        if (!targetPub.WaitForCount(1)) {
            return failScenario("enqueue alloc-failure publish timed out");
        }
        // The 31-character canonical keys make the MSVC string allocation
        // size equal (length + 1) characters under both exact and masked
        // capacity growth, which keeps this size expectation stable.
        const uint64_t expectedKeyBytes =
            static_cast<uint64_t>((canonKey.size() + 1u) * sizeof(wchar_t));
        const uint64_t expectedNodeBytes = static_cast<uint64_t>(4u * sizeof(void*));
        const bool targetOk = targetPub.CountSnapshot() == 1 &&
            targetPub.HrSnapshot() == E_OUTOFMEMORY && !targetPub.HasPsoSnapshot() &&
            compileCalls.load(std::memory_order_acquire) == 0 &&
            compiler->WorkerPoolTelemetry().coldQueueDepth == 0u &&
            pso_alloc_injection_detail::FiredCount() == 1ull &&
            pso_alloc_injection_detail::FiredOrdinal() == 2ull &&
            pso_alloc_injection_detail::FiredSize() == expectedNodeBytes &&
            pso_alloc_injection_detail::FiredSize() != expectedKeyBytes &&
            pso_alloc_injection_detail::FiredThreadId() == armedThreadId.load(std::memory_order_acquire) &&
            armedThreadId.load(std::memory_order_acquire) != 0u &&
            armedThreadId.load(std::memory_order_acquire) != ::GetCurrentThreadId() &&
            !pso_alloc_injection_detail::IsArmed();
        if (!targetOk) {
            std::fprintf(stderr,
                "FAIL: enqueue alloc-failure target violated (count=%d hr=0x%08lX hasPso=%u compiles=%d coldDepth=%lu fired=%llu ordinal=%llu size=%llu node=%llu key=%llu armedTid=%lu firedTid=%lu)\n",
                targetPub.CountSnapshot(), static_cast<unsigned long>(targetPub.HrSnapshot()),
                targetPub.HasPsoSnapshot() ? 1u : 0u, compileCalls.load(std::memory_order_acquire),
                static_cast<unsigned long>(compiler->WorkerPoolTelemetry().coldQueueDepth),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredCount()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredOrdinal()),
                static_cast<unsigned long long>(pso_alloc_injection_detail::FiredSize()),
                static_cast<unsigned long long>(expectedNodeBytes),
                static_cast<unsigned long long>(expectedKeyBytes),
                static_cast<unsigned long>(armedThreadId.load(std::memory_order_acquire)),
                static_cast<unsigned long>(pso_alloc_injection_detail::FiredThreadId()));
            releaseGates();
            (void)compiler->Shutdown();
            return false;
        }
        releaseGates();
        ColdTransferPubRecorder retryPub;
        if (!SubmitResolvedColdTransferJob(*compiler, synthKey, canonKey, realPso, compileCalls,
                                           retryPub, nullptr, 0ull)) {
            return failScenario("enqueue alloc-failure resubmit submit failed");
        }
        if (!retryPub.WaitForCount(1)) {
            return failScenario("enqueue alloc-failure resubmit publish timed out");
        }
        if (!(retryPub.CountSnapshot() == 1 && retryPub.HrSnapshot() == S_OK &&
              retryPub.HasPsoSnapshot() && compileCalls.load(std::memory_order_acquire) == 1 &&
              pso_alloc_injection_detail::FiredCount() == 1ull &&
              !pso_alloc_injection_detail::IsArmed())) {
            std::fprintf(stderr, "FAIL: enqueue alloc-failure resubmit violated\n");
            (void)compiler->Shutdown();
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: enqueue alloc-failure compiler Shutdown failed\n");
            return false;
        }
        break;
    }
    }
    return !pso_alloc_injection_detail::IsArmed();
}

class FailInjectingDevice1 final : public ID3D12Device1 {
public:
    explicit FailInjectingDevice1(ComPtr<ID3D12Device1> inner) noexcept
        : inner_(std::move(inner))
    {
    }

    std::atomic<bool> failCreateLibrary{false};
    bool failSnapshotCreate = false;
    bool hideAdapterLuid = false;
    HANDLE snapshotEntered = nullptr;
    HANDLE snapshotContinue = nullptr;
    std::atomic<uint32_t> injectedFailures{0u};
    std::atomic<uint32_t> createLibraryCalls{0u};
    std::atomic<bool> failFeatureSupport{false};
    std::atomic<uint32_t> featureSupportCalls{0u};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) ||
            IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(riid, __uuidof(ID3D12Device)) ||
            IsEqualIID(riid, __uuidof(ID3D12Device1))) {
            *ppvObject = static_cast<ID3D12Device1*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) override
    {
        return inner_->GetPrivateData(guid, pDataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void* pData) override
    {
        return inner_->SetPrivateData(guid, DataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) override
    {
        return inner_->SetPrivateDataInterface(guid, pData);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
    {
        return inner_->SetName(Name);
    }

    UINT STDMETHODCALLTYPE GetNodeCount() override { return inner_->GetNodeCount(); }
    HRESULT STDMETHODCALLTYPE CreateCommandQueue(
        const D3D12_COMMAND_QUEUE_DESC* pDesc, REFIID riid, void** ppCommandQueue) override
    {
        return inner_->CreateCommandQueue(pDesc, riid, ppCommandQueue);
    }
    HRESULT STDMETHODCALLTYPE CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** ppCommandAllocator) override
    {
        return inner_->CreateCommandAllocator(type, riid, ppCommandAllocator);
    }
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState) override
    {
        return inner_->CreateGraphicsPipelineState(pDesc, riid, ppPipelineState);
    }
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState) override
    {
        return inner_->CreateComputePipelineState(pDesc, riid, ppPipelineState);
    }
    HRESULT STDMETHODCALLTYPE CreateCommandList(
        UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* pCommandAllocator,
        ID3D12PipelineState* pInitialState, REFIID riid, void** ppCommandList) override
    {
        return inner_->CreateCommandList(nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList);
    }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
        D3D12_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize) override
    {
        featureSupportCalls.fetch_add(1u, std::memory_order_relaxed);
        if (failFeatureSupport.load(std::memory_order_acquire)) {
            return E_FAIL;
        }
        return inner_->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
    }
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(
        const D3D12_DESCRIPTOR_HEAP_DESC* pDescriptorHeapDesc, REFIID riid, void** ppvHeap) override
    {
        return inner_->CreateDescriptorHeap(pDescriptorHeapDesc, riid, ppvHeap);
    }
    UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) override
    {
        return inner_->GetDescriptorHandleIncrementSize(DescriptorHeapType);
    }
    HRESULT STDMETHODCALLTYPE CreateRootSignature(
        UINT nodeMask, const void* pBlobWithRootSignature, SIZE_T blobLengthInBytes,
        REFIID riid, void** ppvRootSignature) override
    {
        return inner_->CreateRootSignature(nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);
    }
    void STDMETHODCALLTYPE CreateConstantBufferView(
        const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateConstantBufferView(pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CreateShaderResourceView(
        ID3D12Resource* pResource, const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateShaderResourceView(pResource, pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CreateUnorderedAccessView(
        ID3D12Resource* pResource, ID3D12Resource* pCounterResource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateUnorderedAccessView(pResource, pCounterResource, pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CreateRenderTargetView(
        ID3D12Resource* pResource, const D3D12_RENDER_TARGET_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateRenderTargetView(pResource, pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CreateDepthStencilView(
        ID3D12Resource* pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateDepthStencilView(pResource, pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CreateSampler(
        const D3D12_SAMPLER_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override
    {
        inner_->CreateSampler(pDesc, DestDescriptor);
    }
    void STDMETHODCALLTYPE CopyDescriptors(
        UINT NumDestDescriptorRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
        const UINT* pDestDescriptorRangeSizes, UINT NumSrcDescriptorRanges,
        const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts, const UINT* pSrcDescriptorRangeSizes,
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override
    {
        inner_->CopyDescriptors(
            NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes,
            NumSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, DescriptorHeapsType);
    }
    void STDMETHODCALLTYPE CopyDescriptorsSimple(
        UINT NumDescriptors, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
        D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override
    {
        inner_->CopyDescriptorsSimple(
            NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType);
    }
    D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(
        UINT visibleMask, UINT numResourceDescs, const D3D12_RESOURCE_DESC* pResourceDescs) override
    {
        return inner_->GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs);
    }
    D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(
        UINT nodeMask, D3D12_HEAP_TYPE heapType) override
    {
        return inner_->GetCustomHeapProperties(nodeMask, heapType);
    }
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(
        const D3D12_HEAP_PROPERTIES* pHeapProperties, D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riidResource, void** ppvResource) override
    {
        return inner_->CreateCommittedResource(
            pHeapProperties, HeapFlags, pDesc, InitialResourceState, pOptimizedClearValue, riidResource, ppvResource);
    }
    HRESULT STDMETHODCALLTYPE CreateHeap(
        const D3D12_HEAP_DESC* pDesc, REFIID riid, void** ppvHeap) override
    {
        return inner_->CreateHeap(pDesc, riid, ppvHeap);
    }
    HRESULT STDMETHODCALLTYPE CreatePlacedResource(
        ID3D12Heap* pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid, void** ppvResource) override
    {
        return inner_->CreatePlacedResource(
            pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    }
    HRESULT STDMETHODCALLTYPE CreateReservedResource(
        const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource) override
    {
        return inner_->CreateReservedResource(pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    }
    HRESULT STDMETHODCALLTYPE CreateSharedHandle(
        ID3D12DeviceChild* pObject, const SECURITY_ATTRIBUTES* pAttributes,
        DWORD Access, LPCWSTR Name, HANDLE* pHandle) override
    {
        return inner_->CreateSharedHandle(pObject, pAttributes, Access, Name, pHandle);
    }
    HRESULT STDMETHODCALLTYPE OpenSharedHandle(
        HANDLE NTHandle, REFIID riid, void** ppvObj) override
    {
        return inner_->OpenSharedHandle(NTHandle, riid, ppvObj);
    }
    HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(
        LPCWSTR Name, DWORD Access, HANDLE* pNTHandle) override
    {
        return inner_->OpenSharedHandleByName(Name, Access, pNTHandle);
    }
    HRESULT STDMETHODCALLTYPE MakeResident(
        UINT NumObjects, ID3D12Pageable* const* ppObjects) override
    {
        return inner_->MakeResident(NumObjects, ppObjects);
    }
    HRESULT STDMETHODCALLTYPE Evict(
        UINT NumObjects, ID3D12Pageable* const* ppObjects) override
    {
        return inner_->Evict(NumObjects, ppObjects);
    }
    HRESULT STDMETHODCALLTYPE CreateFence(
        UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void** ppFence) override
    {
        return inner_->CreateFence(InitialValue, Flags, riid, ppFence);
    }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override
    {
        return inner_->GetDeviceRemovedReason();
    }
    void STDMETHODCALLTYPE GetCopyableFootprints(
        const D3D12_RESOURCE_DESC* pResourceDesc, UINT FirstSubresource, UINT NumSubresources,
        UINT64 BaseOffset, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts, UINT* pNumRows,
        UINT64* pRowSizeInBytes, UINT64* pTotalBytes) override
    {
        inner_->GetCopyableFootprints(
            pResourceDesc, FirstSubresource, NumSubresources, BaseOffset,
            pLayouts, pNumRows, pRowSizeInBytes, pTotalBytes);
    }
    HRESULT STDMETHODCALLTYPE CreateQueryHeap(
        const D3D12_QUERY_HEAP_DESC* pDesc, REFIID riid, void** ppvHeap) override
    {
        return inner_->CreateQueryHeap(pDesc, riid, ppvHeap);
    }
    HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL Enable) override
    {
        return inner_->SetStablePowerState(Enable);
    }
    HRESULT STDMETHODCALLTYPE CreateCommandSignature(
        const D3D12_COMMAND_SIGNATURE_DESC* pDesc, ID3D12RootSignature* pRootSignature,
        REFIID riid, void** ppvCommandSignature) override
    {
        return inner_->CreateCommandSignature(pDesc, pRootSignature, riid, ppvCommandSignature);
    }
    void STDMETHODCALLTYPE GetResourceTiling(
        ID3D12Resource* pTiledResource, UINT* pNumTilesForEntireResource,
        D3D12_PACKED_MIP_INFO* pPackedMipDesc, D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
        UINT* pNumSubresourceTilings, UINT FirstSubresourceTilingToGet,
        D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips) override
    {
        inner_->GetResourceTiling(
            pTiledResource, pNumTilesForEntireResource, pPackedMipDesc,
            pStandardTileShapeForNonPackedMips, pNumSubresourceTilings,
            FirstSubresourceTilingToGet, pSubresourceTilingsForNonPackedMips);
    }
    LUID STDMETHODCALLTYPE GetAdapterLuid() override
    {
        return hideAdapterLuid ? LUID{MAXDWORD, -1} : inner_->GetAdapterLuid();
    }

    HRESULT STDMETHODCALLTYPE CreatePipelineLibrary(
        const void* pLibraryBlob, SIZE_T BlobLength, REFIID riid, void** ppPipelineLibrary) override
    {
        createLibraryCalls.fetch_add(1u, std::memory_order_relaxed);
        if (BlobLength != 0u && snapshotEntered) {
            SetEvent(snapshotEntered);
            if (WaitForSingleObject(snapshotContinue, 5000u) != WAIT_OBJECT_0) {
                return E_ABORT;
            }
        }
        if ((BlobLength != 0u && failSnapshotCreate) ||
            failCreateLibrary.load(std::memory_order_acquire)) {
            if (ppPipelineLibrary) {
                *ppPipelineLibrary = nullptr;
            }
            injectedFailures.fetch_add(1u, std::memory_order_relaxed);
            return E_OUTOFMEMORY;
        }
        return inner_->CreatePipelineLibrary(pLibraryBlob, BlobLength, riid, ppPipelineLibrary);
    }
    HRESULT STDMETHODCALLTYPE SetEventOnMultipleFenceCompletion(
        ID3D12Fence* const* ppFences, const UINT64* pFenceValues, UINT NumFences,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS Flags, HANDLE hEvent) override
    {
        return inner_->SetEventOnMultipleFenceCompletion(ppFences, pFenceValues, NumFences, Flags, hEvent);
    }
    HRESULT STDMETHODCALLTYPE SetResidencyPriority(
        UINT NumObjects, ID3D12Pageable* const* ppObjects, const D3D12_RESIDENCY_PRIORITY* pPriorities) override
    {
        return inner_->SetResidencyPriority(NumObjects, ppObjects, pPriorities);
    }

private:
    ComPtr<ID3D12Device1> inner_;
    std::atomic<ULONG> refCount_{1u};
};

// NEW-LARP2-11R: a failed feature query must not be cached as a definite
// false. While queries fail, every call retries (miss counter advances, no
// hits); once the query answers, the definite result is cached and later
// calls hit without touching the driver again.
bool CheckDeviceFeatureCacheFailureRetry(ID3D12Device* device)
{
    ComPtr<ID3D12Device1> innerDev1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(innerDev1.GetAddressOf())))) {
        return false;
    }
    ComPtr<FailInjectingDevice1> failDev;
    failDev.Attach(new FailInjectingDevice1(innerDev1));
    ID3D12Device* wrapped = failDev.Get();
    ReleaseDeviceTranslationCaches(wrapped);

    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    const bool expectedSm66 =
        SUCCEEDED(innerDev1->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6);

    bool ok = true;
    failDev->failFeatureSupport.store(true, std::memory_order_release);
    ok = ok && !DeviceSupportsSm66Cached(wrapped) && !DeviceSupportsSm66Cached(wrapped);
    ok = ok && failDev->featureSupportCalls.load(std::memory_order_relaxed) == 2u;

    failDev->failFeatureSupport.store(false, std::memory_order_release);
    ok = ok && DeviceSupportsSm66Cached(wrapped) == expectedSm66 &&
        failDev->featureSupportCalls.load(std::memory_order_relaxed) == 3u;
    ok = ok && DeviceSupportsSm66Cached(wrapped) == expectedSm66 &&
        failDev->featureSupportCalls.load(std::memory_order_relaxed) == 3u;

    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS19 opts{};
        const bool expectedAniso =
            SUCCEEDED(innerDev1->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &opts, sizeof(opts))) &&
            opts.AnisoFilterWithPointMipSupported != FALSE;
        const uint32_t callsBefore = failDev->featureSupportCalls.load(std::memory_order_relaxed);
        ok = ok && DeviceSupportsAnisoPointMipCached(wrapped) == expectedAniso &&
            DeviceSupportsAnisoPointMipCached(wrapped) == expectedAniso &&
            failDev->featureSupportCalls.load(std::memory_order_relaxed) == callsBefore + 1u;
    }
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
        const bool expectedRt =
            SUCCEEDED(innerDev1->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) &&
            opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
        const uint32_t callsBefore = failDev->featureSupportCalls.load(std::memory_order_relaxed);
        ok = ok && DeviceSupportsRaytracingTier11Cached(wrapped) == expectedRt &&
            DeviceSupportsRaytracingTier11Cached(wrapped) == expectedRt &&
            failDev->featureSupportCalls.load(std::memory_order_relaxed) == callsBefore + 1u;
    }

    ReleaseDeviceTranslationCaches(wrapped);
    if (!ok) {
        std::fprintf(stderr, "FAIL: device feature cache failure-retry contract violated\n");
    }
    return ok;
}

bool CheckDormantReopenFailureInjectionAndFallback(
    ID3D12Device* device,
    const std::vector<uint8_t>& csBytecode)
{
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> realPso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    if (!CreateMinimalComputeFixture(device, csBytecode, root, realPso, csDesc)) {
        std::fprintf(stderr, "FAIL: dormant reopen failure-injection fixture creation failed\n");
        return false;
    }

    const wchar_t* kKeyA = L"C_reopen_fallback_key_a_0000000000000001";
    const wchar_t* kKeyB = L"C_reopen_fallback_key_b_0000000000000002";

    // Missing PCI identity with an explicit cache directory still allows a
    // real native pipeline to round-trip through the memory-only library.
    {
        ComPtr<ID3D12Device1> innerDev1;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(innerDev1.GetAddressOf())))) {
            return false;
        }
        ComPtr<FailInjectingDevice1> unknownDevice;
        unknownDevice.Attach(new FailInjectingDevice1(innerDev1));
        unknownDevice->hideAdapterLuid = true;
        TempDirGuard tempDir;
        if (tempDir.path.empty()) {
            return false;
        }
        TranslatedPipelineLibrary lib(unknownDevice.Get(), tempDir.path);
        ComPtr<ID3D12PipelineState> loaded;
        if (FAILED(lib.Status()) || !lib.Path().empty() || lib.IsWarmLibrary() ||
            lib.StorePipeline(kKeyA, realPso.Get()) != S_OK ||
            lib.TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(loaded.GetAddressOf())) != S_OK ||
            !loaded || lib.SaveIfDirty(/*force=*/true) != S_FALSE ||
            !std::filesystem::is_empty(tempDir.path)) {
            std::fprintf(stderr, "FAIL: missing adapter identity touched the disk cache or lost memory caching\n");
            return false;
        }
    }

    // Part 1: Disk reopen fails (corrupt .psolib) -> empty-library fallback must clear
    // names, reset snapshotPublishedOnDisk/blobBytes/generation/savedGeneration so old
    // keys can be re-stored (S_OK, not S_FALSE) and re-persisted cleanly.
    {
        TempDirGuard tempDir;
        if (tempDir.path.empty()) {
            std::fprintf(stderr, "FAIL: Part 1 tempDir creation failed\n");
            return false;
        }
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(lib->Status())) {
            std::fprintf(stderr, "FAIL: Part 1 cold library init failed\n");
            return false;
        }
        if (lib->StorePipeline(kKeyA, realPso.Get()) != S_OK ||
            lib->StorePipeline(kKeyB, realPso.Get()) != S_OK) {
            std::fprintf(stderr, "FAIL: Part 1 initial StorePipeline failed\n");
            return false;
        }
        if (lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: Part 1 initial SaveIfDirty failed\n");
            return false;
        }
        lib->TrimIdleState(/*force=*/true);
        if (lib->Telemetry().materializedLibraryShardCount != 0u) {
            std::fprintf(stderr, "FAIL: Part 1 library did not enter dormancy\n");
            return false;
        }

        // Corrupt the on-disk .psolib so EnsurePrimaryLibraryLocked falls back to emptyLib.
        {
            std::ofstream corrupt(lib->Path(), std::ios::binary | std::ios::trunc);
            const char junk[] = "CORRUPTED_PSOLIB_HEADER_FOR_FALLBACK_TEST";
            corrupt.write(junk, sizeof(junk) - 1u);
            corrupt.flush();
            if (!corrupt) {
                std::fprintf(stderr, "FAIL: Part 1 failed to corrupt .psolib on disk\n");
                return false;
            }
        }

        ComPtr<ID3D12PipelineState> missPso;
        bool missDedup = true;
        const HRESULT missHr = lib->TryLoadCompute(
            kKeyA, csDesc, IID_PPV_ARGS(missPso.GetAddressOf()), &missDedup);
        if (SUCCEEDED(missHr) || missPso != nullptr ||
            lib->Telemetry().blobBytes != 0ull) {
            std::fprintf(stderr,
                "FAIL: Part 1 corrupt-disk fallback did not cleanly miss/reset state "
                "(hr=0x%08lX blobBytes=%llu)\n",
                static_cast<unsigned long>(missHr),
                static_cast<unsigned long long>(lib->Telemetry().blobBytes));
            return false;
        }

        // Old key kKeyA must be accepted as a fresh store (S_OK, not S_FALSE from stale names).
        const HRESULT restoreHr = lib->StorePipeline(kKeyA, realPso.Get());
        if (restoreHr != S_OK) {
            std::fprintf(stderr,
                "FAIL: Part 1 StorePipeline(kKeyA) after empty fallback returned 0x%08lX (expected S_OK)\n",
                static_cast<unsigned long>(restoreHr));
            return false;
        }

        // Load kKeyA directly from the reopened fallback library (no dedup fingerprint stored).
        ComPtr<ID3D12PipelineState> reloadedPso;
        bool reloadedDedup = true;
        const HRESULT reloadHr = lib->TryLoadCompute(
            kKeyA, csDesc, IID_PPV_ARGS(reloadedPso.GetAddressOf()), &reloadedDedup);
        if (FAILED(reloadHr) || !reloadedPso || reloadedDedup) {
            std::fprintf(stderr,
                "FAIL: Part 1 TryLoadCompute(kKeyA) after re-store failed (hr=0x%08lX dedup=%u)\n",
                static_cast<unsigned long>(reloadHr), reloadedDedup ? 1u : 0u);
            return false;
        }

        // SaveIfDirty without forceRewrite must observe generation != savedGeneration and persist.
        const HRESULT resaveHr = lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false);
        if (resaveHr != S_OK || lib->Telemetry().blobBytes == 0ull) {
            std::fprintf(stderr,
                "FAIL: Part 1 SaveIfDirty after fallback re-store failed (hr=0x%08lX blobBytes=%llu)\n",
                static_cast<unsigned long>(resaveHr),
                static_cast<unsigned long long>(lib->Telemetry().blobBytes));
            return false;
        }

        // Fresh process reopen must warm-load kKeyA from the re-persisted .psolib.
        auto reopened = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        ComPtr<ID3D12PipelineState> persistedPso;
        bool persistedDedup = true;
        if (FAILED(reopened->Status()) || !reopened->IsWarmLibrary() ||
            FAILED(reopened->TryLoadCompute(
                kKeyA, csDesc, IID_PPV_ARGS(persistedPso.GetAddressOf()), &persistedDedup)) ||
            !persistedPso || persistedDedup) {
            std::fprintf(stderr, "FAIL: Part 1 fresh reopen did not warm-load re-persisted kKeyA\n");
            return false;
        }
    }

    // Part 2: Concurrent empty-library fallback when .psolib is deleted while dormant
    // under simultaneous TryLoadCompute + StorePipeline traffic.
    {
        TempDirGuard tempDir;
        if (tempDir.path.empty()) {
            std::fprintf(stderr, "FAIL: Part 2 tempDir creation failed\n");
            return false;
        }
        auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(lib->Status()) ||
            lib->StorePipeline(kKeyA, realPso.Get()) != S_OK ||
            lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: Part 2 setup failed\n");
            return false;
        }
        lib->TrimIdleState(/*force=*/true);
        if (lib->Telemetry().materializedLibraryShardCount != 0u) {
            std::fprintf(stderr, "FAIL: Part 2 dormancy entry failed\n");
            return false;
        }
        std::error_code delEc;
        std::filesystem::remove(lib->Path(), delEc);
        if (delEc || std::filesystem::exists(lib->Path(), delEc)) {
            std::fprintf(stderr, "FAIL: Part 2 failed to delete dormant .psolib\n");
            return false;
        }

        std::atomic<bool> start{false};
        std::atomic<bool> badError{false};
        std::vector<std::thread> workers;
        for (int t = 0; t < 6; ++t) {
            workers.emplace_back([&, t] {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 64; ++i) {
                    ComPtr<ID3D12PipelineState> outPso;
                    const wchar_t* key = ((i + t) & 1) ? kKeyB : kKeyA;
                    (void)lib->TryLoadCompute(key, csDesc, IID_PPV_ARGS(outPso.GetAddressOf()));
                }
            });
        }
        for (int t = 0; t < 2; ++t) {
            workers.emplace_back([&, t] {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 32; ++i) {
                    const std::wstring key = L"C_conc_fallback_" + std::to_wstring(t) +
                        L"_" + std::to_wstring(i);
                    const HRESULT hr = lib->StorePipeline(key.c_str(), realPso.Get());
                    if (FAILED(hr)) {
                        badError.store(true, std::memory_order_relaxed);
                    }
                }
            });
        }
        start.store(true, std::memory_order_release);
        for (auto& th : workers) {
            th.join();
        }
        if (badError.load(std::memory_order_relaxed)) {
            std::fprintf(stderr, "FAIL: Part 2 concurrent empty-library fallback failed\n");
            return false;
        }
        const HRESULT restoreHr = lib->StorePipeline(kKeyA, realPso.Get());
        if (FAILED(restoreHr)) {
            std::fprintf(stderr, "FAIL: Part 2 re-store of kKeyA failed (0x%08lX)\n",
                         static_cast<unsigned long>(restoreHr));
            return false;
        }
        if (lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false) != S_OK) {
            std::fprintf(stderr, "FAIL: Part 2 SaveIfDirty after concurrent fallback failed\n");
            return false;
        }
        auto reopened = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        ComPtr<ID3D12PipelineState> persistedPso;
        if (FAILED(reopened->Status()) || !reopened->IsWarmLibrary() ||
            FAILED(reopened->TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(persistedPso.GetAddressOf()))) ||
            !persistedPso) {
            std::fprintf(stderr, "FAIL: Part 2 fresh reopen missed re-persisted kKeyA\n");
            return false;
        }
    }

    // Part 3: Inject EnsurePrimaryLibraryLocked() failure (CreatePipelineLibrary -> E_OUTOFMEMORY)
    // under concurrent loads, stores (mutating names), and TrimIdleState(true) to verify
    // zero unlocked library/snapshot/names access and clean recovery once failures clear.
    {
        ComPtr<ID3D12Device1> innerDev1;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(innerDev1.GetAddressOf()))) || !innerDev1) {
            std::fprintf(stderr, "FAIL: Part 3 ID3D12Device1 QI failed\n");
            return false;
        }
        ComPtr<FailInjectingDevice1> failDev;
        failDev.Attach(new FailInjectingDevice1(innerDev1));

        TempDirGuard tempDir;
        if (tempDir.path.empty()) {
            std::fprintf(stderr, "FAIL: Part 3 tempDir creation failed\n");
            return false;
        }
        auto lib = std::make_shared<TranslatedPipelineLibrary>(failDev.Get(), tempDir.path, 0u, 0u, false);
        if (FAILED(lib->Status()) ||
            lib->StorePipeline(kKeyA, realPso.Get()) != S_OK ||
            lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: Part 3 setup failed\n");
            return false;
        }
        lib->TrimIdleState(/*force=*/true);
        if (lib->Telemetry().materializedLibraryShardCount != 0u) {
            std::fprintf(stderr, "FAIL: Part 3 dormancy entry failed\n");
            return false;
        }

        // Reject only the otherwise valid payload. The driver can create an
        // empty library, which must not replace the already published data.
        const auto readSnapshot = [&]() {
            std::ifstream file(lib->Path(), std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        };
        const auto priorSnapshot = readSnapshot();
        failDev->failSnapshotCreate = true;
        {
            ComPtr<ID3D12PipelineState> outPso;
            const HRESULT loadHr = lib->TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (loadHr != E_INVALIDARG || outPso != nullptr ||
                failDev->injectedFailures.load(std::memory_order_relaxed) == 0u) {
                std::fprintf(stderr,
                    "FAIL: Part 3 injected reopen failure on TryLoadCompute unexpected "
                    "(hr=0x%08lX inj=%u)\n",
                    static_cast<unsigned long>(loadHr),
                    failDev->injectedFailures.load(std::memory_order_relaxed));
                return false;
            }
            const HRESULT storeHr = lib->StorePipeline(kKeyB, realPso.Get());
            if (storeHr != E_OUTOFMEMORY ||
                lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true) != E_OUTOFMEMORY ||
                priorSnapshot.empty() || readSnapshot() != priorSnapshot) {
                std::fprintf(stderr,
                    "FAIL: Part 3 injected reopen failure on StorePipeline unexpected "
                    "(hr=0x%08lX)\n",
                    static_cast<unsigned long>(storeHr));
                return false;
            }
        }
        failDev->failSnapshotCreate = false;
        failDev->failCreateLibrary.store(true, std::memory_order_release);

        // Concurrent storm: readers hit EnsurePrimaryLibraryLocked failure path while
        // writers mutate names and toggler cycles save -> dormant -> fault-injected reopen.
        std::atomic<bool> start{false};
        std::atomic<bool> stopToggle{false};
        std::vector<std::thread> workers;
        for (int t = 0; t < 6; ++t) {
            workers.emplace_back([&] {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 200; ++i) {
                    ComPtr<ID3D12PipelineState> outPso;
                    const HRESULT hr = lib->TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(outPso.GetAddressOf()));
                    (void)hr;
                }
            });
        }
        for (int t = 0; t < 2; ++t) {
            workers.emplace_back([&, t] {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 64; ++i) {
                    const std::wstring key = L"C_fail_inj_" + std::to_wstring(t) +
                        L"_" + std::to_wstring(i);
                    (void)lib->StorePipeline(key.c_str(), realPso.Get());
                }
            });
        }
        std::thread toggler([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            uint32_t step = 0u;
            while (!stopToggle.load(std::memory_order_acquire)) {
                if ((step & 1u) == 0u) {
                    failDev->failCreateLibrary.store(false, std::memory_order_release);
                    (void)lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false);
                    lib->TrimIdleState(/*force=*/true);
                    failDev->failCreateLibrary.store(true, std::memory_order_release);
                } else {
                    failDev->failCreateLibrary.store(false, std::memory_order_release);
                }
                ++step;
                std::this_thread::yield();
            }
        });

        start.store(true, std::memory_order_release);
        for (auto& th : workers) {
            th.join();
        }
        stopToggle.store(true, std::memory_order_release);
        toggler.join();

        // Clear fault injection and verify full recovery from dormant/reopened state.
        failDev->failCreateLibrary.store(false, std::memory_order_release);
        if (failDev->injectedFailures.load(std::memory_order_relaxed) < 2u) {
            std::fprintf(stderr, "FAIL: Part 3 fault injection did not exercise failure path\n");
            return false;
        }
        ComPtr<ID3D12PipelineState> recoveredPso;
        HRESULT recoverHr = lib->TryLoadCompute(
            kKeyA, csDesc, IID_PPV_ARGS(recoveredPso.GetAddressOf()));
        if (FAILED(recoverHr) || !recoveredPso) {
            std::fprintf(stderr,
                "FAIL: Part 3 recovery TryLoadCompute(kKeyA) failed after clearing fault "
                "(hr=0x%08lX)\n",
                static_cast<unsigned long>(recoverHr));
            return false;
        }
    }

    // Part 4: Record a pending store while the library lock is held by
    // a dormant snapshot load. A failed drain must leave it queued.
    {
        ComPtr<ID3D12Device1> innerDev1;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(innerDev1.GetAddressOf())))) {
            return false;
        }
        ComPtr<FailInjectingDevice1> failDev;
        failDev.Attach(new FailInjectingDevice1(innerDev1));
        TempDirGuard tempDir;
        if (tempDir.path.empty()) {
            return false;
        }
        auto lib = std::make_unique<TranslatedPipelineLibrary>(failDev.Get(), tempDir.path);
        if (FAILED(lib->Status()) || lib->StorePipeline(kKeyA, realPso.Get()) != S_OK ||
            lib->SaveIfDirty(/*force=*/true) != S_OK) {
            return false;
        }
        lib->TrimIdleState(/*force=*/true);
        if (lib->Telemetry().materializedLibraryShardCount != 0u) {
            return false;
        }
        using pc_compat::test_fixtures::ScopedHandle;
        ScopedHandle entered(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        ScopedHandle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!entered.Get() || !release.Get()) {
            return false;
        }
        failDev->snapshotEntered = entered.Get();
        failDev->snapshotContinue = release.Get();
        failDev->failSnapshotCreate = true;
        std::thread loadThread([&] {
            ComPtr<ID3D12PipelineState> loaded;
            (void)lib->TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(loaded.GetAddressOf()));
        });
        const HRESULT queuedHr = WaitForSingleObject(entered.Get(), 5000u) == WAIT_OBJECT_0
            ? lib->StorePipeline(kKeyB, realPso.Get()) : E_ABORT;
        SetEvent(release.Get());
        loadThread.join();
        failDev->snapshotEntered = nullptr;
        failDev->snapshotContinue = nullptr;
        if (queuedHr != S_OK ||
            lib->SaveIfDirty(/*force=*/true) != E_OUTOFMEMORY) {
            std::fprintf(stderr, "FAIL: pending PSO store failure was not retained and reported\n");
            return false;
        }
        failDev->failSnapshotCreate = false;
        if (lib->SaveIfDirty(/*force=*/true) != S_OK) {
            std::fprintf(stderr, "FAIL: retained pending PSO store did not retry\n");
            return false;
        }
        lib.reset();
        TranslatedPipelineLibrary verifier(device, tempDir.path);
        ComPtr<ID3D12PipelineState> diskA;
        ComPtr<ID3D12PipelineState> diskB;
        if (FAILED(verifier.Status()) ||
            verifier.TryLoadCompute(kKeyA, csDesc, IID_PPV_ARGS(diskA.GetAddressOf())) != S_OK ||
            verifier.TryLoadCompute(kKeyB, csDesc, IID_PPV_ARGS(diskB.GetAddressOf())) != S_OK ||
            !diskA || !diskB) {
            std::fprintf(stderr, "FAIL: pending store recovery did not publish both pipelines\n");
            return false;
        }
    }

    return true;
}

// Verifies cold graphics ID3D12PipelineState LRU eviction, active-recording
// retention safety, COM destruction via PruneUnreferencedDedupPsos, inline
// .psolib reload on re-demand, and concurrent reader/evictor stress safety.
bool CheckColdGraphicsPsoLruEvictionAndReload(ID3D12Device* device)
{
    using Registry = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;
    using Recording = pc_compat::scarlett_pipeline::GraphicsPipelineRecording;

    struct DestructionObserver final : public IUnknown {
        std::atomic<ULONG> refs{1u};
        std::atomic<uint32_t>* destroyed = nullptr;

        explicit DestructionObserver(std::atomic<uint32_t>* counter) noexcept
            : destroyed(counter) {}
        ~DestructionObserver()
        {
            if (destroyed) {
                destroyed->fetch_add(1u, std::memory_order_acq_rel);
            }
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (!ppv) return E_POINTER;
            *ppv = nullptr;
            if (riid == __uuidof(IUnknown)) {
                *ppv = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG next = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (next == 0u) {
                delete this;
            }
            return next;
        }
    };

    static constexpr GUID kObserverGuid = {
        0x7f3a11c2u, 0x4b9du, 0x42e1u, {0xa8u, 0x13u, 0x5cu, 0x9eu, 0x71u, 0x04u, 0xd2u, 0x6bu}};

    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> psBytecode;
    if (!CompileMinimalVs50(vsBytecode) || !CompileMinimalPs50(psBytecode)) {
        std::fprintf(stderr, "FAIL: cold LRU test could not compile vs_5_0/ps_5_0\n");
        return false;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> rootBlob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, rootBlob)) || !root) {
        std::fprintf(stderr, "FAIL: cold LRU test root signature intern failed\n");
        return false;
    }

    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        std::fprintf(stderr, "FAIL: cold LRU test temp dir failed\n");
        return false;
    }
    auto lib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path);
    if (FAILED(lib->Status())) {
        std::fprintf(stderr, "FAIL: cold LRU test library open failed\n");
        return false;
    }

    auto registry = std::make_shared<Registry>();
    constexpr size_t kSlotCount = 4u;
    static constexpr DXGI_FORMAT kFormats[kSlotCount] = {
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
        DXGI_FORMAT_B8G8R8A8_UNORM,
    };

    struct TestSlotState {
        Registry::Registration reg;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        uint64_t fp = 0ull;
        std::wstring key;
        std::shared_ptr<const TranslatedGraphicsPlan> plan;
        std::shared_ptr<Registry::TranslatedOverlaySlot> slot;
        std::atomic<uint32_t> coldCompiles{0u};
        std::atomic<uint32_t> cacheReloads{0u};
        std::atomic<uint32_t> destroyed{0u};
    };
    std::array<TestSlotState, kSlotCount> slots{};

    for (size_t i = 0u; i < kSlotCount; ++i) {
        auto& s = slots[i];
        s.desc = MakeMinimalGraphicsDesc(root.Get(), vsBytecode, psBytecode, kFormats[i]);
        s.fp = TranslatedPipelineLibrary::FingerprintGraphicsDesc(s.desc);
        s.key = L"G_cold_lru_test_" + std::to_wstring(i);
        s.plan = CloneGraphicsPlanWithFixedState({}, s.desc, false);
        const void* titleKey = &s.reg;
        if (!s.plan ||
            FAILED(registry->RegisterCreatedPipeline(titleKey, nullptr, root.Get(), root.Get(), s.reg))) {
            std::fprintf(stderr, "FAIL: cold LRU test RegisterCreatedPipeline[%zu] failed\n", i);
            return false;
        }
        const auto binding = registry->Find(titleKey);
        if (!binding || !binding->translatedOverlay.Slot()) {
            std::fprintf(stderr, "FAIL: cold LRU test Find[%zu] failed\n", i);
            return false;
        }
        s.slot = binding->translatedOverlay.Slot();
        std::weak_ptr<Registry::TranslatedOverlaySlot> weakSlot = s.slot;
        const bool armed = registry->AttachTranslatedLazyCompile(
            titleKey,
            [device, root, lib, weakSlot, &s](uint64_t attempt) -> HRESULT {
                ComPtr<ID3D12PipelineState> pso;
                bool fromDedup = false;
                HRESULT hr = lib->TryLoadGraphics(
                    s.key.c_str(), s.desc, IID_PPV_ARGS(pso.GetAddressOf()), &fromDedup);
                if (SUCCEEDED(hr) && pso) {
                    s.cacheReloads.fetch_add(1u, std::memory_order_acq_rel);
                } else {
                    hr = device->CreateGraphicsPipelineState(&s.desc, IID_PPV_ARGS(pso.GetAddressOf()));
                    if (FAILED(hr) || !pso) {
                        return FAILED(hr) ? hr : E_FAIL;
                    }
                    s.coldCompiles.fetch_add(1u, std::memory_order_acq_rel);
                    (void)lib->StorePipelineWithFingerprint(s.key.c_str(), pso.Get(), s.fp);
                }
                ComPtr<DestructionObserver> obs;
                obs.Attach(new (std::nothrow) DestructionObserver(&s.destroyed));
                if (obs) {
                    (void)pso->SetPrivateDataInterface(kObserverGuid, obs.Get());
                }
                if (const auto target = weakSlot.lock()) {
                    Registry::TranslatedOverlay ov{};
                    ov.pipeline = std::move(pso);
                    ov.root = root;
                    ov.plan = s.plan;
                    target->PublishLazyOverlay(attempt, std::move(ov));
                }
                return S_OK;
            },
            s.slot.get());
        if (!armed || s.slot->ResolveDemandedOverlay(500u, 5u) != S_OK || !s.slot->HasOverlay()) {
            std::fprintf(stderr, "FAIL: cold LRU test initial materialize[%zu] failed\n", i);
            return false;
        }
    }

    // Persist all 4 PSOs into .psolib so post-eviction reloads hit the library.
    if (FAILED(lib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/false))) {
        std::fprintf(stderr, "FAIL: cold LRU test SaveIfDirty failed\n");
        return false;
    }

    // Part 1: Menu/boot guard (curFrame3d == 0 never evicts), 3D-frame + wall
    // LRU ordering, minResidentSlots, and real COM destruction via TrimIdleState.
    // Mark slots 0 and 1 cold (frame=5/6, t=1000/2000), slots 2 and 3 hot
    // (frame=95/96, t=95000/96000).
    std::atomic<uint64_t> injectedFrame3d{0ull};
    const auto readInjectedFrame3d = [](void* ctx) noexcept -> uint64_t {
        return static_cast<const std::atomic<uint64_t>*>(ctx)->load(std::memory_order_acquire);
    };
    const pc_compat::scarlett_pipeline::PsoLruFrame3dProvider provider{
        readInjectedFrame3d, &injectedFrame3d};
    const pc_compat::scarlett_pipeline::ScopedPsoLruFrame3dProvider scopedFrame3d(provider);
    if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 0ull) {
        std::fprintf(stderr, "FAIL: cold LRU injected scene-frame provider did not report 0\n");
        return false;
    }
    slots[0].slot->Touch(1000ull, 5ull);
    slots[1].slot->Touch(2000ull, 6ull);
    slots[2].slot->Touch(95000ull, 95ull);
    slots[3].slot->Touch(96000ull, 96ull);

    std::atomic<uint64_t> hookNowMs{100000ull};
    std::atomic<uint64_t> hookCurFrame3d{0ull};
    std::atomic<uint64_t> hookIdleFrames{45ull};
    std::atomic<size_t> hookMinResident{2u};
    std::atomic<uint64_t> hookIdleMs{30000ull};
    lib->RegisterIdleTrimHook(registry.get(), [&](uint64_t, bool) {
        (void)registry->EvictColdOverlays(
            hookNowMs.load(std::memory_order_acquire),
            hookIdleMs.load(std::memory_order_acquire),
            hookMinResident.load(std::memory_order_acquire),
            128u,
            hookCurFrame3d.load(std::memory_order_acquire),
            hookIdleFrames.load(std::memory_order_acquire));
    });

    // Menu/boot check: curFrame3d == 0 must NEVER evict even when wall age >> 30s.
    lib->TrimIdleState(/*force=*/true);
    for (size_t i = 0u; i < kSlotCount; ++i) {
        if (!slots[i].slot->HasOverlay() || slots[i].destroyed.load(std::memory_order_acquire) != 0u) {
            std::fprintf(stderr,
                "FAIL: cold LRU Part 1 menu guard evicted slot %zu while curFrame3d == 0\n", i);
            return false;
        }
    }

    // Slow-FPS check: wall age >= 30s (t=1000 -> 100000) but only 20 3D frames
    // elapsed (frame 5 -> 25 < 45) must NOT evict active-scene PSOs.
    hookCurFrame3d.store(25ull, std::memory_order_release);
    lib->TrimIdleState(/*force=*/true);
    for (size_t i = 0u; i < kSlotCount; ++i) {
        if (!slots[i].slot->HasOverlay() || slots[i].destroyed.load(std::memory_order_acquire) != 0u) {
            std::fprintf(stderr,
                "FAIL: cold LRU Part 1 slow-FPS guard evicted slot %zu before 45 3D frames elapsed\n", i);
            return false;
        }
    }

    // Advance to 3D frame 100 (>= 45 frames and >= 30s past slots 0/1).
    hookCurFrame3d.store(100ull, std::memory_order_release);

    // Pin slot 1 via an active GraphicsPipelineRecording so Part 2 verifies
    // in-flight recording protection before releasing it.
    Recording recording;
    {
        auto pinned = slots[1].slot->LoadShared(2000ull, 6ull);
        if (!pinned || !recording.RetainOverlay(pinned)) {
            std::fprintf(stderr, "FAIL: cold LRU test RetainOverlay(slot 1) failed\n");
            return false;
        }
    }

    lib->TrimIdleState(/*force=*/true);
    if (slots[0].slot->HasOverlay() || slots[0].destroyed.load(std::memory_order_acquire) == 0u) {
        std::fprintf(stderr,
            "FAIL: cold LRU Part 1 did not evict and destroy unreferenced cold slot 0 "
            "(has=%u destroyed=%u)\n",
            slots[0].slot->HasOverlay() ? 1u : 0u,
            slots[0].destroyed.load(std::memory_order_acquire));
        return false;
    }
    if (!slots[1].slot->HasOverlay() || slots[1].destroyed.load(std::memory_order_acquire) != 0u) {
        std::fprintf(stderr,
            "FAIL: cold LRU Part 2 evicted slot 1 while pinned by active Recording "
            "(has=%u destroyed=%u)\n",
            slots[1].slot->HasOverlay() ? 1u : 0u,
            slots[1].destroyed.load(std::memory_order_acquire));
        return false;
    }
    if (!slots[2].slot->HasOverlay() || !slots[3].slot->HasOverlay()) {
        std::fprintf(stderr, "FAIL: cold LRU Part 1 evicted hot slots 2/3\n");
        return false;
    }

    // Verify AppendSubmissionObjects retains slot 1's pipeline for GPU fence safety,
    // then reset the recording and confirm slot 1 is now evicted and destroyed.
    std::vector<IUnknown*> keepAlive;
    recording.AppendSubmissionObjects(keepAlive);
    if (keepAlive.empty()) {
        std::fprintf(stderr, "FAIL: cold LRU Part 2 AppendSubmissionObjects missed retained overlay\n");
        return false;
    }
    recording.Reset();
    lib->TrimIdleState(/*force=*/true);
    if (slots[1].slot->HasOverlay() || slots[1].destroyed.load(std::memory_order_acquire) == 0u) {
        std::fprintf(stderr,
            "FAIL: cold LRU Part 2 did not evict slot 1 after recording Reset "
            "(has=%u destroyed=%u)\n",
            slots[1].slot->HasOverlay() ? 1u : 0u,
            slots[1].destroyed.load(std::memory_order_acquire));
        return false;
    }

    // Part 3: Transparent inline .psolib reload on re-demand (zero cold recompiles)
    // and 2x reload backoff preventing re-eviction at 1x threshold.
    injectedFrame3d.store(101ull, std::memory_order_release);
    if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 101ull) {
        std::fprintf(stderr, "FAIL: cold LRU injected scene-frame provider did not advance to 101\n");
        return false;
    }
    if (slots[0].slot->ResolveDemandedOverlay(500u, 5u) != S_OK ||
        slots[1].slot->ResolveDemandedOverlay(500u, 5u) != S_OK) {
        std::fprintf(stderr, "FAIL: cold LRU Part 3 re-demand reload failed\n");
        return false;
    }
    auto reloaded0 = slots[0].slot->LoadShared(101000ull, 101ull);
    auto reloaded1 = slots[1].slot->LoadShared(101000ull, 101ull);
    if (!reloaded0 || !reloaded0->pipeline || !reloaded1 || !reloaded1->pipeline ||
        slots[0].coldCompiles.load(std::memory_order_acquire) != 1u ||
        slots[1].coldCompiles.load(std::memory_order_acquire) != 1u ||
        slots[0].cacheReloads.load(std::memory_order_acquire) < 1u ||
        slots[1].cacheReloads.load(std::memory_order_acquire) < 1u) {
        std::fprintf(stderr,
            "FAIL: cold LRU Part 3 did not reload cleanly from .psolib "
            "(cold=%u/%u reloads=%u/%u)\n",
            slots[0].coldCompiles.load(), slots[1].coldCompiles.load(),
            slots[0].cacheReloads.load(), slots[1].cacheReloads.load());
        return false;
    }
    reloaded0.reset();
    reloaded1.reset();

    // Reload backoff verification: slots 0/1 have evictCount == 1, so they need
    // 2x thresholds (90 3D frames and 60s). At +50 frames / +40s (1x passed, 2x not),
    // slots 0/1 must stay resident while slots 2/3 stay hot.
    slots[2].slot->Touch(150000ull, 150ull);
    slots[3].slot->Touch(150000ull, 150ull);
    hookNowMs.store(141000ull, std::memory_order_release);
    hookCurFrame3d.store(151ull, std::memory_order_release);
    lib->TrimIdleState(/*force=*/true);
    if (!slots[0].slot->HasOverlay() || !slots[1].slot->HasOverlay()) {
        std::fprintf(stderr, "FAIL: cold LRU Part 3b reload backoff evicted slots 0/1 at 1x threshold\n");
        return false;
    }
    // At +95 frames / +70s (>= 2x), slots 0/1 become eligible again.
    slots[2].slot->Touch(195000ull, 195ull);
    slots[3].slot->Touch(195000ull, 195ull);
    hookNowMs.store(171000ull, std::memory_order_release);
    hookCurFrame3d.store(196ull, std::memory_order_release);
    lib->TrimIdleState(/*force=*/true);
    if (slots[0].slot->HasOverlay() || slots[1].slot->HasOverlay()) {
        std::fprintf(stderr, "FAIL: cold LRU Part 3b did not evict slots 0/1 after 2x backoff elapsed\n");
        return false;
    }

    // Part 4: Concurrent reader + evictor stress across all 4 slots.
    hookMinResident.store(0u, std::memory_order_release);
    hookIdleMs.store(0ull, std::memory_order_release);
    hookIdleFrames.store(0ull, std::memory_order_release);
    std::atomic<bool> start{false};
    std::atomic<bool> stopTrimmer{false};
    std::atomic<bool> readerFailed{false};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int iter = 0; iter < 64; ++iter) {
                auto& s = slots[static_cast<size_t>((t + iter) & 3)];
                auto ov = s.slot->LoadShared(200000ull + static_cast<uint64_t>(iter), 200ull + static_cast<uint64_t>(iter));
                if (!ov) {
                    if (s.slot->ResolveDemandedOverlay(1000u, 2u) != S_OK) {
                        readerFailed.store(true, std::memory_order_release);
                        return;
                    }
                    ov = s.slot->LoadShared(200000ull + static_cast<uint64_t>(iter), 200ull + static_cast<uint64_t>(iter));
                }
                if (ov && !ov->pipeline) {
                    readerFailed.store(true, std::memory_order_release);
                    return;
                }
            }
        });
    }
    std::thread trimmer([&] {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!stopTrimmer.load(std::memory_order_acquire)) {
            lib->TrimIdleState(/*force=*/false);
            std::this_thread::yield();
        }
    });
    start.store(true, std::memory_order_release);
    for (auto& th : readers) {
        th.join();
    }
    stopTrimmer.store(true, std::memory_order_release);
    trimmer.join();
    lib->UnregisterIdleTrimHook(registry.get());

    // Verify scarlett_pipeline::SetPsoLruFrame3dProvider restores cleanly.
    {
        std::atomic<uint64_t> altFrame{777ull};
        const pc_compat::scarlett_pipeline::PsoLruFrame3dProvider altProvider{
            readInjectedFrame3d, &altFrame};
        const auto prev = pc_compat::scarlett_pipeline::SetPsoLruFrame3dProvider(altProvider);
        const bool sawAlt = (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() == 777ull);
        (void)pc_compat::scarlett_pipeline::SetPsoLruFrame3dProvider(prev);
        if (!sawAlt || pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 101ull) {
            std::fprintf(stderr, "FAIL: SetPsoLruFrame3dProvider restore mismatch\n");
            return false;
        }
    }

    if (readerFailed.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "FAIL: cold LRU Part 4 concurrent reader/evictor stress failed\n");
        return false;
    }
    return true;
}

constexpr std::string_view kPipelineProbe = "--isolated-pipeline=";

// The pipeline tests need a fresh native library and scheduler instance.
bool RunPipelineProbe(std::string_view mode)
{
    ComPtr<ID3D12Device> device;
    if (!CreateWarpDevice(device)) return false;
    const ScopedDeviceTranslationCacheCleanup cleanup(device.Get());
    if (mode == "graphics-four-phase") return CheckGraphicsFourPhasePipeline(device.Get());

    std::vector<uint8_t> csBytecode;
    if (!CompileMinimalCs50(csBytecode)) return false;
    if (mode == "warm-library") return CheckDecoupledSchedulerAndWarmLibrary(device.Get(), csBytecode);
    return false;
}

bool CheckIsolatedPipeline(std::wstring_view childArgs)
{
    auto probe = pc_compat::test_runner::Utf8ToWide(kPipelineProbe);
    probe.append(childArgs);
    return pc_compat::test_fixtures::RunSelfWithEnvironment(nullptr, nullptr, probe, 120000u);
}

bool CheckPsoLruProviderLifetime()
{
    const auto readAtomic = [](void* ctx) noexcept -> uint64_t {
        return static_cast<const std::atomic<uint64_t>*>(ctx)->load(std::memory_order_acquire);
    };

    // 2. N10 out-of-order overlapping ScopedPsoLruFrame3dProvider scopes must never restore a
    //    destroyed provider or corrupt the active top-of-stack provider.
    const uint64_t baselineFrame = pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d();
    {
        std::atomic<uint64_t> frameA{111ull};
        std::atomic<uint64_t> frameB{222ull};
        std::optional<pc_compat::scarlett_pipeline::ScopedPsoLruFrame3dProvider> scopeA;
        std::optional<pc_compat::scarlett_pipeline::ScopedPsoLruFrame3dProvider> scopeB;
        scopeA.emplace(pc_compat::scarlett_pipeline::PsoLruFrame3dProvider{readAtomic, &frameA});
        if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 111ull) {
            std::fprintf(stderr, "FAIL: N10 scopeA did not report 111\n");
            return false;
        }
        scopeB.emplace(pc_compat::scarlett_pipeline::PsoLruFrame3dProvider{readAtomic, &frameB});
        if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 222ull) {
            std::fprintf(stderr, "FAIL: N10 scopeB did not report 222\n");
            return false;
        }
        // Destroy outer scopeA BEFORE inner scopeB, then poison frameA.
        scopeA.reset();
        frameA.store(0xDEADDEADDEADDEADull, std::memory_order_release);
        if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != 222ull) {
            std::fprintf(stderr, "FAIL: N10 out-of-order scopeA destroy corrupted active scopeB\n");
            return false;
        }
        scopeB.reset();
        frameB.store(0xDEADDEADDEADDEADull, std::memory_order_release);
        if (pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() != baselineFrame) {
            std::fprintf(stderr, "FAIL: N10 scopeB destroy did not restore baseline frame\n");
            return false;
        }
    }

    // 3. N10 concurrent reader + rapid scoped install/destroy drain verification:
    //    ~ScopedPsoLruFrame3dProvider() must drain all active pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d() readers
    //    under its exclusive SRWLOCK before returning, so poisoning the context immediately
    //    after destruction must never be observed by any concurrent reader.
    constexpr uint64_t kPoison = 0xDEADDEADDEADDEADull;
    constexpr int kReaderThreads = 4;
    std::atomic<int> readyReaders{0};
    std::atomic<bool> stopReaders{false};
    std::atomic<bool> sawPoison{false};
    std::atomic<uint64_t> totalReads{0ull};
    std::vector<std::thread> readers;
    readers.reserve(static_cast<size_t>(kReaderThreads));
    for (int t = 0; t < kReaderThreads; ++t) {
        readers.emplace_back([&]() {
            readyReaders.fetch_add(1, std::memory_order_release);
            uint64_t localReads = 0ull;
            while (!stopReaders.load(std::memory_order_acquire)) {
                const uint64_t v = pc_compat::scarlett_pipeline::CurrentPsoLruFrame3d();
                ++localReads;
                if (v == kPoison) {
                    sawPoison.store(true, std::memory_order_release);
                    break;
                }
            }
            totalReads.fetch_add(localReads, std::memory_order_relaxed);
        });
    }
    while (readyReaders.load(std::memory_order_acquire) < kReaderThreads) {
        std::this_thread::yield();
    }
    for (uint64_t iter = 0ull; iter < 256ull; ++iter) {
        std::atomic<uint64_t> scopedVal{1000ull + iter};
        {
            const pc_compat::scarlett_pipeline::ScopedPsoLruFrame3dProvider guard(
                pc_compat::scarlett_pipeline::PsoLruFrame3dProvider{readAtomic, &scopedVal});
            std::this_thread::yield();
        }
        // Immediately poison after guard destruction; if any reader were still inside the
        // callback without SRWLOCK drain, it could observe kPoison (or UAF on stack exit).
        scopedVal.store(kPoison, std::memory_order_release);
    }
    stopReaders.store(true, std::memory_order_release);
    for (auto& th : readers) {
        th.join();
    }
    if (sawPoison.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "FAIL: N10 concurrent reader observed poisoned provider context (reads=%llu)\n",
                     static_cast<unsigned long long>(totalReads.load(std::memory_order_relaxed)));
        return false;
    }
    if (totalReads.load(std::memory_order_relaxed) == 0ull) {
        std::fprintf(stderr, "FAIL: N10 concurrent readers performed zero reads\n");
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2) {
        const std::string_view arg(argv[1]);
        if (arg.starts_with(kPipelineProbe)) {
            return RunPipelineProbe(arg.substr(kPipelineProbe.size())) ? 0 : 1;
        }
        if (arg == "--pso-writer-lease-blocked" || arg == "--pso-writer-lease-available") {
            return CheckCacheWriterLeaseChild(arg == "--pso-writer-lease-available") ? 0 : 1;
        }
    }
    namespace tr = pc_compat::test_runner;

    ComPtr<ID3D12Device> device;
    std::unique_ptr<ScopedDeviceTranslationCacheCleanup> cleanup;
    std::vector<uint8_t> csBytecode;

    auto ensureCs = [&]() -> bool {
        if (!csBytecode.empty()) {
            return true;
        }
        return CompileMinimalCs50(csBytecode);
    };
    auto wrap = [](bool ok, const char* failReason) -> tr::CaseResult {
        return ok ? tr::CaseResult::Pass() : tr::CaseResult::Fail(failReason);
    };

    const std::vector<tr::CaseSpec> cases = {
        {"lru_frame3d_provider_lifetime", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Concurrent frame3d provider replacement waits for readers",
         [&](const tr::CaseContext&) {
             return wrap(CheckPsoLruProviderLifetime(),
                         "Frame provider lifetime check failed");
         }},
        {"static_sampler_and_key_determinism", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Static sampler canonicalization, priming digest, and key determinism",
         [&](const tr::CaseContext&) {
             return wrap(CheckStaticSamplerAndKeyDeterminism(device.Get()),
                         "static sampler and key determinism failed");
         }},
        {"root_sig_intern", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Root signature interning and device cache cleanup",
         [&](const tr::CaseContext&) {
             return wrap(CheckRootSigIntern(device.Get()),
                         "root signature intern or device cleanup failed");
         }},
        {"device_feature_cache_failure_retry", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Unified device feature cache: failed queries retry, definite answers hit",
         [&](const tr::CaseContext&) {
             return wrap(CheckDeviceFeatureCacheFailureRetry(device.Get()),
                         "device feature cache failure retry failed");
         }},
        {"decoupled_scheduler_and_warm_library", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Decoupled PSO scheduler, warm .psolib sharding, dedup, and dormancy",
         [&](const tr::CaseContext&) {
             return wrap(CheckIsolatedPipeline(L"warm-library"),
                         "decoupled scheduler and warm library failed");
         }},
        {"four_phase_contract", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Four-phase compute PSO build contract",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckFourPhaseContract(device.Get(), csBytecode),
                         "four-phase contract failed");
         }},
        {"graphics_fixed_state_padding", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Graphics fixed-state PSO key ignores padding and preserves semantic differences",
         [&](const tr::CaseContext&) {
             return wrap(CheckGraphicsFixedStatePadding(), "graphics fixed-state padding failed");
         }},
        {"graphics_four_phase_pipeline", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Graphics four-phase lazy materializer and frame wait budgets",
         [&](const tr::CaseContext&) {
             return wrap(CheckIsolatedPipeline(L"graphics-four-phase"),
                         "graphics four-phase pipeline failed");
         }},
        {"fingerprint_and_key_parity", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "PSO descriptor fingerprint and key parity",
         [&](const tr::CaseContext&) {
             return wrap(CheckFingerprintAndKeyParity(), "fingerprint and key parity failed");
         }},
        {"publish_retry_and_persistence_edge_cases", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Library publish retry and persistence edge cases",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckPublishRetryAndPersistenceEdgeCases(device.Get(), csBytecode),
                         "publish retry and persistence edge cases failed");
         }},
        {"shared_demand_order", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Shared workers prioritize promoted cold demand while allowing queued loads to progress",
         [&](const tr::CaseContext&) {
             return wrap(CheckSharedDemandOrder(), "shared worker queue depth or demand order incorrect");
         }},
        {"coalesced_follower_promotes_owner", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "A demand by a late follower key promotes its canonical PSO owner",
         [&](const tr::CaseContext&) {
             return wrap(CheckCoalescedFollowerPromotesOwner(), "late follower could not promote owner");
         }},
        {"coalesced_publish_waits_for_prior_callback", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "A coalesced async caller is notified after the preceding publish callback",
         [&](const tr::CaseContext&) {
             return wrap(CheckCoalescedPublishWaitsForPriorCallback(), "coalesced publish order incorrect");
         }},
        {"shutdown_drains_pending_foreground_phase1", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Shutdown drains an accepted foreground cache miss before cold workers exit",
         [](const tr::CaseContext&) { return CheckShutdownDrainsPendingForegroundPhase1(); }},
        {"shutdown_releases_cold_workers_after_cache_hit", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "A foreground cache hit releases idle cold workers during shutdown",
         [](const tr::CaseContext&) { return CheckShutdownDrainsPendingForegroundPhase1(ShutdownForegroundOutcome::Hit); }},
        {"shutdown_coalesces_accepted_foreground_keys", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Shutdown coalesces two accepted foreground keys without a duplicate compile",
         [](const tr::CaseContext&) { return CheckShutdownDrainsPendingForegroundPhase1(ShutdownForegroundOutcome::Coalesced); }},
        {"urgent_demand_coalescing_and_telemetry_parity", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Urgent PSO demand coalescing and telemetry parity",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckUrgentDemandCoalescingAndTelemetryParity(device.Get(), csBytecode),
                         "urgent demand coalescing and telemetry parity failed");
         }},
        {"pso_cold_transfer_rekey_alloc_failure", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Cold-transfer rekey allocation failure publishes E_OUTOFMEMORY once and resubmission succeeds",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckPsoColdTransferAllocFailure(device.Get(), csBytecode,
                                                           ColdTransferAllocScenario::Rekey),
                         "cold-transfer rekey allocation failure handling failed");
         }},
        {"pso_cold_transfer_waiter_alloc_failure", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Cold-transfer waiter registration allocation failure publishes E_OUTOFMEMORY once and canonical owner succeeds",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckPsoColdTransferAllocFailure(device.Get(), csBytecode,
                                                           ColdTransferAllocScenario::Waiter),
                         "cold-transfer waiter allocation failure handling failed");
         }},
        {"pso_cold_transfer_enqueue_alloc_failure", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Cold-transfer enqueue allocation failure publishes E_OUTOFMEMORY once and resubmission succeeds",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckPsoColdTransferAllocFailure(device.Get(), csBytecode,
                                                           ColdTransferAllocScenario::Enqueue),
                         "cold-transfer enqueue allocation failure handling failed");
         }},
        {"dormant_reopen_failure_injection_and_fallback", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Dormant pipeline library reopen failure injection and cold fallback",
         [&](const tr::CaseContext&) {
             if (!ensureCs()) return tr::CaseResult::Blocked("could not compile minimal cs_5_0 shader");
             return wrap(CheckDormantReopenFailureInjectionAndFallback(device.Get(), csBytecode),
                         "dormant reopen failure injection and fallback failed");
         }},
        {"cold_graphics_pso_lru_eviction_and_reload", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Cold graphics PSO LRU eviction, recording pin, .psolib reload, and concurrent stress",
         [&](const tr::CaseContext&) {
             return wrap(CheckColdGraphicsPsoLruEvictionAndReload(device.Get()),
                         "cold graphics PSO LRU eviction and reload failed");
         }},
    };

    tr::RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_pso_pipeline_test";
    cfg.beforeRun = [&](const tr::RunOptions&, uint32_t selectedDepsMask,
                        const std::vector<size_t>&) -> tr::CaseResult {
        if ((selectedDepsMask & tr::kDepGpu) != 0u) {
            if (!CreateWarpDevice(device)) {
                return tr::CaseResult::Blocked("could not initialize WARP D3D12 device");
            }
            cleanup = std::make_unique<ScopedDeviceTranslationCacheCleanup>(device.Get());
        }
        return tr::CaseResult::Pass();
    };
    cfg.afterRun = [&](const tr::RunOptions&) -> tr::CaseResult {
        cleanup.reset();
        device.Reset();
        return tr::CaseResult::Pass();
    };
    return tr::RunSuite(cfg, cases, argc, argv);
}

