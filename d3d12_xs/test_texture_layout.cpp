#include "descriptors/descriptor_null_texture.h"
#include "uma_upload/uma_upload_detile.h"
#include "uma_upload/uma_upload_recorder.h"
#include "uma_upload/uma_payload_digest.h"
#include "uma_upload/uma_texture_transfer_plan.h"
#include "srv_backing/srv_backing_resident_mips.h"
#include "srv_backing/srv_backing_formats.h"
#include "srv_backing/srv_backing_xcrdapi_notify.h"
#include "srv_backing/dead_va_sweep_cursor.h"
#include "srv_backing/kept_trim_policy.h"
#include "srv_backing/srv_backing_texture_store.h"
#include "uma_upload/uma_auxiliary_queue_wait.h"
#include "d3d12_xs_abi.h"
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include "test_common_runner.h"
#include "view_reconcile/desc_synthesis.h"
#include "tests/descriptors/neutral_init_completion_oracle.h"
#include "../common/scarlett_native_unwrap.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"
#include "compute/rdna2_detile_cs.h"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

// Independent address oracle: fill the original SDK tiled allocation, then
// compare every decoded element against the SDK's per-element byte address.
static pc_compat::test_runner::CaseResult CheckSdkLayouts(UINT kind = 0u) {
    const bool linearOnly = kind == 1u;
    using namespace pc_compat;
    using pc_compat::test_runner::CaseResult;
    wchar_t root[32768]{};
    const DWORD n = GetEnvironmentVariableW(L"GameDKXboxLatest", root, ARRAYSIZE(root));
    if (n == 0u || n >= ARRAYSIZE(root)) {
        return CaseResult::Skip("GameDKXboxLatest environment variable unavailable");
    }
    std::wstring path(root, n);
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"xbox\\bin\\devpctools\\gen9\\xg_xs.dll";
    HMODULE dll = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (dll == nullptr) {
        return CaseResult::Skip("GDKX gen9 xg_xs.dll unavailable");
    }
    const auto create = std::bit_cast<decltype(&XGCreateTextureComputer)>(GetProcAddress(dll, "XGCreateTextureComputer"));
    if (create == nullptr) {
        FreeLibrary(dll);
        return CaseResult::Fail("XGCreateTextureComputer export missing from xg_xs.dll");
    }
    UINT cases = 0u;
    size_t compared = 0u;
    for (const bool volume : {false, true}) {
        for (const auto format : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                                  DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC7_UNORM}) {
            const auto f = rdna2::describe(format);
            if (volume && f.texels != 1u) continue;
            for (const UINT mode : {0u,1u,2u,5u,6u,9u,10u,17u,18u,21u,22u,24u,25u,26u,27u}) {
                if ((mode == 0u ? 1u : mode < 16u ? 2u : 0u) != kind) continue;
                // 256B_S volume is a local XG extension, not accepted by the SDK PC tools.
                if (volume && (mode == 1u || mode == 2u || mode == 6u || mode == 10u)) continue;
                if (volume && (mode == 18u || mode == 22u)) continue;
                if (mode == 24u && (f.bytes == 16u || f.texels != 1u)) continue;
                if (volume && mode == 26u && f.bytes > 4u) continue;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                desc.Width = 257u; desc.Height = 129u;
                desc.DepthOrArraySize = volume ? 17u : 4u;
                desc.MipLevels = 4u; desc.Format = format; desc.SampleDesc = {1,0};
                desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
                XG_RESOURCE_DESC xg{volume ? XG_RESOURCE_DIMENSION_TEXTURE3D : XG_RESOURCE_DIMENSION_TEXTURE2D,
                    0,0,desc.Width,desc.Height,desc.DepthOrArraySize,desc.MipLevels,desc.Format,1,0,0x100u|mode,0};
                IXGTextureAddressComputer* ref = nullptr;
                const HRESULT hr = create(&xg, &ref);
                if (FAILED(hr)) {
                    // SDK may forbid a swizzle for a particular BC format.
                    CHECK(f.texels != 1u);
                    continue;
                }
                CHECK(ref != nullptr);
                std::printf("SDK case dim=%u fmt=%u mode=%u\n", UINT(desc.Dimension), UINT(format), mode);
                XG_RESOURCE_LAYOUT original{};
                CHECK(ref->GetResourceLayout(&original) == S_OK);
                ScarlettTextureLayout actual{};
                CHECK(ComputeScarlettTextureLayout(desc, actual) == S_OK);
                CHECK((actual.xorEquation != nullptr) == (kind == 0u));
                CHECK(actual.totalSizeBytes == original.SizeBytes);
                CHECK(actual.arrayStrideBytes == original.Plane[0].SliceSizeBytes);
                CHECK(actual.firstTailMip == original.Plane[0].StandardMipCount);
                std::vector<std::byte> tiled(actual.totalSizeBytes);
                uint32_t rng = 0xC14F183Bu;
                for (auto& b : tiled) {
                    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                    b = static_cast<std::byte>(rng & 255u);
                }
                // Compare the inverse transfer against independent SDK offsets, not
                // merely a round trip. Check the whole allocation after every mip.
                std::vector<std::byte> retiled(tiled.size(), std::byte{0xA5});
                std::vector<std::byte> expectedTiled = retiled;
                for (UINT slice = 0; slice < actual.slices; ++slice) {
                    for (UINT level = 0; level < actual.mipLevels; ++level) {
                        const auto& m = actual.mips[level];
                        const UINT depth = volume ? m.realDepth : 1u;
                        const UINT row = m.widthElements * f.bytes;
                        const size_t spanBase = size_t(slice) * actual.arrayStrideBytes + m.offsetBytes;
                        const size_t spanBytes = actual.SubresourceBytes(m);
                        CHECK(spanBase <= tiled.size() && spanBytes <= tiled.size() - spanBase);
                        std::vector<std::byte> linear(size_t(row) * m.heightElements * depth);
                        CHECK(uma_upload_detail::DetileSubresourceToStaging(actual, level,
                            tiled.data() + spanBase, spanBytes, linear.data(), linear.size(),
                            row, m.heightElements, depth, f.bytes, false, slice));
                        if (!linearOnly) {
                            const auto storage = actual.SubresourceStorage(m);
                            CHECK(storage.SpanBytes() == spanBytes);
                            std::vector<std::byte> packed(storage.PackedBytes()), decoded(linear.size());
                            CHECK(uma_upload_detail::CopyPackedSubresource(storage, tiled.data() + spanBase,
                                packed.data(), false));
                            uint64_t lo = 0, hi = 0, packedLo = 0, packedHi = 0;
                            bool nonZero = false;
                            CHECK(uma_upload_detail::ComputeStorageDigestGuarded(storage,
                                reinterpret_cast<uintptr_t>(tiled.data() + spanBase), lo, hi, nonZero));
                            uma_upload_detail::FullDigest128State hash{};
                            hash.Init(packed.size());
                            hash.UpdateUnchecked(packed.data(), packed.size());
                            hash.Finalize(packedLo, packedHi);
                            CHECK(lo == packedLo && hi == packedHi && nonZero == hash.HasNonZero());
                            if (storage.count > 1 && storage.strideBytes > storage.segmentBytes) {
                                // A write in the inter-slab hole belongs to another mip.
                                auto& gap = tiled[spanBase + storage.segmentBytes];
                                const auto originalGap = gap;
                                gap ^= std::byte{0xFF};
                                CHECK(uma_upload_detail::ComputeStorageDigestGuarded(storage,
                                    reinterpret_cast<uintptr_t>(tiled.data() + spanBase), lo, hi, nonZero));
                                CHECK(lo == packedLo && hi == packedHi);
                                gap = originalGap;
                            }
                            CHECK(uma_upload_detail::DetileSubresourceToStaging(actual, level,
                                packed.data(), packed.size(), decoded.data(), decoded.size(),
                                row, m.heightElements, depth, f.bytes, false, slice,
                                uma_upload_detail::SubresourceSource::Packed));
                            CHECK(decoded == linear);
                            if (packed.size() < spanBytes) {
                                CHECK(!uma_upload_detail::DetileSubresourceToStaging(actual, level,
                                    packed.data(), packed.size(), decoded.data(), decoded.size(),
                                    row, m.heightElements, depth, f.bytes, false, slice));
                            }
                        }
                        if (linearOnly) {
                            std::vector<std::byte> guarded(linear.size());
                            bool unreadable = false;
                            CHECK(uma_upload_detail::CopyLinearSubresourceFromUmaGuarded(actual, level,
                                tiled.data() + spanBase, actual.LinearReadBytes(m), guarded.data(), guarded.size(),
                                row, m.heightElements, depth, f.bytes, false, unreadable));
                            CHECK(!unreadable && guarded == linear);
                            CHECK(m.offsetBytes == original.Plane[0].MipLayout[level].OffsetBytes);
                            CHECK(m.paddedDepth == original.Plane[0].MipLayout[level].PaddedDepthOrArraySize);
                        }
                        CHECK(uma_upload_detail::TileSubresourceFromLinear(actual, level,
                            retiled.data() + spanBase, spanBytes, linear.data(), linear.size(),
                            row, m.heightElements, depth, slice));
                        for (UINT z=0; z<depth; ++z)
                            for (UINT y=0; y<m.heightElements; ++y)
                                for (UINT x=0; x<m.widthElements; ++x) {
                                    const UINT64 off = ref->GetTexelElementOffsetBytes(0,level,x,y,volume?z:slice,0,nullptr);
                                    CHECK(off != XG_INVALID_OFFSET && off <= tiled.size() && f.bytes <= tiled.size()-off);
                                    const size_t dst = (size_t(z)*m.heightElements + y)*row + size_t(x)*f.bytes;
                                    if (std::memcmp(linear.data()+dst,tiled.data()+off,f.bytes)!=0)
                                        std::fprintf(stderr,"Mismatch m=%u x=%u y=%u z=%u slice=%u SDK=%llu\n",level,x,y,z,slice,off);
                                    CHECK(std::memcmp(linear.data()+dst,tiled.data()+off,f.bytes)==0);
                                    std::memcpy(expectedTiled.data()+off, linear.data()+dst, f.bytes);
                                    ++compared;
                                }
                        CHECK(retiled == expectedTiled);
                    }
                }
                ++cases;
                ref->Release();
            }
        }
    }
    FreeLibrary(dll);
    std::printf("PASS: %u SDK %s texture cases, %zu exact element comparisons.\n", cases, linearOnly ? "linear" : kind == 2u ? "additive" : "XOR", compared);
    return CaseResult::Pass();
}

// Run the production GPU detiler (including PSO selection, packed slab uploads,
// root constants, batched dispatch and texture readback) on the native device.
static pc_compat::test_runner::CaseResult CheckGpuXor(bool sdkOracle = false) {
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    HMODULE sdkDll = nullptr;
    decltype(&XGCreateTextureComputer) sdkCreate = nullptr;
    if (sdkOracle) {
        wchar_t root[32768]{};
        const DWORD n = GetEnvironmentVariableW(L"GameDKXboxLatest", root, ARRAYSIZE(root));
        if (n == 0u || n >= ARRAYSIZE(root)) {
            return CaseResult::Skip("GameDKXboxLatest environment variable unavailable");
        }
        std::wstring path(root, n);
        if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
        path += L"xbox\\bin\\devpctools\\gen9\\xg_xs.dll";
        sdkDll = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!sdkDll) {
            return CaseResult::Skip("GDKX gen9 xg_xs.dll unavailable");
        }
        sdkCreate = std::bit_cast<decltype(&XGCreateTextureComputer)>(GetProcAddress(sdkDll, "XGCreateTextureComputer"));
        if (!sdkCreate) {
            FreeLibrary(sdkDll);
            return CaseResult::Fail("XGCreateTextureComputer export missing from xg_xs.dll");
        }
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(pc_compat::test_fixtures::CreateNativeD3D12Device(device))) {
        if (sdkDll) FreeLibrary(sdkDll);
        return CaseResult::Blocked("D3D12CreateDevice failed");
    }
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    CHECK(SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
          IID_PPV_ARGS(list.GetAddressOf()))));
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(fence.GetAddressOf()))));
    const auto detiler = Rdna2DetileCs::Create(device.Get());
    CHECK(detiler && detiler->IsReady());
    struct Case {
        D3D12_RESOURCE_DESC desc{};
        ScarlettTextureLayout layout{};
        ComPtr<ID3D12Resource> texture, readback;
        std::vector<std::byte> tiled;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        std::vector<UINT> rows;
    };
    struct Spec { bool volume; UINT mode; DXGI_FORMAT format; };
    constexpr Spec specs[] = {
        {false,17,DXGI_FORMAT_R8_UNORM},{false,18,DXGI_FORMAT_R16_FLOAT},
        {false,21,DXGI_FORMAT_R8G8B8A8_UNORM},{false,22,DXGI_FORMAT_R16G16B16A16_FLOAT},
        {false,24,DXGI_FORMAT_R8_UNORM},{false,25,DXGI_FORMAT_BC7_UNORM},
        {false,26,DXGI_FORMAT_R8G8B8A8_UNORM},{false,27,DXGI_FORMAT_R8G8B8A8_UNORM},
        {true,17,DXGI_FORMAT_R16_FLOAT},{true,21,DXGI_FORMAT_R8G8B8A8_UNORM},
        {true,24,DXGI_FORMAT_R8_UNORM},{true,25,DXGI_FORMAT_R16_FLOAT},
        {true,26,DXGI_FORMAT_R8G8B8A8_UNORM},{true,27,DXGI_FORMAT_R8G8B8A8_UNORM},
        {false,5,DXGI_FORMAT_R8G8B8A8_UNORM},{false,9,DXGI_FORMAT_R8G8B8A8_UNORM},
        {true,5,DXGI_FORMAT_R8G8B8A8_UNORM},{true,9,DXGI_FORMAT_R16_FLOAT}
    };
    std::array<Case, std::size(specs)> cases{};
    std::vector<Rdna2DetileCs::DetileUploadRequest> requests;
    std::vector<ComPtr<ID3D12Resource>> retained;
    for (size_t i=0; i<std::size(specs); ++i) {
        const auto& s=specs[i]; auto& c=cases[i];
        c.desc.Dimension=s.volume?D3D12_RESOURCE_DIMENSION_TEXTURE3D:D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        c.desc.Width=129; c.desc.Height=65; c.desc.DepthOrArraySize=s.volume?17:(i==0?6:4);
        if (i==0) c.desc.Height=129; // six square faces, as used by a cube SRV
        c.desc.MipLevels=4; c.desc.Format=s.format; c.desc.SampleDesc={1,0};
        c.desc.Layout=static_cast<D3D12_TEXTURE_LAYOUT>(0x100u|s.mode);
        CHECK(ComputeScarlettTextureLayout(c.desc,c.layout)==S_OK);
        CHECK((c.layout.xorEquation != nullptr) == (s.mode >= 16u));
        c.tiled.resize(c.layout.totalSizeBytes);
        uint32_t rng=0x12345678u+static_cast<uint32_t>(i);
        for (auto& b:c.tiled) {
            rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; b=static_cast<std::byte>(rng&255u);
        }
        auto native=c.desc; native.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // BC formats require multiples of four at the base resource.
        if (rdna2::describe(s.format).texels>1u) {
            c.desc.Width=native.Width=132; c.desc.Height=native.Height=68;
            CHECK(ComputeScarlettTextureLayout(c.desc,c.layout)==S_OK);
            c.tiled.resize(c.layout.totalSizeBytes);
            for (auto& b : c.tiled) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                b = static_cast<std::byte>(rng & 255u);
            }
        }
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT,D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,1,1};
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&native,
            D3D12_RESOURCE_STATE_COPY_SOURCE,nullptr,IID_PPV_ARGS(c.texture.GetAddressOf()))));
        const UINT n=c.layout.slices*c.layout.mipLevels;
        c.footprints.resize(n); c.rows.resize(n);
        UINT64 total=0;
        device->GetCopyableFootprints(&native,0,n,0,c.footprints.data(),c.rows.data(),nullptr,&total);
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width=total; buffer.Height=1;
        buffer.DepthOrArraySize=1; buffer.MipLevels=1; buffer.SampleDesc={1,0}; buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type=D3D12_HEAP_TYPE_READBACK;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(c.readback.GetAddressOf()))));
        Rdna2DetileCs::DetileUploadRequest req{};
        req.destTexture=c.texture.Get(); req.scarlettDesc=&c.desc; req.cpuSrc=c.tiled.data();
        req.currentState=D3D12_RESOURCE_STATE_COPY_SOURCE; req.precomputedLayout=&c.layout;
        req.minBytesThreshold=0;
        requests.push_back(req);
    }
    // First case exercises the single-request path; the others exercise batch PSO
    // and per-slice root-constant changes across different GF(2) equations.
    HRESULT singleResult = E_FAIL;
    const HRESULT single = detiler->RecordTextureDetileUploadBatch(
        *list.Get(), requests.data(), 1u, retained, &singleResult);
    if (FAILED(single)) std::fprintf(stderr,"GPU single HRESULT=%08lX\n",DWORD(single));
    CHECK(SUCCEEDED(single) && SUCCEEDED(singleResult));
    // Reject a missing live source before recording GPU work.
    auto invalidReq = requests[1];
    invalidReq.cpuSrc = nullptr;
    Rdna2DetileCs::DetileRejectReason invalidReason{};
    invalidReq.outRejectReason = &invalidReason;
    HRESULT invalidResult = S_OK;
    CHECK(detiler->RecordTextureDetileUploadBatch(*list.Get(), &invalidReq, 1u,
        retained, &invalidResult) == E_POINTER && invalidResult == E_POINTER &&
        invalidReason == Rdna2DetileCs::DetileRejectReason::UnreadableOrError);
    std::vector<HRESULT> results(requests.size()-1);
    CHECK(SUCCEEDED(detiler->RecordTextureDetileUploadBatch(*list.Get(),requests.data()+1,requests.size()-1,retained,results.data())));
    for (size_t i=0;i<results.size();++i) {
        if (FAILED(results[i])) std::fprintf(stderr,"GPU batch case %zu HRESULT=%08lX\n",i+1,DWORD(results[i]));
        CHECK(SUCCEEDED(results[i]));
    }
    for (auto& c:cases)
        for (UINT sub=0;sub<c.footprints.size();++sub) {
            D3D12_TEXTURE_COPY_LOCATION src{},dst{};
            src.pResource=c.texture.Get(); src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex=sub;
            dst.pResource=c.readback.Get(); dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint=c.footprints[sub];
            list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        }
    CHECK(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[]={list.Get()}; queue->ExecuteCommandLists(1,lists);
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    CHECK(SUCCEEDED(pc_compat::test_fixtures::WaitForNativeFence(
        fence.Get(), 1ull, 30000u, nullptr, device.Get())));
    size_t checked=0;
    for (size_t i=0;i<cases.size();++i) {
        auto& c=cases[i]; void* raw=nullptr;
        CHECK(SUCCEEDED(c.readback->Map(0,nullptr,&raw)) && raw);
        const auto* gpu=static_cast<const std::byte*>(raw);
        IXGTextureAddressComputer* ref = nullptr;
        if (sdkOracle) {
            XG_RESOURCE_DESC xg{c.layout.volume ? XG_RESOURCE_DIMENSION_TEXTURE3D : XG_RESOURCE_DIMENSION_TEXTURE2D,
                0,0,c.desc.Width,c.desc.Height,c.desc.DepthOrArraySize,c.desc.MipLevels,c.desc.Format,1,0,
                static_cast<UINT>(c.desc.Layout),0};
            CHECK(SUCCEEDED(sdkCreate(&xg, &ref)) && ref);
            XG_RESOURCE_LAYOUT sdkLayout{};
            CHECK(ref->GetResourceLayout(&sdkLayout) == S_OK);
            CHECK(sdkLayout.SizeBytes == c.tiled.size());
        }
        std::vector<std::byte> retiled, expectedTiled;
        if (ref) {
            retiled.assign(c.tiled.size(), std::byte{0xA5});
            expectedTiled = retiled;
        }
        for (UINT sub=0;sub<c.footprints.size();++sub) {
            const UINT level=sub%c.layout.mipLevels, slice=sub/c.layout.mipLevels;
            const auto& m=c.layout.mips[level]; const auto& fp=c.footprints[sub];
            const UINT depth=c.layout.volume?m.realDepth:1u;
            const UINT row=m.widthElements*c.layout.format.bytes;
            std::vector<std::byte> expected(size_t(row)*m.heightElements*depth);
            const size_t base=m.offsetBytes+size_t(slice)*c.layout.arrayStrideBytes;
            CHECK(uma_upload_detail::DetileSubresourceToStaging(c.layout,level,c.tiled.data()+base,
                c.layout.SubresourceBytes(m),expected.data(),expected.size(),row,m.heightElements,
                depth,c.layout.format.bytes,false,slice));
            if (ref) {
                CHECK(uma_upload_detail::TileSubresourceFromLinear(c.layout, level,
                    retiled.data()+base, c.layout.SubresourceBytes(m), gpu+fp.Offset,
                    static_cast<size_t>(c.readback->GetDesc().Width-fp.Offset),
                    fp.Footprint.RowPitch, c.rows[sub], depth, slice));
            }
            for(UINT z=0;z<depth;++z) for(UINT y=0;y<m.heightElements;++y) {
                const auto* a=expected.data()+(size_t(z)*m.heightElements+y)*row;
                const auto* b=gpu+fp.Offset+(size_t(z)*c.rows[sub]+y)*fp.Footprint.RowPitch;
                if (std::memcmp(a,b,row)!=0) std::fprintf(stderr,"GPU mismatch case %zu sub %u z %u y %u\n",i,sub,z,y);
                CHECK(std::memcmp(a,b,row)==0);
                if (ref) {
                    const UINT bpe = c.layout.format.bytes;
                    for (UINT x=0; x<m.widthElements; ++x) {
                        const UINT64 off = ref->GetTexelElementOffsetBytes(0,level,x,y,c.layout.volume?z:slice,0,nullptr);
                        CHECK(off != XG_INVALID_OFFSET && off <= c.tiled.size() && bpe <= c.tiled.size()-off);
                        CHECK(std::memcmp(b + size_t(x)*bpe,c.tiled.data()+off,bpe)==0);
                        std::memcpy(expectedTiled.data()+off,b+size_t(x)*bpe,bpe);
                    }
                }
                checked+=row;
            }
            if (ref) CHECK(retiled == expectedTiled);
        }
        if (ref) ref->Release();
        c.readback->Unmap(0,nullptr);
    }
    // Hold an actual native GPU queue behind an unsignalled fence. Fill both
    // uploader slots, verify the third submit returns backpressure, then
    // release the gate and prove the same uploader can submit again.
    Rdna2AsyncTextureUploader::Options options{};
    options.preferredQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    options.ringSize = 2;
    const auto async = Rdna2AsyncTextureUploader::Create(device.Get(), options);
    CHECK(async && async->IsReady());
    ComPtr<ID3D12Fence> gate;
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))));
    CHECK(SUCCEEDED(async->GetCommandQueue()->Wait(gate.Get(), 1)));
    const auto& first = cases.front();
    Rdna2AsyncTextureUploader::TextureUploadJob job{};
    job.destTexture = first.texture.Get();
    job.scarlettDesc = &first.desc;
    job.cpuSrc = first.tiled.data();
    job.currentState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    job.precomputedLayout = &first.layout;
    job.minBytesThreshold = 0;
    UINT callbacks = 0;
    std::array<UINT64, 3> callbackFences{};
    const auto callback = [&](const Rdna2AsyncTextureUploader::BatchCompletion& completion) {
        CHECK(completion.batchResult == S_OK && completion.succeededJobs == 1);
        CHECK(callbacks < callbackFences.size());
        callbackFences[callbacks++] = completion.fenceValue;
    };
    const auto jobs = std::span<const Rdna2AsyncTextureUploader::TextureUploadJob>(&job, 1);
    auto& auxReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
    const auto rejectWaitFn = +[](ID3D12CommandQueue*) noexcept { return DXGI_ERROR_INVALID_CALL; };
    CHECK(auxReg.RegisterAuxiliaryQueueWait(rejectWaitFn));
    UINT64 dependencyFence = 99;
    bool dependencyWaitFailed = false;
    const HRESULT dependencyHr = async->SubmitBatch(
        jobs, callback, &dependencyFence, nullptr, &dependencyWaitFailed);
    auxReg.UnregisterAuxiliaryQueueWait(rejectWaitFn);
    CHECK(dependencyHr == DXGI_ERROR_INVALID_CALL && dependencyWaitFailed);
    CHECK(dependencyFence == 0 && callbacks == 0);

    UINT64 firstFence = 0, secondFence = 0, rejectedFence = 99;
    CHECK(async->SubmitBatch(jobs, callback, &firstFence) == S_OK);
    CHECK(async->SubmitBatch(jobs, callback, &secondFence) == S_OK);
    CHECK(firstFence != 0 && secondFence > firstFence);
    const UINT64 begin = GetTickCount64();
    std::vector<HRESULT> rejectedResults;
    const HRESULT saturated = async->SubmitBatch(jobs, callback, &rejectedFence, &rejectedResults);
    const UINT64 elapsed = GetTickCount64() - begin;
    CHECK(SUCCEEDED(gate->Signal(1)));
    CHECK(saturated == E_PENDING && rejectedFence == 0);
    CHECK(rejectedResults.size() == 1 && rejectedResults[0] == E_PENDING);
    CHECK(elapsed < 3000);
    CHECK(async->WaitForFence(secondFence, 30000) == S_OK);
    CHECK(callbacks == 2 && callbackFences[0] == firstFence && callbackFences[1] == secondFence);
    UINT64 resumedFence = 0;
    CHECK(async->SubmitBatch(jobs, callback, &resumedFence) == S_OK);
    CHECK(resumedFence > secondFence && async->WaitForFence(resumedFence, 30000) == S_OK);
    CHECK(callbacks == 3 && callbackFences[2] == resumedFence);
    async->Shutdown();
    std::printf("PASS: saturated detile ring returned E_PENDING in %llu ms, drained and reused slots.\n",
        static_cast<unsigned long long>(elapsed));
    if (sdkDll) FreeLibrary(sdkDll);
    std::printf("PASS: %zu GPU XOR/additive cases, %zu byte comparisons.\n",
        cases.size(),checked);
    if (sdkOracle) std::puts("PASS: SDK addresses, CPU detile, GPU readback and inverse tiling agree; adjacent mip and padding bytes preserved.");
    // Keep the system DLL pinned for the lifetime of the COM objects.
    return CaseResult::Pass();
}

// Real page protections: mip 1 is resident in two separated depth slices,
// while mip 0 must not be read or lose its guard protection.
static void CheckSparseResidentVolume() {
    using namespace pc_compat;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Width = 256; desc.Height = 32; desc.DepthOrArraySize = 4;
    desc.MipLevels = 2; desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc = {1,0}; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(desc, layout) == S_OK);
    SYSTEM_INFO info{}; GetSystemInfo(&info);
    const auto& mip = layout.mips[1];
    CHECK(mip.offsetBytes == 0 && mip.slice2DSizeBytes == info.dwPageSize);
    const auto storage = layout.SubresourceStorage(mip);
    CHECK(storage.count == 2 && storage.strideBytes > storage.segmentBytes);
    auto* data = static_cast<std::byte*>(VirtualAlloc(nullptr, layout.totalSizeBytes,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(data);
    for (UINT z = 0; z < storage.count; ++z)
        std::memset(data + z * storage.strideBytes, 0x21 + z, storage.segmentBytes);
    DWORD old = 0;
    CHECK(VirtualProtect(data + storage.segmentBytes,
        storage.strideBytes - storage.segmentBytes, PAGE_READWRITE | PAGE_GUARD, &old));
    std::vector<std::byte> packed(storage.PackedBytes());
    CHECK(uma_upload_detail::CopyPackedSubresource(storage, data, packed.data(), false));
    uint64_t lo = 0, hi = 0, expectedLo = 0, expectedHi = 0;
    bool hashNonZero = false;
    CHECK(uma_upload_detail::ComputeStorageDigestGuarded(storage,
        reinterpret_cast<uintptr_t>(data), lo, hi, hashNonZero) && hashNonZero);
    uma_upload_detail::FullDigest128State hash{};
    hash.Init(packed.size());
    hash.UpdateUnchecked(packed.data(), packed.size());
    hash.Finalize(expectedLo, expectedHi);
    CHECK(lo == expectedLo && hi == expectedHi);

    // The runtime upload payload ends at the last active row of each slice.
    // Probe, hash and direct/packed row copies must all skip the protected hole.
    const auto transfer = layout.TransferStorage(mip);
    CHECK(transfer.count == storage.count && transfer.strideBytes == storage.strideBytes);
    CHECK(transfer.segmentBytes < storage.segmentBytes);
    CHECK(transfer.SpanBytes() == layout.LinearReadBytes(mip));
    UINT64 resolved = 0ull;
    CHECK(uma_upload_detail::ProbeStorageAlias(transfer, reinterpret_cast<UINT64>(data), resolved));
    CHECK(resolved == reinterpret_cast<UINT64>(data));
    std::vector<std::byte> transferPacked(transfer.PackedBytes());
    CHECK(uma_upload_detail::CopyPackedSubresource(transfer, data, transferPacked.data(), false));
    const UINT rowPitch = mip.widthElements * layout.format.bytes;
    std::vector<std::byte> linear(size_t(rowPitch) * mip.heightElements * mip.realDepth);
    std::vector<std::byte> direct(linear.size());
    bool unreadable = false;
    CHECK(uma_upload_detail::CopyLinearSubresourceFromUmaGuarded(layout, 1, data,
        transfer.SpanBytes(), direct.data(), direct.size(), rowPitch, mip.heightElements,
        mip.realDepth, layout.format.bytes, false, unreadable));
    CHECK(!unreadable);
    CHECK(uma_upload_detail::DetileSubresourceToStaging(layout, 1, transferPacked.data(),
        transferPacked.size(), linear.data(), linear.size(), rowPitch, mip.heightElements,
        mip.realDepth, layout.format.bytes, false, 0, uma_upload_detail::SubresourceSource::Packed));
    CHECK(linear == direct);
    CHECK(uma_upload_detail::ComputeStorageDigestGuarded(transfer, resolved, lo, hi, hashNonZero));
    hash.Init(transferPacked.size());
    hash.UpdateUnchecked(transferPacked.data(), transferPacked.size());
    hash.Finalize(expectedLo, expectedHi);
    CHECK(lo == expectedLo && hi == expectedHi && hashNonZero);
    for (UINT z = 0; z < storage.count; ++z)
        for (size_t i = 0; i < storage.segmentBytes; ++i)
            CHECK(packed[z * storage.segmentBytes + i] == static_cast<std::byte>(0x21 + z));
    std::vector<std::byte> snapshot;
    bool nonZero = false;
    CHECK(srv_backing::ReadResidentMipsIntoBuffer(layout, reinterpret_cast<UINT64>(data),
        1, snapshot, nonZero));
    CHECK(nonZero && snapshot.size() == layout.totalSizeBytes);
    for (size_t i = 0; i < snapshot.size(); ++i) {
        const size_t z = i / storage.strideBytes, off = i % storage.strideBytes;
        const std::byte expected = z < storage.count && off < storage.segmentBytes
            ? static_cast<std::byte>(0x21 + z) : std::byte{0};
        CHECK(snapshot[i] == expected);
    }
    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(VirtualQuery(data + storage.segmentBytes, &mbi, sizeof(mbi)));
    CHECK((mbi.Protect & PAGE_GUARD) != 0);
    // Zero detection must ignore the hole but distinguish an unreadable active slab.
    std::memset(data, 0, storage.segmentBytes);
    CHECK(uma_upload_detail::ScanStorageNonZero(storage, data, false, nonZero) && nonZero);
    std::memset(data + storage.strideBytes, 0, storage.segmentBytes);
    CHECK(uma_upload_detail::ScanStorageNonZero(storage, data, false, nonZero) && !nonZero);
    CHECK(uma_upload_detail::ScanStorageNonZero(transfer, data, true, nonZero) && !nonZero);
    CHECK(VirtualProtect(data + storage.strideBytes, storage.segmentBytes, PAGE_NOACCESS, &old));
    uma_upload_detail::InvalidateUmaIntervalCacheSlot(reinterpret_cast<uintptr_t>(data + storage.strideBytes));
    CHECK(!uma_upload_detail::ScanStorageNonZero(storage, data, false, nonZero) && !nonZero);
    CHECK(!uma_upload_detail::ProbeStorageAlias(transfer, reinterpret_cast<UINT64>(data), resolved));
    CHECK(!uma_upload_detail::CopyLinearSubresourceFromUmaGuarded(layout, 1, data,
        transfer.SpanBytes(), direct.data(), direct.size(), rowPitch, mip.heightElements,
        mip.realDepth, layout.format.bytes, false, unreadable) && unreadable);
    CHECK(!uma_upload_detail::ComputeStorageDigestGuarded(transfer,
        reinterpret_cast<uintptr_t>(data), lo, hi, hashNonZero));
    CHECK(!uma_upload_detail::ComputeStorageDigestGuarded(storage,
        reinterpret_cast<uintptr_t>(data), lo, hi, hashNonZero));
    CHECK(!lo && !hi && !hashNonZero);
    CHECK(!srv_backing::ReadResidentMipsIntoBuffer(layout, reinterpret_cast<UINT64>(data),
        1, snapshot, nonZero));
    CHECK(snapshot.empty() && !nonZero);
    CHECK(VirtualQuery(data + storage.segmentBytes, &mbi, sizeof(mbi)));
    CHECK((mbi.Protect & PAGE_GUARD) != 0);
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    std::puts("PASS: packed transfer and sparse volume snapshot exclude guarded inter-mip gaps.");
}

static void CheckStreamingDigest() {
    using namespace pc_compat::uma_upload_detail;
    struct Golden { size_t size; uint64_t lo, hi; };
    // Legacy one-shot algorithm, computed independently for fixed payloads.
    constexpr Golden golden[] = {
        {0u, 0xbe8ed71e536865dbull, 0x8704c842ef99572bull},
        {1u, 0x62ca0a4e9fb0c274ull, 0xc869b354f223cbf7ull},
        {7u, 0xb49ef1106e951af4ull, 0xd03e5c07d7cca671ull},
        {8u, 0xc9c5a7212261355aull, 0x94a73ce825a8fd91ull},
        {31u, 0xc2a7de96b2b72cf4ull, 0x99e3eef608e5b147ull},
        {32u, 0x3fb4799e679288ddull, 0xf799874e5675972full},
        {33u, 0x93577c82645e94b7ull, 0xc03ffa48744a89e5ull},
        {63u, 0x8b2566d7418a02ffull, 0xf277d4f5be5e8ad3ull},
        {64u, 0x7dbee4b66704274eull, 0x6cba651272f3a0f5ull},
        {65u, 0x99a5401910e920b2ull, 0x4015a255c70f0cedull},
        {127u, 0xf424f15994e6e5a0ull, 0x9223d41b4f52d804ull},
        {257u, 0xfaa6540dc7688eb4ull, 0xa39cb6dd7136b2eaull}
    };
    std::array<std::byte, 257> bytes{};
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::byte>((i * 37u + 11u) & 255u);
    for (const auto& v : golden) {
        for (size_t split = 0; split <= v.size; ++split) {
            FullDigest128State h{};
            h.Init(v.size);
            h.UpdateUnchecked(bytes.data(), split);
            h.UpdateUnchecked(bytes.data() + split, v.size - split);
            uint64_t lo = 0, hi = 0;
            h.Finalize(lo, hi);
            CHECK(lo == v.lo && hi == v.hi && h.totalBytes == v.size);
            CHECK(h.HasNonZero() == (v.size != 0));
        }
        FullDigest128State h{};
        h.Init(v.size);
        for (size_t i = 0; i < v.size; ++i) h.UpdateUnchecked(bytes.data() + i, 1);
        uint64_t lo = 0, hi = 0;
        h.Finalize(lo, hi);
        CHECK(lo == v.lo && hi == v.hi);
        h.Finalize(lo, hi);
        CHECK(lo == v.lo && hi == v.hi);
    }
    FullDigest128State h{};
    bytes.fill(std::byte{0});
    h.Init(bytes.size());
    h.UpdateUnchecked(bytes.data(), bytes.size() - 1);
    CHECK(!h.HasNonZero());
    bytes.back() = std::byte{1};
    h.UpdateUnchecked(&bytes.back(), 1);
    CHECK(h.HasNonZero());
    std::puts("PASS: streaming digest is chunk invariant and preserves legacy one-shot results.");
}

// The title writes packed HDR through R32_UINT UAVs and samples a separate
// R9G9B9E5 twin. Exercise the actual registry, not a stand-in copy routine.
static void CheckHdrAliasTwin() {
    using namespace pc_compat::srv_backing;
    using Microsoft::WRL::ComPtr;
    HMODULE dll = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(dll);
    const auto getDebug = std::bit_cast<decltype(&D3D12GetDebugInterface)>(
        GetProcAddress(dll, "D3D12GetDebugInterface"));
    ComPtr<ID3D12Debug> debug;
    CHECK(getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(debug.GetAddressOf()))));
    debug->EnableDebugLayer();
    const auto create = std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(dll, "D3D12CreateDevice"));
    ComPtr<ID3D12Device> device;
    CHECK(create && SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))));
    ComPtr<ID3D12InfoQueue> info;
    CHECK(SUCCEEDED(device.As(&info)));
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
        IID_PPV_ARGS(list.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    auto& registry = CrossFormatAliasTwinRegistry::Instance();
    std::vector<ComPtr<ID3D12Resource>> retained;
    const auto transition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        list->ResourceBarrier(1, &b);
    };
    const auto makeBuffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = bytes; b.Height = 1; b.DepthOrArraySize = 1; b.MipLevels = 1;
        b.SampleDesc = {1, 0}; b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> result;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, state, nullptr,
            IID_PPV_ARGS(result.GetAddressOf()))));
        return result;
    };
    const auto pattern = [](UINT pass, UINT sub, UINT x, UINT y) {
        // Include bit patterns interpreted as float NaNs if copied via a wrong format.
        return (0x7FC00000u ^ (pass * 0x9E3779B9u) ^ (sub * 0x01010101u) ^ (x * 31u + y * 997u));
    };
    constexpr UINT subs = 6;
    struct Case {
        ComPtr<ID3D12Resource> source, twin;
        std::array<ComPtr<ID3D12Resource>, 2> uploads, readbacks;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, subs> srcFp{}, dstFp{};
    };
    std::array<Case, 2> cases{};
    for (UINT i = 0; i < cases.size(); ++i) {
        auto& c = cases[i];
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = 127; d.Height = 65; d.DepthOrArraySize = 2; d.MipLevels = 3;
        d.Format = i ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
        d.SampleDesc = {1, 0}; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(c.source.GetAddressOf()))));
        CHECK(NeedsCrossFormatGpuAliasTwin(d.Format, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, d.Format, 1, true));
        D3D12_RESOURCE_DESC twinDesc{};
        CHECK(registry.GetOrCreateTwin(device.Get(), c.source.Get(), c.source->GetDesc(),
            DXGI_FORMAT_R9G9B9E5_SHAREDEXP, c.twin, twinDesc));
        UINT64 srcBytes = 0, dstBytes = 0;
        d.Format = DXGI_FORMAT_R32_UINT;
        device->GetCopyableFootprints(&d, 0, subs, 0, c.srcFp.data(), nullptr, nullptr, &srcBytes);
        device->GetCopyableFootprints(&twinDesc, 0, subs, 0, c.dstFp.data(), nullptr, nullptr, &dstBytes);
        CHECK(srcBytes && dstBytes && srcBytes == dstBytes);
        for (UINT pass = 0; pass < 2; ++pass) {
            c.uploads[pass] = makeBuffer(D3D12_HEAP_TYPE_UPLOAD, srcBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
            c.readbacks[pass] = makeBuffer(D3D12_HEAP_TYPE_READBACK, dstBytes, D3D12_RESOURCE_STATE_COPY_DEST);
            void* raw = nullptr;
            D3D12_RANGE noRead{0, 0};
            CHECK(SUCCEEDED(c.uploads[pass]->Map(0, &noRead, &raw)) && raw);
            for (UINT sub = 0; sub < subs; ++sub) {
                const auto& fp = c.srcFp[sub];
                for (UINT y = 0; y < fp.Footprint.Height; ++y)
                    for (UINT x = 0; x < fp.Footprint.Width; ++x) {
                        const uint32_t v = pattern(pass, sub, x, y);
                        std::memcpy(static_cast<std::byte*>(raw) + fp.Offset + size_t(y) * fp.Footprint.RowPitch + x * 4u,
                            &v, sizeof(v));
                    }
            }
            c.uploads[pass]->Unmap(0, nullptr);
            transition(c.source.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            for (UINT sub = 0; sub < subs; ++sub) {
                D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                src.pResource = c.uploads[pass].Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint = c.srcFp[sub];
                dst.pResource = c.source.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = sub;
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
            transition(c.source.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            registry.MarkSourceWritten(c.source.Get());
            ID3D12Resource* twins[]{c.twin.Get(), c.twin.Get()};
            CHECK(registry.SyncBoundTwins(device.Get(), list.Get(), 1, twins, 2, &retained) == 1);
            CHECK(registry.SyncBoundTwins(device.Get(), list.Get(), 1, twins, 2, &retained) == 0);
            transition(c.twin.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            for (UINT sub = 0; sub < subs; ++sub) {
                D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                src.pResource = c.twin.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = sub;
                dst.pResource = c.readbacks[pass].Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint = c.dstFp[sub];
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
            transition(c.twin.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
    }
    registry.OnCommandListClosing(list.Get(), 1);
    CHECK(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    CHECK(SUCCEEDED(pc_compat::test_fixtures::WaitForNativeFence(
        fence.Get(), 1ull, 30000u, nullptr, device.Get())));
    size_t checked = 0;
    for (const auto& c : cases) for (UINT pass = 0; pass < 2; ++pass) {
        void* raw = nullptr;
        CHECK(SUCCEEDED(c.readbacks[pass]->Map(0, nullptr, &raw)) && raw);
        for (UINT sub = 0; sub < subs; ++sub) {
            const auto& fp = c.dstFp[sub];
            for (UINT y = 0; y < fp.Footprint.Height; ++y)
                for (UINT x = 0; x < fp.Footprint.Width; ++x) {
                    uint32_t v = 0;
                    std::memcpy(&v, static_cast<const std::byte*>(raw) + fp.Offset +
                        size_t(y) * fp.Footprint.RowPitch + x * 4u, sizeof(v));
                    CHECK(v == pattern(pass, sub, x, y));
                    ++checked;
                }
        }
        c.readbacks[pass]->Unmap(0, nullptr);
    }
    size_t errors = 0;
    for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
        SIZE_T bytes = 0;
        if (FAILED(info->GetMessage(i, nullptr, &bytes)) || !bytes) continue;
        std::vector<std::byte> buf(bytes);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        CHECK(SUCCEEDED(info->GetMessage(i, msg, &bytes)));
        if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
            std::fprintf(stderr, "D3D12 error %u: %s\n", UINT(msg->ID), msg->pDescription);
            ++errors;
        }
    }
    CHECK(errors == 0);
    std::printf("PASS: HDR alias twin, %zu exact packed texels, 2 writes, 2 formats, 0 debug errors.\n", checked);
}

static pc_compat::test_runner::CaseResult CheckMixedUmaRead(const pc_compat::test_runner::CaseContext& ctx) {
    using pc_compat::test_runner::CaseResult;
    // Use real xmem physical mappings, not a simulated alias resolver.
    HMODULE xmem = nullptr;
    if (ctx.options && !ctx.options->xmemPath.empty()) {
        const std::wstring explicitPath = pc_compat::test_runner::Utf8ToWide(ctx.options->xmemPath);
        xmem = pc_compat::test_fixtures::TryLoadXMemModule(explicitPath);
        if (!xmem) {
            return CaseResult::Fail("failed to load explicit --xmem DLL: " + ctx.options->xmemPath);
        }
    } else {
        xmem = pc_compat::test_fixtures::TryLoadXMemModule();
        if (!xmem) {
            return CaseResult::Skip("xmem.dll unavailable");
        }
    }
    using AllocFn = BOOL(WINAPI*)(ULONGLONG,PULONG_PTR,PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR,PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID,ULONG_PTR,PULONG_PTR);
    using VaFn = PVOID(WINAPI*)(PVOID,SIZE_T,DWORD,ULONGLONG,DWORD);
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem,"XMemAllocatePhysicalPages"));
    const auto free = std::bit_cast<FreeFn>(GetProcAddress(xmem,"XMemFreePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem,"XMemMapPhysicalPages"));
    const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem,"XMemVirtualAlloc"));
    CHECK(alloc && free && map && reserve);
    constexpr size_t page = 65536;
    constexpr DWORD mem64k = 0x20400000u;
    ULONG_PTR count = 3, pfns[3]{};
    CHECK(alloc(0x180ull, &count, pfns) && count == 3);
    auto* a = static_cast<uint8_t*>(reserve(nullptr, 2*page, MEM_RESERVE|mem64k, 0x21ull, PAGE_READWRITE));
    auto* b = static_cast<uint8_t*>(reserve(nullptr, 2*page, MEM_RESERVE|mem64k, 0x03ull, PAGE_READWRITE | PAGE_GRAPHICS_READWRITE));
    CHECK(a && b);
    CHECK(map(a, 2, pfns));
    CHECK(map(b+page, 1, pfns+2));
    std::memset(a+page-8, 0x19, 16);
    std::memset(b+page, 0x73, 8);
    auto* start = b+page-8;
    uint8_t data[16]{};
    CHECK(!pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(reinterpret_cast<uint64_t>(start), sizeof(data)).readable);
    CHECK(pc_compat::SafeReadUmaBytes(start, data, sizeof(data)));
    for (size_t i=0;i<sizeof(data);++i) CHECK(data[i] == (i<8 ? 0x19 : 0x73));
    bool nonzero = false;
    CHECK(pc_compat::HasNonZeroUmaBytes(start, sizeof(data), nonzero) && nonzero);
    CHECK(map(b+page, 1, nullptr));
    CHECK(map(a+page, 1, nullptr));
    std::memset(data, 0xcd, sizeof(data));
    CHECK(!pc_compat::SafeReadUmaBytes(start, data, sizeof(data)));
    for (const auto byte : data) CHECK(byte == 0xcd);
    CHECK(map(a,2,nullptr));
    CHECK(map(b,2,nullptr));
    CHECK(VirtualFree(a,0,MEM_RELEASE));
    CHECK(VirtualFree(b,0,MEM_RELEASE));

    // N07: XMem full-span liveness probe keeps a 3-page placeholder alive when ONLY the
    // middle 64 KiB page is mapped (head & tail MEM_RESERVE), and marks dead once unmapped.
    {
        auto* c = static_cast<uint8_t*>(reserve(nullptr, 3u * page, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
        CHECK(c != nullptr);
        const auto mappedApi = pc_compat::mapped_identity::Resolve();
        CHECK(mappedApi.queryUmaRange != nullptr);
        CHECK(map(c + page, 1u, pfns + 1));
        bool allFree = true;
        bool allReserveOrFree = true;
        CHECK(pc_compat::srv_backing::ProbeFullSpanHasCommittedBytes(
            reinterpret_cast<UINT64>(c), 3u * page, mappedApi, allFree, allReserveOrFree));
        CHECK(!allFree && !allReserveOrFree);
        CHECK(map(c + page, 1u, nullptr));
        CHECK(!pc_compat::srv_backing::ProbeFullSpanHasCommittedBytes(
            reinterpret_cast<UINT64>(c), 3u * page, mappedApi, allFree, allReserveOrFree));
        CHECK(!allFree && allReserveOrFree);
        CHECK(VirtualFree(c, 0, MEM_RELEASE));
    }

    CHECK(free(3,pfns));
    // Keep xmem loaded: the UMA probe caches its export pointers.
    std::puts("PASS: mixed direct/peer UMA read and XMem middle-page full-span probe verified");
    return CaseResult::Pass();
}

static void CheckMultiRegionUmaIntervalCache() {
    using namespace pc_compat;
    constexpr size_t kPage = 4096u;
    constexpr size_t kTotal = 4u * kPage;
    auto* mem = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kTotal, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    for (size_t i = 0u; i < kTotal; ++i) {
        mem[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }
    DWORD oldProt = 0u;
    // Fragment the span into 4 alternating RO/RW VADs (simulating RO write-watch guards).
    CHECK(VirtualProtect(mem, kPage, PAGE_READONLY, &oldProt));
    CHECK(VirtualProtect(mem + 2u * kPage, kPage, PAGE_READONLY, &oldProt));

    const uint64_t va = reinterpret_cast<uint64_t>(mem);
    uma_upload_detail::InvalidateUmaIntervalCacheSlot(va);
    const auto first = uma_upload::QueryUmaRangeStateZeroExcept(va, kTotal);
    CHECK(first.readable && first.state == MEM_COMMIT && first.cpuVa == va);

    const auto& regions = uma_upload_detail::ThreadUmaProbeCache().regions;
    const auto& entry = regions[uma_upload_detail::UmaPageSlotIndex64k(va, regions.size())];
    CHECK(entry.hitsRemaining != 0u && entry.begin <= va && entry.end >= va + kTotal);
    const auto hitsBefore = entry.hitsRemaining;

    const auto second = uma_upload::QueryUmaRangeStateZeroExcept(va, kTotal);
    CHECK(second.readable && second.state == MEM_COMMIT && second.cpuVa == va);
    CHECK(entry.hitsRemaining == hitsBefore - 1u);

    std::vector<uint8_t> copyBuf(kTotal, 0u);
    CHECK(SafeReadUmaBytes(mem, copyBuf.data(), kTotal));
    CHECK(std::memcmp(copyBuf.data(), mem, kTotal) == 0);

    // Protecting a middle page PAGE_NOACCESS must be caught by SEH and invalidate the cache slot.
    CHECK(VirtualProtect(mem + 2u * kPage, kPage, PAGE_NOACCESS, &oldProt));
    CHECK(!SafeReadUmaBytes(mem, copyBuf.data(), kTotal));
    CHECK(entry.hitsRemaining == 0u);
    const auto afterFault = uma_upload::QueryUmaRangeStateZeroExcept(va, kTotal);
    CHECK(!afterFault.readable);

    CHECK(VirtualProtect(mem, kTotal, PAGE_READWRITE, &oldProt));
    CHECK(VirtualFree(mem, 0u, MEM_RELEASE));
    std::puts("PASS: multi-region RO/RW UMA interval cache hits cleanly and invalidates on SEH fault");
}

// Shared Scarlett d3d12_xs.dll compute-dispatch harness used by the decomposed
// unaligned raw shadow and neutral mid-gray GPU parity suites.
struct ScarlettComputeHarness final {
    using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
    using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateComputePsoFn = HRESULT(STDMETHODCALLTYPE*)(
        void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(
        void*, const ScarlettCommandListDesc*, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateDescHeapFn = HRESULT(STDMETHODCALLTYPE*)(
        void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetDescIncFn = UINT(STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CreateRootSigFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    using CreateSrvFn = void(STDMETHODCALLTYPE*)(
        void*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    using CreateUavFn = void(STDMETHODCALLTYPE*)(
        void*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
        D3D12_CPU_DESCRIPTOR_HANDLE);
    using CopyDescSimpleFn = void(STDMETHODCALLTYPE*)(
        void*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(
        void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(
        void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE*, REFIID, void**);
    using WriteSrvXFn = void(STDMETHODCALLTYPE*)(void*, const void*, const void*, SIZE_T);
    using HeapCpuStartFn = SIZE_T(STDMETHODCALLTYPE*)(void*);
    using HeapGpuStartFn = UINT64(STDMETHODCALLTYPE*)(void*);
    using ExecListsFn = void(STDMETHODCALLTYPE*)(void*, UINT, ID3D12CommandList* const*);
    using SignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
    using ResetListFn = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
    using CopyBufFn = void(STDMETHODCALLTYPE*)(
        void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    using SetPsoFn = void(STDMETHODCALLTYPE*)(void*, ID3D12PipelineState*);
    using BarrierFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, ID3D12DescriptorHeap* const*);
    using SetComputeRootSigFn = void(STDMETHODCALLTYPE*)(void*, ID3D12RootSignature*);
    using SetComputeTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT64);

    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeRoot = nullptr;
    void* rawDev = nullptr;
    ReleaseFn devRelease = nullptr;
    CreateQueueFn createQueue = nullptr;
    CreateAllocFn createAlloc = nullptr;
    CreateComputePsoFn createComputePso = nullptr;
    CreateDescHeapFn createDescHeap = nullptr;
    GetDescIncFn getDescInc = nullptr;
    CreateRootSigFn createRootSig = nullptr;
    CreateSrvFn createSrv = nullptr;
    CreateUavFn createUav = nullptr;
    CopyDescSimpleFn copyDescSimple = nullptr;
    CreateCommittedFn createCommitted = nullptr;
    CreatePlacedXFn createPlacedX = nullptr;
    WriteSrvXFn writeSrvX = nullptr;
    CreateListXFn createListX = nullptr;

    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12Device> desktopDev;
    Microsoft::WRL::ComPtr<IUnknown> queueUnk;
    ExecListsFn execLists = nullptr;
    SignalFn signalQ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0ull;

    Microsoft::WRL::ComPtr<IUnknown> cpuHeapUnk;
    Microsoft::WRL::ComPtr<IUnknown> visHeapUnk;
    UINT inc = 0u;
    SIZE_T cpuStart = 0u;
    SIZE_T visCpuStart = 0u;
    UINT64 visGpuStart = 0ull;

    void* rawList = nullptr;
    ReleaseFn clRelease = nullptr;
    CloseFn clClose = nullptr;
    ResetListFn clReset = nullptr;
    DispatchFn clDispatch = nullptr;
    CopyBufFn clCopyBuf = nullptr;
    SetPsoFn clSetPso = nullptr;
    BarrierFn clBarrier = nullptr;
    SetHeapsFn clSetHeaps = nullptr;
    SetComputeRootSigFn clSetRoot = nullptr;
    SetComputeTableFn clSetTable = nullptr;

    void Initialize(UINT visHeapCount, UINT cpuHeapCount = 0u, bool closeInitialList = false) {
        const HMODULE xsMod = LoadLibraryExW(
            L"d3d12_xs.dll", nullptr,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        CHECK(xsMod != nullptr);
        const auto createDevice = std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
            GetProcAddress(xsMod, "D3D12XboxCreateDevice"));
        serializeRoot = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(xsMod, "D3D12SerializeVersionedRootSignature"));
        CHECK(createDevice != nullptr && serializeRoot != nullptr);

        D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
        params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
        params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
        CHECK(SUCCEEDED(createDevice(nullptr, &params, __uuidof(ID3D12Device11), &rawDev)) && rawDev != nullptr);

        const FARPROC* devVt = *static_cast<const FARPROC* const*>(rawDev);
        devRelease = std::bit_cast<ReleaseFn>(devVt[2]);
        createQueue = std::bit_cast<CreateQueueFn>(devVt[0x40 / sizeof(FARPROC)]);
        createAlloc = std::bit_cast<CreateAllocFn>(devVt[0x48 / sizeof(FARPROC)]);
        createComputePso = std::bit_cast<CreateComputePsoFn>(devVt[0x58 / sizeof(FARPROC)]);
        createDescHeap = std::bit_cast<CreateDescHeapFn>(devVt[0x70 / sizeof(FARPROC)]);
        getDescInc = std::bit_cast<GetDescIncFn>(devVt[0x78 / sizeof(FARPROC)]);
        createRootSig = std::bit_cast<CreateRootSigFn>(devVt[0x80 / sizeof(FARPROC)]);
        createSrv = std::bit_cast<CreateSrvFn>(devVt[0x90 / sizeof(FARPROC)]);
        createUav = std::bit_cast<CreateUavFn>(devVt[0x98 / sizeof(FARPROC)]);
        copyDescSimple = std::bit_cast<CopyDescSimpleFn>(devVt[0xC0 / sizeof(FARPROC)]);
        createCommitted = std::bit_cast<CreateCommittedFn>(devVt[0xD8 / sizeof(FARPROC)]);
        createPlacedX = std::bit_cast<CreatePlacedXFn>(devVt[0x160 / sizeof(FARPROC)]);
        writeSrvX = std::bit_cast<WriteSrvXFn>(devVt[0x230 / sizeof(FARPROC)]);
        createListX = std::bit_cast<CreateListXFn>(devVt[0x248 / sizeof(FARPROC)]);

        CHECK(SUCCEEDED(createAlloc(rawDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    IID_PPV_ARGS(alloc.GetAddressOf()))) && alloc);
        CHECK(SUCCEEDED(alloc->GetDevice(pc_compat::kScarlettNativeDeviceUnwrapIid,
            reinterpret_cast<void**>(desktopDev.GetAddressOf()))) && desktopDev);

        const D3D12_COMMAND_QUEUE_DESC qDesc{
            D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        CHECK(SUCCEEDED(createQueue(rawDev, &qDesc, __uuidof(ID3D12CommandQueue),
                                    reinterpret_cast<void**>(queueUnk.GetAddressOf()))) && queueUnk);
        const FARPROC* qVt = *reinterpret_cast<const FARPROC* const*>(queueUnk.Get());
        execLists = std::bit_cast<ExecListsFn>(qVt[0x50 / sizeof(FARPROC)]);
        signalQ = std::bit_cast<SignalFn>(qVt[0x80 / sizeof(FARPROC)]);
        CHECK(SUCCEEDED(desktopDev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                IID_PPV_ARGS(fence.GetAddressOf()))) && fence);

        inc = getDescInc(rawDev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(inc != 0u);
        if (cpuHeapCount > 0u) {
            const D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpuHeapCount, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            CHECK(SUCCEEDED(createDescHeap(rawDev, &cpuHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                           reinterpret_cast<void**>(cpuHeapUnk.GetAddressOf()))) && cpuHeapUnk);
            const FARPROC* cpuHeapVt = *reinterpret_cast<const FARPROC* const*>(cpuHeapUnk.Get());
            cpuStart = std::bit_cast<HeapCpuStartFn>(cpuHeapVt[9])(cpuHeapUnk.Get());
            CHECK(cpuStart != 0u);
        }
        const D3D12_DESCRIPTOR_HEAP_DESC visHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visHeapCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        CHECK(SUCCEEDED(createDescHeap(rawDev, &visHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                       reinterpret_cast<void**>(visHeapUnk.GetAddressOf()))) && visHeapUnk);
        const FARPROC* visHeapVt = *reinterpret_cast<const FARPROC* const*>(visHeapUnk.Get());
        visCpuStart = std::bit_cast<HeapCpuStartFn>(visHeapVt[9])(visHeapUnk.Get());
        visGpuStart = std::bit_cast<HeapGpuStartFn>(visHeapVt[10])(visHeapUnk.Get());
        CHECK(visCpuStart != 0u && visGpuStart != 0ull);

        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        CHECK(SUCCEEDED(createListX(rawDev, &listDesc, alloc.Get(), nullptr,
                                    __uuidof(ID3D12GraphicsCommandList), &rawList)) && rawList != nullptr);
        const FARPROC* clVt = *static_cast<const FARPROC* const*>(rawList);
        clRelease = std::bit_cast<ReleaseFn>(clVt[2]);
        clClose = std::bit_cast<CloseFn>(clVt[0x48 / sizeof(FARPROC)]);
        clReset = std::bit_cast<ResetListFn>(clVt[0x50 / sizeof(FARPROC)]);
        clDispatch = std::bit_cast<DispatchFn>(clVt[0x70 / sizeof(FARPROC)]);
        clCopyBuf = std::bit_cast<CopyBufFn>(clVt[0x78 / sizeof(FARPROC)]);
        clSetPso = std::bit_cast<SetPsoFn>(clVt[0xC8 / sizeof(FARPROC)]);
        clBarrier = std::bit_cast<BarrierFn>(clVt[0xD0 / sizeof(FARPROC)]);
        clSetHeaps = std::bit_cast<SetHeapsFn>(clVt[0x100 / sizeof(FARPROC)]);
        clSetRoot = std::bit_cast<SetComputeRootSigFn>(clVt[0x108 / sizeof(FARPROC)]);
        clSetTable = std::bit_cast<SetComputeTableFn>(clVt[0x118 / sizeof(FARPROC)]);
        if (closeInitialList) {
            CHECK(SUCCEEDED(clClose(rawList)));
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE CpuAt(UINT s) const noexcept {
        return D3D12_CPU_DESCRIPTOR_HANDLE{cpuStart + SIZE_T{s} * inc};
    }
    D3D12_CPU_DESCRIPTOR_HANDLE VisCpuAt(UINT s) const noexcept {
        return D3D12_CPU_DESCRIPTOR_HANDLE{visCpuStart + SIZE_T{s} * inc};
    }
    UINT64 VisGpuAt(UINT s) const noexcept { return visGpuStart + UINT64{s} * inc; }
    ID3D12DescriptorHeap* VisHeapArg() const noexcept {
        return reinterpret_cast<ID3D12DescriptorHeap*>(visHeapUnk.Get());
    }

    void MakeBuffer(D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                    D3D12_RESOURCE_STATES initState, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) const {
        const D3D12_HEAP_PROPERTIES hp = pc_compat::test_fixtures::HeapProps(heapType);
        const D3D12_RESOURCE_DESC rd = pc_compat::test_fixtures::BufferDesc(bytes, flags);
        CHECK(SUCCEEDED(createCommitted(rawDev, &hp, D3D12_HEAP_FLAG_NONE, &rd, initState,
                                        nullptr, IID_PPV_ARGS(outRes.GetAddressOf()))) && outRes);
    }

    void CreateRootSig(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc,
                       Microsoft::WRL::ComPtr<ID3D12RootSignature>& outSig) const {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        CHECK(SUCCEEDED(serializeRoot(&desc, blob.GetAddressOf(), nullptr)) && blob);
        CHECK(SUCCEEDED(createRootSig(rawDev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                      IID_PPV_ARGS(outSig.GetAddressOf()))) && outSig);
    }

    void CreateComputePso(ID3D12RootSignature* rootSig, const std::vector<uint8_t>& csBytes,
                          Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso) const {
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig;
        psoDesc.CS = {csBytes.data(), csBytes.size()};
        CHECK(SUCCEEDED(createComputePso(rawDev, &psoDesc, IID_PPV_ARGS(outPso.GetAddressOf()))) && outPso);
    }

    void ResetRecording() const {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
    }

    void CloseExecuteAndWait() {
        CHECK(SUCCEEDED(clClose(rawList)));
        ID3D12CommandList* execArr[1]{reinterpret_cast<ID3D12CommandList*>(rawList)};
        execLists(queueUnk.Get(), 1u, execArr);
        ++fenceVal;
        CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), fenceVal)));
        CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), fenceVal, 5000u)));
    }

    void ReleaseList() {
        if (rawList) {
            clRelease(rawList);
            rawList = nullptr;
        }
    }

    void TeardownAndCheckZeroLeaks() {
        ReleaseList();
        visHeapUnk.Reset();
        cpuHeapUnk.Reset();
        fence.Reset();
        queueUnk.Reset();
        desktopDev.Reset();
        alloc.Reset();
        if (rawDev) {
            CHECK(devRelease(rawDev) == 0u);
            rawDev = nullptr;
        }
    }
};

// Shared fixture for the 3 decomposed unaligned raw / 12-byte typed shadow GPU parity cases.
struct RawShadowComputeEnv final {
    static constexpr UINT64 kSrcBytes = 4096ull;
    static constexpr UINT64 kOutBytes = 256ull;

    ScarlettComputeHarness h;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoRaw;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoTyped3;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> srcBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> outBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
    D3D12_RESOURCE_BARRIER uavBarrier{};

    void Initialize(bool closeInitialList = false) {
        constexpr char kRawCsSrc[] =
            "ByteAddressBuffer srcRaw : register(t0);\n"
            "RWBuffer<uint> dstOut : register(u0);\n"
            "[numthreads(16, 1, 1)]\n"
            "void main(uint3 tid : SV_DispatchThreadID) {\n"
            "    dstOut[tid.x] = srcRaw.Load(tid.x * 4);\n"
            "}\n";
        constexpr char kTyped3CsSrc[] =
            "Buffer<uint3> srcTyped : register(t0);\n"
            "RWBuffer<uint> dstOut : register(u0);\n"
            "[numthreads(4, 1, 1)]\n"
            "void main(uint3 tid : SV_DispatchThreadID) {\n"
            "    uint3 v = srcTyped[tid.x];\n"
            "    dstOut[tid.x * 3 + 0] = v.x;\n"
            "    dstOut[tid.x * 3 + 1] = v.y;\n"
            "    dstOut[tid.x * 3 + 2] = v.z;\n"
            "}\n";
        std::vector<uint8_t> csRawBytes;
        std::vector<uint8_t> csTyped3Bytes;
        CHECK(pc_compat::test_fixtures::CompileHlslShaderDxbc(
            std::string_view(kRawCsSrc, sizeof(kRawCsSrc) - 1u), "main", "cs_5_0", 0u, csRawBytes));
        CHECK(pc_compat::test_fixtures::CompileHlslShaderDxbc(
            std::string_view(kTyped3CsSrc, sizeof(kTyped3CsSrc) - 1u), "main", "cs_5_0", 0u, csTyped3Bytes));

        h.Initialize(64u, 16u, closeInitialList);

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1u;
        ranges[0].BaseShaderRegister = 0u;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1u;
        ranges[1].BaseShaderRegister = 0u;
        D3D12_ROOT_PARAMETER rootParams[2]{};
        for (UINT p = 0u; p < 2u; ++p) {
            rootParams[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rootParams[p].DescriptorTable.NumDescriptorRanges = 1u;
            rootParams[p].DescriptorTable.pDescriptorRanges = &ranges[p];
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        rootDesc.Desc_1_0.NumParameters = 2u;
        rootDesc.Desc_1_0.pParameters = rootParams;
        h.CreateRootSig(rootDesc, rootSig);
        h.CreateComputePso(rootSig.Get(), csRawBytes, psoRaw);
        h.CreateComputePso(rootSig.Get(), csTyped3Bytes, psoTyped3);

        h.MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, kSrcBytes, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, uploadBuf);
        h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON, srcBuf);
        h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON, outBuf);
        h.MakeBuffer(D3D12_HEAP_TYPE_READBACK, kOutBytes, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, rbBuf);

        uavBarrier = {};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = outBuf.Get();
    }

    void WriteUploadPattern(uint32_t tag) const {
        void* mapped = nullptr;
        constexpr D3D12_RANGE noRead{0u, 0u};
        CHECK(SUCCEEDED(uploadBuf->Map(0u, &noRead, &mapped)) && mapped != nullptr);
        auto* words = static_cast<uint32_t*>(mapped);
        for (uint32_t k = 0u; k < static_cast<uint32_t>(kSrcBytes / sizeof(uint32_t)); ++k) {
            words[k] = tag | k;
        }
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(kSrcBytes)};
        uploadBuf->Unmap(0u, &written);
    }

    void WriteOutUav(D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT firstElem, UINT numElems) const {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = firstElem;
        uav.Buffer.NumElements = numElems;
        h.createUav(h.rawDev, outBuf.Get(), nullptr, &uav, dst);
    }

    void ReadbackWords(std::vector<uint32_t>& outWords) const {
        outWords.resize(static_cast<size_t>(kOutBytes / sizeof(uint32_t)));
        CHECK(SUCCEEDED(pc_compat::test_fixtures::ReadbackBufferBytes(
            rbBuf.Get(), 0ull, outWords.data(), static_cast<size_t>(kOutBytes))));
    }

    void Teardown() {
        h.ReleaseList();
        rbBuf.Reset();
        outBuf.Reset();
        srcBuf.Reset();
        uploadBuf.Reset();
        psoTyped3.Reset();
        psoRaw.Reset();
        rootSig.Reset();
        h.TeardownAndCheckZeroLeaks();
    }
};

// Decomposed from CheckUnalignedRawShadowGpuParity (Passes 1 & 2): direct-written and
// CPU-mirror-copied unaligned raw buffer SRVs + 12-byte typed R32G32B32_UINT SRVs and live mutation sync.
static void CheckUnalignedRawAndTypedShadowGpu() {
    RawShadowComputeEnv env;
    env.Initialize(false);
    auto& h = env.h;

    env.WriteUploadPattern(0xA55A0000u);

    D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv0{};
    rawSrv0.Format = DXGI_FORMAT_R32_TYPELESS;
    rawSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    rawSrv0.Buffer.FirstElement = 5u;
    rawSrv0.Buffer.NumElements = 16u;
    rawSrv0.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &rawSrv0, h.VisCpuAt(0u));

    D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv1 = rawSrv0;
    rawSrv1.Buffer.FirstElement = 7u;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &rawSrv1, h.CpuAt(0u));
    h.copyDescSimple(h.rawDev, 1u, h.VisCpuAt(2u), h.CpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_SHADER_RESOURCE_VIEW_DESC typedSrv0{};
    typedSrv0.Format = DXGI_FORMAT_R32G32B32_UINT;
    typedSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    typedSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    typedSrv0.Buffer.FirstElement = 1u;
    typedSrv0.Buffer.NumElements = 4u;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &typedSrv0, h.CpuAt(1u));
    h.copyDescSimple(h.rawDev, 1u, h.VisCpuAt(3u), h.CpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_SHADER_RESOURCE_VIEW_DESC typedSrv1 = typedSrv0;
    typedSrv1.Buffer.FirstElement = 3u;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &typedSrv1, h.VisCpuAt(4u));

    env.WriteOutUav(h.VisCpuAt(1u), 0u, 16u);
    env.WriteOutUav(h.VisCpuAt(5u), 16u, 16u);
    env.WriteOutUav(h.VisCpuAt(6u), 32u, 12u);
    env.WriteOutUav(h.VisCpuAt(7u), 44u, 12u);

    auto* visHeapArg = h.VisHeapArg();

    // Pass 1: upload 0xA55A0000|k -> dispatch all 4 views -> verify non-zero exact bytes.
    h.clCopyBuf(h.rawList, env.srcBuf.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
    h.clSetHeaps(h.rawList, 1u, &visHeapArg);
    h.clSetRoot(h.rawList, env.rootSig.Get());
    h.clSetPso(h.rawList, env.psoRaw.Get());
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(0u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(1u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(2u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(5u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clSetPso(h.rawList, env.psoTyped3.Get());
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(3u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(6u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(4u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(7u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clBarrier(h.rawList, 1u, &env.uavBarrier);
    h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
    h.CloseExecuteAndWait();

    std::vector<uint32_t> pass1;
    env.ReadbackWords(pass1);
    for (uint32_t k = 0u; k < 16u; ++k) {
        CHECK(pass1[0u + k] == (0xA55A0000u | (5u + k)));
        CHECK(pass1[16u + k] == (0xA55A0000u | (7u + k)));
    }
    for (uint32_t k = 0u; k < 12u; ++k) {
        CHECK(pass1[32u + k] == (0xA55A0000u | (3u + k)));
        CHECK(pass1[44u + k] == (0xA55A0000u | (9u + k)));
    }

    // Pass 2: mutate live GPU srcBuf to 0xBEEF0000|k and re-dispatch with identical descriptors.
    env.WriteUploadPattern(0xBEEF0000u);
    h.ResetRecording();
    h.clCopyBuf(h.rawList, env.srcBuf.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
    h.clSetHeaps(h.rawList, 1u, &visHeapArg);
    h.clSetRoot(h.rawList, env.rootSig.Get());
    h.clSetPso(h.rawList, env.psoRaw.Get());
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(0u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(1u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clSetTable(h.rawList, 0u, h.VisGpuAt(2u));
    h.clSetTable(h.rawList, 1u, h.VisGpuAt(5u));
    h.clDispatch(h.rawList, 1u, 1u, 1u);
    h.clBarrier(h.rawList, 1u, &env.uavBarrier);
    h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
    h.CloseExecuteAndWait();

    std::vector<uint32_t> pass2;
    env.ReadbackWords(pass2);
    for (uint32_t k = 0u; k < 16u; ++k) {
        CHECK(pass2[0u + k] == (0xBEEF0000u | (5u + k)));
        CHECK(pass2[16u + k] == (0xBEEF0000u | (7u + k)));
    }

    env.Teardown();
    std::puts("PASS: real-GPU unaligned raw/raw-twin & 12B typed buffer SRV shadows read exact live source bytes");
}

// Decomposed from CheckUnalignedRawShadowGpuParity (Pass 3a/b/c/d): 1M-slot overflow ring heap
// content-keyed reuse, live source mutation coherence, 600 simultaneous shadows, and O(1) selective purge.
static void CheckOverflowRingShadowCacheAndPurgeGpu() {
    RawShadowComputeEnv env;
    env.Initialize(true);
    auto& h = env.h;

    D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv0{};
    rawSrv0.Format = DXGI_FORMAT_R32_TYPELESS;
    rawSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    rawSrv0.Buffer.FirstElement = 7u;
    rawSrv0.Buffer.NumElements = 16u;
    rawSrv0.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &rawSrv0, h.CpuAt(0u));

    D3D12_SHADER_RESOURCE_VIEW_DESC typedSrv0{};
    typedSrv0.Format = DXGI_FORMAT_R32G32B32_UINT;
    typedSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    typedSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    typedSrv0.Buffer.FirstElement = 1u;
    typedSrv0.Buffer.NumElements = 4u;
    h.createSrv(h.rawDev, env.srcBuf.Get(), &typedSrv0, h.CpuAt(1u));

    {
        const D3D12_DESCRIPTOR_HEAP_DESC ovHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        Microsoft::WRL::ComPtr<IUnknown> ovHeapUnk;
        CHECK(SUCCEEDED(h.createDescHeap(h.rawDev, &ovHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                         reinterpret_cast<void**>(ovHeapUnk.GetAddressOf()))) && ovHeapUnk);
        const FARPROC* ovHeapVt = *reinterpret_cast<const FARPROC* const*>(ovHeapUnk.Get());
        const SIZE_T ovCpuStart = std::bit_cast<ScarlettComputeHarness::HeapCpuStartFn>(ovHeapVt[9])(ovHeapUnk.Get());
        const UINT64 ovGpuStart = std::bit_cast<ScarlettComputeHarness::HeapGpuStartFn>(ovHeapVt[10])(ovHeapUnk.Get());
        CHECK(ovCpuStart != 0u && ovGpuStart != 0ull);
        const auto ovCpuAt = [&](UINT s) noexcept {
            return D3D12_CPU_DESCRIPTOR_HANDLE{ovCpuStart + SIZE_T{s} * h.inc};
        };
        const auto ovGpuAt = [&](UINT s) noexcept { return ovGpuStart + UINT64{s} * h.inc; };

        constexpr UINT kOvSlotRawA = 700000u;
        constexpr UINT kOvSlotRawB = 700100u;
        constexpr UINT kOvSlotTypA = 700002u;
        constexpr UINT kOvSlotTypB = 700102u;
        h.copyDescSimple(h.rawDev, 1u, ovCpuAt(kOvSlotRawA), h.CpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        h.copyDescSimple(h.rawDev, 1u, ovCpuAt(kOvSlotRawB), h.CpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        h.copyDescSimple(h.rawDev, 1u, ovCpuAt(kOvSlotTypA), h.CpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        h.copyDescSimple(h.rawDev, 1u, ovCpuAt(kOvSlotTypB), h.CpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        env.WriteOutUav(ovCpuAt(kOvSlotRawA + 1u), 0u, 16u);
        env.WriteOutUav(ovCpuAt(kOvSlotRawB + 1u), 16u, 16u);
        env.WriteOutUav(ovCpuAt(kOvSlotTypA + 1u), 32u, 12u);
        env.WriteOutUav(ovCpuAt(kOvSlotTypB + 1u), 44u, 12u);

        constexpr UINT kOvStressBase = 701000u;
        constexpr UINT kOvStressCount = 600u;
        for (UINT s = 0u; s < kOvStressCount; ++s) {
            D3D12_SHADER_RESOURCE_VIEW_DESC stressSrv = rawSrv0;
            stressSrv.Buffer.FirstElement = 1u + (s % 3u) + 4u * (s / 3u);
            stressSrv.Buffer.NumElements = 16u;
            h.createSrv(h.rawDev, env.srcBuf.Get(), &stressSrv, ovCpuAt(kOvStressBase + s));
        }
        env.WriteOutUav(ovCpuAt(kOvStressBase + kOvStressCount), 0u, 16u);
        env.WriteOutUav(ovCpuAt(kOvStressBase + kOvStressCount + 1u), 16u, 16u);

        auto* ovHeapArg = reinterpret_cast<ID3D12DescriptorHeap*>(ovHeapUnk.Get());
        auto runOverflowPass = [&](uint32_t tag) {
            env.WriteUploadPattern(tag);
            h.ResetRecording();
            h.clCopyBuf(h.rawList, env.srcBuf.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
            h.clSetHeaps(h.rawList, 1u, &ovHeapArg);
            h.clSetRoot(h.rawList, env.rootSig.Get());
            h.clSetPso(h.rawList, env.psoRaw.Get());
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvSlotRawA));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvSlotRawA + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvSlotRawB));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvSlotRawB + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clSetPso(h.rawList, env.psoTyped3.Get());
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvSlotTypA));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvSlotTypA + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvSlotTypB));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvSlotTypB + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clBarrier(h.rawList, 1u, &env.uavBarrier);
            h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
            h.CloseExecuteAndWait();
            std::vector<uint32_t> words;
            env.ReadbackWords(words);
            for (uint32_t k = 0u; k < 16u; ++k) {
                CHECK(words[0u + k] == (tag | (7u + k)));
                CHECK(words[16u + k] == (tag | (7u + k)));
            }
            for (uint32_t k = 0u; k < 12u; ++k) {
                CHECK(words[32u + k] == (tag | (3u + k)));
                CHECK(words[44u + k] == (tag | (3u + k)));
            }
        };
        runOverflowPass(0xCAFE0000u);
        runOverflowPass(0x51500000u);

        // Verify first (FirstElement=1) and last (FirstElement=799) of the 600 unaligned shadows.
        h.ResetRecording();
        h.clSetHeaps(h.rawList, 1u, &ovHeapArg);
        h.clSetRoot(h.rawList, env.rootSig.Get());
        h.clSetPso(h.rawList, env.psoRaw.Get());
        h.clSetTable(h.rawList, 0u, ovGpuAt(kOvStressBase));
        h.clSetTable(h.rawList, 1u, ovGpuAt(kOvStressBase + kOvStressCount));
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.clSetTable(h.rawList, 0u, ovGpuAt(kOvStressBase + kOvStressCount - 1u));
        h.clSetTable(h.rawList, 1u, ovGpuAt(kOvStressBase + kOvStressCount + 1u));
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.clBarrier(h.rawList, 1u, &env.uavBarrier);
        h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
        h.CloseExecuteAndWait();
        std::vector<uint32_t> stressWords;
        env.ReadbackWords(stressWords);
        for (uint32_t k = 0u; k < 16u; ++k) {
            CHECK(stressWords[0u + k] == (0x51500000u | (1u + k)));
            CHECK(stressWords[16u + k] == (0x51500000u | (799u + k)));
        }

        // Pass 3(d): O(1) PurgeOverflowResource selective purge + idle-bucket recycling across destruction.
        constexpr UINT kOvTmpSlot = 702000u;
        env.WriteOutUav(ovCpuAt(kOvTmpSlot + 1u), 0u, 16u);
        env.WriteOutUav(ovCpuAt(kOvTmpSlot + 2u), 16u, 16u);
        {
            Microsoft::WRL::ComPtr<ID3D12Resource> tmpBufA;
            h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, env.kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_COMMON, tmpBufA);
            D3D12_SHADER_RESOURCE_VIEW_DESC tmpSrvA = rawSrv0;
            tmpSrvA.Buffer.FirstElement = 9u;
            tmpSrvA.Buffer.NumElements = 16u;
            h.createSrv(h.rawDev, tmpBufA.Get(), &tmpSrvA, ovCpuAt(kOvTmpSlot));
            env.WriteUploadPattern(0x77110000u);
            h.ResetRecording();
            h.clCopyBuf(h.rawList, tmpBufA.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
            h.clSetHeaps(h.rawList, 1u, &ovHeapArg);
            h.clSetRoot(h.rawList, env.rootSig.Get());
            h.clSetPso(h.rawList, env.psoRaw.Get());
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvTmpSlot));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvTmpSlot + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clBarrier(h.rawList, 1u, &env.uavBarrier);
            h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
            h.CloseExecuteAndWait();
            std::vector<uint32_t> tmpWordsA;
            env.ReadbackWords(tmpWordsA);
            for (uint32_t k = 0u; k < 16u; ++k) {
                CHECK(tmpWordsA[0u + k] == (0x77110000u | (9u + k)));
            }
        }
        {
            Microsoft::WRL::ComPtr<ID3D12Resource> tmpBufB;
            h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, env.kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_COMMON, tmpBufB);
            D3D12_SHADER_RESOURCE_VIEW_DESC tmpSrvB = rawSrv0;
            tmpSrvB.Buffer.FirstElement = 11u;
            tmpSrvB.Buffer.NumElements = 16u;
            h.createSrv(h.rawDev, tmpBufB.Get(), &tmpSrvB, ovCpuAt(kOvTmpSlot));
            env.WriteUploadPattern(0x88220000u);
            h.ResetRecording();
            h.clCopyBuf(h.rawList, tmpBufB.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
            h.clSetHeaps(h.rawList, 1u, &ovHeapArg);
            h.clSetRoot(h.rawList, env.rootSig.Get());
            h.clSetPso(h.rawList, env.psoRaw.Get());
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvTmpSlot));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvTmpSlot + 1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clSetTable(h.rawList, 0u, ovGpuAt(kOvSlotRawA));
            h.clSetTable(h.rawList, 1u, ovGpuAt(kOvTmpSlot + 2u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clBarrier(h.rawList, 1u, &env.uavBarrier);
            h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
            h.CloseExecuteAndWait();
            std::vector<uint32_t> tmpWordsB;
            env.ReadbackWords(tmpWordsB);
            for (uint32_t k = 0u; k < 16u; ++k) {
                CHECK(tmpWordsB[0u + k] == (0x88220000u | (11u + k)));
                CHECK(tmpWordsB[16u + k] == (0x51500000u | (7u + k)));
            }
        }
    }

    env.Teardown();
    std::puts("PASS: real-GPU overflow ring shadow cache, 600-shadow stress & O(1) selective purge verified");
}

// Decomposed from CheckUnalignedRawShadowGpuParity (Passes 4 & 5): unaligned 12B-typed
// WriteShaderResourceViewX on lazy UAV CreatePlacedResourceX buffer + UmaBufferSlabPool
// 64 KiB page promotion and 128 KiB LargeStaticSpan covering-span reuse.
static void CheckLazyUavUnalignedShadowAndSlabCoalesceGpu() {
    pc_compat::test_fixtures::ScopedVirtualAlloc lazyUavMem;
    pc_compat::test_fixtures::ScopedVirtualAlloc staticCoalesceMem;
    CHECK(lazyUavMem.Allocate(65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(staticCoalesceMem.Allocate(256u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    {
        auto* words = staticCoalesceMem.As<uint32_t>();
        for (uint32_t i = 0u; i < (256u * 1024u) / sizeof(uint32_t); ++i) {
            words[i] = 0xC0A10000u | i;
        }
    }

    RawShadowComputeEnv env;
    env.Initialize(true);
    auto& h = env.h;
    env.WriteOutUav(h.VisCpuAt(1u), 0u, 16u);
    auto* visHeapArg = h.VisHeapArg();

    // Pass 4 (Phase 16): raw WriteShaderResourceViewX at +20B on unmaterialized lazy UAV buffer.
    {
        const D3D12_RESOURCE_DESC lazyDesc = pc_compat::test_fixtures::BufferDesc(
            env.kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        Microsoft::WRL::ComPtr<ID3D12Resource> lazyUavBuf;
        CHECK(SUCCEEDED(h.createPlacedX(
            h.rawDev, static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(lazyUavMem.Address()),
            &lazyDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(lazyUavBuf.GetAddressOf()))) && lazyUavBuf);

        const D3D12_RESOURCE_DESC rawBufDesc = pc_compat::test_fixtures::BufferDesc(1024ull);
        alignas(8) uint8_t rawView[64u]{};
        D3D12_SHADER_RESOURCE_VIEW_DESC rawTyped{};
        rawTyped.Format = DXGI_FORMAT_R32G32B32_UINT;
        rawTyped.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawTyped.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawTyped.Buffer = {0ull, 6u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        const UINT64 unalignedAddr = lazyUavMem.Address() + 20ull;
        std::memcpy(rawView, &rawTyped, sizeof(rawTyped));
        std::memcpy(rawView + 0x28u, &unalignedAddr, sizeof(unalignedAddr));
        h.writeSrvX(h.rawDev, &rawBufDesc, rawView, h.VisCpuAt(8u).ptr);

        h.ResetRecording();
        h.clSetHeaps(h.rawList, 1u, &visHeapArg);
        h.clSetRoot(h.rawList, env.rootSig.Get());
        h.clSetPso(h.rawList, env.psoTyped3.Get());
        h.clSetTable(h.rawList, 0u, h.VisGpuAt(8u));
        h.clSetTable(h.rawList, 1u, h.VisGpuAt(1u));
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.CloseExecuteAndWait();

        env.WriteUploadPattern(0xFACE0000u);
        h.ResetRecording();
        h.clCopyBuf(h.rawList, lazyUavBuf.Get(), 0ull, env.uploadBuf.Get(), 0ull, env.kSrcBytes);
        h.clSetHeaps(h.rawList, 1u, &visHeapArg);
        h.clSetRoot(h.rawList, env.rootSig.Get());
        h.clSetPso(h.rawList, env.psoTyped3.Get());
        h.clSetTable(h.rawList, 0u, h.VisGpuAt(8u));
        h.clSetTable(h.rawList, 1u, h.VisGpuAt(1u));
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.clBarrier(h.rawList, 1u, &env.uavBarrier);
        h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
        h.CloseExecuteAndWait();
        std::vector<uint32_t> pass4;
        env.ReadbackWords(pass4);
        for (uint32_t k = 0u; k < 12u; ++k) {
            CHECK(pass4[k] == (0xFACE0000u | (5u + k)));
        }
    }

    // Pass 5 (Phase 18): UmaBufferSlabPool 64 KiB static page promotion + 128 KiB LargeStaticSpan reuse.
    {
        auto writeRawBufSlice = [&](UINT slot, UINT64 byteOffset, UINT64 spanBytes) {
            const D3D12_RESOURCE_DESC rbd = pc_compat::test_fixtures::BufferDesc(spanBytes);
            alignas(8) uint8_t rawView[64u]{};
            D3D12_SHADER_RESOURCE_VIEW_DESC rsrv{};
            rsrv.Format = DXGI_FORMAT_R32_TYPELESS;
            rsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            rsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            rsrv.Buffer = {0ull, static_cast<UINT>(spanBytes / 4ull), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
            const UINT64 va = staticCoalesceMem.Address() + byteOffset;
            std::memcpy(rawView, &rsrv, sizeof(rsrv));
            std::memcpy(rawView + 0x28u, &va, sizeof(va));
            h.writeSrvX(h.rawDev, &rbd, rawView, h.VisCpuAt(slot).ptr);
        };
        writeRawBufSlice(9u, 0ull, 1024ull);
        writeRawBufSlice(10u, 4096ull, 1024ull);
        writeRawBufSlice(11u, 16384ull, 1024ull);
        writeRawBufSlice(12u, 65536ull, 131072ull);
        writeRawBufSlice(13u, 65536ull + 61440ull, 8192ull);

        struct SliceExpect { UINT slot; uint32_t firstDwordIdx; };
        const SliceExpect checks[] = {
            {9u, 0u},
            {10u, 1024u},
            {11u, 4096u},
            {12u, 16384u},
            {13u, 16384u + 15360u},
        };
        for (const auto& c : checks) {
            h.ResetRecording();
            h.clSetHeaps(h.rawList, 1u, &visHeapArg);
            h.clSetRoot(h.rawList, env.rootSig.Get());
            h.clSetPso(h.rawList, env.psoRaw.Get());
            h.clSetTable(h.rawList, 0u, h.VisGpuAt(c.slot));
            h.clSetTable(h.rawList, 1u, h.VisGpuAt(1u));
            h.clDispatch(h.rawList, 1u, 1u, 1u);
            h.clBarrier(h.rawList, 1u, &env.uavBarrier);
            h.clCopyBuf(h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
            h.CloseExecuteAndWait();
            std::vector<uint32_t> words;
            env.ReadbackWords(words);
            for (uint32_t k = 0u; k < 16u; ++k) {
                CHECK(words[k] == (0xC0A10000u | (c.firstDwordIdx + k)));
            }
        }
    }

    env.Teardown();
    std::puts("PASS: real-GPU lazy UAV unaligned raw shadow & UmaBufferSlabPool 64K/128K coalesce verified");
}

// Shared fixture for the 4 decomposed neutral mid-gray GPU parity cases.
struct NeutralGraySampleEnv final {
    static constexpr UINT64 kOutBytes = 64ull;

    ScarlettComputeHarness h;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> bindlessRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> bindlessPso;
    Microsoft::WRL::ComPtr<ID3D12Resource> outBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
    D3D12_RESOURCE_BARRIER uavBarrier{};
    UINT nextSlot = 1u;

    void Initialize(bool withBindless = false) {
        constexpr char kSampleCsSrc[] =
            "Texture2D<float4> srcTex : register(t0);\n"
            "SamplerState samp : register(s0);\n"
            "RWBuffer<uint> dstOut : register(u0);\n"
            "[numthreads(1, 1, 1)]\n"
            "void main() {\n"
            "    float4 v = srcTex.SampleLevel(samp, float2(0.5, 0.5), 0.0);\n"
            "    dstOut[0] = (uint)(saturate(v.r) * 255.0 + 0.5);\n"
            "    dstOut[1] = (uint)(saturate(v.g) * 255.0 + 0.5);\n"
            "    dstOut[2] = (uint)(saturate(v.b) * 255.0 + 0.5);\n"
            "    dstOut[3] = (uint)(saturate(v.a) * 255.0 + 0.5);\n"
            "    float yr = saturate(v.r + 1.402 * (v.b - 0.5));\n"
            "    float yg = saturate(v.r - 0.344136 * (v.g - 0.5) - 0.714136 * (v.b - 0.5));\n"
            "    float yb = saturate(v.r + 1.772 * (v.g - 0.5));\n"
            "    dstOut[4] = (uint)(yr * 255.0 + 0.5);\n"
            "    dstOut[5] = (uint)(yg * 255.0 + 0.5);\n"
            "    dstOut[6] = (uint)(yb * 255.0 + 0.5);\n"
            "}\n";
        std::vector<uint8_t> csBytes;
        CHECK(pc_compat::test_fixtures::CompileHlslShaderDxbc(
            std::string_view(kSampleCsSrc, sizeof(kSampleCsSrc) - 1u), "main", "cs_5_0", 0u, csBytes));

        h.Initialize(withBindless ? 4096u : 256u, 0u, true);

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1u;
        ranges[0].BaseShaderRegister = 0u;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1u;
        ranges[1].BaseShaderRegister = 0u;
        D3D12_ROOT_PARAMETER rootParams[2]{};
        for (UINT p = 0u; p < 2u; ++p) {
            rootParams[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rootParams[p].DescriptorTable.NumDescriptorRanges = 1u;
            rootParams[p].DescriptorTable.pDescriptorRanges = &ranges[p];
        }
        D3D12_STATIC_SAMPLER_DESC staticSamp{};
        staticSamp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        staticSamp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSamp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSamp.MaxAnisotropy = 1u;
        staticSamp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        staticSamp.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        staticSamp.MinLOD = 0.0f;
        staticSamp.MaxLOD = D3D12_FLOAT32_MAX;
        staticSamp.ShaderRegister = 0u;
        staticSamp.RegisterSpace = 0u;
        staticSamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        rootDesc.Desc_1_0.NumParameters = 2u;
        rootDesc.Desc_1_0.pParameters = rootParams;
        rootDesc.Desc_1_0.NumStaticSamplers = 1u;
        rootDesc.Desc_1_0.pStaticSamplers = &staticSamp;
        h.CreateRootSig(rootDesc, rootSig);
        h.CreateComputePso(rootSig.Get(), csBytes, pso);

        if (withBindless) {
            constexpr char kBindlessSampleCsSrc[] =
                "Texture2D<float4> bindlessTex[] : register(t0);\n"
                "SamplerState samp : register(s0);\n"
                "RWBuffer<uint> dstOut : register(u0);\n"
                "[numthreads(1, 1, 1)]\n"
                "void main() {\n"
                "    float4 v = bindlessTex[699].SampleLevel(samp, float2(0.5, 0.5), 0.0);\n"
                "    dstOut[0] = (uint)(saturate(v.r) * 255.0 + 0.5);\n"
                "    dstOut[1] = (uint)(saturate(v.g) * 255.0 + 0.5);\n"
                "    dstOut[2] = (uint)(saturate(v.b) * 255.0 + 0.5);\n"
                "    dstOut[3] = (uint)(saturate(v.a) * 255.0 + 0.5);\n"
                "    float yr = saturate(v.r + 1.402 * (v.b - 0.5));\n"
                "    float yg = saturate(v.r - 0.344136 * (v.g - 0.5) - 0.714136 * (v.b - 0.5));\n"
                "    float yb = saturate(v.r + 1.772 * (v.g - 0.5));\n"
                "    dstOut[4] = (uint)(yr * 255.0 + 0.5);\n"
                "    dstOut[5] = (uint)(yg * 255.0 + 0.5);\n"
                "    dstOut[6] = (uint)(yb * 255.0 + 0.5);\n"
                "}\n";
            std::vector<uint8_t> csBindlessBytes;
            CHECK(pc_compat::test_fixtures::CompileHlslShaderDxbc(
                std::string_view(kBindlessSampleCsSrc, sizeof(kBindlessSampleCsSrc) - 1u),
                "main", "cs_5_1", D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES, csBindlessBytes));

            D3D12_DESCRIPTOR_RANGE bindlessRanges[2]{};
            bindlessRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            bindlessRanges[0].NumDescriptors = UINT_MAX;
            bindlessRanges[0].BaseShaderRegister = 0u;
            bindlessRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            bindlessRanges[1].NumDescriptors = 1u;
            bindlessRanges[1].BaseShaderRegister = 0u;
            D3D12_ROOT_PARAMETER bindlessParams[2]{};
            for (UINT p = 0u; p < 2u; ++p) {
                bindlessParams[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                bindlessParams[p].DescriptorTable.NumDescriptorRanges = 1u;
                bindlessParams[p].DescriptorTable.pDescriptorRanges = &bindlessRanges[p];
            }
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC bindlessRootDesc{};
            bindlessRootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            bindlessRootDesc.Desc_1_0.NumParameters = 2u;
            bindlessRootDesc.Desc_1_0.pParameters = bindlessParams;
            bindlessRootDesc.Desc_1_0.NumStaticSamplers = 1u;
            bindlessRootDesc.Desc_1_0.pStaticSamplers = &staticSamp;
            h.CreateRootSig(bindlessRootDesc, bindlessRootSig);
            h.CreateComputePso(bindlessRootSig.Get(), csBindlessBytes, bindlessPso);
        }

        h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON, outBuf);
        h.MakeBuffer(D3D12_HEAP_TYPE_READBACK, kOutBytes, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, rbBuf);

        D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
        outUav.Format = DXGI_FORMAT_R32_UINT;
        outUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        outUav.Buffer.FirstElement = 0u;
        outUav.Buffer.NumElements = 16u;
        h.createUav(h.rawDev, outBuf.Get(), nullptr, &outUav, h.VisCpuAt(0u));

        uavBarrier = {};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = outBuf.Get();
        nextSlot = 1u;
    }

    void RunSample(UINT srvSlot, uint32_t outVals[7]) {
        auto* visHeapArg = h.VisHeapArg();
        h.ResetRecording();
        h.clSetHeaps(h.rawList, 1u, &visHeapArg);
        h.clSetRoot(h.rawList, rootSig.Get());
        h.clSetPso(h.rawList, pso.Get());
        h.clSetTable(h.rawList, 0u, h.VisGpuAt(srvSlot));
        h.clSetTable(h.rawList, 1u, h.VisGpuAt(0u));
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.clBarrier(h.rawList, 1u, &uavBarrier);
        h.clCopyBuf(h.rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
        h.CloseExecuteAndWait();
        CHECK(SUCCEEDED(pc_compat::test_fixtures::ReadbackBufferBytes(
            rbBuf.Get(), 0ull, outVals, sizeof(uint32_t) * 7u)));
    }

    void WriteRawTex2dSrv(UINT slot, DXGI_FORMAT resFmt, UINT width, UINT height,
                          UINT16 mips, UINT64 titleAddr,
                          DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN,
                          UINT mostDetailedMip = 0u,
                          UINT srvMipLevels = 0u,
                          D3D12_TEXTURE_LAYOUT layout = D3D12_TEXTURE_LAYOUT_UNKNOWN) const {
        const D3D12_RESOURCE_DESC rdesc = pc_compat::test_fixtures::Texture2DDesc(
            width, height, resFmt, mips, 1u, D3D12_RESOURCE_FLAG_NONE, layout);
        alignas(8) uint8_t rawView[64u]{};
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = (viewFmt != DXGI_FORMAT_UNKNOWN) ? viewFmt : resFmt;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const UINT effSrvMips = (srvMipLevels != 0u) ? srvMipLevels : (static_cast<UINT>(mips) - mostDetailedMip);
        srv.Texture2D = {mostDetailedMip, effSrvMips, 0u, 0.0f};
        std::memcpy(rawView, &srv, sizeof(srv));
        std::memcpy(rawView + 0x28u, &titleAddr, sizeof(titleAddr));
        h.writeSrvX(h.rawDev, &rdesc, rawView, h.VisCpuAt(slot).ptr);
    }

    static void AssertNeutralGrayRgb(const char* label, const uint32_t v[7], uint32_t expectedAlpha = 0u) {
        const bool ok =
            (v[0] >= 126u && v[0] <= 132u) &&
            (v[1] >= 126u && v[1] <= 132u) &&
            (v[2] >= 126u && v[2] <= 132u) &&
            (v[3] == expectedAlpha) &&
            (v[4] >= 124u && v[4] <= 134u) &&
            (v[5] >= 124u && v[5] <= 134u) &&
            (v[6] >= 124u && v[6] <= 134u);
        if (!ok) {
            std::fprintf(stderr, "NeutralGrayGpuParity[%s]: rgba=(%u,%u,%u,%u expA=%u) ycbcr=(%u,%u,%u)\n",
                         label, v[0], v[1], v[2], v[3], expectedAlpha, v[4], v[5], v[6]);
        }
        CHECK(ok);
    }

    static std::array<uint8_t, 16u> MakeBc7Mode6SolidRedBlock() noexcept {
        // BC7 Mode 6 solid red: R0=R1=127, G0=G1=0, B0=B1=0, A0=A1=127, P0=P1=1 -> (255, 1, 1, 255).
        std::array<uint8_t, 16u> block{};
        UINT bitPos = 0u;
        const auto writeBits = [&](uint32_t value, UINT count) noexcept {
            for (UINT b = 0u; b < count; ++b, ++bitPos) {
                if ((value >> b) & 1u) {
                    block[bitPos >> 3u] = static_cast<uint8_t>(block[bitPos >> 3u] | (1u << (bitPos & 7u)));
                }
            }
        };
        writeBits(0x40u, 7u);
        writeBits(127u, 7u); writeBits(127u, 7u);
        writeBits(0u, 7u);   writeBits(0u, 7u);
        writeBits(0u, 7u);   writeBits(0u, 7u);
        writeBits(127u, 7u); writeBits(127u, 7u);
        writeBits(1u, 1u);   writeBits(1u, 1u);
        return block;
    }

    static constexpr uint8_t kBc5SolidMaxBlock[16u] = {
        0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};

    void Teardown() {
        h.ReleaseList();
        rbBuf.Reset();
        outBuf.Reset();
        bindlessPso.Reset();
        bindlessRootSig.Reset();
        pso.Reset();
        rootSig.Reset();
        h.TeardownAndCheckZeroLeaks();
    }
};

static pc_compat::test_runner::CaseResult CheckPackedAliasRemainingMipsGpu() {
    using Microsoft::WRL::ComPtr;
    namespace fx = pc_compat::test_fixtures;
    using pc_compat::test_runner::CaseResult;
    constexpr auto rgb9 = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    constexpr UINT wordsPerRun = 12u, runs = 11u;
    constexpr UINT64 stride = sizeof(uint32_t) * wordsPerRun;
    constexpr UINT stamp = 0x50A17E03u;
    constexpr uint32_t writerWord = 0xC0100401u, readerWord = 0xC0802008u;
    constexpr uint32_t writerLastWord = 0xC0180A03u, readerLastWord = 0xC0441A09u;
    using Rgb = std::array<uint32_t, 3>;
    constexpr Rgb writerRgb{0x3F800000u, 0x40000000u, 0x40800000u};
    constexpr Rgb readerRgb{0x41000000u, 0x41800000u, 0x42000000u};
    constexpr Rgb writerLastRgb{0x40400000u, 0x40A00000u, 0x40C00000u};

    const auto d3d12 = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto dxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto freeModules = fx::MakeScopeExit([&] { if (dxgi) FreeLibrary(dxgi); if (d3d12) FreeLibrary(d3d12); });
    if (!d3d12 || !dxgi) return CaseResult::Blocked("D3D12/DXGI unavailable");
    const auto getDebug = std::bit_cast<decltype(&D3D12GetDebugInterface)>(GetProcAddress(d3d12, "D3D12GetDebugInterface"));
    const auto createFactory = std::bit_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    ComPtr<ID3D12Debug> debug;
    if (!getDebug || FAILED(getDebug(IID_PPV_ARGS(&debug)))) return CaseResult::Blocked("D3D12 debug layer unavailable");
    debug->EnableDebugLayer();

    // The title ranges outlive the shim device and both placed aliases.
    std::array<fx::ScopedVirtualAlloc, 2> memory;
    ScarlettComputeHarness h;
    h.Initialize(2u * runs, 0u, true);
    const auto cleanup = fx::MakeScopeExit([&] { h.TeardownAndCheckZeroLeaks(); });
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12InfoQueue> info;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    const LUID adapterLuid = h.desktopDev->GetAdapterLuid();
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&adapterDesc)) || (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
        FAILED(h.desktopDev.As(&info))) return CaseResult::Blocked("no verified hardware adapter with InfoQueue");
    D3D12_FEATURE_DATA_FORMAT_SUPPORT srvSupport{rgb9}, writerSupport{DXGI_FORMAT_R32_UINT};
    constexpr UINT srvFlags = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
    constexpr UINT writerFlags = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    if (FAILED(h.desktopDev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &srvSupport, sizeof(srvSupport))) ||
        FAILED(h.desktopDev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &writerSupport, sizeof(writerSupport))) ||
        (srvSupport.Support1 & srvFlags) != srvFlags || (writerSupport.Support1 & writerFlags) != writerFlags)
        return CaseResult::Blocked("hardware lacks RGB9E5 Load or R32_UINT UAV support");

    std::printf("packed SRV hardware=%ls vendor=%04X device=%04X LUID=%08lX:%08lX\n", adapterDesc.Description,
        adapterDesc.VendorId, adapterDesc.DeviceId,
        static_cast<unsigned long>(adapterLuid.HighPart), static_cast<unsigned long>(adapterLuid.LowPart));
    const auto noErrors = [&] {
        for (UINT64 i = 0u; i < info->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
            SIZE_T size = 0u;
            if (FAILED(info->GetMessage(i, nullptr, &size)) || !size) return false;
            std::vector<std::byte> msg(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(msg.data());
            if (FAILED(info->GetMessage(i, m, &size))) return false;
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::fprintf(stderr, "packed SRV debug %u: %s\n", static_cast<UINT>(m->ID), m->pDescription);
                return false;
            }
        }
        return true;
    };
    constexpr char shader[] = R"(
        Texture2DArray<float4> src : register(t0);
        RWBuffer<uint> dst : register(u0);
        cbuffer Control : register(b0) { uint probeTail; };
        [numthreads(1,1,1)] void main() {
            float4 v = src.Load(int4(0,0,0,0));
            uint w, h, slices, levels;
            src.GetDimensions(0, w, h, slices, levels);
            uint3 tail = uint3(0,0,0);
            uint tailSize = 0u;
            [branch] if (probeTail != 0u && levels == 3u && w == 64u && h == 64u && slices == 1u) {
                uint tw, th, ts, tl;
                src.GetDimensions(2, tw, th, ts, tl);
                [branch] if (tw == 16u && th == 16u && ts == 1u) {
                    tail = asuint(src.Load(int4(0,0,0,2)).rgb);
                    tailSize = (tw << 16u) | th;
                }
            }
            dst[0] = asuint(v.r); dst[1] = asuint(v.g); dst[2] = asuint(v.b);
            dst[3] = 0x50A17E03u; dst[4] = levels; dst[5] = w; dst[6] = h; dst[7] = slices;
            dst[8] = tail.r; dst[9] = tail.g; dst[10] = tail.b; dst[11] = tailSize;
        })";
    std::vector<uint8_t> cs;
    CHECK(fx::CompileHlslShaderDxbc(shader, "main", "cs_5_0", 0u, cs));
    const D3D12_DESCRIPTOR_RANGE ranges[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u}};
    D3D12_ROOT_PARAMETER params[3]{};
    for (UINT i = 0u; i < 2u; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1u, &ranges[i]};
    }
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants = {0u, 0u, 1u};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rs.Desc_1_0 = {3u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    h.CreateRootSig(rs, root);
    h.CreateComputePso(root.Get(), cs, pso);

    fx::CommandQueueFixture native;
    CHECK(SUCCEEDED(native.Initialize(h.desktopDev.Get())));
    ComPtr<ID3D12Resource> out, readback;
    h.MakeBuffer(D3D12_HEAP_TYPE_DEFAULT, stride * runs, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COMMON, out);
    h.MakeBuffer(D3D12_HEAP_TYPE_READBACK, stride * runs, D3D12_RESOURCE_FLAG_NONE,
                 D3D12_RESOURCE_STATE_COPY_DEST, readback);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = wordsPerRun;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = rgb9;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray = {0u, 1u, 0u, 1u, 0u, 0.0f};
    const std::array barriers{
        fx::TransitionBarrier(out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        fx::TransitionBarrier(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        fx::TransitionBarrier(out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON)};
    using SetRootConstant = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
    const auto* const listVt = *static_cast<const FARPROC* const*>(h.rawList);
    const auto setRootConstant = std::bit_cast<SetRootConstant>(listVt[0x128 / sizeof(FARPROC)]);
    const auto sample = [&](UINT run, bool probeTail) {
        uav.Buffer.FirstElement = UINT64(run) * wordsPerRun;
        h.createUav(h.rawDev, out.Get(), nullptr, &uav, h.VisCpuAt(2u * run + 1u));
        CHECK(noErrors());
        auto* heap = h.VisHeapArg();
        h.ResetRecording();
        h.clBarrier(h.rawList, 1u, &barriers[0]);
        h.clSetHeaps(h.rawList, 1u, &heap);
        h.clSetRoot(h.rawList, root.Get());
        h.clSetPso(h.rawList, pso.Get());
        h.clSetTable(h.rawList, 0u, h.VisGpuAt(2u * run));
        h.clSetTable(h.rawList, 1u, h.VisGpuAt(2u * run + 1u));
        setRootConstant(h.rawList, 2u, probeTail ? 1u : 0u, 0u);
        h.clDispatch(h.rawList, 1u, 1u, 1u);
        h.clBarrier(h.rawList, 1u, &barriers[1]);
        h.clCopyBuf(h.rawList, readback.Get(), stride * run, out.Get(), stride * run, stride);
        h.clBarrier(h.rawList, 1u, &barriers[2]);
        CHECK(SUCCEEDED(h.clClose(h.rawList)) && noErrors());
        ID3D12CommandList* lists[]{reinterpret_cast<ID3D12CommandList*>(h.rawList)};
        h.execLists(h.queueUnk.Get(), 1u, lists);
        CHECK(SUCCEEDED(h.signalQ(h.queueUnk.Get(), h.fence.Get(), ++h.fenceVal)) &&
              SUCCEEDED(pc_compat::WaitForFenceProgress(h.fence.Get(), h.fenceVal, 5000u)) && noErrors());
        std::array<uint32_t, wordsPerRun> values{};
        CHECK(SUCCEEDED(fx::ReadbackBufferBytes(readback.Get(), stride * run, values.data(), sizeof(values))));
        CHECK(values[3] == stamp);
        return values;
    };
    // Explicit public typed NULL SRV with the same format/dimension, not an
    // empty slot or a second invocation of the raw descriptor being tested.
    h.createSrv(h.rawDev, nullptr, &srv, h.VisCpuAt(0u));
    const auto nullSample = sample(0u, false);
    const Rgb nullRgb{nullSample[0], nullSample[1], nullSample[2]};
    CHECK(nullRgb == Rgb{} && !nullSample[8] && !nullSample[9] && !nullSample[10] && !nullSample[11]);

    constexpr auto layout = static_cast<D3D12_TEXTURE_LAYOUT>(rdna2::kExplicitSwizzleFlag | XG_SWIZZLE_MODE_4KB_S);
    constexpr UINT firstMip = 1u, slice = 3u;
    std::array<ComPtr<ID3D12Resource>, 2> writers, readers;
    UINT run = 1u;
    for (UINT compatible : {0u, 1u}) {
        const auto writerDesc = fx::Texture2DDesc(128u, 128u, DXGI_FORMAT_R32_UINT,
            static_cast<UINT16>(4u + compatible), 6u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, layout);
        const auto readerDesc = fx::Texture2DDesc(128u, 128u, rgb9,
            static_cast<UINT16>(compatible ? 4u : 2u), 6u, D3D12_RESOURCE_FLAG_NONE, layout);
        CHECK(memory[compatible].Allocate(1024u * 1024u));
        std::memset(memory[compatible].Bytes(), 0x5Au, 1024u * 1024u); // Distinct from either native pattern or NULL.
        const UINT64 va = memory[compatible].Address();
        auto& writer = writers[compatible];
        auto& reader = readers[compatible];
        CHECK(SUCCEEDED(h.createPlacedX(h.rawDev, va, &readerDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&reader))));
        CHECK(SUCCEEDED(h.createPlacedX(h.rawDev, va, &writerDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&writer))));
        ComPtr<ID3D12Resource> w, r;
        bool wrappedW = false, wrappedR = false;
        CHECK(pc_compat::UnwrapScarlettNativeResource(writer.Get(), w, &wrappedW) && wrappedW &&
              pc_compat::UnwrapScarlettNativeResource(reader.Get(), r, &wrappedR) && wrappedR && w.Get() != r.Get());
        const auto wd = w->GetDesc(), rd = r->GetDesc();
        CHECK(wd.MipLevels == writerDesc.MipLevels && rd.MipLevels == readerDesc.MipLevels &&
              wd.Width == 128u && rd.Width == 128u && wd.Height == 128u && rd.Height == 128u &&
              wd.DepthOrArraySize == 6u && rd.DepthOrArraySize == 6u &&
              (wd.Format == DXGI_FORMAT_R32_UINT || wd.Format == DXGI_FORMAT_R32_TYPELESS));
        // The plain native-compute harness does not guarantee a mirror-based
        // BitCopy twin sync. Use naturally tagged DirectCast allocations only.
        uint8_t castTag = 0u;
        UINT tagSize = sizeof(castTag);
        if (rd.Format != rgb9 || FAILED(w->GetPrivateData(pc_compat::kScarlettPackedHdrCastableGuid, &tagSize, &castTag)) ||
            tagSize != sizeof(castTag) || castTag != 1u)
            return CaseResult::Blocked("native RGB9E5 reader and relaxed-format writer required");
        D3D12_HEAP_PROPERTIES writerHeap{}, readerHeap{};
        CHECK(SUCCEEDED(w->GetHeapProperties(&writerHeap, nullptr)) &&
              SUCCEEDED(r->GetHeapProperties(&readerHeap, nullptr)) &&
              writerHeap.Type == D3D12_HEAP_TYPE_DEFAULT && readerHeap.Type == D3D12_HEAP_TYPE_DEFAULT);
        const UINT ws = firstMip + slice * wd.MipLevels, rr = firstMip + slice * rd.MipLevels;
        CHECK(fx::SeedTextureSubresourceU32(native, w.Get(), ws, writerWord) &&
              fx::SeedTextureSubresourceU32(native, r.Get(), rr, readerWord) &&
              fx::VerifyTextureSubresourceU32(native, w.Get(), ws, writerWord, "writer control") &&
              fx::VerifyTextureSubresourceU32(native, r.Get(), rr, readerWord, "reader control") && noErrors());
        if (compatible) {
            // Visible LOD 2 is resource mip 3, on the same slice of each allocation.
            CHECK(fx::SeedTextureSubresourceU32(native, w.Get(), ws + 2u, writerLastWord) &&
                  fx::SeedTextureSubresourceU32(native, r.Get(), rr + 2u, readerLastWord) &&
                  fx::VerifyTextureSubresourceU32(native, w.Get(), ws + 2u, writerLastWord, "writer last mip") &&
                  fx::VerifyTextureSubresourceU32(native, r.Get(), rr + 2u, readerLastWord, "reader last mip") && noErrors());
        }
        for (UINT requested : {1u, UINT_MAX, 3u}) for (UINT raw : {0u, 1u}) {
            if (!compatible && requested == 3u) continue;
            const bool probeTail = compatible && requested != 1u;
            srv.Texture2DArray = {firstMip, requested, slice, 1u, 0u, 0.0f};
            const UINT srvSlot = 2u * run;
            if (raw) {
                alignas(8) std::array<std::byte, 64> blob{};
                std::memcpy(blob.data(), &srv, sizeof(srv));
                std::memcpy(blob.data() + 0x28u, &va, sizeof(va));
                h.writeSrvX(h.rawDev, &readerDesc, blob.data(), h.VisCpuAt(srvSlot).ptr);
            } else {
                h.createSrv(h.rawDev, reader.Get(), &srv, h.VisCpuAt(srvSlot));
            }
            const auto values = sample(run++, probeTail);
            const Rgb rgb{values[0], values[1], values[2]}, tailRgb{values[8], values[9], values[10]};
            const bool expectNull = !compatible && raw;
            const UINT levels = probeTail ? 3u : 1u;
            std::printf("packed SRV writer=%u reader=%u all=%u raw=%u RGB=%08X/%08X/%08X stamp=%08X levels=%u "
                        "requested=%u tail=%08X/%08X/%08X tail_wh=%08X\n",
                static_cast<unsigned>(wd.MipLevels), static_cast<unsigned>(rd.MipLevels), requested == UINT_MAX ? 1u : 0u,
                raw, rgb[0], rgb[1], rgb[2], values[3], values[4], requested,
                tailRgb[0], tailRgb[1], tailRgb[2], values[11]);
            // The mismatched raw alias has no typed owner; compare only its
            // Load with the explicit NULL, not unspecified NULL dimensions.
            CHECK(rgb == (compatible ? writerRgb : (expectNull ? nullRgb : readerRgb)));
            CHECK(expectNull || (values[4] == levels && values[5] == 64u && values[6] == 64u && values[7] == 1u));
            CHECK(tailRgb == (probeTail ? writerLastRgb : Rgb{}));
            CHECK(values[11] == (probeTail ? ((16u << 16u) | 16u) : 0u));
        }
    }
    CHECK(run == runs);
    return CaseResult::Pass("typed/raw packed alias selection matched independently seeded native controls");
}

// Decomposed from CheckNeutralGrayGpuParity (Subtests 1-4): shared placeholder textures across
// RGBA8/BC1/BC2/BC3/BC4/BC5/BC7 + sRGB, unbounded SM 5.1 bindless lazy CreatePlacedResourceX RT SRV,
// uncommitted MEM_RESERVE streaming textures, and exact committed real pixel / all-black preservation.
static void CheckNeutralGrayPlaceholdersAndBindlessLazyGpu() {
    pc_compat::test_fixtures::ScopedVirtualAlloc reservePlacedPtr;
    pc_compat::test_fixtures::ScopedVirtualAlloc reserveStreamPtr;
    pc_compat::test_fixtures::ScopedVirtualAlloc commitPtr;
    CHECK(reservePlacedPtr.Allocate(256u * 1024u, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(reserveStreamPtr.Allocate(256u * 1024u, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(commitPtr.Allocate(131072u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));

    UINT64 unmappedFreeVa = 0ull;
    for (UINT64 probe = 0x0000500000000000ull; probe < 0x0000600000000000ull; probe += 0x1000000ull) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(probe)), &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.State == MEM_FREE && mbi.RegionSize >= 1024u * 1024u) {
            unmappedFreeVa = probe;
            break;
        }
    }
    CHECK(unmappedFreeVa != 0ull);
    {
        auto* p = commitPtr.Bytes();
        for (size_t i = 0u; i < 65536u; i += 4u) {
            p[i + 0u] = 0xE0u;
            p[i + 1u] = 0x20u;
            p[i + 2u] = 0x40u;
            p[i + 3u] = 0xFFu;
        }
        std::memset(p + 65536u, 0, 65536u);
    }

    NeutralGraySampleEnv env;
    env.Initialize(/*withBindless=*/true);

    // 1) Shared placeholder textures (unmapped MEM_FREE address) across RGBA8/BC1/BC2/BC3/BC4/BC5/BC7.
    struct ColorPhCase { DXGI_FORMAT fmt; const char* name; };
    const ColorPhCase colorPhFmts[] = {
        {DXGI_FORMAT_R8G8B8A8_UNORM, "placeholder_RGBA8"},
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "placeholder_RGBA8_SRGB"},
        {DXGI_FORMAT_BC1_UNORM, "placeholder_BC1"},
        {DXGI_FORMAT_BC1_UNORM_SRGB, "placeholder_BC1_SRGB"},
        {DXGI_FORMAT_BC2_UNORM, "placeholder_BC2"},
        {DXGI_FORMAT_BC2_UNORM_SRGB, "placeholder_BC2_SRGB"},
        {DXGI_FORMAT_BC3_UNORM, "placeholder_BC3"},
        {DXGI_FORMAT_BC3_UNORM_SRGB, "placeholder_BC3_SRGB"},
        {DXGI_FORMAT_BC7_UNORM, "placeholder_BC7"},
        {DXGI_FORMAT_BC7_UNORM_SRGB, "placeholder_BC7_SRGB"},
    };
    for (const auto& tc : colorPhFmts) {
        const UINT slot = env.nextSlot++;
        env.WriteRawTex2dSrv(slot, tc.fmt, 256u, 256u, 1u, unmappedFreeVa);
        uint32_t vals[7]{};
        env.RunSample(slot, vals);
        const uint32_t expA =
            (tc.fmt == DXGI_FORMAT_BC1_UNORM || tc.fmt == DXGI_FORMAT_BC1_UNORM_SRGB) ? 255u : 0u;
        NeutralGraySampleEnv::AssertNeutralGrayRgb(tc.name, vals, expA);
    }
    {
        const UINT bc4Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(bc4Slot, DXGI_FORMAT_BC4_UNORM, 256u, 256u, 1u, unmappedFreeVa);
        uint32_t vals[7]{};
        env.RunSample(bc4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[placeholder_BC4]: r=%u\n", vals[0]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);

        const UINT bc5Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(bc5Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 1u, unmappedFreeVa);
        env.RunSample(bc5Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[placeholder_BC5]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);
        CHECK(vals[1] >= 126u && vals[1] <= 130u);
    }

    // 2) Lazy unmaterialized CreatePlacedResourceX Texture2D SRV sampled via unbounded SM 5.1 bindless table.
    {
        const D3D12_RESOURCE_DESC placedDesc = pc_compat::test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        Microsoft::WRL::ComPtr<ID3D12Resource> placedTex;
        CHECK(SUCCEEDED(env.h.createPlacedX(
            env.h.rawDev, static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reservePlacedPtr.Address()),
            &placedDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(placedTex.GetAddressOf()))) && placedTex);
        D3D12_SHADER_RESOURCE_VIEW_DESC placedSrv{};
        placedSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        placedSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        placedSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        placedSrv.Texture2D = {0u, 1u, 0u, 0.0f};
        constexpr UINT kBindlessLazySlot = 700u;
        env.h.createSrv(env.h.rawDev, placedTex.Get(), &placedSrv, env.h.VisCpuAt(kBindlessLazySlot));

        auto* visHeapArg = env.h.VisHeapArg();
        env.h.ResetRecording();
        env.h.clSetHeaps(env.h.rawList, 1u, &visHeapArg);
        env.h.clSetRoot(env.h.rawList, env.bindlessRootSig.Get());
        env.h.clSetPso(env.h.rawList, env.bindlessPso.Get());
        env.h.clSetTable(env.h.rawList, 0u, env.h.VisGpuAt(1u));
        env.h.clSetTable(env.h.rawList, 1u, env.h.VisGpuAt(0u));
        env.h.clDispatch(env.h.rawList, 1u, 1u, 1u);
        env.h.clBarrier(env.h.rawList, 1u, &env.uavBarrier);
        env.h.clCopyBuf(env.h.rawList, env.rbBuf.Get(), 0ull, env.outBuf.Get(), 0ull, env.kOutBytes);
        env.h.CloseExecuteAndWait();
        uint32_t vals[7]{};
        CHECK(SUCCEEDED(pc_compat::test_fixtures::ReadbackBufferBytes(
            env.rbBuf.Get(), 0ull, vals, sizeof(uint32_t) * 7u)));
        NeutralGraySampleEnv::AssertNeutralGrayRgb("lazy_placed_ResolveNeutralDeferredTex", vals);
    }

    // 3) Uncommitted MEM_RESERVE streaming textures (Reserved BC7 + non-Reserved RGBA8).
    {
        const UINT bc7StreamSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(bc7StreamSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 9u, reserveStreamPtr.Address());
        uint32_t vals[7]{};
        env.RunSample(bc7StreamSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_reserve_BC7_reserved", vals);

        const UINT rgbaStreamSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(rgbaStreamSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u,
                             reserveStreamPtr.Address() + 131072ull);
        env.RunSample(rgbaStreamSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_reserve_RGBA8_committed", vals);
    }

    // 4) Committed real pixels and genuine committed all-black non-streaming masks stay exact.
    {
        const UINT realSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(realSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u, commitPtr.Address());
        uint32_t vals[7]{};
        env.RunSample(realSlot, vals);
        CHECK(vals[0] == 0xE0u && vals[1] == 0x20u && vals[2] == 0x40u && vals[3] == 0xFFu);

        const UINT blackSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(blackSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u, commitPtr.Address() + 65536ull);
        env.RunSample(blackSlot, vals);
        CHECK(vals[0] == 0u && vals[1] == 0u && vals[2] == 0u && vals[3] == 0u);
    }

    env.Teardown();
    std::puts("PASS: real-GPU neutral gray placeholders, bindless lazy placed RT, MEM_RESERVE & exact committed pixels verified");
}

// Decomposed from CheckNeutralGrayGpuParity (Subtests 5-8): committed all-zero streaming/BC/RG8/RG16
// textures, partial-zero BC1 MinLOD clamping to solid-red tail, placed non-RT/DS zero textures, and
// 8-format back-to-back async neutral-gray burst ordering.
static void CheckNeutralGrayCommittedZeroAndAsyncBurstGpu() {
    pc_compat::test_fixtures::ScopedVirtualAlloc commitZeroStreamPtr;
    CHECK(commitZeroStreamPtr.Allocate(4096u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));

    const D3D12_RESOURCE_DESC partialBc1Desc = pc_compat::test_fixtures::Texture2DDesc(
        512ull, 512u, DXGI_FORMAT_BC1_UNORM, 10u, 1u,
        D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    pc_compat::ScarlettTextureLayout partialBc1Layout{};
    CHECK(pc_compat::ComputeScarlettTextureLayout(partialBc1Desc, partialBc1Layout) == S_OK);
    CHECK(partialBc1Layout.firstTailMip > 0u && partialBc1Layout.firstTailMip < partialBc1Layout.mipLevels);
    CHECK(partialBc1Layout.MinResidentBytes() > 0u && partialBc1Layout.MinResidentBytes() < partialBc1Layout.totalSizeBytes);
    for (UINT m = 0u; m < partialBc1Layout.firstTailMip; ++m) {
        CHECK(partialBc1Layout.mips[m].offsetBytes >= partialBc1Layout.MinResidentBytes());
    }
    const size_t partialAllocBytes = (partialBc1Layout.totalSizeBytes + 65535u) & ~size_t{65535u};
    pc_compat::test_fixtures::ScopedVirtualAlloc partialCommitPtr;
    CHECK(partialCommitPtr.Allocate(partialAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    {
        static constexpr uint8_t kBc1Red[8u] = {0x00u, 0xF8u, 0x00u, 0xF0u, 0x00u, 0x00u, 0x00u, 0x00u};
        auto* dst = partialCommitPtr.Bytes();
        for (size_t off = 0u; off + 8u <= partialBc1Layout.MinResidentBytes(); off += 8u) {
            std::memcpy(dst + off, kBc1Red, 8u);
        }
    }

    NeutralGraySampleEnv env;
    env.Initialize(false);

    // 5) Committed all-zero streaming/BC textures seed neutral gray.
    {
        uint32_t vals[7]{};
        const UINT64 zBase = commitZeroStreamPtr.Address();

        const UINT commitZeroBc7MipsSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroBc7MipsSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 9u, zBase);
        env.RunSample(commitZeroBc7MipsSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC7_reserved", vals);

        const UINT commitZeroBc5TypelessSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroBc5TypelessSlot, DXGI_FORMAT_BC5_TYPELESS, 256u, 256u, 9u,
                             zBase + 262144ull, DXGI_FORMAT_BC5_UNORM);
        env.RunSample(commitZeroBc5TypelessSlot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[mem_commit_zero_BC5_TYPELESS]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);
        CHECK(vals[1] >= 126u && vals[1] <= 130u);

        const UINT commitZeroBc7SingleSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroBc7SingleSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 1u, zBase + 524288ull);
        env.RunSample(commitZeroBc7SingleSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC7_1mip", vals);

        const UINT commitZeroRg8SmallSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroRg8SmallSlot, DXGI_FORMAT_R8G8_UNORM, 32u, 32u, 1u, zBase + 655360ull);
        env.RunSample(commitZeroRg8SmallSlot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[mem_commit_zero_RG8_small]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);
        CHECK(vals[1] >= 126u && vals[1] <= 130u);

        const UINT commitZeroBc1SmallSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroBc1SmallSlot, DXGI_FORMAT_BC1_UNORM, 32u, 32u, 1u, zBase + 720896ull);
        env.RunSample(commitZeroBc1SmallSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC1_small_1mip", vals, 255u);

        const UINT commitZeroRg16SmallSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(commitZeroRg16SmallSlot, DXGI_FORMAT_R16G16_UNORM, 32u, 32u, 1u, zBase + 753664ull);
        env.RunSample(commitZeroRg16SmallSlot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[mem_commit_zero_RG16_small]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);
        CHECK(vals[1] >= 126u && vals[1] <= 130u);
    }

    // 6) Committed partial-zero multi-mip BC1 clamps MinLOD to resident solid-red mip tail.
    {
        uint32_t vals[7]{};
        const UINT partialSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(partialSlot, DXGI_FORMAT_BC1_UNORM, 512u, 512u, 10u, partialCommitPtr.Address());
        env.RunSample(partialSlot, vals);
        if (!(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[partial_zero_top_mips_BC1]: rgba=(%u,%u,%u,%u)\n",
                         vals[0], vals[1], vals[2], vals[3]);
        }
        CHECK(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);
    }

    // 7) Placed non-RT/DS BC7, BC5_TYPELESS, and BC4_TYPELESS over committed all-zero RAM.
    {
        const D3D12_RESOURCE_DESC placedBc7Desc = pc_compat::test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_BC7_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        Microsoft::WRL::ComPtr<ID3D12Resource> placedBc7;
        CHECK(SUCCEEDED(env.h.createPlacedX(
            env.h.rawDev, commitZeroStreamPtr.Address() + 786432ull,
            &placedBc7Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(placedBc7.GetAddressOf()))) && placedBc7);
        D3D12_SHADER_RESOURCE_VIEW_DESC placedBc7Srv{};
        placedBc7Srv.Format = DXGI_FORMAT_BC7_UNORM;
        placedBc7Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        placedBc7Srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        placedBc7Srv.Texture2D = {0u, 9u, 0u, 0.0f};
        const UINT placedBc7Slot = env.nextSlot++;
        env.h.createSrv(env.h.rawDev, placedBc7.Get(), &placedBc7Srv, env.h.VisCpuAt(placedBc7Slot));
        uint32_t vals[7]{};
        env.RunSample(placedBc7Slot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("placed_commit_zero_BC7", vals);

        D3D12_RESOURCE_DESC placedBc5Desc = placedBc7Desc;
        placedBc5Desc.Format = DXGI_FORMAT_BC5_TYPELESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> placedBc5;
        CHECK(SUCCEEDED(env.h.createPlacedX(
            env.h.rawDev, commitZeroStreamPtr.Address() + 1024ull * 1024ull,
            &placedBc5Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(placedBc5.GetAddressOf()))) && placedBc5);
        D3D12_SHADER_RESOURCE_VIEW_DESC placedBc5Srv = placedBc7Srv;
        placedBc5Srv.Format = DXGI_FORMAT_BC5_UNORM;
        const UINT placedBc5Slot = env.nextSlot++;
        env.h.createSrv(env.h.rawDev, placedBc5.Get(), &placedBc5Srv, env.h.VisCpuAt(placedBc5Slot));
        env.RunSample(placedBc5Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[placed_commit_zero_BC5_TYPELESS]: rg=(%u,%u)\n",
                         vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);

        D3D12_RESOURCE_DESC placedBc4Desc = placedBc7Desc;
        placedBc4Desc.Format = DXGI_FORMAT_BC4_TYPELESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> placedBc4;
        CHECK(SUCCEEDED(env.h.createPlacedX(
            env.h.rawDev, commitZeroStreamPtr.Address() + 1280ull * 1024ull,
            &placedBc4Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(placedBc4.GetAddressOf()))) && placedBc4);
        D3D12_SHADER_RESOURCE_VIEW_DESC placedBc4Srv = placedBc7Srv;
        placedBc4Srv.Format = DXGI_FORMAT_BC4_UNORM;
        const UINT placedBc4Slot = env.nextSlot++;
        env.h.createSrv(env.h.rawDev, placedBc4.Get(), &placedBc4Srv, env.h.VisCpuAt(placedBc4Slot));
        env.RunSample(placedBc4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[placed_commit_zero_BC4_TYPELESS]: r=%u\n", vals[0]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u);
    }

    // 8) Multi-pattern async neutral-gray burst: 8 distinct-format placed textures back-to-back.
    {
        struct AsyncBurstCase {
            DXGI_FORMAT resFmt;
            DXGI_FORMAT srvFmt;
            UINT channels;
            const char* label;
        };
        const AsyncBurstCase burstCases[] = {
            {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, 4u, "async_burst_BC7_0"},
            {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, 2u, "async_burst_BC5_TYPELESS"},
            {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, 1u, "async_burst_BC4_TYPELESS"},
            {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, 4u, "async_burst_BC1"},
            {DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, 2u, "async_burst_RG8"},
            {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, "async_burst_RGBA8"},
            {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, 4u, "async_burst_BC3"},
            {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, 4u, "async_burst_BC7_TYPELESS"},
        };
        constexpr size_t kBurstCount = sizeof(burstCases) / sizeof(burstCases[0]);
        Microsoft::WRL::ComPtr<ID3D12Resource> burstRes[kBurstCount];
        UINT burstSlots[kBurstCount]{};
        for (size_t i = 0u; i < kBurstCount; ++i) {
            const D3D12_RESOURCE_DESC bd = pc_compat::test_fixtures::Texture2DDesc(
                64ull, 64u, burstCases[i].resFmt, 7u, 1u,
                D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
            const UINT64 va = commitZeroStreamPtr.Address() +
                (1536ull + static_cast<UINT64>(i) * 256ull) * 1024ull;
            CHECK(SUCCEEDED(env.h.createPlacedX(
                env.h.rawDev, va, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(burstRes[i].GetAddressOf()))) && burstRes[i]);
            D3D12_SHADER_RESOURCE_VIEW_DESC bsrv{};
            bsrv.Format = burstCases[i].srvFmt;
            bsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            bsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            bsrv.Texture2D = {0u, 7u, 0u, 0.0f};
            burstSlots[i] = env.nextSlot++;
            env.h.createSrv(env.h.rawDev, burstRes[i].Get(), &bsrv, env.h.VisCpuAt(burstSlots[i]));
        }
        for (size_t i = 0u; i < kBurstCount; ++i) {
            uint32_t vals[7]{};
            env.RunSample(burstSlots[i], vals);
            if (burstCases[i].channels == 4u) {
                const uint32_t expA = (burstCases[i].resFmt == DXGI_FORMAT_BC1_UNORM) ? 255u : 0u;
                NeutralGraySampleEnv::AssertNeutralGrayRgb(burstCases[i].label, vals, expA);
            } else if (burstCases[i].channels == 2u) {
                CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
            } else {
                CHECK(vals[0] >= 126u && vals[0] <= 130u);
            }
        }
    }

    env.Teardown();
    std::puts("PASS: real-GPU committed-zero BC/RG textures, partial-zero BC1 MinLOD & 8-format async burst verified");
}

// Decomposed from CheckNeutralGrayGpuParity (Subtests 9, 10, 11, 12, 13a/Phase 20):
// non-pow2 300x300 BC7 raw+placed zero mip 0, small 128x128 BC7 zero head, BC5 zero coarser tail,
// clamped-to-full BC5 streaming upgrade, and BC5 per-mip packed XOR tail scanning.
static void CheckNeutralGrayPartialMipAndStreamingUpgradeGpu() {
    NeutralGraySampleEnv env;
    env.Initialize(false);
    const auto bc7Red = NeutralGraySampleEnv::MakeBc7Mode6SolidRedBlock();

    // 9) Non-pow2 300x300 9-mip BC7 with all-zero mip 0 and solid-red mips [1..8].
    pc_compat::test_fixtures::ScopedVirtualAlloc npPtr;
    pc_compat::test_fixtures::ScopedVirtualAlloc npPlacedPtr;
    {
        const D3D12_RESOURCE_DESC npDesc = pc_compat::test_fixtures::Texture2DDesc(
            300ull, 300u, DXGI_FORMAT_BC7_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        pc_compat::ScarlettTextureLayout npLayout{};
        CHECK(pc_compat::ComputeScarlettTextureLayout(npDesc, npLayout) == S_OK);
        CHECK(!npLayout.mips[0].inMipTail && npLayout.mips[0].offsetBytes > 0u &&
              npLayout.mips[0].offsetBytes >= npLayout.MinResidentBytes());
        const size_t npAllocBytes = (npLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
        CHECK(npPtr.Allocate(npAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        for (size_t off = 0u; off + 16u <= npLayout.mips[0].offsetBytes; off += 16u) {
            std::memcpy(npPtr.Bytes() + off, bc7Red.data(), 16u);
        }

        const UINT npRawSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(npRawSlot, DXGI_FORMAT_BC7_UNORM, 300u, 300u, 9u, npPtr.Address());
        uint32_t vals[7]{};
        env.RunSample(npRawSlot, vals);
        const bool isRed = (vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);
        const bool isGray = (vals[0] >= 120u && vals[0] <= 136u &&
                             vals[1] >= 120u && vals[1] <= 136u &&
                             vals[2] >= 120u && vals[2] <= 136u);
        if (!isRed && !isGray) {
            std::fprintf(stderr, "NeutralGrayGpuParity[nonpow2_300_BC7_raw]: rgba=(%u,%u,%u,%u)\n",
                         vals[0], vals[1], vals[2], vals[3]);
        }
        CHECK(isRed || isGray);

        CHECK(npPlacedPtr.Allocate(npAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        std::memcpy(npPlacedPtr.Get(), npPtr.Get(), npLayout.mips[0].offsetBytes);
        Microsoft::WRL::ComPtr<ID3D12Resource> npPlaced;
        CHECK(SUCCEEDED(env.h.createPlacedX(
            env.h.rawDev, npPlacedPtr.Address(), &npDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(npPlaced.GetAddressOf()))) && npPlaced);
        D3D12_SHADER_RESOURCE_VIEW_DESC npSrv{};
        npSrv.Format = DXGI_FORMAT_BC7_UNORM;
        npSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        npSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        npSrv.Texture2D = {0u, 9u, 0u, 0.0f};
        const UINT npPlacedSlot = env.nextSlot++;
        env.h.createSrv(env.h.rawDev, npPlaced.Get(), &npSrv, env.h.VisCpuAt(npPlacedSlot));
        env.RunSample(npPlacedSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("nonpow2_300_BC7_placed_mip0", vals);

        D3D12_SHADER_RESOURCE_VIEW_DESC npSrvMip1 = npSrv;
        npSrvMip1.Texture2D = {1u, 8u, 0u, 0.0f};
        const UINT npPlacedMip1Slot = env.nextSlot++;
        env.h.createSrv(env.h.rawDev, npPlaced.Get(), &npSrvMip1, env.h.VisCpuAt(npPlacedMip1Slot));
        env.RunSample(npPlacedMip1Slot, vals);
        CHECK(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);
    }

    // 10) Small (< 128 KiB) multi-mip 128x128 8-mip BC7 with all-zero mip 0 and solid-red mips [1..7].
    pc_compat::test_fixtures::ScopedVirtualAlloc smallPtr;
    {
        const D3D12_RESOURCE_DESC smallDesc = pc_compat::test_fixtures::Texture2DDesc(
            128ull, 128u, DXGI_FORMAT_BC7_UNORM, 8u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        pc_compat::ScarlettTextureLayout smallLayout{};
        CHECK(pc_compat::ComputeScarlettTextureLayout(smallDesc, smallLayout) == S_OK);
        CHECK(smallLayout.totalSizeBytes < 128u * 1024u &&
              !smallLayout.mips[0].inMipTail && smallLayout.mips[0].offsetBytes > 0u);
        const size_t smallAllocBytes = (smallLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
        CHECK(smallPtr.Allocate(smallAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        for (size_t off = 0u; off + 16u <= smallLayout.mips[0].offsetBytes; off += 16u) {
            std::memcpy(smallPtr.Bytes() + off, bc7Red.data(), 16u);
        }

        const UINT smallSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(smallSlot, DXGI_FORMAT_BC7_UNORM, 128u, 128u, 8u, smallPtr.Address());
        uint32_t vals[7]{};
        env.RunSample(smallSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("small_multimip_zero_head_BC7_first", vals);
        env.RunSample(smallSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("small_multimip_zero_head_BC7_recheck", vals);
    }

    // 11) Phase 18: 256x256 9-mip BC5_UNORM with populated mip 0 (RG=255) and zero mips [1..8].
    pc_compat::test_fixtures::ScopedVirtualAlloc bc5TailZeroPtr;
    {
        const D3D12_RESOURCE_DESC bc5Desc = pc_compat::test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_BC5_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        pc_compat::ScarlettTextureLayout bc5Layout{};
        CHECK(pc_compat::ComputeScarlettTextureLayout(bc5Desc, bc5Layout) == S_OK);
        CHECK(!bc5Layout.mips[0].inMipTail && bc5Layout.mips[0].offsetBytes > 0u);
        const size_t bc5AllocBytes = (bc5Layout.totalSizeBytes + 65535u) & ~size_t{65535u};
        CHECK(bc5TailZeroPtr.Allocate(bc5AllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        for (size_t off = bc5Layout.mips[0].offsetBytes; off + 16u <= bc5Layout.totalSizeBytes; off += 16u) {
            std::memcpy(bc5TailZeroPtr.Bytes() + off, NeutralGraySampleEnv::kBc5SolidMaxBlock, 16u);
        }

        const UINT bc5Mip0Slot = env.nextSlot++;
        const UINT bc5Mip4Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(bc5Mip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5TailZeroPtr.Address(), DXGI_FORMAT_UNKNOWN, 0u);
        env.WriteRawTex2dSrv(bc5Mip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5TailZeroPtr.Address(), DXGI_FORMAT_UNKNOWN, 4u);
        uint32_t vals[7]{};
        env.RunSample(bc5Mip0Slot, vals);
        if (!(vals[0] >= 250u && vals[1] >= 250u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_zero_tail_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 250u && vals[1] >= 250u);

        env.RunSample(bc5Mip4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_zero_tail_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
    }

    // 12) Phase 19: Clamped-to-full streaming upgrade (TryUpgradeClampedTexture) on BC5_UNORM.
    pc_compat::test_fixtures::ScopedVirtualAlloc bc5UpgradeZeroTailPtr;
    {
        const D3D12_RESOURCE_DESC upDesc = pc_compat::test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_BC5_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        pc_compat::ScarlettTextureLayout upLayout{};
        CHECK(pc_compat::ComputeScarlettTextureLayout(upDesc, upLayout) == S_OK);
        CHECK(!upLayout.mips[0].inMipTail && upLayout.mips[0].offsetBytes > 0u);
        const size_t upAllocBytes = (upLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
        const size_t tailCommitBytes = (upLayout.MinResidentBytes() + 65535u) & ~size_t{65535u};
        CHECK(tailCommitBytes > 0u && tailCommitBytes < upAllocBytes);
        CHECK(bc5UpgradeZeroTailPtr.Allocate(upAllocBytes, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(::VirtualAlloc(bc5UpgradeZeroTailPtr.Get(), tailCommitBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);

        const UINT upInitMip4Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(upInitMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5UpgradeZeroTailPtr.Address(), DXGI_FORMAT_UNKNOWN, 4u);
        uint32_t vals[7]{};
        env.RunSample(upInitMip4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_upgrade_init_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);

        auto* upBase = bc5UpgradeZeroTailPtr.Bytes();
        CHECK(::VirtualAlloc(upBase + tailCommitBytes, upAllocBytes - tailCommitBytes,
                             MEM_COMMIT, PAGE_READWRITE) != nullptr);
        for (size_t off = upLayout.mips[0].offsetBytes; off + 16u <= upLayout.totalSizeBytes; off += 16u) {
            std::memcpy(upBase + off, NeutralGraySampleEnv::kBc5SolidMaxBlock, 16u);
        }

        const UINT upPostMip0Slot = env.nextSlot++;
        const UINT upPostMip4Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(upPostMip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5UpgradeZeroTailPtr.Address(), DXGI_FORMAT_UNKNOWN, 0u);
        env.WriteRawTex2dSrv(upPostMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5UpgradeZeroTailPtr.Address(), DXGI_FORMAT_UNKNOWN, 4u);
        env.RunSample(upPostMip0Slot, vals);
        if (!(vals[0] >= 250u && vals[1] >= 250u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_upgrade_post_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 250u && vals[1] >= 250u);

        env.RunSample(upPostMip4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_upgrade_post_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
    }

    // 13) Phase 20: Per-mip packed XOR tail scanning with populated mip 0 + mip 8 and zero mip 4.
    pc_compat::test_fixtures::ScopedVirtualAlloc bc5PartialTailMipPtr;
    {
        constexpr auto xorLayout = static_cast<D3D12_TEXTURE_LAYOUT>(
            pc_compat::srv_backing::kExplicitSwizzleFlag | XG_SWIZZLE_MODE_64KB_S_X);
        const D3D12_RESOURCE_DESC ptDesc = pc_compat::test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_BC5_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, xorLayout);
        pc_compat::ScarlettTextureLayout ptLayout{};
        CHECK(pc_compat::ComputeScarlettTextureLayout(ptDesc, ptLayout) == S_OK);
        CHECK(ptLayout.xorEquation && ptLayout.firstTailMip <= 4u && ptLayout.mipLevels == 9u);
        const size_t ptAllocBytes = (ptLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
        CHECK(bc5PartialTailMipPtr.Allocate(ptAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));

        auto* ptBase = bc5PartialTailMipPtr.StdBytes();
        for (size_t off = ptLayout.mips[0].offsetBytes; off + 16u <= ptLayout.totalSizeBytes; off += 16u) {
            std::memcpy(ptBase + off, NeutralGraySampleEnv::kBc5SolidMaxBlock, 16u);
        }
        std::byte mip8Linear[16u]{};
        std::memcpy(mip8Linear, NeutralGraySampleEnv::kBc5SolidMaxBlock, 16u);
        CHECK(pc_compat::uma_upload_detail::TransferSubresource<true>(
            ptLayout, 8u, ptBase + ptLayout.mips[8].offsetBytes,
            ptLayout.SubresourceBytes(ptLayout.mips[8]),
            mip8Linear, sizeof(mip8Linear), 16u, 1u, 1u, 16u, false, 0u,
            pc_compat::uma_upload_detail::SubresourceSource::Physical));

        const UINT ptMip0Slot = env.nextSlot++;
        const UINT ptMip4Slot = env.nextSlot++;
        const UINT ptMip8Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(ptMip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5PartialTailMipPtr.Address(), DXGI_FORMAT_UNKNOWN, 0u, 0u, xorLayout);
        env.WriteRawTex2dSrv(ptMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5PartialTailMipPtr.Address(), DXGI_FORMAT_UNKNOWN, 4u, 0u, xorLayout);
        env.WriteRawTex2dSrv(ptMip8Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             bc5PartialTailMipPtr.Address(), DXGI_FORMAT_UNKNOWN, 8u, 1u, xorLayout);
        uint32_t vals[7]{};
        env.RunSample(ptMip0Slot, vals);
        if (!(vals[0] >= 250u && vals[1] >= 250u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_partial_tail_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 250u && vals[1] >= 250u);

        env.RunSample(ptMip4Slot, vals);
        if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[bc5_partial_tail_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
        }
        CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
        env.RunSample(ptMip8Slot, vals);
        CHECK(vals[0] >= 250u && vals[1] >= 250u);
    }

    env.Teardown();
    std::puts("PASS: real-GPU non-pow2/small zero-head BC7, BC5 zero-tail, streaming upgrade & partial XOR tail verified");
}

// Decomposed from CheckNeutralGrayGpuParity (Subtests 13b/Phase 21 & 14/Phase 22/24):
// _UNORM_SRGB neutral mid-gray parity across Reserved REUSE_SINGLE_TILE & typeless streaming,
// plus placed 1/2-channel typeless chroma/luma textures and deferred real non-zero RG8_TYPELESS pixels.
static void CheckNeutralGraySrgbAndTypelessChromaGpu() {
    pc_compat::test_fixtures::ScopedVirtualAlloc reserveSrgbStreamPtr;
    pc_compat::test_fixtures::ScopedVirtualAlloc commitZeroStreamPtr;
    pc_compat::test_fixtures::ScopedVirtualAlloc typelessChromaZeroPtr;
    CHECK(reserveSrgbStreamPtr.Allocate(256u * 1024u, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(commitZeroStreamPtr.Allocate(4096u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(typelessChromaZeroPtr.Allocate(768u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));

    NeutralGraySampleEnv env;
    env.Initialize(false);

    // 13b) Phase 21: _UNORM_SRGB neutral mid-gray parity across Reserved & committed-zero typeless textures.
    {
        uint32_t vals[7]{};
        const UINT64 srgbReserveVa = reserveSrgbStreamPtr.Address();
        const UINT srgbResTailSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbResTailSlot, DXGI_FORMAT_BC7_UNORM_SRGB, 256u, 256u, 9u, srgbReserveVa);
        env.RunSample(srgbResTailSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_reserve_BC7_SRGB_reserved_tail", vals);

        const UINT srgbResTopSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbResTopSlot, DXGI_FORMAT_BC7_UNORM_SRGB, 256u, 256u, 9u, srgbReserveVa,
                             DXGI_FORMAT_BC7_UNORM_SRGB, 0u, 1u);
        env.RunSample(srgbResTopSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_reserve_BC7_SRGB_reserved_top", vals);

        const UINT64 zSrgbBase = commitZeroStreamPtr.Address() + 1048576ull;
        const UINT srgbZeroBc7Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbZeroBc7Slot, DXGI_FORMAT_BC7_TYPELESS, 256u, 256u, 9u,
                             zSrgbBase, DXGI_FORMAT_BC7_UNORM_SRGB);
        env.RunSample(srgbZeroBc7Slot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC7_TYPELESS_SRGB", vals);

        const UINT srgbZeroBc3Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbZeroBc3Slot, DXGI_FORMAT_BC3_UNORM_SRGB, 256u, 256u, 1u,
                             zSrgbBase + 262144ull);
        env.RunSample(srgbZeroBc3Slot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC3_SRGB_1mip", vals);

        const UINT srgbZeroBc1Slot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbZeroBc1Slot, DXGI_FORMAT_BC1_TYPELESS, 256u, 256u, 1u,
                             zSrgbBase + 393216ull, DXGI_FORMAT_BC1_UNORM_SRGB);
        env.RunSample(srgbZeroBc1Slot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_BC1_TYPELESS_SRGB", vals, 255u);

        const UINT srgbZeroRgbaSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(srgbZeroRgbaSlot, DXGI_FORMAT_R8G8B8A8_TYPELESS, 256u, 256u, 9u,
                             commitZeroStreamPtr.Address() + 3584ull * 1024ull,
                             DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        env.RunSample(srgbZeroRgbaSlot, vals);
        NeutralGraySampleEnv::AssertNeutralGrayRgb("mem_commit_zero_RGBA8_TYPELESS_SRGB", vals);
    }

    // 14) Phase 22/24: Placed 1/2-channel typeless chroma/luma zero seed & real non-zero RG8_TYPELESS pixels.
    {
        const UINT64 baseVa = typelessChromaZeroPtr.Address();
        struct PlacedTypelessChromaCase {
            DXGI_FORMAT resFmt;
            DXGI_FORMAT srvFmt;
            UINT channels;
            UINT64 offsetBytes;
            const char* label;
        };
        const PlacedTypelessChromaCase chromaCases[] = {
            {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, 2u, 0ull, "placed_commit_zero_RG8_TYPELESS"},
            {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM, 2u, 131072ull, "placed_commit_zero_RG16_TYPELESS"},
            {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, 1u, 327680ull, "placed_commit_zero_R8_TYPELESS"},
            {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, 1u, 393216ull, "placed_commit_zero_R16_TYPELESS"},
            {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, 2u, 524288ull, "placed_commit_zero_BC5_TYPELESS"},
        };
        for (const auto& tc : chromaCases) {
            const D3D12_RESOURCE_DESC td = pc_compat::test_fixtures::Texture2DDesc(
                64ull, 64u, tc.resFmt, 7u, 1u, D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
            Microsoft::WRL::ComPtr<ID3D12Resource> placedTex;
            CHECK(SUCCEEDED(env.h.createPlacedX(
                env.h.rawDev, baseVa + tc.offsetBytes, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(placedTex.GetAddressOf()))) && placedTex);
            D3D12_SHADER_RESOURCE_VIEW_DESC tsrv{};
            tsrv.Format = tc.srvFmt;
            tsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            tsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            tsrv.Texture2D = {0u, 7u, 0u, 0.0f};
            const UINT slot = env.nextSlot++;
            env.h.createSrv(env.h.rawDev, placedTex.Get(), &tsrv, env.h.VisCpuAt(slot));
            uint32_t vals[7]{};
            env.RunSample(slot, vals);
            const bool ok = (tc.channels == 2u)
                ? (vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)
                : (vals[0] >= 126u && vals[0] <= 130u);
            if (!ok) {
                std::fprintf(stderr, "NeutralGrayGpuParity[%s]: rg=(%u,%u)\n", tc.label, vals[0], vals[1]);
            }
            CHECK(ok);
        }

        auto* const realChromaPtr = typelessChromaZeroPtr.Bytes() + 655360u;
        for (size_t b = 0u; b + 1u < 114688u; b += 2u) {
            realChromaPtr[b] = 0xC0u;
            realChromaPtr[b + 1u] = 0x40u;
        }
        const UINT realChromaSlot = env.nextSlot++;
        env.WriteRawTex2dSrv(realChromaSlot, DXGI_FORMAT_R8G8_TYPELESS, 64u, 64u, 7u,
                             baseVa + 655360ull, DXGI_FORMAT_R8G8_UNORM);
        uint32_t realVals[7]{};
        env.RunSample(realChromaSlot, realVals);
        if (!(realVals[0] >= 190u && realVals[0] <= 194u && realVals[1] >= 62u && realVals[1] <= 66u)) {
            std::fprintf(stderr, "NeutralGrayGpuParity[deferred_real_RG8_TYPELESS]: rg=(%u,%u)\n",
                         realVals[0], realVals[1]);
        }
        CHECK(realVals[0] >= 190u && realVals[0] <= 194u && realVals[1] >= 62u && realVals[1] <= 66u);
    }

    env.Teardown();
    std::puts("PASS: real-GPU sRGB neutral mid-gray & 1/2-channel typeless chroma/luma parity verified");
}

static void CheckPhase14DecodeAndResidencyHelpers() {
    using namespace pc_compat;

    // A normal short SRV on a full chain is different from a view placed
    // with a shorter resource description at the same address.
    {
        const D3D12_RESOURCE_DESC writer{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 128u, 128u, 6u, 4u, DXGI_FORMAT_R32_UINT, {1u, 0u},
            static_cast<D3D12_TEXTURE_LAYOUT>(rdna2::kExplicitSwizzleFlag | XG_SWIZZLE_MODE_4KB_S),
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        auto reader = writer;
        reader.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        reader.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = reader.Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2DArray = {1u, 1u, 3u, 1u, 0u, 0.0f};
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, view));
        auto longerWriter = writer;
        longerWriter.MipLevels = 5u; // Same tail tile and same address for the selected standard mip.
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(longerWriter, reader, view));

        using view_reconcile_detail::BoundPackedAliasAllMipCount;
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, view) == 0u);
        auto allMipsView = view;
        allMipsView.Texture2DArray.MipLevels = UINT_MAX;
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, allMipsView) == 3u);
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, allMipsView));
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(longerWriter, reader, allMipsView));
        auto unboundedSlices = allMipsView;
        for (UINT count : {0u, 4u, UINT_MAX}) {
            unboundedSlices.Texture2DArray.ArraySize = count;
            CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, unboundedSlices) == 0u);
        }
        unboundedSlices.Texture2DArray = {1u, UINT_MAX, 6u, 1u, 0u, 0.0f};
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, unboundedSlices) == 0u);
        CHECK(BoundPackedAliasAllMipCount(reader, reader.MipLevels, allMipsView) == 0u);
        allMipsView.Texture2DArray.MostDetailedMip = 0u;
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, allMipsView) == 4u);
        auto defaultChain = reader;
        defaultChain.MipLevels = 0u; // A 128x128 resource has eight full mips, not one.
        CHECK(BoundPackedAliasAllMipCount(defaultChain, longerWriter.MipLevels, allMipsView) == 0u);
        defaultChain.MipLevels = 1u;
        CHECK(BoundPackedAliasAllMipCount(defaultChain, longerWriter.MipLevels, allMipsView) == 1u);
        allMipsView.Texture2DArray.MostDetailedMip = 4u;
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, allMipsView) == 0u);
        allMipsView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        CHECK(BoundPackedAliasAllMipCount(reader, longerWriter.MipLevels, allMipsView) == 0u);
        auto oneLayer = reader;
        oneLayer.DepthOrArraySize = 1u;
        allMipsView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        allMipsView.Texture2D = {1u, UINT_MAX, 0u, 0.0f};
        CHECK(BoundPackedAliasAllMipCount(oneLayer, longerWriter.MipLevels, allMipsView) == 3u);

        reader.MipLevels = 2u;
        ScarlettTextureLayout writeLayout{}, readLayout{};
        CHECK(ComputeScarlettTextureLayout(writer, writeLayout) == S_OK);
        CHECK(ComputeScarlettTextureLayout(reader, readLayout) == S_OK);
        CHECK(writeLayout.mips[1].offsetBytes + 3u * writeLayout.arrayStrideBytes == 278528u);
        CHECK(readLayout.mips[1].offsetBytes + 3u * readLayout.arrayStrideBytes == 245760u);
        CHECK(srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, view));
        auto implicitWriter = writer;
        auto implicitReader = reader;
        implicitWriter.Layout = implicitReader.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(implicitWriter, reader, view));
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, implicitReader, view));
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(implicitWriter, implicitReader, view));
        implicitWriter.Layout = implicitReader.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(implicitWriter, implicitReader, view));

        view.Texture2DArray.MipLevels = 0u;
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, view));
        view.Texture2DArray.MipLevels = UINT_MAX;
        CHECK(srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, view));
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, reader, unboundedSlices));
        CHECK(!srv_backing::PackedHdrAliasHasDifferentGuestSubresource(writer, implicitReader, view));

        auto oneSliceWriter = writer;
        auto oneSliceReader = reader;
        oneSliceWriter.DepthOrArraySize = oneSliceReader.DepthOrArraySize = 1u;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D = {1u, 1u, 0u, 0.0f};
        CHECK(srv_backing::PackedHdrAliasHasDifferentGuestSubresource(oneSliceWriter, oneSliceReader, view));
        view.Texture2D.MipLevels = UINT_MAX;
        CHECK(srv_backing::PackedHdrAliasHasDifferentGuestSubresource(oneSliceWriter, oneSliceReader, view));
    }

    // Legal typed null descriptors must have the shader's view dimension even
    // when no GPU backing exists. Inspect metadata only, never a mismatched access.
    {
        using namespace descriptor_bridge_detail;
        D3D12_RESOURCE_DESC resource{};
        resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        resource.Width = resource.Height = 16u;
        resource.DepthOrArraySize = 8u;
        resource.MipLevels = 2u;
        resource.SampleDesc.Count = 1u;
        resource.Format = DXGI_FORMAT_R32_UINT;
        resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto volumeSrv = NullTextureSrv(resource, nullptr, resource.Format);
        const auto volumeUav = NullTextureUav(resource, nullptr, resource.Format);
        CHECK(volumeSrv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D && volumeSrv.Format == DXGI_FORMAT_R32_UINT);
        CHECK(volumeUav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D && volumeUav.Format == DXGI_FORMAT_R32_UINT);

        resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        resource.DepthOrArraySize = 6u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC array{};
        array.Format = DXGI_FORMAT_R32_UINT;
        array.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        array.Texture2DArray = {1u, 2u, 3u, 0u};
        const auto arrayUav = NullTextureUav(resource, &array, array.Format);
        const auto arraySrv = NullTextureSrv(resource, nullptr, resource.Format);
        CHECK(arrayUav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY && arrayUav.Texture2DArray.ArraySize == 3u);
        CHECK(arraySrv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && arraySrv.Texture2DArray.ArraySize == 6u);
        D3D12_SHADER_RESOURCE_VIEW_DESC cube{};
        cube.Format = DXGI_FORMAT_R32_UINT;
        cube.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        cube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        cube.TextureCube.MipLevels = 1u;
        CHECK(NullTextureSrv(resource, &cube, cube.Format).ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE);

        resource.DepthOrArraySize = 1u;
        CHECK(NullTextureSrv(resource, nullptr, resource.Format).ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D);
        resource.MipLevels = 1u;
        resource.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        resource.Flags = D3D12_RESOURCE_FLAG_NONE;
        resource.SampleDesc.Count = 4u;
        CHECK(NullTextureSrv(resource, nullptr, resource.Format).ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS);
    }

    // 1) Multi-64 KiB QueryUmaRangeStateFastCached + QueryDirectPhysicalSpanCached safety.
    constexpr size_t kCommitSpan = 256u * 1024u;
    void* const commitMem = ::VirtualAlloc(nullptr, kCommitSpan, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* const reserveMem = ::VirtualAlloc(nullptr, 128u * 1024u, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(commitMem != nullptr && reserveMem != nullptr);
    const UINT64 commitVa = reinterpret_cast<UINT64>(commitMem);
    const UINT64 reserveVa = reinterpret_cast<UINT64>(reserveMem);

    const auto probe192k = srv_backing::QueryUmaRangeStateFastCached(commitVa, 192u * 1024u);
    CHECK(probe192k.readable && probe192k.state == MEM_COMMIT && probe192k.cpuVa == commitVa);
    const auto probeStraddle = srv_backing::QueryUmaRangeStateFastCached(commitVa + 4096ull, 131072u);
    CHECK(probeStraddle.readable && probeStraddle.state == MEM_COMMIT &&
          probeStraddle.cpuVa == commitVa + 4096ull);
    const auto probeRes = srv_backing::QueryUmaRangeStateFastCached(reserveVa, 128u * 1024u);
    // Verify Phase 18 HasAnyZeroOrUnreadableMipOrSlice detects zero array slices and zero mip tails.
    {
        D3D12_RESOURCE_DESC arrDesc{};
        arrDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        arrDesc.Width = 128ull;
        arrDesc.Height = 128u;
        arrDesc.DepthOrArraySize = 4u;
        arrDesc.MipLevels = 8u;
        arrDesc.Format = DXGI_FORMAT_BC7_UNORM;
        arrDesc.SampleDesc = {1u, 0u};
        arrDesc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(
            srv_backing::kExplicitSwizzleFlag | XG_SWIZZLE_MODE_64KB_S_X);
        ScarlettTextureLayout arrLay{};
        CHECK(ComputeScarlettTextureLayout(arrDesc, arrLay) == S_OK && arrLay.slices == 4u && arrLay.xorEquation);
        const size_t arrBytes = (arrLay.totalSizeBytes + 65535u) & ~size_t{65535u};
        void* const arrMem = ::VirtualAlloc(nullptr, arrBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(arrMem != nullptr);
        const UINT64 arrVa = reinterpret_cast<UINT64>(arrMem);
        // Only slice 0 populated -> slice 1..3 zero -> must return true.
        std::memset(arrMem, 0x55, arrLay.arrayStrideBytes);
        CHECK(srv_backing::HasAnyZeroOrUnreadableMipOrSlice(arrLay, arrVa, 0u, arrLay.mipLevels));
        // All 4 slices populated -> must return false.
        std::memset(arrMem, 0x55, arrLay.totalSizeBytes);
        CHECK(!srv_backing::HasAnyZeroOrUnreadableMipOrSlice(arrLay, arrVa, 0u, arrLay.mipLevels));
        // Zero ONLY slice 2's packed mip tail -> must return true.
        const size_t s2TailOff = 2u * arrLay.arrayStrideBytes + arrLay.mips[arrLay.firstTailMip].offsetBytes;
        const size_t tailLen = arrLay.MinResidentBytes() ? arrLay.MinResidentBytes() : arrLay.SubresourceBytes(arrLay.mips[arrLay.firstTailMip]);
        std::memset(static_cast<uint8_t*>(arrMem) + s2TailOff, 0, tailLen);
        CHECK(srv_backing::HasAnyZeroOrUnreadableMipOrSlice(arrLay, arrVa, 0u, arrLay.mipLevels));
        // Phase 20: populate ONLY the coarsest mip (1x1) inside slice 2's shared packed tail;
        // finer mips inside that same 64 KiB packed tail are still all-zero -> must STILL return true!
        const UINT coarsestMip = arrLay.mipLevels - 1u;
        std::byte oneBlock[16u]{};
        std::memset(oneBlock, 0xAA, sizeof(oneBlock));
        const auto writeCoarsest = [&]() {
            return uma_upload_detail::TransferSubresource<true>(
                arrLay, coarsestMip,
                static_cast<std::byte*>(arrMem) + s2TailOff,
                arrLay.SubresourceBytes(arrLay.mips[coarsestMip]),
                oneBlock, sizeof(oneBlock), 16u, 1u, 1u, 16u, false, 2u);
        };
        CHECK(writeCoarsest());
        CHECK(srv_backing::ScanPackedTailMipHasNonZeroBytesSeh(arrLay, 2u, coarsestMip, arrVa));
        CHECK(!srv_backing::ScanPackedTailMipHasNonZeroBytesSeh(arrLay, 2u, arrLay.firstTailMip, arrVa));
        CHECK(srv_backing::HasAnyZeroOrUnreadableMipOrSlice(arrLay, arrVa, 0u, arrLay.mipLevels));

        // Leave only one packed mip populated. A shared physical tail cannot
        // promote zero siblings, even after the guest bytes were snapshotted.
        std::memset(arrMem, 0, arrLay.totalSizeBytes);
        CHECK(writeCoarsest());
        CHECK(!srv_backing::HasNonZeroBytesInMipRange(arrLay, arrVa, arrLay.firstTailMip, coarsestMip));
        UINT first = UINT_MAX;
        CHECK(srv_backing::FindFirstNonZeroCommittedBaseMip(
            arrLay, arrDesc.Dimension, arrDesc.Width, arrDesc.Height, true, arrVa, 0u,
            first, nullptr, /*alignBaseMipForClamp=*/false) && first == coarsestMip);
        CHECK(srv_backing::FindFirstNonZeroCommittedBaseMip(
            arrLay, arrDesc.Dimension, arrDesc.Width, arrDesc.Height, true, arrVa, 0u, first) &&
            first == arrLay.firstTailMip);
        std::vector<std::byte> tailSnapshot;
        bool anyNonZero = false;
        CHECK(srv_backing::ReadResidentMipsIntoBuffer(
            arrLay, arrVa, arrLay.firstTailMip, tailSnapshot, anyNonZero, &first) &&
            anyNonZero && first == coarsestMip);
        DWORD oldProtect = 0u;
        CHECK(::VirtualProtect(static_cast<std::byte*>(arrMem) + s2TailOff, tailLen,
                               PAGE_NOACCESS, &oldProtect) != FALSE);
        bool exact = true;
        CHECK(!srv_backing::ScanPackedTailMipHasNonZeroBytesSeh(arrLay, 2u, coarsestMip, arrVa, &exact) && !exact);
        CHECK(::VirtualFree(arrMem, 0u, MEM_RELEASE) != FALSE);
    }
    CHECK(!probeRes.readable);
    const auto physSpan = srv_backing::QueryDirectPhysicalSpanCached(commitVa, 4096u);
    CHECK(!physSpan.Valid());

    CHECK(::VirtualFree(commitMem, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(reserveMem, 0u, MEM_RELEASE) != FALSE);

    // 1b) Phase 19: QueryUmaRangeStateFastCached > 512 KiB (2 MiB) non-XMem TLS cache hit
    //     and partially-committed MEM_COMMIT + MEM_RESERVE boundary reporting.
    {
        constexpr size_t kLargeCommit = 2u * 1024u * 1024u;
        void* const bigMem = ::VirtualAlloc(nullptr, kLargeCommit, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(bigMem != nullptr);
        const UINT64 bigVa = reinterpret_cast<UINT64>(bigMem);
        const auto p1 = uma_upload::QueryUmaRangeStateZeroExcept(bigVa, kLargeCommit);
        const auto p2 = srv_backing::QueryUmaRangeStateFastCached(bigVa + 65536ull, kLargeCommit - 65536u);
        CHECK(p1.readable && p1.state == MEM_COMMIT && p1.cpuVa == bigVa);
        CHECK(p2.readable && p2.state == MEM_COMMIT && p2.cpuVa == bigVa + 65536ull);

        // A range warmed by the guarded-copy path is shared with the SRV
        // probe. The SRV probe must still reject a new protection boundary
        // and invalidate the interval for the next guarded-copy probe.
        auto* const protectedPage = static_cast<std::byte*>(bigMem) + 65536u;
        DWORD oldProtect = 0u;
        CHECK(::VirtualProtect(protectedPage, 4096u, PAGE_NOACCESS, &oldProtect));
        const auto inaccessible = srv_backing::QueryUmaRangeStateFastCached(bigVa, kLargeCommit);
        CHECK(inaccessible.state == MEM_COMMIT && !inaccessible.readable);
        const auto afterInvalidation = uma_upload::QueryUmaRangeStateZeroExcept(bigVa, kLargeCommit);
        CHECK(afterInvalidation.state == MEM_COMMIT && !afterInvalidation.readable);
        DWORD ignoredProtect = 0u;
        CHECK(::VirtualProtect(protectedPage, 4096u, oldProtect, &ignoredProtect));

        void* const partMem = ::VirtualAlloc(nullptr, 128u * 1024u, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(partMem != nullptr);
        CHECK(::VirtualAlloc(partMem, 64u * 1024u, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        const UINT64 partVa = reinterpret_cast<UINT64>(partMem);
        const auto pHalf = srv_backing::QueryUmaRangeStateFastCached(partVa, 64u * 1024u);
        const auto pFull = srv_backing::QueryUmaRangeStateFastCached(partVa, 128u * 1024u);
        CHECK(pHalf.readable && pHalf.state == MEM_COMMIT && pHalf.cpuVa == partVa);
        CHECK(!pFull.readable && pFull.state == MEM_COMMIT);
        CHECK(::VirtualFree(partMem, 0u, MEM_RELEASE) != FALSE);
        CHECK(::VirtualFree(bigMem, 0u, MEM_RELEASE) != FALSE);
    }

    // 2) ReadResidentMipsIntoBuffer reports exact firstNonZeroMip so zero-padded top mips
    //    never overwrite neutral-gray-seeded top mips during partial streaming uploads.
    //    512x512 10-mip BC7 has mip 0 (256 KiB) and mip 1 (64 KiB) outside the mip tail
    //    and firstTailMip == 2 (128x128 = 16 KiB packed tail).
    D3D12_RESOURCE_DESC bc7Desc{};
    bc7Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    bc7Desc.Width = 512ull;
    bc7Desc.Height = 512u;
    bc7Desc.DepthOrArraySize = 1u;
    bc7Desc.MipLevels = 10u;
    bc7Desc.Format = DXGI_FORMAT_BC7_UNORM;
    bc7Desc.SampleDesc = {1u, 0u};
    bc7Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ScarlettTextureLayout bc7Lay{};
    CHECK(ComputeScarlettTextureLayout(bc7Desc, bc7Lay) == S_OK);
    CHECK(bc7Lay.firstTailMip > 1u && bc7Lay.firstTailMip < bc7Lay.mipLevels);

    const size_t allocBytes = (bc7Lay.totalSizeBytes + 65535u) & ~size_t{65535u};
    void* const texMem = ::VirtualAlloc(nullptr, allocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(texMem != nullptr);
    auto* bytes = static_cast<uint8_t*>(texMem);

    // Populate ONLY packed mip tail [0 .. MinResidentBytes): firstNonZeroMip must equal firstTailMip.
    std::memset(bytes, 0x5Au, bc7Lay.MinResidentBytes());
    std::vector<std::byte> residentBuf;
    bool anyNonZero = false;
    UINT firstNonZeroMip = UINT_MAX;
    CHECK(srv_backing::ReadResidentMipsIntoBuffer(
        bc7Lay, reinterpret_cast<UINT64>(texMem), 0u, residentBuf, anyNonZero, &firstNonZeroMip));
    CHECK(anyNonZero && firstNonZeroMip == bc7Lay.firstTailMip);

    // Also populate mip 1 (leaving mip 0 all-zero): firstNonZeroMip must drop to 1.
    const auto& m1 = bc7Lay.mips[1];
    CHECK(!m1.inMipTail && m1.offsetBytes + bc7Lay.SubresourceBytes(m1) <= bc7Lay.totalSizeBytes);
    std::memset(bytes + m1.offsetBytes, 0xA5u, bc7Lay.SubresourceBytes(m1));
    firstNonZeroMip = UINT_MAX;
    CHECK(srv_backing::ReadResidentMipsIntoBuffer(
        bc7Lay, reinterpret_cast<UINT64>(texMem), 0u, residentBuf, anyNonZero, &firstNonZeroMip));
    CHECK(anyNonZero && firstNonZeroMip == 1u);

    CHECK(::VirtualFree(texMem, 0u, MEM_RELEASE) != FALSE);
    std::puts("PASS: multi-64KiB cached UMA range probes and ReadResidentMipsIntoBuffer exact firstNonZeroMip");
}

static void CheckLayoutArrayLinearAndXor() {
    using namespace pc_compat;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 257;
    desc.Height = 129;
    desc.DepthOrArraySize = 4;
    desc.MipLevels = 3;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1, 0};
    for (UINT mode : {0u, 1u, 2u, 5u, 6u, 9u, 10u,17u,18u,21u,22u,24u,25u,26u,27u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        ScarlettTextureLayout full{}, single{}, clamped{};
        CHECK(ComputeScarlettTextureLayout(desc, full) == S_OK);
        auto one = desc;
        one.DepthOrArraySize = 1;
        CHECK(ComputeScarlettTextureLayout(one, single) == S_OK);
        CHECK(full.slices == 4u && full.totalSizeBytes == 4u * single.totalSizeBytes);
        CHECK(full.arrayStrideBytes == single.arrayStrideBytes);
        CHECK(full.Mip0Bytes() == single.Mip0Bytes());
        CHECK(full.MinResidentBytes() == single.MinResidentBytes());
        for (UINT m = 0; m < full.mipLevels; ++m) {
            const auto& a = full.mips[m];
            const auto& b = single.mips[m];
            CHECK(a.sizeBytes == 4u * b.sizeBytes);
            CHECK(full.SubresourceBytes(a) == b.sizeBytes);
            CHECK(a.offsetBytes == b.offsetBytes);
            const size_t base = a.inMipTail ? 0u : a.offsetBytes;
            CHECK(base + full.SubresourceBytes(a) <= full.arrayStrideBytes);
        }
        CHECK(MakeMipClampedScarlettLayout(full, 1, clamped));
        CHECK(clamped.totalSizeBytes == full.totalSizeBytes);
        CHECK(clamped.arrayStrideBytes == full.arrayStrideBytes);
        CHECK(clamped.mips[0].offsetBytes == full.mips[1].offsetBytes);
        CHECK(clamped.Mip0Bytes() == full.SubresourceBytes(full.mips[1]));
    }
    // Native mip-on-demand descriptors must agree with the shifted UMA layout
    // even when the original descriptor uses the implicit full mip chain.
    for (const auto dimension : {D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_DIMENSION_TEXTURE3D}) {
        auto implicit = desc;
        implicit.Dimension = dimension;
        implicit.Width = 257u;
        implicit.Height = 129u;
        implicit.DepthOrArraySize = dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 17u : 4u;
        implicit.MipLevels = 0;
        implicit.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ScarlettTextureLayout full{}, shifted{};
        CHECK(ComputeScarlettTextureLayout(implicit, full) == S_OK);
        CHECK(MakeMipClampedScarlettLayout(full, 2u, shifted));
        const auto native = MakeMipClampedScarlettDesc(implicit, 2u);
        CHECK(native.Width == shifted.width && native.Height == shifted.height);
        CHECK(native.MipLevels == shifted.mipLevels);
        CHECK(native.DepthOrArraySize == (full.volume ? full.mips[2].realDepth : full.slices));
    }
    // UNKNOWN color render targets use the verified render-optimized X equation.
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ScarlettTextureLayout target{};
    CHECK(ComputeScarlettTextureLayout(desc,target)==S_OK);
    CHECK(target.swizzleMode==XG_SWIZZLE_MODE_64KB_R_X && target.xorEquation);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    // Odd-sized linear mip chains use the same padded extents and reverse offsets as XG.
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout linear{};
    CHECK(ComputeScarlettTextureLayout(desc, linear) == S_OK);
    CHECK(linear.mips[2].offsetBytes == 0u);
    CHECK(linear.mips[2].pitchElements == 128u && linear.mips[2].paddedHeightElements == 33u);
    CHECK(linear.mips[1].offsetBytes == linear.mips[2].slice2DSizeBytes);
    CHECK(linear.mips[0].offsetBytes == linear.mips[1].offsetBytes + linear.mips[1].slice2DSizeBytes);
    CHECK(linear.arrayStrideBytes == linear.mips[0].offsetBytes + linear.mips[0].slice2DSizeBytes);
    CHECK(linear.MinResidentBytes() == linear.mips[2].slice2DSizeBytes);
    for (UINT mode : {3u, 4u, 7u, 8u, 11u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        CHECK(ComputeScarlettTextureLayout(desc, linear) == DXGI_ERROR_UNSUPPORTED);
    }
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.DepthOrArraySize = 17;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x109u);
    ScarlettTextureLayout volume{};
    CHECK(ComputeScarlettTextureLayout(desc, volume) == S_OK);
    CHECK(volume.volume && volume.slices == 1u);
    CHECK(volume.SubresourceBytes(volume.mips[0]) >= volume.mips[0].sizeBytes);
    for (UINT m=0; m<volume.mipLevels; ++m)
        CHECK(volume.mips[m].offsetBytes + volume.SubresourceBytes(volume.mips[m]) <= volume.totalSizeBytes);
    for (UINT mode : {17u,21u,24u,25u,26u,27u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        CHECK(ComputeScarlettTextureLayout(desc, volume) == S_OK && volume.xorEquation);
        for (UINT m=0; m<volume.mipLevels; ++m)
            CHECK(volume.mips[m].offsetBytes + volume.SubresourceBytes(volume.mips[m]) <= volume.totalSizeBytes);
    }
    for (UINT mode : {2u,6u,10u,18u,22u,31u}) {
        desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | mode);
        CHECK(ComputeScarlettTextureLayout(desc, volume) == DXGI_ERROR_UNSUPPORTED);
    }
    CHECK(volume.totalSizeBytes == 0u);
    // An implicit volume RT uses one thin 64 KiB tile per Z slice for this
    // shape, matching the explicit R_X layout and the alias-pool span.
    {
        const D3D12_RESOURCE_DESC rtVolume{
            D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0u, 129u, 33u, 17u, 1u,
            DXGI_FORMAT_R16_FLOAT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        ScarlettTextureLayout rtLayout{};
        D3D12_RESOURCE_ALLOCATION_INFO rtAllocation{};
        constexpr UINT64 sliceBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        CHECK(ComputeScarlettTextureLayout(rtVolume, rtLayout) == S_OK);
        CHECK(rtLayout.swizzleMode == XG_SWIZZLE_MODE_64KB_R_X);
        CHECK(rtLayout.arrayStrideBytes == sliceBytes && rtLayout.totalSizeBytes == 17u * sliceBytes);
        CHECK(QueryScarlettTiledAllocation(rtVolume, rtAllocation));
        CHECK(rtAllocation.Alignment == sliceBytes && rtAllocation.SizeInBytes == rtLayout.totalSizeBytes);
    }
    // Regression: 3D 64KB_D_X packed mip tails and 3D 64KB_S_X z >= 128 (z[7] = 0x0100)
    // through ComputeScarlettTextureLayout + CPU tile/detile round-trip.
    {
        D3D12_RESOURCE_DESC d3d{};
        d3d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d3d.Width = 65u; d3d.Height = 33u; d3d.DepthOrArraySize = 37u;
        d3d.MipLevels = 7u; d3d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d3d.SampleDesc = {1u, 0u};
        d3d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(XG_SWIZZLE_MODE_64KB_D_X));
        ScarlettTextureLayout dxTail{};
        CHECK(ComputeScarlettTextureLayout(d3d, dxTail) == S_OK && dxTail.xorEquation != nullptr);
        CHECK(dxTail.firstTailMip == 3u && dxTail.totalSizeBytes == 1966080u);
        CHECK(dxTail.mips[3].inMipTail && dxTail.mips[3].offsetBytes == 0u && dxTail.mips[3].slice2DSizeBytes == 4096u);
        std::vector<std::byte> tiled(dxTail.totalSizeBytes, std::byte{0x5A});
        for (UINT m = 0u; m < dxTail.mipLevels; ++m) {
            const auto& mip = dxTail.mips[m];
            const UINT row = mip.widthElements * 4u;
            const size_t bytes = size_t(row) * mip.heightElements * mip.realDepth;
            std::vector<std::byte> src(bytes), dst(bytes, std::byte{0});
            for (size_t i = 0u; i < bytes; ++i) src[i] = static_cast<std::byte>((i * 29u + m * 13u + 7u) & 0xFFu);
            const size_t spanBytes = dxTail.SubresourceBytes(mip);
            CHECK(uma_upload_detail::TileSubresourceFromLinear(
                dxTail, m, tiled.data() + mip.offsetBytes, spanBytes, src.data(), src.size(),
                row, mip.heightElements, mip.realDepth, 0u));
            CHECK(uma_upload_detail::DetileSubresourceToStaging(
                dxTail, m, tiled.data() + mip.offsetBytes, spanBytes, dst.data(), dst.size(),
                row, mip.heightElements, mip.realDepth, 4u, false, 0u));
            CHECK(dst == src);
        }

        // 3D 64KB_S_X 1B/2B with depth=130 exercises z[7] = 0x0100 without colliding z=128 with z=0.
        for (DXGI_FORMAT zFmt : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT}) {
            D3D12_RESOURCE_DESC zDesc{};
            zDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            zDesc.Width = 16u; zDesc.Height = 16u; zDesc.DepthOrArraySize = 130u;
            zDesc.MipLevels = 1u; zDesc.Format = zFmt; zDesc.SampleDesc = {1u, 0u};
            zDesc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(XG_SWIZZLE_MODE_64KB_S_X));
            ScarlettTextureLayout zLay{};
            CHECK(ComputeScarlettTextureLayout(zDesc, zLay) == S_OK && zLay.xorEquation != nullptr);
            CHECK(zLay.xorEquation->z[7] == 0x0100u);
            const UINT bpe = zLay.format.bytes;
            const UINT row = 16u * bpe;
            const size_t bytes = size_t(row) * 16u * 130u;
            std::vector<std::byte> zTiled(zLay.totalSizeBytes, std::byte{0});
            std::vector<std::byte> zSrc(bytes), zDst(bytes, std::byte{0});
            for (size_t i = 0u; i < bytes; ++i) zSrc[i] = static_cast<std::byte>((i * 41u + 19u) & 0xFFu);
            CHECK(uma_upload_detail::TileSubresourceFromLinear(
                zLay, 0u, zTiled.data(), zLay.SubresourceBytes(zLay.mips[0]), zSrc.data(), zSrc.size(),
                row, 16u, 130u, 0u));
            CHECK(uma_upload_detail::DetileSubresourceToStaging(
                zLay, 0u, zTiled.data(), zLay.SubresourceBytes(zLay.mips[0]), zDst.data(), zDst.size(),
                row, 16u, 130u, bpe, false, 0u));
            CHECK(zDst == zSrc);
        }
    }
    std::puts("PASS: UMA/SRV array and clamped offsets, linear mip order, XOR layout and invalid swizzle handling.");
}

// Verify the shared Texture Transfer Plan & CPU staging executor on a live D3D12 device:
// linear 2D array, swizzled 64KB_S_X with mip tail, B4G4R4A4->RGBA8 expansion, exact
// zero-TOCTOU 128-bit digest parity, all-zero skipping, and boundary rejections.
static void CheckTextureTransferPlanGpu(ID3D12Device* dev) {
    using namespace pc_compat;
    CHECK(dev != nullptr);
    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                           D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};

    // Match the actual volume upload range to its title placement footprint.
    // This odd shape makes the three distinct swizzle geometries observable.
    const D3D12_RESOURCE_DESC volumeNative{
        D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0u, 129u, 33u, 17u, 1u,
        DXGI_FORMAT_R16_FLOAT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> volume;
    CHECK(SUCCEEDED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &volumeNative,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(volume.GetAddressOf()))));
    for (const auto mode : {XG_SWIZZLE_MODE_INVALID, XG_SWIZZLE_MODE_4KB_S,
                           XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_S_T,
                           XG_SWIZZLE_MODE_64KB_D_X, XG_SWIZZLE_MODE_64KB_Z_X,
                           XG_SWIZZLE_MODE_64KB_R_X, XG_SWIZZLE_MODE_VAR_S,
                           XG_SWIZZLE_MODE_VAR_S_X}) {
        auto volumeScarlett = volumeNative;
        if (mode != XG_SWIZZLE_MODE_INVALID) {
            volumeScarlett.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(rdna2::kExplicitSwizzleFlag | mode);
        }
        D3D12_RESOURCE_ALLOCATION_INFO allocation{};
        uma_upload_detail::UmaTextureTransferPlan volumePlan{};
        const bool allocOk = QueryScarlettTiledAllocation(volumeScarlett, allocation);
        const HRESULT hr = uma_upload_detail::BuildUmaTextureTransferPlan(
            *dev, *volume.Get(), volumeScarlett, &volumeNative, nullptr, 0u, 1u,
            kMaxSingleUploadBytes, false, true, volumePlan);
        if (rdna2::isVariableSwizzleMode(mode)) {
            CHECK(!allocOk && hr == DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        CHECK(allocOk && hr == S_OK);
        CHECK(volumePlan.layout->swizzleMode == (mode == XG_SWIZZLE_MODE_INVALID ? XG_SWIZZLE_MODE_4KB_S : mode));
        CHECK(allocation.SizeInBytes == rdna2::align(volumePlan.layout->totalSizeBytes, allocation.Alignment));
        CHECK(allocation.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        CHECK(volumePlan.spans[0].umaOffsetBytes == 0u);
        CHECK(volumePlan.spans[0].storage.SpanBytes() == volumePlan.layout->totalSizeBytes);
    }

    auto smallVolume = volumeNative;
    smallVolume.Width = 32u;
    smallVolume.Height = 32u;
    smallVolume.DepthOrArraySize = 31u;
    smallVolume.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    smallVolume.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(ResolveScarlettSwizzleMode(smallVolume) == XG_SWIZZLE_MODE_4KB_S);
    smallVolume.DepthOrArraySize = 32u;
    D3D12_RESOURCE_ALLOCATION_INFO thresholdAllocation{};
    CHECK(ResolveScarlettSwizzleMode(smallVolume) == XG_SWIZZLE_MODE_64KB_S);
    CHECK(QueryScarlettTiledAllocation(smallVolume, thresholdAllocation));
    CHECK(thresholdAllocation.SizeInBytes == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
        thresholdAllocation.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
    smallVolume.DepthOrArraySize = 16u;
    smallVolume.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    CHECK(ResolveScarlettSwizzleMode(smallVolume) == XG_SWIZZLE_MODE_64KB_S);

    // 1. Swizzled 64KB_S_X 2D array with mip tail + exact digest parity + subset range
    D3D12_RESOURCE_DESC swizNative{};
    swizNative.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    swizNative.Width = 131u;
    swizNative.Height = 67u;
    swizNative.DepthOrArraySize = 2u;
    swizNative.MipLevels = 4u;
    swizNative.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swizNative.SampleDesc = {1u, 0u};
    swizNative.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D12Resource> swizTex;
    CHECK(SUCCEEDED(dev->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &swizNative, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(swizTex.GetAddressOf()))));

    D3D12_RESOURCE_DESC swizScarlett = swizNative;
    swizScarlett.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(XG_SWIZZLE_MODE_64KB_S_X));
    uma_upload_detail::UmaTextureTransferPlan plan{};
    CHECK(SUCCEEDED(uma_upload_detail::BuildUmaTextureTransferPlan(
        *dev, *swizTex.Get(), swizScarlett, &swizNative, nullptr,
        1u, 5u, kMaxSingleUploadBytes, /*allowRenderTargetOrUav=*/false,
        /*requireStrictDeviceHeap=*/true, plan)));
    CHECK(!plan.linear && plan.subresourceCount == 5u && plan.firstSubresource == 1u);
    CHECK(plan.layout != nullptr && plan.totalStagingBytes > 0ull);

    std::vector<std::byte> zeroUma(plan.layout->totalSizeBytes, std::byte{0});
    CHECK(SUCCEEDED(uma_upload_detail::BindUmaTransferPlanSource(
        plan, zeroUma.data(), /*skipRangeValidation=*/true, /*probeAffineLinearAlias=*/false)));
    CHECK(uma_upload_detail::ScanUmaTransferPlanNonZero(plan, zeroUma.data(), true) == S_FALSE);

    std::vector<std::byte> filledUma(plan.layout->totalSizeBytes);
    uint32_t rng = 0x51A7BEEFu;
    for (auto& b : filledUma) {
        rng ^= rng << 13u; rng ^= rng >> 17u; rng ^= rng << 5u;
        b = static_cast<std::byte>(rng & 0xFFu);
    }
    CHECK(SUCCEEDED(uma_upload_detail::BindUmaTransferPlanSource(
        plan, filledUma.data(), /*skipRangeValidation=*/true, /*probeAffineLinearAlias=*/false)));
    CHECK(uma_upload_detail::ScanUmaTransferPlanNonZero(plan, filledUma.data(), true) == S_OK);

    std::vector<std::byte> stagingBuf(static_cast<size_t>(plan.totalStagingBytes), std::byte{0});
    std::unique_ptr<std::byte[]> scratch;
    size_t scratchCap = 0u;
    std::vector<uma_upload_detail::SubresourceDigestOutput> digests;
    bool unreadable = false;
    CHECK(uma_upload_detail::StageUmaTextureTransferPlan(
        plan, filledUma.data(), stagingBuf.data(), plan.totalStagingBytes,
        /*skipRangeValidation=*/true, scratch, scratchCap, &digests, unreadable));
    CHECK(!unreadable && digests.size() == 5u);
    for (size_t i = 0u; i < digests.size(); ++i) {
        uint64_t expLo = 0ull, expHi = 0ull;
        bool nonZero = false;
        const UINT64 spanAddr = reinterpret_cast<UINT64>(filledUma.data()) + plan.spans[i].umaOffsetBytes;
        CHECK(uma_upload_detail::ComputeStorageDigestGuarded(
            plan.spans[i].storage, spanAddr, expLo, expHi, nonZero));
        CHECK(digests[i].subresource == plan.spans[i].subresource);
        CHECK(digests[i].digestLo == expLo && digests[i].digestHi == expHi);
    }

    // 2. B4G4R4A4 -> R8G8B8A8 linear expansion check
    D3D12_RESOURCE_DESC b4Native = swizNative;
    b4Native.Width = 16u; b4Native.Height = 8u; b4Native.DepthOrArraySize = 1u; b4Native.MipLevels = 1u;
    Microsoft::WRL::ComPtr<ID3D12Resource> b4Tex;
    CHECK(SUCCEEDED(dev->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &b4Native, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(b4Tex.GetAddressOf()))));
    D3D12_RESOURCE_DESC b4Scarlett = b4Native;
    b4Scarlett.Format = DXGI_FORMAT_B4G4R4A4_UNORM;
    b4Scarlett.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uma_upload_detail::UmaTextureTransferPlan b4Plan{};
    CHECK(SUCCEEDED(uma_upload_detail::BuildUmaTextureTransferPlan(
        *dev, *b4Tex.Get(), b4Scarlett, &b4Native, nullptr,
        0u, UINT_MAX, kMaxSingleUploadBytes, true, true, b4Plan)));
    CHECK(b4Plan.linear && b4Plan.validation.expandB4G4R4A4);
    std::vector<std::byte> b4Src(b4Plan.layout->totalSizeBytes, std::byte{0});
    const uint16_t pixel = 0xF840u; // A=15(0xFF), R=8(0x88), G=4(0x44), B=0(0x00)
    std::memcpy(b4Src.data() + b4Plan.spans[0].umaOffsetBytes, &pixel, sizeof(pixel));
    CHECK(SUCCEEDED(uma_upload_detail::BindUmaTransferPlanSource(b4Plan, b4Src.data(), true, false)));
    std::vector<std::byte> b4Dst(static_cast<size_t>(b4Plan.totalStagingBytes), std::byte{0});
    CHECK(uma_upload_detail::StageUmaTextureTransferPlan(
        b4Plan, b4Src.data(), b4Dst.data(), b4Plan.totalStagingBytes,
        true, scratch, scratchCap, nullptr, unreadable));
    CHECK(static_cast<uint8_t>(b4Dst[0]) == 0x88u && static_cast<uint8_t>(b4Dst[1]) == 0x44u &&
          static_cast<uint8_t>(b4Dst[2]) == 0x00u && static_cast<uint8_t>(b4Dst[3]) == 0xFFu);

    // 3. Boundary rejections: mismatched width, out-of-range subresource, upload heap dest
    D3D12_RESOURCE_DESC badWidth = swizScarlett;
    badWidth.Width = swizScarlett.Width + 1u;
    uma_upload_detail::UmaTextureTransferPlan badPlan{};
    CHECK(uma_upload_detail::BuildUmaTextureTransferPlan(
        *dev, *swizTex.Get(), badWidth, &swizNative, nullptr,
        0u, UINT_MAX, kMaxSingleUploadBytes, true, true, badPlan) == E_INVALIDARG);
    CHECK(uma_upload_detail::BuildUmaTextureTransferPlan(
        *dev, *swizTex.Get(), swizScarlett, &swizNative, nullptr,
        8u, 1u, kMaxSingleUploadBytes, true, true, badPlan) == E_INVALIDARG);
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = 256u; bufDesc.Height = 1u; bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u; bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
    CHECK(SUCCEEDED(dev->CreateCommittedResource(
        &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(uploadBuf.GetAddressOf()))));
    CHECK(!uma_upload_detail::IsUploadableTextureDestinationHeap(*uploadBuf.Get(), false));
    CHECK(!uma_upload_detail::IsUploadableTextureDestinationHeap(*uploadBuf.Get(), true));

    uploadBuf.Reset();
    b4Tex.Reset();
    swizTex.Reset();
    std::puts("PASS: unified Texture Transfer Plan, staging digests, B4G4R4A4 expansion and boundary rejections.");
}

// N11: Single canonical pure-CPU parameterized pinning & deferral policy oracle.
static void CheckPinningPolicyTable() {
    using namespace pc_compat::srv_backing;

    // Deferral bypass: A8_UNORM glyph atlases and 1D LUTs bypass lazy deferral.
    CHECK(IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM));
    CHECK(!IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_TYPELESS));
    CHECK(!IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS));
    CHECK(!IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT));
    CHECK(!IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT));
    CHECK(!IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS));
    CHECK(IsPinnedUmaTextureDimension(D3D12_RESOURCE_DIMENSION_TEXTURE1D));
    CHECK(!IsPinnedUmaTextureDimension(D3D12_RESOURCE_DIMENSION_TEXTURE2D));
    CHECK(IsImmediateUmaDeferralBypassTexture(
        D3D12_RESOURCE_DIMENSION_TEXTURE1D, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM));

    // Unconditionally non-downgradable formats (glyphs & integer tables/masks).
    CHECK(IsPinnedUmaTextureFormat(DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM));
    CHECK(IsPinnedUmaTextureFormat(DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT));
    CHECK(IsPinnedUmaTextureFormat(DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_TYPELESS));
    CHECK(!IsPinnedUmaTextureFormat(DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_TYPELESS));
    CHECK(!IsPinnedUmaTextureFormat(DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT));
    CHECK(!IsPinnedUmaTextureFormat(DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS));

    // Data / mask / LUT classification.
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R8_UNORM));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R16_UNORM));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R16_FLOAT));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R32_FLOAT));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R8G8_UNORM));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R16G16_FLOAT));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_BC4_UNORM));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R9G9B9E5_SHAREDEXP));
    CHECK(IsDataOrMaskUmaFormat(DXGI_FORMAT_R16G16B16A16_FLOAT));
    CHECK(!IsDataOrMaskUmaFormat(DXGI_FORMAT_BC7_UNORM));
    CHECK(!IsDataOrMaskUmaFormat(DXGI_FORMAT_BC1_UNORM));
    CHECK(!IsDataOrMaskUmaFormat(DXGI_FORMAT_BC3_UNORM));
    CHECK(!IsDataOrMaskUmaFormat(DXGI_FORMAT_BC5_UNORM));
    CHECK(!IsDataOrMaskUmaFormat(DXGI_FORMAT_R8G8B8A8_UNORM));

    // Small critical thresholds (<=256 KiB uncompressed, <=64 KiB BC).
    CHECK(IsSmallCriticalUmaTexture(256u, 256u, 1u, 4u, 1u, false));
    CHECK(!IsSmallCriticalUmaTexture(512u, 512u, 1u, 4u, 1u, false));
    CHECK(IsSmallCriticalUmaTexture(256u, 256u, 1u, 16u, 4u, true));
    CHECK(!IsSmallCriticalUmaTexture(1024u, 1024u, 1u, 16u, 4u, true));

    // Unified parameterized ShouldPinUmaTextureFromEviction matrix covering integer,
    // small data/mask, small BC, 1D LUT, 3D volume, CubeMap, HDR IBL, and large 2D maps.
    struct PinPolicyRow {
        DXGI_FORMAT createFmt;
        DXGI_FORMAT scarlettFmt;
        UINT64 totalLayoutBytes;
        UINT64 width;
        UINT height;
        UINT16 depthOrArray;
        UINT elemBytes;
        UINT texels;
        bool isBc;
        D3D12_RESOURCE_DIMENSION expectedDim;
        bool expectedPinned;
    };
    static constexpr PinPolicyRow kRows[] = {
        {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, 4ull << 20u, 1024u, 1024u, 1u, 4u, 1u, false, D3D12_RESOURCE_DIMENSION_UNKNOWN, true},
        {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS, 128ull << 10u, 256u, 256u, 1u, 2u, 1u, false, D3D12_RESOURCE_DIMENSION_UNKNOWN, true},
        {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_TYPELESS, 128ull << 10u, 512u, 512u, 1u, 8u, 4u, true, D3D12_RESOURCE_DIMENSION_UNKNOWN, true},
        {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS, 64ull << 10u, 256u, 256u, 1u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_UNKNOWN, true},
        {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_TYPELESS, 512ull << 10u, 1024u, 1024u, 1u, 8u, 4u, true, D3D12_RESOURCE_DIMENSION_UNKNOWN, false},
        {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8ull << 20u, 1024u, 1024u, 1u, 8u, 1u, false, D3D12_RESOURCE_DIMENSION_UNKNOWN, false},
        {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS, 2ull << 20u, 1024u, 1024u, 1u, 2u, 1u, false, D3D12_RESOURCE_DIMENSION_UNKNOWN, false},
        {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS, 1ull << 20u, 1024u, 1024u, 1u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_UNKNOWN, false},
        {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 2ull << 20u, 64u, 64u, 64u, 4u, 1u, false, D3D12_RESOURCE_DIMENSION_TEXTURE3D, true},
        {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, 1ull << 20u, 256u, 256u, 6u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_TEXTURE2D, true},
        {DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_UF16, 2ull << 20u, 1024u, 1024u, 1u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_TEXTURE2D, true},
        {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 2ull << 20u, 512u, 512u, 1u, 8u, 1u, false, D3D12_RESOURCE_DIMENSION_TEXTURE2D, true},
        {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, 4ull << 20u, 2048u, 2048u, 1u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_TEXTURE2D, false},
        {DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_UF16, 8ull << 20u, 2048u, 2048u, 1u, 16u, 4u, true, D3D12_RESOURCE_DIMENSION_TEXTURE2D, false},
        {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4ull << 10u, 1024u, 1u, 1u, 4u, 1u, false, D3D12_RESOURCE_DIMENSION_TEXTURE1D, true},
    };
    for (const auto& row : kRows) {
        CHECK(ShouldPinUmaTextureFromEviction(
            row.createFmt, row.scarlettFmt, row.totalLayoutBytes,
            row.width, row.height, row.depthOrArray,
            row.elemBytes, row.texels, row.isBc, row.expectedDim) == row.expectedPinned);
    }
    std::printf("PASS: N11 consolidated pinning policy table (%zu rows).\n", std::size(kRows));
}

// N07 + N08: Pure-CPU regression for full-span dead-VA probe (middle page committed),
// same-key ABA / generation validation, and fair wrap-around sweep cursor beyond 4096.
static void CheckDeadVaProbeAbaAndCursor() {
    using namespace pc_compat;
    using namespace pc_compat::srv_backing;

    // Both dispositions can have a zero kept target. The target does not
    // choose the scan limits, retirement age, or uploader age.
    constexpr auto maintenance = GetKeptTrimPolicy(KeptTrimMode::BudgetMaintenance);
    constexpr auto purge = GetKeptTrimPolicy(KeptTrimMode::ForcedPurge);
    CHECK(!maintenance.forced && maintenance.maxScan == 4096u &&
          maintenance.maxCandidates == 512u && maintenance.minSafeDropAgeFrames == 4ull &&
          maintenance.minUploaderIdleMs == 5000ull);
    CHECK(purge.forced && purge.maxScan > maintenance.maxScan && purge.maxCandidates == 2048u &&
          purge.minSafeDropAgeFrames == 0ull && purge.minUploaderIdleMs == 0ull);
    std::puts("[H07] budget maintenance and forced purge retain distinct safety limits");

    // 1. N07 Win32 full-span liveness probe: 3x64 KiB reserve with ONLY middle page committed.
    {
        constexpr UINT64 kPage64K = 65536ull;
        constexpr UINT64 kSpanBytes = 3ull * kPage64K;
        auto* base = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, static_cast<SIZE_T>(kSpanBytes), MEM_RESERVE, PAGE_NOACCESS));
        CHECK(base != nullptr);
        const UINT64 va = reinterpret_cast<UINT64>(base);
        const mapped_identity::Api emptyApi{};
        bool allFree = true;
        bool allReserveOrFree = true;

        // All MEM_RESERVE -> dead, !allFree, allReserveOrFree.
        CHECK(!ProbeFullSpanHasCommittedBytes(va, kSpanBytes, emptyApi, allFree, allReserveOrFree));
        CHECK(!allFree && allReserveOrFree);

        // Commit ONLY the middle 64 KiB page while head & tail remain MEM_RESERVE -> MUST stay alive!
        CHECK(VirtualAlloc(base + kPage64K, static_cast<SIZE_T>(kPage64K),
                           MEM_COMMIT, PAGE_READWRITE) == base + kPage64K);
        CHECK(ProbeFullSpanHasCommittedBytes(va, kSpanBytes, emptyApi, allFree, allReserveOrFree));
        CHECK(!allFree && !allReserveOrFree);

        // Committed middle page with PAGE_NOACCESS still has MEM_COMMIT backing -> MUST stay alive!
        DWORD oldProt = 0u;
        CHECK(VirtualProtect(base + kPage64K, static_cast<SIZE_T>(kPage64K), PAGE_NOACCESS, &oldProt));
        CHECK(ProbeFullSpanHasCommittedBytes(va, kSpanBytes, emptyApi, allFree, allReserveOrFree));
        CHECK(!allFree && !allReserveOrFree);

        // Decommit middle page -> back to all MEM_RESERVE -> dead.
        CHECK(VirtualFree(base + kPage64K, static_cast<SIZE_T>(kPage64K), MEM_DECOMMIT));
        CHECK(!ProbeFullSpanHasCommittedBytes(va, kSpanBytes, emptyApi, allFree, allReserveOrFree));
        CHECK(!allFree && allReserveOrFree);

        // Release whole reservation -> MEM_FREE -> dead with allFree == true.
        CHECK(VirtualFree(base, 0u, MEM_RELEASE));
        CHECK(!ProbeFullSpanHasCommittedBytes(va, kSpanBytes, emptyApi, allFree, allReserveOrFree));
        CHECK(allFree && allReserveOrFree);
    }

    // 2. N07 same-key ABA token, resource/hosted identity, and XMem mapGen verification.
    {
        const auto* resA = reinterpret_cast<const ID3D12Resource*>(uintptr_t{0x1000u});
        const auto* resB = reinterpret_cast<const ID3D12Resource*>(uintptr_t{0x2000u});
        const auto* hostA = reinterpret_cast<const HostedUmaTexture*>(uintptr_t{0x3000u});
        const auto* hostB = reinterpret_cast<const HostedUmaTexture*>(uintptr_t{0x4000u});
        CHECK(MatchesDeadVaDetachIdentity(101ull, 101ull, resA, resA, hostA, hostA, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(0ull, 0ull, resA, resA, hostA, hostA, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(101ull, 101ull, nullptr, nullptr, hostA, hostA, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(101ull, 102ull, resA, resA, hostA, hostA, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(101ull, 101ull, resA, resB, hostA, hostA, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(101ull, 101ull, resA, resA, hostA, hostB, 7ull, 7ull));
        CHECK(!MatchesDeadVaDetachIdentity(101ull, 101ull, resA, resA, hostA, hostA, 7ull, 8ull));
    }

    // 3. N08 fair incremental wrap-around cursor across > 4096 live bindings + splice/erase safety.
    {
        constexpr UINT64 kTotalBindings = 5000ull;
        constexpr UINT64 kDeadFirst = 4501ull;
        constexpr UINT64 kDeadLast = 4510ull;
        constexpr size_t kPassCap = 512u;

        std::list<UINT64> lru;
        std::unordered_map<UINT64, std::list<UINT64>::iterator> index;
        index.reserve(static_cast<size_t>(kTotalBindings));
        for (UINT64 k = 1ull; k <= kTotalBindings; ++k) {
            lru.push_back(k);
            index.emplace(k, std::prev(lru.end()));
        }

        DeadVaSweepCursor<UINT64> cursor{};
        size_t retiredDead = 0u;
        size_t passes = 0u;
        while (retiredDead < (kDeadLast - kDeadFirst + 1ull) && passes < 12u) {
            ++passes;
            std::vector<UINT64> batch;
            batch.reserve(kPassCap);
            cursor.Scan(lru, kPassCap, [&](UINT64 key) {
                batch.push_back(key);
                return true;
            });
            for (UINT64 key : batch) {
                const auto it = index.find(key);
                CHECK(it != index.end());
                if (key >= kDeadFirst && key <= kDeadLast) {
                    cursor.AdvancePast(it->second, lru);
                    lru.erase(it->second);
                    index.erase(it);
                    ++retiredDead;
                } else if ((key % 257ull) == 0ull) {
                    // Simulate concurrent hot LRU touch-splice while cursor is active.
                    cursor.AdvancePast(it->second, lru);
                    lru.splice(lru.begin(), lru, it->second);
                }
            }
        }
        CHECK(retiredDead == 10u && passes <= 10u && lru.size() == kTotalBindings - 10ull);

        // A candidate cap can stop a batch AFTER it wraps (as in the resolver's 512
        // candidates / 4096 scanned). The third batch must start at 2, not 1 again.
        std::list<UINT64> ring{1ull, 2ull, 3ull, 4ull, 5ull};
        DeadVaSweepCursor<UINT64> ringCursor;
        std::array<UINT64, 9> visited{};
        size_t written = 0u;
        for (size_t batch = 0; batch < 3u; ++batch) {
            ringCursor.Scan(ring, ring.size(), [&](UINT64 key) {
                CHECK(written < visited.size());
                visited[written++] = key;
                return written % 3u != 0u;
            });
        }
        const std::array<UINT64, 9> expected{1, 2, 3, 4, 5, 1, 2, 3, 4};
        CHECK(written == expected.size() && visited == expected);

        // Erase the cursor's next entry first in the middle and then at the tail.
        std::list<UINT64> tiny{10ull, 20ull, 30ull, 40ull};
        DeadVaSweepCursor<UINT64> tinyCursor;
        const auto checkNext = [&](UINT64 expectedKey) {
            UINT64 actual = 0ull;
            tinyCursor.Scan(tiny, 1u, [&](UINT64 key) { actual = key; return false; });
            CHECK(actual == expectedKey);
        };
        checkNext(10ull);
        auto it20 = std::next(tiny.begin());
        tinyCursor.AdvancePast(it20, tiny);
        tiny.erase(it20);
        checkNext(30ull);
        auto it40 = std::prev(tiny.end());
        tinyCursor.AdvancePast(it40, tiny);
        tiny.erase(it40);
        checkNext(10ull);
    }

    std::puts("PASS: N07 full-span dead-VA probe + ABA guard and N08 fair >4096 sweep cursor verified.");
}

static void CheckPinnedPolicyAndContentStoreGpu(ID3D12Device* dev) {
    using namespace pc_compat;
    CHECK(dev != nullptr);
    // 4. V2 per-mip foreign overlap guard, stand-in SRV format mapping,
    //    UmaAuxiliaryQueueWaitRegistry, TextureContentStore, and N06 dead 1D/Cube/3D/HDR retirement.
    {
            using namespace pc_compat::srv_backing;

            // V2: per-mip foreign overlap guard skips overlapped top mips without rejecting resident tail.
            D3D12_RESOURCE_DESC streamDesc{};
            streamDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            streamDesc.Width = 1024u;
            streamDesc.Height = 1024u;
            streamDesc.DepthOrArraySize = 1u;
            streamDesc.MipLevels = 11u;
            streamDesc.Format = DXGI_FORMAT_BC7_UNORM;
            streamDesc.SampleDesc = {1u, 0u};
            streamDesc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(XG_SWIZZLE_MODE_64KB_S_X));
            ScarlettTextureLayout streamLay{};
            CHECK(ComputeScarlettTextureLayout(streamDesc, streamLay) == S_OK);
            CHECK(streamLay.totalSizeBytes >= kMipOnDemandMinTotalBytes);
            CHECK(streamLay.firstTailMip > 2u && streamLay.firstTailMip < streamLay.mipLevels);

            std::vector<std::byte> streamUma(streamLay.totalSizeBytes, std::byte{0x3Cu});
            const UINT64 baseVa = reinterpret_cast<UINT64>(streamUma.data());
            struct MockForeignCtx {
                UINT64 s0, e0, s1, e1;
                bool blockAllNonTail;
            };
            const auto foreignFn = +[](const void* ctx, UINT64 rs, UINT64 re) noexcept -> bool {
                const auto& c = *static_cast<const MockForeignCtx*>(ctx);
                if (c.blockAllNonTail) return true;
                return (rs < c.e0 && c.s0 < re) || (rs < c.e1 && c.s1 < re);
            };
            MockForeignCtx blockTop2{
                baseVa + streamLay.mips[0].offsetBytes,
                baseVa + streamLay.mips[0].offsetBytes + streamLay.SubresourceBytes(streamLay.mips[0]),
                baseVa + streamLay.mips[1].offsetBytes,
                baseVa + streamLay.mips[1].offsetBytes + streamLay.SubresourceBytes(streamLay.mips[1]),
                false};
            UINT probedBase = 0u;
            UINT64 resolvedVa = 0ull;
            bool anyMapped = false;
            ProbeMipOnDemandActiveBase(
                streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                baseVa, 0u, probedBase, resolvedVa, anyMapped, nullptr, foreignFn, &blockTop2);
            CHECK(anyMapped && (!IsMipOnDemandEnabled() || probedBase == 2u));

            MockForeignCtx blockAllTop{0ull, 0ull, 0ull, 0ull, true};
            ProbeMipOnDemandActiveBase(
                streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                baseVa, 0u, probedBase, resolvedVa, anyMapped, nullptr, foreignFn, &blockAllTop);
            CHECK(anyMapped && (!IsMipOnDemandEnabled() || probedBase == streamLay.firstTailMip));

            // FindFirstNonZeroCommittedBaseMip skips committed-but-all-zero top mips cleanly.
            {
                std::vector<std::byte> zeroStream(streamLay.totalSizeBytes, std::byte{0});
                const UINT64 zVa = reinterpret_cast<UINT64>(zeroStream.data());
                UINT nzBase = 99u;
                UINT64 nzHeld = 0ull;
                CHECK(!FindFirstNonZeroCommittedBaseMip(
                    streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                    zVa, 0u, nzBase, &nzHeld));

                // Populate only the packed mip tail -> clamps to firstTailMip.
                const UINT firstTailMip = streamLay.firstTailMip;
                const auto& tail = streamLay.mips[firstTailMip];
                const UINT rowBytes = tail.widthElements * streamLay.format.bytes;
                std::vector<std::byte> filledTail(size_t(rowBytes) * tail.heightElements, std::byte{0x7Fu});
                CHECK(uma_upload_detail::TransferSubresource<true>(
                    streamLay, firstTailMip, zeroStream.data() + tail.offsetBytes,
                    streamLay.SubresourceBytes(tail), filledTail.data(), filledTail.size(), rowBytes,
                    tail.heightElements, 1u, streamLay.format.bytes, false, 0u));
                CHECK(FindFirstNonZeroCommittedBaseMip(
                    streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                    zVa, 0u, nzBase, &nzHeld));
                CHECK(nzBase == streamLay.firstTailMip && nzHeld >= streamLay.MinResidentBytes());

                // Populate mip 2 while mips 0..1 stay zero -> advances cleanly to mip 2.
                zeroStream[streamLay.mips[2].offsetBytes] = std::byte{0x55u};
                CHECK(FindFirstNonZeroCommittedBaseMip(
                    streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                    zVa, 0u, nzBase, &nzHeld));
                CHECK(nzBase == 2u);

                // Populate mip 0 -> full resolution mip 0.
                zeroStream[streamLay.mips[0].offsetBytes] = std::byte{0xAAu};
                CHECK(FindFirstNonZeroCommittedBaseMip(
                    streamLay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024u, 1024u, true,
                    zVa, 0u, nzBase, &nzHeld));
                CHECK(nzBase == 0u && nzHeld == streamLay.totalSizeBytes);

                // Non-pow2 BC texture (300x300, mip 1 = 150x150 not %4):
                // alignBaseMipForClamp=true walks back to mip 0 for mip-clamped resources,
                // while alignBaseMipForClamp=false preserves exact mip 1 for Placed/Reserved
                // resources so mip 0 is seeded neutral gray rather than left all-zero.
                D3D12_RESOURCE_DESC np2Desc{};
                np2Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                np2Desc.Width = 300ull;
                np2Desc.Height = 300u;
                np2Desc.DepthOrArraySize = 1u;
                np2Desc.MipLevels = 9u;
                np2Desc.Format = DXGI_FORMAT_BC7_UNORM;
                np2Desc.SampleDesc = {1u, 0u};
                np2Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                ScarlettTextureLayout np2Lay{};
                CHECK(ComputeScarlettTextureLayout(np2Desc, np2Lay) == S_OK && np2Lay.firstTailMip > 1u);
                std::vector<std::byte> np2Mem(np2Lay.totalSizeBytes, std::byte{0});
                np2Mem[np2Lay.mips[1].offsetBytes] = std::byte{0x5Au};
                const UINT64 np2Va = reinterpret_cast<UINT64>(np2Mem.data());
                UINT alignedBase = 99u;
                UINT exactBase = 99u;
                CHECK(FindFirstNonZeroCommittedBaseMip(
                    np2Lay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 300u, 300u, true,
                    np2Va, 0u, alignedBase, nullptr, /*alignBaseMipForClamp=*/true));
                CHECK(FindFirstNonZeroCommittedBaseMip(
                    np2Lay, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 300u, 300u, true,
                    np2Va, 0u, exactBase, nullptr, /*alignBaseMipForClamp=*/false));
                CHECK(alignedBase == 0u && exactBase == 1u);
            }

            // Stand-in bit-copy guard, bidirectional alias twin guard, and 4-lane RGB9E5 stand-in swizzle.
            {
                CHECK(IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN,
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_UNKNOWN));
                CHECK(IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_UNKNOWN,
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN));
                CHECK(IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT));
                CHECK(IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT,
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP));
                CHECK(IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM,
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT));
                CHECK(!IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT));
                CHECK(!IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT,
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT));
                CHECK(!IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP));
                CHECK(!IsIncompatibleStandInBitCopy(
                    DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM,
                    DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT));

                CHECK(!NeedsCrossFormatGpuAliasTwin(
                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 1u, true));
                CHECK(!NeedsCrossFormatGpuAliasTwin(
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R11G11B10_FLOAT,
                    DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 1u, true));
                CHECK(NeedsCrossFormatGpuAliasTwin(
                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
                    DXGI_FORMAT_R32_UINT, 1u, true));

                const UINT swizzleWithAlphaInRAndA = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3,
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3);
                const UINT expectedSwizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                    D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
                    D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
                for (DXGI_FORMAT standInFmt : {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
                    D3D12_RESOURCE_DESC hdrRes{};
                    hdrRes.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    hdrRes.Width = 64u;
                    hdrRes.Height = 64u;
                    hdrRes.DepthOrArraySize = 1u;
                    hdrRes.MipLevels = 1u;
                    hdrRes.Format = standInFmt;
                    hdrRes.SampleDesc = {1u, 0u};
                    D3D12_SHADER_RESOURCE_VIEW_DESC outSrv{};
                    BuildTextureSrvDesc(
                        hdrRes, standInFmt, D3D12_SRV_DIMENSION_TEXTURE2D, swizzleWithAlphaInRAndA,
                        0u, 1u, 0u, 1u, nullptr, outSrv, DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
                    CHECK(outSrv.Format == standInFmt);
                    CHECK(outSrv.Shader4ComponentMapping == expectedSwizzle);
                }
            }

            // P0-M2: Verify UmaAuxiliaryQueueWaitRegistry fan-out + TextureContentStore
            // live dedup, COW detach, unreferenced kept LRU promotion, and kept-only trim.
            {
                auto& auxReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
                Microsoft::WRL::ComPtr<ID3D12CommandQueue> consumerQueue;
                const D3D12_COMMAND_QUEUE_DESC cqd{
                    D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                    D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
                CHECK(SUCCEEDED(dev->CreateCommandQueue(&cqd, IID_PPV_ARGS(consumerQueue.GetAddressOf()))));

                static ID3D12CommandQueue* s_auxQueueA = nullptr;
                static UINT s_auxCallsA = 0u;
                static UINT s_auxCallsB = 0u;
                static std::atomic<UINT> s_submitCalls{0u};
                s_auxQueueA = nullptr;
                s_auxCallsA = 0u;
                s_auxCallsB = 0u;
                s_submitCalls.store(0u, std::memory_order_relaxed);
                const auto waitFnA = +[](ID3D12CommandQueue* q) noexcept {
                    s_auxQueueA = q;
                    ++s_auxCallsA;
                    return S_OK;
                };
                const auto waitFnB = +[](ID3D12CommandQueue*) noexcept {
                    ++s_auxCallsB;
                    return S_OK;
                };
                const auto submitFn = +[]() noexcept {
                    s_submitCalls.fetch_add(1u, std::memory_order_relaxed);
                };
                CHECK(auxReg.RegisterAuxiliaryQueueWait(waitFnA));
                CHECK(auxReg.RegisterAuxiliaryQueueWait(waitFnA)); // idempotent dedup
                CHECK(auxReg.RegisterAuxiliaryQueueWait(waitFnB));
                CHECK(auxReg.RegisterAsyncSubmitNotify(submitFn));
                CHECK(SUCCEEDED(auxReg.QueueGpuWaitLatest(consumerQueue.Get())));
                CHECK(s_auxQueueA == consumerQueue.Get() && s_auxCallsA == 1u && s_auxCallsB == 1u);
                auxReg.NotifyAsyncSubmit();
                CHECK(s_submitCalls.load(std::memory_order_relaxed) == 1u);
                auxReg.UnregisterAuxiliaryQueueWait(waitFnA);
                auxReg.UnregisterAuxiliaryQueueWait(waitFnB);
                auxReg.UnregisterAsyncSubmitNotify(submitFn);

                auto& store = srv_backing::TextureContentStore::Instance();
                int ownerTag = 0;
                const D3D12_HEAP_PROPERTIES defHeap{
                    D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                D3D12_RESOURCE_DESC texDesc{};
                texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                texDesc.Width = 256u;
                texDesc.Height = 256u;
                texDesc.DepthOrArraySize = 1u;
                texDesc.MipLevels = 9u;
                texDesc.Format = DXGI_FORMAT_BC7_UNORM;
                texDesc.SampleDesc = {1u, 0u};
                const UINT64 texBytes = dev->GetResourceAllocationInfo(0u, 1u, &texDesc).SizeInBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> nativeTex;
                CHECK(SUCCEEDED(dev->CreateCommittedResource(
                    &defHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(nativeTex.GetAddressOf()))));

                srv_backing::TextureContentKey ck{};
                ck.owner = &ownerTag;
                ck.dimension = static_cast<UINT>(texDesc.Dimension);
                ck.width = static_cast<UINT>(texDesc.Width);
                ck.height = texDesc.Height;
                ck.depthOrArray = texDesc.DepthOrArraySize;
                ck.fullMipLevels = texDesc.MipLevels;
                ck.createFormat = static_cast<UINT>(texDesc.Format);
                ck.scarlettFormat = static_cast<UINT>(texDesc.Format);
                ck.allocatedBaseMip = 0u;
                ck.digestLo = 0x1122334455667788ull;
                ck.digestHi = 0x99AABBCCDDEEFF00ull;

                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dropped;
                UINT64 droppedBytes = 0ull;
                auto hosted1 = store.RegisterNewHosted(
                    &ownerTag, dev, nativeTex, texBytes, 0u, texDesc.MipLevels,
                    &ck, 10ull, dropped, droppedBytes);
                CHECK(hosted1 && !hosted1->IsShared() && dropped.empty() && droppedBytes == 0ull);
                CHECK(!store.IsResourceShared(nativeTex.Get()));

                // Live dedup: second VA with identical content shares ONE GPU resource.
                std::shared_ptr<srv_backing::HostedUmaTexture> hosted2;
                bool wasKept = true;
                CHECK(store.AcquireByContentKey(ck, 11ull, hosted2, wasKept));
                CHECK(!wasKept && hosted2.get() == hosted1.get() && hosted1->IsShared());
                CHECK(store.IsResourceShared(nativeTex.Get()));
                auto st = store.SnapshotStats(&ownerTag);
                CHECK(st.liveHostedCount == 1ull && st.liveBindingCount == 2ull &&
                      st.sharedBindingCount == 1ull && st.liveBytes == texBytes &&
                      st.dedupHitsLive == 1ull && st.dedupBytesSaved == texBytes);

                // Alias-VA hits must account for a live binding exactly like a content hit.
                CHECK(store.BindExistingHosted(hosted1, 11ull));
                st = store.SnapshotStats(&ownerTag);
                CHECK(st.liveHostedCount == 1ull && st.liveBindingCount == 3ull &&
                      st.sharedBindingCount == 2ull && st.liveBytes == texBytes &&
                      st.dedupHitsLive == 2ull && st.dedupBytesSaved == 2ull * texBytes);
                bool unref = true, enteredKept = true;
                store.ReleaseBinding(hosted1, 11ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                CHECK(!unref && !enteredKept && hosted1->IsShared());

                // COW detach of first binding keeps second binding live & untouched.
                store.ReleaseBinding(hosted1, 12ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                CHECK(!unref && !enteredKept && !hosted2->IsShared() && dropped.empty());

                // Detach of final binding moves resource into unreferenced kept LRU (0 live bytes).
                store.ReleaseBinding(hosted2, 13ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                CHECK(unref && enteredKept && dropped.empty());
                st = store.SnapshotStats(&ownerTag);
                CHECK(st.liveHostedCount == 0ull && st.liveBytes == 0ull &&
                      st.keptCount == 1ull && st.keptBytes == texBytes);

                // Reload at new VA promotes directly from kept LRU with zero allocation.
                std::shared_ptr<srv_backing::HostedUmaTexture> hosted3;
                CHECK(store.AcquireByContentKey(ck, 14ull, hosted3, wasKept));
                CHECK(wasKept && hosted3->resource.Get() == nativeTex.Get());
                st = store.SnapshotStats(&ownerTag);
                CHECK(st.liveHostedCount == 1ull && st.keptCount == 0ull && st.dedupHitsKept == 1ull);

                // The alias-VA path must also promote a kept resource without reallocating.
                store.ReleaseBinding(hosted3, 15ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                CHECK(unref && enteredKept);
                CHECK(store.BindExistingHosted(hosted3, 16ull));
                st = store.SnapshotStats(&ownerTag);
                CHECK(st.liveHostedCount == 1ull && st.liveBindingCount == 1ull &&
                      st.sharedBindingCount == 0ull && st.liveBytes == texBytes &&
                      st.keptCount == 0ull && st.keptBytes == 0ull && st.dedupHitsKept == 2ull &&
                      hosted3->resource.Get() == nativeTex.Get());

                // Return to kept and verify safe-age TrimKeptForOwner drops aged entry cleanly.
                store.ReleaseBinding(hosted3, 20ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                CHECK(unref && enteredKept);
                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> immDrops;
                std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Resource>, UINT64>> retireDrops;
                UINT64 immDropBytes = 0ull;
                store.TrimKeptForOwner(&ownerTag, 0ull, 25ull, 4ull, immDrops, immDropBytes, retireDrops);
                CHECK(immDrops.size() == 1u && immDropBytes == texBytes && retireDrops.empty());
                immDrops.clear();

                // N06: Dead unmapped 1D / CubeMap / 3D / HDR (nonDowngradable) textures preserve
                // live siblings while shared, and retire into kept/free when their final VA detaches.
                struct NonDowngradableRetireCase {
                    D3D12_RESOURCE_DIMENSION dim;
                    UINT64 width;
                    UINT height;
                    UINT16 depthOrArray;
                    DXGI_FORMAT fmt;
                    UINT64 digestSeed;
                };
                static constexpr NonDowngradableRetireCase kRetireCases[] = {
                    {D3D12_RESOURCE_DIMENSION_TEXTURE1D, 256u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 0x101ull},
                    {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 6u, DXGI_FORMAT_BC7_UNORM, 0x202ull},
                    {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 16u, 16u, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 0x303ull},
                    {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, DXGI_FORMAT_BC6H_UF16, 0x404ull},
                };
                for (const auto& rc : kRetireCases) {
                    D3D12_RESOURCE_DESC d{};
                    d.Dimension = rc.dim;
                    d.Width = rc.width;
                    d.Height = rc.height;
                    d.DepthOrArraySize = rc.depthOrArray;
                    d.MipLevels = 1u;
                    d.Format = rc.fmt;
                    d.SampleDesc = {1u, 0u};
                    const UINT64 bytes = dev->GetResourceAllocationInfo(0u, 1u, &d).SizeInBytes;
                    CHECK(bytes > 0ull);
                    Microsoft::WRL::ComPtr<ID3D12Resource> res;
                    CHECK(SUCCEEDED(dev->CreateCommittedResource(
                        &defHeap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(res.GetAddressOf()))));
                    srv_backing::TextureContentKey key{};
                    key.owner = &ownerTag;
                    key.dimension = static_cast<UINT>(d.Dimension);
                    key.width = static_cast<UINT>(d.Width);
                    key.height = d.Height;
                    key.depthOrArray = d.DepthOrArraySize;
                    key.fullMipLevels = d.MipLevels;
                    key.createFormat = static_cast<UINT>(d.Format);
                    key.scarlettFormat = static_cast<UINT>(d.Format);
                    key.allocatedBaseMip = 0u;
                    key.digestLo = rc.digestSeed;
                    key.digestHi = rc.digestSeed ^ 0xA5A5A5A5A5A5A5A5ull;

                    dropped.clear();
                    droppedBytes = 0ull;
                    auto hA = store.RegisterNewHosted(&ownerTag, dev, res, bytes, 0u, 1u, &key, 30ull, dropped, droppedBytes);
                    CHECK(hA != nullptr && dropped.empty());
                    std::shared_ptr<srv_backing::HostedUmaTexture> hB;
                    CHECK(store.AcquireByContentKey(key, 31ull, hB, wasKept) && !wasKept && hB.get() == hA.get());
                    // Releasing the retired texture again must not debit this owner's live bindings.
                    store.ReleaseBinding(hosted3, 31ull, texBytes * 4ull, true, dropped, droppedBytes, unref, enteredKept);
                    CHECK(!unref && !enteredKept && store.SnapshotStats(&ownerTag).liveBindingCount == 2ull);
                    // First dead VA detaches -> sibling VA stays live.
                    store.ReleaseBinding(hA, 32ull, bytes * 2ull, true, dropped, droppedBytes, unref, enteredKept);
                    CHECK(!unref && !enteredKept && !hB->IsShared());
                    auto stMid = store.SnapshotStats(&ownerTag);
                    CHECK(stMid.liveHostedCount == 1ull && stMid.liveBindingCount == 1ull &&
                          stMid.liveBytes == bytes && stMid.keptCount == 0ull);
                    // Final dead VA detaches -> retires cleanly into kept and trims to 0 bytes.
                    store.ReleaseBinding(hB, 33ull, bytes * 2ull, true, dropped, droppedBytes, unref, enteredKept);
                    CHECK(unref && enteredKept);
                    auto stAfter = store.SnapshotStats(&ownerTag);
                    CHECK(stAfter.liveHostedCount == 0ull && stAfter.liveBindingCount == 0ull &&
                          stAfter.liveBytes == 0ull && stAfter.keptCount == 1ull && stAfter.keptBytes == bytes);
                    immDrops.clear();
                    retireDrops.clear();
                    immDropBytes = 0ull;
                    store.TrimKeptForOwner(&ownerTag, 0ull, 40ull, 4ull, immDrops, immDropBytes, retireDrops);
                    CHECK(immDrops.size() == 1u && immDropBytes == bytes && retireDrops.empty());
                    immDrops.clear();
                }

                store.RemoveOwner(&ownerTag);
                std::puts("PASS: P0-M2 UmaAuxiliaryQueueWaitRegistry, TextureContentStore, and N06 1D/Cube/3D/HDR retirement.");
            }
        }
}

// D07 consolidation (moved from test_allocator_fences.cpp):
// Exercise TextureContentStore with real native resources: live sharing keeps
// resources resident while activeBindings > 0, kept LRU promotes unreferenced
// resources on reload, and ownerB cap pressure never debits ownerA's kept cache.
static void CheckTextureContentStoreOwnerIsolationGpu(ID3D12Device* dev) {
    using Microsoft::WRL::ComPtr;
    using pc_compat::srv_backing::TextureContentStore;
    using pc_compat::srv_backing::TextureContentKey;
    using pc_compat::srv_backing::HostedUmaTexture;
    CHECK(dev != nullptr);

    auto& contentStore = TextureContentStore::Instance();
    int ownerA = 0;
    int ownerB = 0;
    const auto ownerCleanup = pc_compat::test_fixtures::MakeScopeExit([&]() noexcept {
        contentStore.RemoveOwner(&ownerA);
        contentStore.RemoveOwner(&ownerB);
    });

    const D3D12_HEAP_PROPERTIES textureHeap = pc_compat::test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC textureDesc = pc_compat::test_fixtures::Texture2DDesc(
        64ull, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u);
    const UINT64 textureBytes = dev->GetResourceAllocationInfo(0u, 1u, &textureDesc).SizeInBytes;
    CHECK(textureBytes > 0ull);

    std::vector<ComPtr<ID3D12Resource>> dropped;
    UINT64 droppedBytes = 0ull;
    auto makeKey = [&](void* owner, uint64_t digestLo) noexcept {
        TextureContentKey k{};
        k.owner = owner;
        k.dimension = static_cast<UINT>(textureDesc.Dimension);
        k.width = static_cast<UINT>(textureDesc.Width);
        k.height = textureDesc.Height;
        k.depthOrArray = textureDesc.DepthOrArraySize;
        k.fullMipLevels = textureDesc.MipLevels;
        k.createFormat = static_cast<UINT>(textureDesc.Format);
        k.scarlettFormat = static_cast<UINT>(textureDesc.Format);
        k.digestLo = digestLo;
        k.digestHi = digestLo ^ 0xA5A5A5A55A5A5A5Aull;
        return k;
    };
    auto createAndPark = [&](void* owner, uint64_t digestLo, UINT64 keptCap, ComPtr<ID3D12Resource>& outRaw) {
        ComPtr<ID3D12Resource> res;
        if (FAILED(dev->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.GetAddressOf())))) {
            return false;
        }
        outRaw = res;
        const TextureContentKey ck = makeKey(owner, digestLo);
        auto hosted = contentStore.RegisterNewHosted(
            owner, dev, res, textureBytes, 0u, 1u, &ck, 10ull, dropped, droppedBytes);
        if (!hosted) {
            return false;
        }
        bool unref = false;
        bool enteredKept = false;
        contentStore.ReleaseBinding(hosted, 10ull, keptCap, true, dropped, droppedBytes, unref, enteredKept);
        return unref && enteredKept;
    };

    ComPtr<ID3D12Resource> rawA;
    ComPtr<ID3D12Resource> rawB;
    ComPtr<ID3D12Resource> rawC;
    CHECK(createAndPark(&ownerA, 0x1001ull, textureBytes, rawA));
    CHECK(createAndPark(&ownerB, 0x2001ull, textureBytes, rawB));
    CHECK(createAndPark(&ownerB, 0x2002ull, textureBytes, rawC));
    // ownerB's second kept texture must evict ONLY ownerB's older kept texture (rawB), leaving ownerA intact.
    CHECK(droppedBytes == textureBytes && dropped.size() == 1u && dropped[0].Get() == rawB.Get());

    std::shared_ptr<HostedUmaTexture> promotedA;
    std::shared_ptr<HostedUmaTexture> promotedC;
    bool wasKeptA = false;
    bool wasKeptC = false;
    CHECK(contentStore.AcquireByContentKey(makeKey(&ownerA, 0x1001ull), 11ull, promotedA, wasKeptA) &&
          wasKeptA && promotedA && promotedA->resource.Get() == rawA.Get());
    CHECK(contentStore.AcquireByContentKey(makeKey(&ownerB, 0x2002ull), 11ull, promotedC, wasKeptC) &&
          wasKeptC && promotedC && promotedC->resource.Get() == rawC.Get());
    promotedA.reset();
    promotedC.reset();
    dropped.clear();
    std::puts("PASS: TextureContentStore promotes kept textures and isolates owner pressure");
}

// Verify async pooled UploadBufferNow with non-zero staging sub-allocation offsets.
static void CheckAsyncImmediateUploaderGpu(ID3D12Device* dev) {
    using namespace pc_compat;
    CHECK(dev != nullptr);
        {
            auto uploader = ScarlettUmaUploader::Create(dev);
            CHECK(uploader != nullptr);
            uma_upload::RegisterAsyncImmediateUploader(uploader);

            constexpr UINT64 kBufBytes = 4096ull;
            const D3D12_HEAP_PROPERTIES defHeap{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_HEAP_PROPERTIES rbHeap{
                D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC pooledBufDesc{
                D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBytes, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                D3D12_RESOURCE_FLAG_NONE};

            Microsoft::WRL::ComPtr<ID3D12Resource> dstBufs[3];
            Microsoft::WRL::ComPtr<ID3D12Resource> rbBufs[3];
            std::vector<uint8_t> srcData[3];
            const auto currentState = [](UINT index) noexcept {
                return index == 0u ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
            };
            for (UINT k = 0u; k < 3u; ++k) {
                CHECK(SUCCEEDED(dev->CreateCommittedResource(
                    &defHeap, D3D12_HEAP_FLAG_NONE, &pooledBufDesc, currentState(k),
                    nullptr, IID_PPV_ARGS(dstBufs[k].GetAddressOf()))));
                CHECK(SUCCEEDED(dev->CreateCommittedResource(
                    &rbHeap, D3D12_HEAP_FLAG_NONE, &pooledBufDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(rbBufs[k].GetAddressOf()))));
                srcData[k].resize(static_cast<size_t>(kBufBytes));
                for (size_t i = 0u; i < srcData[k].size(); ++i) {
                    srcData[k][i] = static_cast<uint8_t>((i + k * 73u + 19u) & 0xFFu);
                }
            }

            auto& auxPool = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
            static ID3D12CommandQueue* observedQueue = nullptr;
            static HRESULT injectedWait = S_OK;
            const auto observeWait = +[](ID3D12CommandQueue* queue) noexcept {
                observedQueue = queue;
                return injectedWait;
            };
            CHECK(auxPool.RegisterAuxiliaryQueueWait(observeWait));
            const auto upload = [&](UINT index, const uint8_t* bytes, UINT64 offset, UINT64 size) {
                observedQueue = nullptr;
                return uploader->UploadBufferNow(
                    *dstBufs[index].Get(), bytes, size, offset, currentState(index),
                    /*skipIfAllZero=*/true);
            };
            CHECK(upload(0u, srcData[0].data(), 0ull, kBufBytes) == S_OK);
            ID3D12CommandQueue* const directQueue = observedQueue;
            CHECK(directQueue && directQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT);
            Microsoft::WRL::ComPtr<IUnknown> ringIdentity;
            UINT ringIdentityBytes = sizeof(IUnknown*);
            CHECK(SUCCEEDED(directQueue->GetPrivateData(
                uma_upload_detail::kImmediateAsyncRingGuid, &ringIdentityBytes, ringIdentity.GetAddressOf())));
            CHECK(ringIdentity && ringIdentityBytes == sizeof(IUnknown*));
            const auto& ring = *static_cast<const uma_upload_detail::ImmediateAsyncRingObject*>(ringIdentity.Get());
            CHECK(ring.maxSubmittedFenceValue != 0ull);
            CHECK(upload(1u, srcData[1].data(), 0ull, kBufBytes) == S_OK);
            ID3D12CommandQueue* const copyQueue = observedQueue;
            CHECK(copyQueue && copyQueue == ring.copyQueue.Get());
            CHECK(copyQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COPY);
            CHECK(ring.maxSubmittedCopyFenceValue != 0ull);
            CHECK(upload(2u, srcData[2].data(), 0ull, kBufBytes) == S_OK);

            Microsoft::WRL::ComPtr<ID3D12CommandQueue> verifyQ;
            const D3D12_COMMAND_QUEUE_DESC vqd{
                D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
            CHECK(SUCCEEDED(dev->CreateCommandQueue(&vqd, IID_PPV_ARGS(verifyQ.GetAddressOf()))));
            Microsoft::WRL::ComPtr<ID3D12Fence> gate;
            CHECK(SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))));
            CHECK(SUCCEEDED(uma_upload::WaitPendingAsyncUploadsOnQueue(verifyQ.Get())));
            CHECK(SUCCEEDED(verifyQ->Signal(gate.Get(), 1ull)));
            CHECK(SUCCEEDED(WaitForFenceProgress(gate.Get(), 1ull, 5000u)));

            // Keep one real staging lease pending in each ring while injecting a
            // dependency failure, so natural GPU retirement cannot mask new leases.
            CHECK(SUCCEEDED(directQueue->Wait(gate.Get(), 2ull)));
            CHECK(SUCCEEDED(copyQueue->Wait(gate.Get(), 2ull)));
            CHECK(upload(0u, srcData[0].data(), 0ull, kBufBytes) == S_OK);
            CHECK(upload(1u, srcData[1].data(), 0ull, kBufBytes) == S_OK);
            const auto retainedSlots = [](const auto& slots) {
                return std::count_if(slots.begin(), slots.end(),
                    [](const auto& slot) { return slot.staging || slot.destination; });
            };
            std::vector<uint8_t> rejectedBytes(static_cast<size_t>(kBufBytes), 0xa5u);
            const auto directRetained = retainedSlots(ring.slots);
            const auto copyRetained = retainedSlots(ring.copySlots);
            CHECK(directRetained > 0 && copyRetained > 0);
            const UINT64 heldBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytes(
                ring.slots, &ring.copySlots);
            CHECK(heldBytes > 0ull);
            const UINT64 directFence = ring.maxSubmittedFenceValue;
            const UINT64 copyFence = ring.maxSubmittedCopyFenceValue;
            const size_t nextDirectSlot = ring.nextSlot;
            const size_t nextCopySlot = ring.nextCopySlot;
            injectedWait = DXGI_ERROR_INVALID_CALL;
            CHECK(upload(0u, rejectedBytes.data(), 0ull, kBufBytes) == DXGI_ERROR_INVALID_CALL);
            CHECK(observedQueue == directQueue);
            CHECK(ring.nextSlot == nextDirectSlot && ring.slots[nextDirectSlot].list);
            CHECK(upload(1u, rejectedBytes.data(), 0ull, kBufBytes) == DXGI_ERROR_INVALID_CALL);
            CHECK(observedQueue == copyQueue);
            CHECK(ring.nextCopySlot == nextCopySlot && ring.copySlots[nextCopySlot].list);
            const HRESULT rejectedWait = uma_upload::WaitPendingAsyncUploadsOnQueue(verifyQ.Get());
            injectedWait = S_OK;
            auxPool.UnregisterAuxiliaryQueueWait(observeWait);
            const auto finalDirectRetained = retainedSlots(ring.slots);
            const auto finalCopyRetained = retainedSlots(ring.copySlots);
            const UINT64 finalHeldBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytes(
                ring.slots, &ring.copySlots);
            CHECK(SUCCEEDED(gate->Signal(2ull)));
            CHECK(rejectedWait == DXGI_ERROR_INVALID_CALL);
            CHECK(finalDirectRetained == directRetained && finalCopyRetained == copyRetained);
            CHECK(finalHeldBytes == heldBytes);
            CHECK(ring.maxSubmittedFenceValue == directFence && ring.maxSubmittedCopyFenceValue == copyFence);
            // Queue a later fence in both rings without overwriting the first half
            // that the rejected command would have modified.
            constexpr UINT64 half = kBufBytes / 2ull;
            CHECK(upload(0u, srcData[0].data() + half, half, half) == S_OK);
            CHECK(upload(1u, srcData[1].data() + half, half, half) == S_OK);
            CHECK(ring.maxSubmittedFenceValue > directFence && ring.maxSubmittedCopyFenceValue > copyFence);

            // The unregistered uploader exercises the separate synchronous recorder.
            const auto syncUploader = ScarlettUmaUploader::Create(dev);
            CHECK(syncUploader);
            CHECK(auxPool.RegisterAuxiliaryQueueWait(observeWait));
            observedQueue = nullptr;
            injectedWait = DXGI_ERROR_INVALID_CALL;
            const HRESULT syncReject = syncUploader->UploadBufferNow(*dstBufs[2].Get(),
                rejectedBytes.data(), kBufBytes, 0ull, D3D12_RESOURCE_STATE_COMMON);
            injectedWait = S_OK;
            auxPool.UnregisterAuxiliaryQueueWait(observeWait);
            CHECK(syncReject == DXGI_ERROR_INVALID_CALL);
            CHECK(observedQueue && observedQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT);
            Microsoft::WRL::ComPtr<IUnknown> syncRing;
            UINT syncRingBytes = sizeof(IUnknown*);
            CHECK(FAILED(observedQueue->GetPrivateData(
                uma_upload_detail::kImmediateAsyncRingGuid, &syncRingBytes, syncRing.GetAddressOf())));
            CHECK(syncUploader->UploadBufferNow(*dstBufs[2].Get(),
                srcData[2].data() + half, half, half, D3D12_RESOURCE_STATE_COMMON) == S_OK);
            CHECK(SUCCEEDED(uma_upload::WaitPendingAsyncUploadsOnQueue(verifyQ.Get())));

            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            CHECK(SUCCEEDED(dev->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
            CHECK(SUCCEEDED(dev->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                IID_PPV_ARGS(list.GetAddressOf()))));
            CHECK(SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
            for (UINT k = 0u; k < 3u; ++k) {
                list->CopyBufferRegion(rbBufs[k].Get(), 0ull, dstBufs[k].Get(), 0ull, kBufBytes);
            }
            CHECK(SUCCEEDED(list->Close()));
            ID3D12CommandList* execLists[] = {list.Get()};
            verifyQ->ExecuteCommandLists(1u, execLists);
            CHECK(SUCCEEDED(verifyQ->Signal(fence.Get(), 1ull)));
            CHECK(SUCCEEDED(WaitForFenceProgress(fence.Get(), 1ull, 5000u)));
            for (UINT k = 0u; k < 3u; ++k) {
                void* mapped = nullptr;
                const D3D12_RANGE rd{0u, static_cast<SIZE_T>(kBufBytes)};
                CHECK(SUCCEEDED(rbBufs[k]->Map(0u, &rd, &mapped)) && mapped != nullptr);
                CHECK(std::memcmp(mapped, srcData[k].data(), static_cast<size_t>(kBufBytes)) == 0);
                const D3D12_RANGE wr{0u, 0u};
                rbBufs[k]->Unmap(0u, &wr);
            }
            std::puts("PASS: immediate Direct and Copy rings preserve retention after a failed wait, and all upload paths preserve buffer bytes.");
        }
}

// Verify ForEachWcStreamBlock produces identical byte/block streams when split on
// 4 KiB chunk boundaries vs single whole-span traversal across aligned and unaligned sizes.
static void CheckChunkedWcStreamingDigest() {
    using namespace pc_compat;
        {
            std::vector<std::byte> srcBuf(65536u + 64u);
            uint32_t seed = 0x5A3C96E1u;
            for (auto& b : srcBuf) {
                seed ^= seed << 13u;
                seed ^= seed >> 17u;
                seed ^= seed << 5u;
                b = static_cast<std::byte>(seed & 0xFFu);
            }
            const auto runDigest = [](const std::byte* p, size_t len, uint64_t& a0, uint64_t& a1) noexcept {
                auto mix4 = [&](uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3) noexcept {
                    a0 = std::rotl(a0 ^ w0, 27) * 0x9E3779B185EBCA87ull;
                    a1 = std::rotl(a1 ^ w1, 29) * 0xC2B2AE3D27D4EB4Full;
                    a0 = std::rotl(a0 ^ w2, 31) * 0x165667B19E3779F9ull;
                    a1 = std::rotl(a1 ^ w3, 25) * 0x85EBCA77C2B2AE63ull;
                };
                uma_upload_detail::ForEachWcStreamBlock(
                    p, len,
                    [&](SIZE_T, auto v0, auto v1, auto v2, auto v3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                        mix4(static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                             static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                             static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                             static_cast<uint64_t>(_mm_extract_epi64(v1, 1)));
                        mix4(static_cast<uint64_t>(_mm_cvtsi128_si64(v2)),
                             static_cast<uint64_t>(_mm_extract_epi64(v2, 1)),
                             static_cast<uint64_t>(_mm_cvtsi128_si64(v3)),
                             static_cast<uint64_t>(_mm_extract_epi64(v3, 1)));
#else
                        (void)v0; (void)v1; (void)v2; (void)v3;
#endif
                    },
                    [&](SIZE_T, auto v0, auto v1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                        mix4(static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                             static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                             static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                             static_cast<uint64_t>(_mm_extract_epi64(v1, 1)));
#else
                        (void)v0; (void)v1;
#endif
                    },
                    [&](const std::byte* tailSrc, SIZE_T, SIZE_T rem) noexcept {
                        SIZE_T i = 0u;
                        while (rem - i >= 32u) {
                            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                            std::memcpy(&w0, tailSrc + i, 8u);
                            std::memcpy(&w1, tailSrc + i + 8u, 8u);
                            std::memcpy(&w2, tailSrc + i + 16u, 8u);
                            std::memcpy(&w3, tailSrc + i + 24u, 8u);
                            mix4(w0, w1, w2, w3);
                            i += 32u;
                        }
                        while (rem - i >= 8u) {
                            uint64_t w = 0ull;
                            std::memcpy(&w, tailSrc + i, 8u);
                            a0 = std::rotl(a0 ^ w, 27) * 0x9E3779B185EBCA87ull;
                            a1 = std::rotl(a1 + w, 29) * 0xC2B2AE3D27D4EB4Full;
                            i += 8u;
                        }
                        if (i < rem) {
                            uint64_t t = 0ull;
                            std::memcpy(&t, tailSrc + i, rem - i);
                            a0 = std::rotl(a0 ^ t, 31) * 0x165667B19E3779F9ull;
                            a1 = std::rotl(a1 + t, 25) * 0x85EBCA77C2B2AE63ull;
                        }
                    });
            };
            const size_t testSizes[] = {13u, 64u, 4096u, 4100u, 4132u, 12345u, 65536u};
            const size_t testAligns[] = {0u, 3u, 16u, 29u};
            for (size_t alignOff : testAligns) {
                for (size_t sz : testSizes) {
                    const std::byte* p = srcBuf.data() + alignOff;
                    uint64_t whole0 = 0x1111111111111111ull, whole1 = 0x2222222222222222ull;
                    runDigest(p, sz, whole0, whole1);
                    uint64_t chunk0 = 0x1111111111111111ull, chunk1 = 0x2222222222222222ull;
                    for (size_t off = 0u; off < sz; off += 4096u) {
                        const size_t clen = (std::min)(size_t{4096u}, sz - off);
                        runDigest(p + off, clen, chunk0, chunk1);
                    }
                    CHECK(whole0 == chunk0 && whole1 == chunk1);
                }
            }
            std::puts("PASS: 4 KiB chunked WC streaming digest matches whole-span traversal bit-for-bit");
        }
}

// Verify R28 tiled TEXTURE1D layout + detile parity against thin TEXTURE2D (Height==1, y==0)
// across all 14 verified Standard and XOR swizzle modes, 5 BPEs, mip chains, and array slices.
static void CheckTiled1dParity() {
    using namespace pc_compat;
        {
            const D3D12_RESOURCE_DESC undef1d{
                D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, 256ull, 1u, 1u, 1u,
                DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE,
                D3D12_RESOURCE_FLAG_NONE};
            CHECK(ResolveScarlettSwizzleMode(undef1d) == XG_SWIZZLE_MODE_LINEAR);
            ScarlettTextureLayout undefLay{};
            CHECK(ComputeScarlettTextureLayout(undef1d, undefLay) == S_OK);
            CHECK(undefLay.swizzleMode == XG_SWIZZLE_MODE_LINEAR && undefLay.pattern2d == nullptr && undefLay.totalSizeBytes == 1024u);

            const D3D12_RESOURCE_DESC std1d{
                D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, 256ull, 1u, 1u, 1u,
                DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE,
                D3D12_RESOURCE_FLAG_NONE};
            CHECK(ResolveScarlettSwizzleMode(std1d) == XG_SWIZZLE_MODE_64KB_S);

            const XG_SWIZZLE_MODE modes1d[] = {
                XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D,
                XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_4KB_D,
                XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D,
                XG_SWIZZLE_MODE_64KB_S_T, XG_SWIZZLE_MODE_64KB_D_T,
                XG_SWIZZLE_MODE_4KB_S_X, XG_SWIZZLE_MODE_4KB_D_X,
                XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_S_X,
                XG_SWIZZLE_MODE_64KB_D_X, XG_SWIZZLE_MODE_64KB_R_X,
            };
            const DXGI_FORMAT fmts1d[] = {
                DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT,
                DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                DXGI_FORMAT_R32G32B32A32_FLOAT,
            };
            UINT checked1d = 0u;
            for (XG_SWIZZLE_MODE mode : modes1d) {
                for (DXGI_FORMAT fmt : fmts1d) {
                    const rdna2::Format fi = rdna2::describe(fmt);
                    if (mode == XG_SWIZZLE_MODE_64KB_Z_X && fi.bytes == 16u) {
                        D3D12_RESOURCE_DESC bad16{
                            D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, 256ull, 1u, 1u, 1u,
                            fmt, {1u, 0u}, static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(mode)),
                            D3D12_RESOURCE_FLAG_NONE};
                        ScarlettTextureLayout badLay{};
                        CHECK(ComputeScarlettTextureLayout(bad16, badLay) == DXGI_ERROR_UNSUPPORTED);
                        continue;
                    }
                    for (UINT width : {256u, 512u}) {
                        const UINT16 mips = (width == 512u) ? 4u : 1u;
                        const UINT16 slices = (width == 512u) ? 2u : 1u;
                        D3D12_RESOURCE_DESC d1{
                            D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, width, 1u, slices, mips,
                            fmt, {1u, 0u}, static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | static_cast<UINT>(mode)),
                            D3D12_RESOURCE_FLAG_NONE};
                        D3D12_RESOURCE_DESC d2 = d1;
                        d2.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                        ScarlettTextureLayout l1{}, l2{};
                        CHECK(ComputeScarlettTextureLayout(d1, l1) == S_OK);
                        CHECK(ComputeScarlettTextureLayout(d2, l2) == S_OK);
                        CHECK(l1.totalSizeBytes == l2.totalSizeBytes);
                        CHECK(l1.arrayStrideBytes == l2.arrayStrideBytes);
                        CHECK(l1.baseAlignmentBytes == l2.baseAlignmentBytes);
                        CHECK(l1.firstTailMip == l2.firstTailMip);
                        CHECK(l1.pattern2d == l2.pattern2d && l1.pattern2d != nullptr);
                        CHECK(l1.xorEquation == l2.xorEquation);
                        std::vector<std::byte> tiled1(l1.totalSizeBytes, std::byte{0xCCu});
                        std::vector<std::byte> tiled2(l2.totalSizeBytes, std::byte{0xCCu});
                        for (UINT s = 0u; s < slices; ++s) {
                            for (UINT m = 0u; m < mips; ++m) {
                                CHECK(l1.mips[m].offsetBytes == l2.mips[m].offsetBytes);
                                CHECK(l1.mips[m].widthElements == l2.mips[m].widthElements);
                                CHECK(l1.mips[m].heightElements == 1u && l2.mips[m].heightElements == 1u);
                                CHECK(l1.mips[m].tailX == l2.mips[m].tailX && l1.mips[m].tailY == l2.mips[m].tailY);
                                const UINT rowBytes = l1.mips[m].widthElements * fi.bytes;
                                std::vector<std::byte> palette(rowBytes);
                                for (UINT b = 0u; b < rowBytes; ++b) {
                                    palette[b] = static_cast<std::byte>((b * 37u + s * 13u + m * 7u + 0x21u) & 0xFFu);
                                }
                                const size_t spanBase = static_cast<size_t>(s) * l1.arrayStrideBytes + l1.mips[m].offsetBytes;
                                const size_t spanBytes = l1.SubresourceBytes(l1.mips[m]);
                                CHECK(uma_upload_detail::TileSubresourceFromLinear(
                                    l1, m, tiled1.data() + spanBase, spanBytes,
                                    palette.data(), palette.size(), rowBytes, 1u, 1u, s));
                                CHECK(uma_upload_detail::TileSubresourceFromLinear(
                                    l2, m, tiled2.data() + spanBase, spanBytes,
                                    palette.data(), palette.size(), rowBytes, 1u, 1u, s));
                                std::vector<std::byte> decoded(rowBytes, std::byte{0u});
                                CHECK(uma_upload_detail::DetileSubresourceToStaging(
                                    l1, m, tiled1.data() + spanBase, spanBytes,
                                    decoded.data(), decoded.size(), rowBytes, 1u, 1u, fi.bytes, false, s));
                                CHECK(decoded == palette);
                            }
                        }
                        CHECK(tiled1 == tiled2);
                        ++checked1d;
                    }
                }
            }
            for (UINT badMode : {3u, 4u, 7u, 8u, 11u, 28u, 31u}) {
                D3D12_RESOURCE_DESC bad1d{
                    D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, 256ull, 1u, 1u, 1u,
                    DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | badMode),
                    D3D12_RESOURCE_FLAG_NONE};
                ScarlettTextureLayout badLay{};
                CHECK(ComputeScarlettTextureLayout(bad1d, badLay) == DXGI_ERROR_UNSUPPORTED);
            }
            std::printf("PASS: R28 tiled TEXTURE1D layout + detile parity verified (%u cases, 100%% 2D H=1 match)\n", checked1d);
        }
}

int main(int argc, char** argv) {
    namespace tr = pc_compat::test_runner;

    pc_compat::test_fixtures::NativeDeviceFixture deviceFixture;

    auto wrapVoid = [](auto fn) {
        return [fn](const tr::CaseContext&) -> tr::CaseResult {
            fn();
            return tr::CaseResult::Pass();
        };
    };

    const std::vector<tr::CaseSpec> cases = {
        {"mixed_uma_read", "xmem", nullptr, tr::kDepXmem, true, false, false,
         "Mixed direct/peer XMem UMA read and XMem middle-page full-span probe",
         [](const tr::CaseContext& ctx) { return CheckMixedUmaRead(ctx); }},
        {"multi_region_uma_interval_cache", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Multi-region RO/RW UMA interval cache hit and SEH fault invalidation",
         wrapVoid(CheckMultiRegionUmaIntervalCache)},
        {"streaming_digest", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Chunk-invariant streaming UMA payload digest parity",
         wrapVoid(CheckStreamingDigest)},
        {"sparse_resident_volume", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Sparse volume packed transfer excluding guarded inter-mip holes",
         wrapVoid(CheckSparseResidentVolume)},
        {"decode_and_residency_helpers", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Decode, residency, format, and XCRDAPI helper contracts",
         wrapVoid(CheckPhase14DecodeAndResidencyHelpers)},
        {"layout_array_linear_xor", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Scarlett array, linear, and XOR texture layout parity",
         wrapVoid(CheckLayoutArrayLinearAndXor)},
        {"chunked_wc_streaming_digest", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Chunked write-combined streaming digest parity",
         wrapVoid(CheckChunkedWcStreamingDigest)},
        {"tiled_1d_parity", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Tiled TEXTURE1D layout and detile parity against 2D H=1",
         wrapVoid(CheckTiled1dParity)},
        {"pinning_policy_table", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Consolidated non-downgradable texture pinning policy table (N11)",
         wrapVoid(CheckPinningPolicyTable)},
        {"dead_va_probe_aba_cursor", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Full-span dead-VA probe, ABA guard, and fair >4096 sweep cursor (N07/N08)",
         wrapVoid(CheckDeadVaProbeAbaAndCursor)},
        {"texture_transfer_plan_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Unified texture transfer plan, staging digests, and B4G4R4A4 expansion",
         [&](const tr::CaseContext&) {
             CheckTextureTransferPlanGpu(deviceFixture.Device());
             return tr::CaseResult::Pass();
         }},
        {"pinned_policy_and_content_store_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Mip-on-demand overlap guard, content store lifecycle, and N06 1D/Cube/3D/HDR retirement",
         [&](const tr::CaseContext&) {
             CheckPinnedPolicyAndContentStoreGpu(deviceFixture.Device());
             return tr::CaseResult::Pass();
         }},
        {"texture_content_store_owner_isolation_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "TextureContentStore kept-cache promotion and multi-owner eviction isolation (D07)",
         [&](const tr::CaseContext&) {
             CheckTextureContentStoreOwnerIsolationGpu(deviceFixture.Device());
             return tr::CaseResult::Pass();
         }},
        {"async_immediate_uploader_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Async pooled immediate uploader with non-zero staging offsets",
         [&](const tr::CaseContext&) {
             CheckAsyncImmediateUploaderGpu(deviceFixture.Device());
             return tr::CaseResult::Pass();
         }},
        {"unaligned_raw_and_typed_shadow_gpu", "gpu", "unaligned_raw_shadow_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU unaligned raw and 12-byte typed buffer SRV shadow parity and live mutation refresh",
         wrapVoid(CheckUnalignedRawAndTypedShadowGpu)},
        {"overflow_ring_shadow_cache_and_purge_gpu", "gpu", "unaligned_raw_shadow_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU 1M-slot overflow ring shadow cache reuse, 600-shadow stress, and O(1) selective purge",
         wrapVoid(CheckOverflowRingShadowCacheAndPurgeGpu)},
        {"lazy_uav_unaligned_shadow_and_slab_coalesce_gpu", "gpu", "unaligned_raw_shadow_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU lazy UAV unaligned raw shadow and UmaBufferSlabPool 64K/128K coalescing",
         wrapVoid(CheckLazyUavUnalignedShadowAndSlabCoalesceGpu)},
        {"neutral_descriptor_init_fence_errors", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Synthetic placeholder initialization event registration error and device removal",
         [](const tr::CaseContext&) { return pc_compat::descriptor_bridge_tests::CheckNeutralInitFenceErrors(); }},
        {"neutral_descriptor_init_leases_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Gated DEFAULT placeholder upload leases, marker recovery and all eight native texture readbacks",
         [&](const tr::CaseContext&) {
             return pc_compat::descriptor_bridge_tests::CheckNeutralInitLeasesGpu(deviceFixture.Device());
         }},
        {"neutral_gray_placeholders_and_bindless_lazy_gpu", "gpu", "neutral_gray_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU neutral mid-gray placeholders, bindless lazy placed RT, MEM_RESERVE, and exact committed pixels",
         wrapVoid(CheckNeutralGrayPlaceholdersAndBindlessLazyGpu)},
        {"neutral_gray_committed_zero_and_async_burst_gpu", "gpu", "neutral_gray_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU committed all-zero BC/RG textures, partial-zero BC1 MinLOD, and 8-format async burst",
         wrapVoid(CheckNeutralGrayCommittedZeroAndAsyncBurstGpu)},
        {"neutral_gray_partial_mip_and_streaming_upgrade_gpu", "gpu", "neutral_gray_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU non-pow2/small zero-head BC7, BC5 zero-tail, streaming upgrade, and per-mip XOR tail",
         wrapVoid(CheckNeutralGrayPartialMipAndStreamingUpgradeGpu)},
        {"neutral_gray_srgb_and_typeless_chroma_gpu", "gpu", "neutral_gray_gpu", tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU sRGB neutral mid-gray and 1/2-channel typeless chroma/luma sampling parity",
         wrapVoid(CheckNeutralGraySrgbAndTypelessChromaGpu)},
        {"sdk_xor", "sdk", nullptr, tr::kDepSdk, false, false, false,
         "GDKX xg_xs.dll XOR swizzle layout address oracle",
         [](const tr::CaseContext&) { return CheckSdkLayouts(0u); }},
        {"sdk_linear", "sdk", nullptr, tr::kDepSdk, false, false, false,
         "GDKX xg_xs.dll linear layout address oracle",
         [](const tr::CaseContext&) { return CheckSdkLayouts(1u); }},
        {"sdk_additive", "sdk", nullptr, tr::kDepSdk, false, false, false,
         "GDKX xg_xs.dll additive swizzle layout address oracle",
         [](const tr::CaseContext&) { return CheckSdkLayouts(2u); }},
        {"gpu_xor", "gpu-special", nullptr, tr::kDepGpu, false, false, false,
         "Native GPU XOR/additive compute detile and async ring backpressure oracle",
         [](const tr::CaseContext&) { return CheckGpuXor(false); }},
        {"gpu_sdk", "sdk", nullptr, tr::kDepGpu | tr::kDepSdk, false, false, false,
         "Native GPU detile cross-checked against GDKX xg_xs.dll element addresses",
         [](const tr::CaseContext&) { return CheckGpuXor(true); }},
        {"packed_alias_remaining_mips_gpu", "gpu-special", nullptr, tr::kDepGpu | tr::kDepDll, false, false, false,
         "Actual typed/raw packed alias selection for finite and remaining-mip readers",
         [](const tr::CaseContext&) { return CheckPackedAliasRemainingMipsGpu(); }},
        {"gpu_hdr_alias", "gpu-special", nullptr, tr::kDepGpu, false, false, false,
         "Native GPU cross-format HDR alias twin oracle with D3D12 debug layer",
         wrapVoid(CheckHdrAliasTwin)},
    };

    tr::RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_texture_layout_test";
    cfg.acceptXmemFlag = true;
    cfg.legacyFlags = {
        {"--sdk-xor", "sdk_xor", nullptr, false, false, true, false, "GDKX xg_xs.dll XOR layout oracle"},
        {"--sdk-linear", "sdk_linear", nullptr, false, false, true, false, "GDKX xg_xs.dll linear layout oracle"},
        {"--sdk-additive", "sdk_additive", nullptr, false, false, true, false, "GDKX xg_xs.dll additive layout oracle"},
        {"--gpu-xor", "gpu_xor", nullptr, true, false, false, false, "Native GPU XOR/additive detile oracle"},
        {"--gpu-sdk", "gpu_sdk", nullptr, true, false, true, false, "Native GPU + GDKX SDK detile oracle"},
        {"--gpu-hdr-alias", "gpu_hdr_alias", nullptr, true, false, false, false, "Native GPU HDR alias twin oracle"},
    };
    cfg.beforeRun = [&](const tr::RunOptions&, uint32_t, const std::vector<size_t>& selectedIndices) -> tr::CaseResult {
        bool needsSharedDevice = false;
        for (size_t idx : selectedIndices) {
            const char* id = cases[idx].id;
            if (std::strcmp(id, "texture_transfer_plan_gpu") == 0 ||
                std::strcmp(id, "pinned_policy_and_content_store_gpu") == 0 ||
                std::strcmp(id, "texture_content_store_owner_isolation_gpu") == 0 ||
                std::strcmp(id, "async_immediate_uploader_gpu") == 0 ||
                std::strcmp(id, "neutral_descriptor_init_leases_gpu") == 0) {
                needsSharedDevice = true;
                break;
            }
        }
        if (!needsSharedDevice) {
            return tr::CaseResult::Pass();
        }
        if (FAILED(deviceFixture.Initialize())) {
            return tr::CaseResult::Blocked("D3D12CreateDevice failed for shared GPU fixture");
        }
        return tr::CaseResult::Pass();
    };
    cfg.afterRun = [&](const tr::RunOptions&) -> tr::CaseResult {
        deviceFixture.Reset();
        return tr::CaseResult::Pass();
    };

    return tr::RunSuite(cfg, cases, argc, argv);
}
