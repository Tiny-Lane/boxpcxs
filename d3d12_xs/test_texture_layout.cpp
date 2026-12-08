#include "uma_upload/uma_upload_detile.h"
#include "uma_upload/uma_upload_recorder.h"
#include "uma_upload/uma_payload_digest.h"
#include "uma_upload/uma_texture_transfer_plan.h"
#include "srv_backing/srv_backing_resident_mips.h"
#include "srv_backing/srv_backing_formats.h"
#include "srv_backing/srv_backing_xcrdapi_notify.h"
#include "srv_backing/srv_backing_texture_store.h"
#include "uma_upload/uma_auxiliary_queue_wait.h"
#include "d3d12_xs_abi.h"
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include "test_common_runner.h"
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
    HMODULE dll = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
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
    auto& first=cases[0];
    const HRESULT single=detiler->RecordTextureDetileUpload(*list.Get(),*first.texture.Get(),first.desc,
        first.tiled.data(),D3D12_RESOURCE_STATE_COPY_SOURCE,retained,0,UINT_MAX,false,&first.layout,0);
    if (FAILED(single)) std::fprintf(stderr,"GPU single HRESULT=%08lX\n",DWORD(single));
    CHECK(SUCCEEDED(single));
    // Exercise the prepacked upload path as well as live single/batch copies.
    const size_t bakeStart = requests.size() / 2u;
    std::vector<Rdna2DetileCs::BakedUploadInput> baked;
    std::vector<HRESULT> bakeResults(requests.size() - bakeStart);
    CHECK(SUCCEEDED(detiler->BakeUploadInputBatch(D3D12_COMMAND_LIST_TYPE_DIRECT,
        requests.data() + bakeStart, requests.size() - bakeStart, baked, bakeResults.data())));
    CHECK(baked.size() == bakeResults.size());
    for (size_t i = 0; i < baked.size(); ++i) {
        CHECK(SUCCEEDED(bakeResults[i]) && baked[i].IsValid());
        requests[bakeStart + i].bakedInput = &baked[i];
        requests[bakeStart + i].cpuSrc = nullptr;
    }
    // A baked snapshot with a misaligned SRV must not record a dispatch.
    auto malformed = baked.front();
    ++malformed.subresourceOffsets[0];
    auto invalidReq = requests[bakeStart];
    invalidReq.bakedInput = &malformed;
    HRESULT invalidResult = S_OK;
    CHECK(detiler->RecordTextureDetileUploadBatch(*list.Get(), &invalidReq, 1,
        retained, &invalidResult) == E_INVALIDARG && invalidResult == E_INVALIDARG);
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
    CHECK(SUCCEEDED(queue->Signal(fence.Get(),1)));
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr); CHECK(event);
    CHECK(SUCCEEDED(fence->SetEventOnCompletion(1,event)));
    CHECK(WaitForSingleObject(event,30000)==WAIT_OBJECT_0); CloseHandle(event);
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));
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
    Rdna2AsyncTextureUploader::TextureUploadJob job{};
    job.destTexture = first.texture.Get();
    job.scarlettDesc = &first.desc;
    job.cpuSrc = first.tiled.data();
    job.currentState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    job.precomputedLayout = &first.layout;
    job.minBytesThreshold = 0;
    UINT callbacks = 0;
    const auto callback = [&](const Rdna2AsyncTextureUploader::BatchCompletion& completion) {
        CHECK(completion.batchResult == S_OK && completion.succeededJobs == 1);
        ++callbacks;
    };
    const auto jobs = std::span<const Rdna2AsyncTextureUploader::TextureUploadJob>(&job, 1);
    auto& auxReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
    const UINT64 executesBeforeReject = async->SnapshotStats().executeCalls;
    const auto rejectWaitFn = +[](ID3D12CommandQueue*) noexcept { return DXGI_ERROR_INVALID_CALL; };
    CHECK(auxReg.RegisterAuxiliaryQueueWait(rejectWaitFn));
    UINT64 dependencyFence = 99;
    bool dependencyWaitFailed = false;
    const HRESULT dependencyHr = async->SubmitBatch(
        jobs, callback, &dependencyFence, nullptr, &dependencyWaitFailed);
    auxReg.UnregisterAuxiliaryQueueWait(rejectWaitFn);
    CHECK(dependencyHr == DXGI_ERROR_INVALID_CALL && dependencyWaitFailed);
    CHECK(dependencyFence == 0 && callbacks == 0);
    CHECK(async->SnapshotStats().executeCalls == executesBeforeReject);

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
    CHECK(elapsed < 3000 && async->SnapshotStats().ringStalls > 0);
    CHECK(async->WaitForFence(secondFence, 30000) == S_OK);
    CHECK(callbacks == 2);
    UINT64 resumedFence = 0;
    CHECK(async->SubmitBatch(jobs, callback, &resumedFence) == S_OK);
    CHECK(resumedFence > secondFence && async->WaitForFence(resumedFence, 30000) == S_OK);
    CHECK(callbacks == 3);
    async->Shutdown();
    std::printf("PASS: saturated detile ring returned E_PENDING in %llu ms, drained and reused slots.\n",
        static_cast<unsigned long long>(elapsed));
    if (sdkDll) FreeLibrary(sdkDll);
    const auto stats=detiler->SnapshotStats();
    CHECK(stats.dispatches>0 && stats.batchCalls>0);
    std::printf("PASS: %zu GPU XOR/additive cases, %zu byte comparisons, %llu production dispatches.\n",
        cases.size(),checked,stats.dispatches);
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
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(event && SUCCEEDED(fence->SetEventOnCompletion(1, event)));
    CHECK(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0);
    CloseHandle(event);
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));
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
        xmem = LoadLibraryW(explicitPath.c_str());
        if (!xmem) {
            return CaseResult::Fail("failed to load explicit --xmem DLL: " + ctx.options->xmemPath);
        }
    } else {
        xmem = GetModuleHandleW(L"xmem.dll");
        if (!xmem) {
            std::wstring exeDir;
            wchar_t exeBuf[MAX_PATH]{};
            const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, ARRAYSIZE(exeBuf));
            if (exeLen > 0u && exeLen < ARRAYSIZE(exeBuf)) {
                exeDir.assign(exeBuf, exeLen);
                const size_t slash = exeDir.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    exeDir.resize(slash + 1u);
                } else {
                    exeDir.clear();
                }
            }
            std::vector<std::wstring> candidates;
            if (!exeDir.empty()) {
                candidates.push_back(exeDir + L"xmem.dll");
                candidates.push_back(exeDir + L"..\\..\\bin\\xmem.dll");
                candidates.push_back(exeDir + L"..\\..\\xmem\\build_ninja\\xmem.dll");
                candidates.push_back(exeDir + L"..\\..\\xmem\\build\\xmem.dll");
            }
            candidates.push_back(L"xmem.dll");
            candidates.push_back(L"..\\..\\bin\\xmem.dll");
            candidates.push_back(L"..\\..\\xmem\\build_ninja\\xmem.dll");
            candidates.push_back(L"..\\..\\xmem\\build\\xmem.dll");
            for (const auto& candidate : candidates) {
                xmem = LoadLibraryW(candidate.c_str());
                if (xmem) break;
            }
        }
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

    auto* cache = uma_upload_detail::ThreadUmaIntervalCache(false);
    CHECK(cache != nullptr);
    const auto& entry = cache[uma_upload_detail::UmaIntervalCacheIndex(static_cast<uintptr_t>(va))];
    CHECK(entry.readable && entry.regionBase <= static_cast<uintptr_t>(va) &&
          entry.regionEnd >= static_cast<uintptr_t>(va) + kTotal &&
          entry.hitsRemaining == uma_upload_detail::kUmaIntervalCacheMultiRegionMaxHits);

    const auto second = uma_upload::QueryUmaRangeStateZeroExcept(va, kTotal);
    CHECK(second.readable && second.state == MEM_COMMIT && second.cpuVa == va);
    CHECK(entry.hitsRemaining == uma_upload_detail::kUmaIntervalCacheMultiRegionMaxHits - 1u);

    std::vector<uint8_t> copyBuf(kTotal, 0u);
    CHECK(SafeReadUmaBytes(mem, copyBuf.data(), kTotal));
    CHECK(std::memcmp(copyBuf.data(), mem, kTotal) == 0);

    // Protecting a middle page PAGE_NOACCESS must be caught by SEH and invalidate the cache slot.
    CHECK(VirtualProtect(mem + 2u * kPage, kPage, PAGE_NOACCESS, &oldProt));
    CHECK(!SafeReadUmaBytes(mem, copyBuf.data(), kTotal));
    CHECK(entry.hitsRemaining == 0u && !entry.readable);
    const auto afterFault = uma_upload::QueryUmaRangeStateZeroExcept(va, kTotal);
    CHECK(!afterFault.readable);

    CHECK(VirtualProtect(mem, kTotal, PAGE_READWRITE, &oldProt));
    CHECK(VirtualFree(mem, 0u, MEM_RELEASE));
    std::puts("PASS: multi-region RO/RW UMA interval cache hits cleanly and invalidates on SEH fault");
}

// Real-GPU end-to-end verification through d3d12_xs.dll proving that unaligned
// raw buffer SRV shadows (both direct-written and CPU-mirror-copied via
// CopyDescriptorsSimple) and unaligned 12-byte typed R32G32B32_UINT buffer SRVs
// (with raw-twin unaligned shadows) pre-sync real live GPU source bytes (never
// all-zero shadows) and refresh across live GPU source buffer mutations.
static void CheckUnalignedRawShadowGpuParity() {
    using Microsoft::WRL::ComPtr;
    const HMODULE xsMod = LoadLibraryExW(
        L"d3d12_xs.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(xsMod != nullptr);
    const auto createDevice = std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
        GetProcAddress(xsMod, "D3D12XboxCreateDevice"));
    const auto serializeRoot = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        GetProcAddress(xsMod, "D3D12SerializeVersionedRootSignature"));
    CHECK(createDevice != nullptr && serializeRoot != nullptr);

    const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = compiler
        ? std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile"))
        : nullptr;
    CHECK(compile != nullptr);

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
    {
        ComPtr<ID3DBlob> csRawBlob;
        ComPtr<ID3DBlob> csTyped3Blob;
        CHECK(SUCCEEDED(compile(kRawCsSrc, sizeof(kRawCsSrc) - 1u, nullptr, nullptr, nullptr,
                                "main", "cs_5_0", 0u, 0u, csRawBlob.GetAddressOf(), nullptr)) && csRawBlob);
        CHECK(SUCCEEDED(compile(kTyped3CsSrc, sizeof(kTyped3CsSrc) - 1u, nullptr, nullptr, nullptr,
                                "main", "cs_5_0", 0u, 0u, csTyped3Blob.GetAddressOf(), nullptr)) && csTyped3Blob);
        csRawBytes.assign(
            static_cast<const uint8_t*>(csRawBlob->GetBufferPointer()),
            static_cast<const uint8_t*>(csRawBlob->GetBufferPointer()) + csRawBlob->GetBufferSize());
        csTyped3Bytes.assign(
            static_cast<const uint8_t*>(csTyped3Blob->GetBufferPointer()),
            static_cast<const uint8_t*>(csTyped3Blob->GetBufferPointer()) + csTyped3Blob->GetBufferSize());
    }
    FreeLibrary(compiler);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* rawDev = nullptr;
    CHECK(SUCCEEDED(createDevice(nullptr, &params, __uuidof(ID3D12Device11), &rawDev)) && rawDev != nullptr);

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

    const FARPROC* devVt = *static_cast<const FARPROC* const*>(rawDev);
    const auto devRelease = std::bit_cast<ReleaseFn>(devVt[2]);
    const auto createQueue = std::bit_cast<CreateQueueFn>(devVt[0x40 / sizeof(FARPROC)]);
    const auto createAlloc = std::bit_cast<CreateAllocFn>(devVt[0x48 / sizeof(FARPROC)]);
    const auto createComputePso = std::bit_cast<CreateComputePsoFn>(devVt[0x58 / sizeof(FARPROC)]);
    const auto createDescHeap = std::bit_cast<CreateDescHeapFn>(devVt[0x70 / sizeof(FARPROC)]);
    const auto getDescInc = std::bit_cast<GetDescIncFn>(devVt[0x78 / sizeof(FARPROC)]);
    const auto createRootSig = std::bit_cast<CreateRootSigFn>(devVt[0x80 / sizeof(FARPROC)]);
    const auto createSrv = std::bit_cast<CreateSrvFn>(devVt[0x90 / sizeof(FARPROC)]);
    const auto createUav = std::bit_cast<CreateUavFn>(devVt[0x98 / sizeof(FARPROC)]);
    const auto copyDescSimple = std::bit_cast<CopyDescSimpleFn>(devVt[0xC0 / sizeof(FARPROC)]);
    const auto createCommitted = std::bit_cast<CreateCommittedFn>(devVt[0xD8 / sizeof(FARPROC)]);
    const auto createPlacedX = std::bit_cast<CreatePlacedXFn>(devVt[0x160 / sizeof(FARPROC)]);
    const auto writeSrvX = std::bit_cast<WriteSrvXFn>(devVt[0x230 / sizeof(FARPROC)]);
    const auto createListX = std::bit_cast<CreateListXFn>(devVt[0x248 / sizeof(FARPROC)]);

    void* const lazyUavMem = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* const staticCoalesceMem = ::VirtualAlloc(nullptr, 256u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(lazyUavMem != nullptr && staticCoalesceMem != nullptr);
    {
        auto* words = static_cast<uint32_t*>(staticCoalesceMem);
        for (uint32_t i = 0u; i < (256u * 1024u) / sizeof(uint32_t); ++i) {
            words[i] = 0xC0A10000u | i;
        }
    }

    {
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(createAlloc(rawDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    IID_PPV_ARGS(alloc.GetAddressOf()))) && alloc);
        ComPtr<ID3D12Device> desktopDev;
        CHECK(SUCCEEDED(alloc->GetDevice(IID_PPV_ARGS(desktopDev.GetAddressOf()))) && desktopDev);

        const D3D12_COMMAND_QUEUE_DESC qDesc{
            D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<IUnknown> queueUnk;
        CHECK(SUCCEEDED(createQueue(rawDev, &qDesc, __uuidof(ID3D12CommandQueue),
                                    reinterpret_cast<void**>(queueUnk.GetAddressOf()))) && queueUnk);
        const FARPROC* qVt = *reinterpret_cast<const FARPROC* const*>(queueUnk.Get());
        const auto execLists = std::bit_cast<ExecListsFn>(qVt[0x50 / sizeof(FARPROC)]);
        const auto signalQ = std::bit_cast<SignalFn>(qVt[0x80 / sizeof(FARPROC)]);

        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(desktopDev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                IID_PPV_ARGS(fence.GetAddressOf()))) && fence);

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
        ComPtr<ID3DBlob> rootBlob;
        ComPtr<ID3D12RootSignature> rootSig;
        CHECK(SUCCEEDED(serializeRoot(&rootDesc, rootBlob.GetAddressOf(), nullptr)) && rootBlob);
        CHECK(SUCCEEDED(createRootSig(rawDev, 0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                      IID_PPV_ARGS(rootSig.GetAddressOf()))) && rootSig);

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.CS = {csRawBytes.data(), csRawBytes.size()};
        ComPtr<ID3D12PipelineState> psoRaw;
        CHECK(SUCCEEDED(createComputePso(rawDev, &psoDesc, IID_PPV_ARGS(psoRaw.GetAddressOf()))) && psoRaw);

        psoDesc.CS = {csTyped3Bytes.data(), csTyped3Bytes.size()};
        ComPtr<ID3D12PipelineState> psoTyped3;
        CHECK(SUCCEEDED(createComputePso(rawDev, &psoDesc, IID_PPV_ARGS(psoTyped3.GetAddressOf()))) && psoTyped3);

        auto makeBuf = [&](D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES initState, ComPtr<ID3D12Resource>& outRes) {
            const D3D12_HEAP_PROPERTIES hp{
                heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC rd{
                D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
            CHECK(SUCCEEDED(createCommitted(rawDev, &hp, D3D12_HEAP_FLAG_NONE, &rd, initState,
                                            nullptr, IID_PPV_ARGS(outRes.GetAddressOf()))) && outRes);
        };
        constexpr UINT64 kSrcBytes = 4096ull;
        constexpr UINT64 kOutBytes = 256ull;
        ComPtr<ID3D12Resource> uploadBuf, srcBuf, outBuf, rbBuf;
        makeBuf(D3D12_HEAP_TYPE_UPLOAD, kSrcBytes, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_GENERIC_READ, uploadBuf);
        makeBuf(D3D12_HEAP_TYPE_DEFAULT, kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON, srcBuf);
        makeBuf(D3D12_HEAP_TYPE_DEFAULT, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON, outBuf);
        makeBuf(D3D12_HEAP_TYPE_READBACK, kOutBytes, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_COPY_DEST, rbBuf);

        auto writeUploadPattern = [&](uint32_t tag) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0u, 0u};
            CHECK(SUCCEEDED(uploadBuf->Map(0u, &noRead, &mapped)) && mapped != nullptr);
            auto* words = static_cast<uint32_t*>(mapped);
            for (uint32_t k = 0u; k < static_cast<uint32_t>(kSrcBytes / sizeof(uint32_t)); ++k) {
                words[k] = tag | k;
            }
            const D3D12_RANGE written{0u, static_cast<SIZE_T>(kSrcBytes)};
            uploadBuf->Unmap(0u, &written);
        };
        writeUploadPattern(0xA55A0000u);

        const D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        const D3D12_DESCRIPTOR_HEAP_DESC visHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        ComPtr<IUnknown> cpuHeapUnk, visHeapUnk;
        CHECK(SUCCEEDED(createDescHeap(rawDev, &cpuHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                       reinterpret_cast<void**>(cpuHeapUnk.GetAddressOf()))) && cpuHeapUnk);
        CHECK(SUCCEEDED(createDescHeap(rawDev, &visHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                       reinterpret_cast<void**>(visHeapUnk.GetAddressOf()))) && visHeapUnk);
        const UINT inc = getDescInc(rawDev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(inc != 0u);
        const FARPROC* cpuHeapVt = *reinterpret_cast<const FARPROC* const*>(cpuHeapUnk.Get());
        const FARPROC* visHeapVt = *reinterpret_cast<const FARPROC* const*>(visHeapUnk.Get());
        const SIZE_T cpuStart = std::bit_cast<HeapCpuStartFn>(cpuHeapVt[9])(cpuHeapUnk.Get());
        const SIZE_T visCpuStart = std::bit_cast<HeapCpuStartFn>(visHeapVt[9])(visHeapUnk.Get());
        const UINT64 visGpuStart = std::bit_cast<HeapGpuStartFn>(visHeapVt[10])(visHeapUnk.Get());
        CHECK(cpuStart != 0u && visCpuStart != 0u && visGpuStart != 0ull);

        const auto cpuAt = [&](UINT s) noexcept { return D3D12_CPU_DESCRIPTOR_HANDLE{cpuStart + SIZE_T{s} * inc}; };
        const auto visCpuAt = [&](UINT s) noexcept { return D3D12_CPU_DESCRIPTOR_HANDLE{visCpuStart + SIZE_T{s} * inc}; };
        const auto visGpuAt = [&](UINT s) noexcept { return visGpuStart + UINT64{s} * inc; };

        // Slot 0 (direct write): unaligned raw buffer SRV at byte offset 20 (FirstElement=5, not 16B aligned).
        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv0{};
        rawSrv0.Format = DXGI_FORMAT_R32_TYPELESS;
        rawSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawSrv0.Buffer.FirstElement = 5u;
        rawSrv0.Buffer.NumElements = 16u;
        rawSrv0.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        createSrv(rawDev, srcBuf.Get(), &rawSrv0, visCpuAt(0u));

        // Slot 2 (CPU-mirror copied via CopyDescriptorsSimple): unaligned raw buffer SRV at byte offset 28.
        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv1 = rawSrv0;
        rawSrv1.Buffer.FirstElement = 7u;
        createSrv(rawDev, srcBuf.Get(), &rawSrv1, cpuAt(0u));
        copyDescSimple(rawDev, 1u, visCpuAt(2u), cpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Slot 3 (CPU-mirror copied): 12-byte typed R32G32B32_UINT SRV at byte offset 12 (unaligned raw twin).
        D3D12_SHADER_RESOURCE_VIEW_DESC typedSrv0{};
        typedSrv0.Format = DXGI_FORMAT_R32G32B32_UINT;
        typedSrv0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        typedSrv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        typedSrv0.Buffer.FirstElement = 1u;
        typedSrv0.Buffer.NumElements = 4u;
        createSrv(rawDev, srcBuf.Get(), &typedSrv0, cpuAt(1u));
        copyDescSimple(rawDev, 1u, visCpuAt(3u), cpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Slot 4 (direct write): 12-byte typed R32G32B32_UINT SRV at byte offset 36 (unaligned raw twin).
        D3D12_SHADER_RESOURCE_VIEW_DESC typedSrv1 = typedSrv0;
        typedSrv1.Buffer.FirstElement = 3u;
        createSrv(rawDev, srcBuf.Get(), &typedSrv1, visCpuAt(4u));

        // Output UAV slices in slots 1, 5, 6, 7.
        auto writeOutUav = [&](UINT slot, UINT firstElem, UINT numElems) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_UINT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.FirstElement = firstElem;
            uav.Buffer.NumElements = numElems;
            createUav(rawDev, outBuf.Get(), nullptr, &uav, visCpuAt(slot));
        };
        writeOutUav(1u, 0u, 16u);
        writeOutUav(5u, 16u, 16u);
        writeOutUav(6u, 32u, 12u);
        writeOutUav(7u, 44u, 12u);

        // Use CreateCommandListX(flags=6) so the list binds the full Scarlett compute/graphics
        // recording vtable (VTableSetComputeRootDescriptorTableX + VTableDispatchX -> RecordUavShadowPreSync).
        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        void* rawList = nullptr;
        CHECK(SUCCEEDED(createListX(rawDev, &listDesc, alloc.Get(), nullptr,
                                    __uuidof(ID3D12GraphicsCommandList), &rawList)) && rawList != nullptr);
        const FARPROC* clVt = *static_cast<const FARPROC* const*>(rawList);
        const auto clRelease = std::bit_cast<ReleaseFn>(clVt[2]);
        const auto clClose = std::bit_cast<CloseFn>(clVt[0x48 / sizeof(FARPROC)]);
        const auto clReset = std::bit_cast<ResetListFn>(clVt[0x50 / sizeof(FARPROC)]);
        const auto clDispatch = std::bit_cast<DispatchFn>(clVt[0x70 / sizeof(FARPROC)]);
        const auto clCopyBuf = std::bit_cast<CopyBufFn>(clVt[0x78 / sizeof(FARPROC)]);
        const auto clSetPso = std::bit_cast<SetPsoFn>(clVt[0xC8 / sizeof(FARPROC)]);
        const auto clBarrier = std::bit_cast<BarrierFn>(clVt[0xD0 / sizeof(FARPROC)]);
        const auto clSetHeaps = std::bit_cast<SetHeapsFn>(clVt[0x100 / sizeof(FARPROC)]);
        const auto clSetRoot = std::bit_cast<SetComputeRootSigFn>(clVt[0x108 / sizeof(FARPROC)]);
        const auto clSetTable = std::bit_cast<SetComputeTableFn>(clVt[0x118 / sizeof(FARPROC)]);

        auto* visHeapArg = reinterpret_cast<ID3D12DescriptorHeap*>(visHeapUnk.Get());
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = outBuf.Get();

        // Pass 1: upload 0xA55A0000|k -> dispatch all 4 views -> verify non-zero exact bytes.
        clCopyBuf(rawList, srcBuf.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
        clSetHeaps(rawList, 1u, &visHeapArg);
        clSetRoot(rawList, rootSig.Get());
        clSetPso(rawList, psoRaw.Get());
        clSetTable(rawList, 0u, visGpuAt(0u));
        clSetTable(rawList, 1u, visGpuAt(1u));
        clDispatch(rawList, 1u, 1u, 1u);
        clSetTable(rawList, 0u, visGpuAt(2u));
        clSetTable(rawList, 1u, visGpuAt(5u));
        clDispatch(rawList, 1u, 1u, 1u);
        clSetPso(rawList, psoTyped3.Get());
        clSetTable(rawList, 0u, visGpuAt(3u));
        clSetTable(rawList, 1u, visGpuAt(6u));
        clDispatch(rawList, 1u, 1u, 1u);
        clSetTable(rawList, 0u, visGpuAt(4u));
        clSetTable(rawList, 1u, visGpuAt(7u));
        clDispatch(rawList, 1u, 1u, 1u);
        clBarrier(rawList, 1u, &uavBarrier);
        clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
        CHECK(SUCCEEDED(clClose(rawList)));

        ID3D12CommandList* execArr[1]{reinterpret_cast<ID3D12CommandList*>(rawList)};
        execLists(queueUnk.Get(), 1u, execArr);
        CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 1ull)));
        CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 1ull, 5000u)));

        auto readbackWords = [&](std::vector<uint32_t>& outWords) {
            void* mapped = nullptr;
            const D3D12_RANGE rd{0u, static_cast<SIZE_T>(kOutBytes)};
            CHECK(SUCCEEDED(rbBuf->Map(0u, &rd, &mapped)) && mapped != nullptr);
            outWords.resize(static_cast<size_t>(kOutBytes / sizeof(uint32_t)));
            std::memcpy(outWords.data(), mapped, static_cast<size_t>(kOutBytes));
            const D3D12_RANGE noWrite{0u, 0u};
            rbBuf->Unmap(0u, &noWrite);
        };
        std::vector<uint32_t> pass1;
        readbackWords(pass1);
        for (uint32_t k = 0u; k < 16u; ++k) {
            CHECK(pass1[0u + k] == (0xA55A0000u | (5u + k)));
            CHECK(pass1[16u + k] == (0xA55A0000u | (7u + k)));
        }
        for (uint32_t k = 0u; k < 12u; ++k) {
            CHECK(pass1[32u + k] == (0xA55A0000u | (3u + k)));
            CHECK(pass1[44u + k] == (0xA55A0000u | (9u + k)));
        }

        // Pass 2: mutate live GPU srcBuf to 0xBEEF0000|k and re-dispatch with the exact same
        // descriptors to prove RecordUavShadowPreSync re-syncs updated source bytes into shadows.
        writeUploadPattern(0xBEEF0000u);
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
        clCopyBuf(rawList, srcBuf.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
        clSetHeaps(rawList, 1u, &visHeapArg);
        clSetRoot(rawList, rootSig.Get());
        clSetPso(rawList, psoRaw.Get());
        clSetTable(rawList, 0u, visGpuAt(0u));
        clSetTable(rawList, 1u, visGpuAt(1u));
        clDispatch(rawList, 1u, 1u, 1u);
        clSetTable(rawList, 0u, visGpuAt(2u));
        clSetTable(rawList, 1u, visGpuAt(5u));
        clDispatch(rawList, 1u, 1u, 1u);
        clBarrier(rawList, 1u, &uavBarrier);
        clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
        CHECK(SUCCEEDED(clClose(rawList)));

        execLists(queueUnk.Get(), 1u, execArr);
        CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 2ull)));
        CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 2ull, 5000u)));

        std::vector<uint32_t> pass2;
        readbackWords(pass2);
        for (uint32_t k = 0u; k < 16u; ++k) {
            CHECK(pass2[0u + k] == (0xBEEF0000u | (5u + k)));
            CHECK(pass2[16u + k] == (0xBEEF0000u | (7u + k)));
        }

        // Pass 3: overflow ring heap (1,000,000 logical descriptors -> dynamicPool_ splits
        // directLimit to 606,783, so slots >= 700,000 are guaranteed overflow slots >= directLimit)
        // exercising:
        // (a) OverflowDescriptorCache miss + cross-slot ring-buffer content-keyed hit,
        // (b) live GPU source mutation coherence on cached overflow shadow entries, and
        // (c) >512 simultaneous unaligned raw buffer shadows (600 distinct unaligned offsets)
        //     in the 16-shard 4,096-entry UnalignedRawBufferShadowPool.
        {
            const D3D12_DESCRIPTOR_HEAP_DESC ovHeapDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            ComPtr<IUnknown> ovHeapUnk;
            CHECK(SUCCEEDED(createDescHeap(rawDev, &ovHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                           reinterpret_cast<void**>(ovHeapUnk.GetAddressOf()))) && ovHeapUnk);
            const FARPROC* ovHeapVt = *reinterpret_cast<const FARPROC* const*>(ovHeapUnk.Get());
            const SIZE_T ovCpuStart = std::bit_cast<HeapCpuStartFn>(ovHeapVt[9])(ovHeapUnk.Get());
            const UINT64 ovGpuStart = std::bit_cast<HeapGpuStartFn>(ovHeapVt[10])(ovHeapUnk.Get());
            CHECK(ovCpuStart != 0u && ovGpuStart != 0ull);
            const auto ovCpuAt = [&](UINT s) noexcept {
                return D3D12_CPU_DESCRIPTOR_HANDLE{ovCpuStart + SIZE_T{s} * inc};
            };
            const auto ovGpuAt = [&](UINT s) noexcept {
                return ovGpuStart + UINT64{s} * inc;
            };
            auto writeOvOutUav = [&](UINT slot, UINT firstElem, UINT numElems) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R32_UINT;
                uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uav.Buffer.FirstElement = firstElem;
                uav.Buffer.NumElements = numElems;
                createUav(rawDev, outBuf.Get(), nullptr, &uav, ovCpuAt(slot));
            };

            // Copy identical unaligned raw SRV (offset 28) and 12B typed SRV (offset 12)
            // into two disjoint overflow slots to verify cross-slot content-keyed reuse.
            constexpr UINT kOvSlotRawA = 700000u;
            constexpr UINT kOvSlotRawB = 700100u;
            constexpr UINT kOvSlotTypA = 700002u;
            constexpr UINT kOvSlotTypB = 700102u;
            copyDescSimple(rawDev, 1u, ovCpuAt(kOvSlotRawA), cpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            copyDescSimple(rawDev, 1u, ovCpuAt(kOvSlotRawB), cpuAt(0u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            copyDescSimple(rawDev, 1u, ovCpuAt(kOvSlotTypA), cpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            copyDescSimple(rawDev, 1u, ovCpuAt(kOvSlotTypB), cpuAt(1u), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            writeOvOutUav(kOvSlotRawA + 1u, 0u, 16u);
            writeOvOutUav(kOvSlotRawB + 1u, 16u, 16u);
            writeOvOutUav(kOvSlotTypA + 1u, 32u, 12u);
            writeOvOutUav(kOvSlotTypB + 1u, 44u, 12u);

            // Populate 600 distinct unaligned raw buffer SRVs (> old 512-entry cap) in overflow slots.
            constexpr UINT kOvStressBase = 701000u;
            constexpr UINT kOvStressCount = 600u;
            for (UINT s = 0u; s < kOvStressCount; ++s) {
                D3D12_SHADER_RESOURCE_VIEW_DESC stressSrv = rawSrv0;
                stressSrv.Buffer.FirstElement = 1u + (s % 3u) + 4u * (s / 3u);
                stressSrv.Buffer.NumElements = 16u;
                createSrv(rawDev, srcBuf.Get(), &stressSrv, ovCpuAt(kOvStressBase + s));
            }
            writeOvOutUav(kOvStressBase + kOvStressCount, 0u, 16u);
            writeOvOutUav(kOvStressBase + kOvStressCount + 1u, 16u, 16u);

            auto* ovHeapArg = reinterpret_cast<ID3D12DescriptorHeap*>(ovHeapUnk.Get());
            auto runOverflowPass = [&](uint32_t tag, UINT64 fenceVal) {
                writeUploadPattern(tag);
                CHECK(SUCCEEDED(alloc->Reset()));
                CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
                clCopyBuf(rawList, srcBuf.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
                clSetHeaps(rawList, 1u, &ovHeapArg);
                clSetRoot(rawList, rootSig.Get());
                clSetPso(rawList, psoRaw.Get());
                clSetTable(rawList, 0u, ovGpuAt(kOvSlotRawA));
                clSetTable(rawList, 1u, ovGpuAt(kOvSlotRawA + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clSetTable(rawList, 0u, ovGpuAt(kOvSlotRawB));
                clSetTable(rawList, 1u, ovGpuAt(kOvSlotRawB + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clSetPso(rawList, psoTyped3.Get());
                clSetTable(rawList, 0u, ovGpuAt(kOvSlotTypA));
                clSetTable(rawList, 1u, ovGpuAt(kOvSlotTypA + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clSetTable(rawList, 0u, ovGpuAt(kOvSlotTypB));
                clSetTable(rawList, 1u, ovGpuAt(kOvSlotTypB + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clBarrier(rawList, 1u, &uavBarrier);
                clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
                CHECK(SUCCEEDED(clClose(rawList)));
                execLists(queueUnk.Get(), 1u, execArr);
                CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), fenceVal)));
                CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), fenceVal, 5000u)));
                std::vector<uint32_t> words;
                readbackWords(words);
                for (uint32_t k = 0u; k < 16u; ++k) {
                    CHECK(words[0u + k] == (tag | (7u + k)));
                    CHECK(words[16u + k] == (tag | (7u + k)));
                }
                for (uint32_t k = 0u; k < 12u; ++k) {
                    CHECK(words[32u + k] == (tag | (3u + k)));
                    CHECK(words[44u + k] == (tag | (3u + k)));
                }
            };
            runOverflowPass(0xCAFE0000u, 3ull);
            runOverflowPass(0x51500000u, 4ull);

            // Verify first (FirstElement=1) and last (FirstElement=799) of the 600 unaligned shadows.
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
            clSetHeaps(rawList, 1u, &ovHeapArg);
            clSetRoot(rawList, rootSig.Get());
            clSetPso(rawList, psoRaw.Get());
            clSetTable(rawList, 0u, ovGpuAt(kOvStressBase));
            clSetTable(rawList, 1u, ovGpuAt(kOvStressBase + kOvStressCount));
            clDispatch(rawList, 1u, 1u, 1u);
            clSetTable(rawList, 0u, ovGpuAt(kOvStressBase + kOvStressCount - 1u));
            clSetTable(rawList, 1u, ovGpuAt(kOvStressBase + kOvStressCount + 1u));
            clDispatch(rawList, 1u, 1u, 1u);
            clBarrier(rawList, 1u, &uavBarrier);
            clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
            CHECK(SUCCEEDED(clClose(rawList)));
            execLists(queueUnk.Get(), 1u, execArr);
            CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 5ull)));
            CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 5ull, 5000u)));
            std::vector<uint32_t> stressWords;
            readbackWords(stressWords);
            for (uint32_t k = 0u; k < 16u; ++k) {
                CHECK(stressWords[0u + k] == (0x51500000u | (1u + k)));
                CHECK(stressWords[16u + k] == (0x51500000u | (799u + k)));
            }

            // Pass 3(d): verify O(1) PurgeOverflowResource selective purge + power-of-2
            // UnalignedRawBufferShadowPool idle-bucket recycling across buffer destruction.
            constexpr UINT kOvTmpSlot = 702000u;
            writeOvOutUav(kOvTmpSlot + 1u, 0u, 16u);
            writeOvOutUav(kOvTmpSlot + 2u, 16u, 16u);
            {
                ComPtr<ID3D12Resource> tmpBufA;
                makeBuf(D3D12_HEAP_TYPE_DEFAULT, kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON, tmpBufA);
                D3D12_SHADER_RESOURCE_VIEW_DESC tmpSrvA = rawSrv0;
                tmpSrvA.Buffer.FirstElement = 9u;
                tmpSrvA.Buffer.NumElements = 16u;
                createSrv(rawDev, tmpBufA.Get(), &tmpSrvA, ovCpuAt(kOvTmpSlot));
                writeUploadPattern(0x77110000u);
                CHECK(SUCCEEDED(alloc->Reset()));
                CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
                clCopyBuf(rawList, tmpBufA.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
                clSetHeaps(rawList, 1u, &ovHeapArg);
                clSetRoot(rawList, rootSig.Get());
                clSetPso(rawList, psoRaw.Get());
                clSetTable(rawList, 0u, ovGpuAt(kOvTmpSlot));
                clSetTable(rawList, 1u, ovGpuAt(kOvTmpSlot + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clBarrier(rawList, 1u, &uavBarrier);
                clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
                CHECK(SUCCEEDED(clClose(rawList)));
                execLists(queueUnk.Get(), 1u, execArr);
                CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 6ull)));
                CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 6ull, 5000u)));
                std::vector<uint32_t> tmpWordsA;
                readbackWords(tmpWordsA);
                for (uint32_t k = 0u; k < 16u; ++k) {
                    CHECK(tmpWordsA[0u + k] == (0x77110000u | (9u + k)));
                }
            } // Destroying tmpBufA triggers ForgetMirroredResource -> O(1) PurgeOverflowResource + shadow recycle.

            {
                ComPtr<ID3D12Resource> tmpBufB;
                makeBuf(D3D12_HEAP_TYPE_DEFAULT, kSrcBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON, tmpBufB);
                D3D12_SHADER_RESOURCE_VIEW_DESC tmpSrvB = rawSrv0;
                tmpSrvB.Buffer.FirstElement = 11u;
                tmpSrvB.Buffer.NumElements = 16u;
                createSrv(rawDev, tmpBufB.Get(), &tmpSrvB, ovCpuAt(kOvTmpSlot));
                writeUploadPattern(0x88220000u);
                CHECK(SUCCEEDED(alloc->Reset()));
                CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
                clCopyBuf(rawList, tmpBufB.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
                clSetHeaps(rawList, 1u, &ovHeapArg);
                clSetRoot(rawList, rootSig.Get());
                clSetPso(rawList, psoRaw.Get());
                clSetTable(rawList, 0u, ovGpuAt(kOvTmpSlot));
                clSetTable(rawList, 1u, ovGpuAt(kOvTmpSlot + 1u));
                clDispatch(rawList, 1u, 1u, 1u);
                // Re-dispatch unrelated cached overflow slot (srcBuf) to verify selective purge.
                clSetTable(rawList, 0u, ovGpuAt(kOvSlotRawA));
                clSetTable(rawList, 1u, ovGpuAt(kOvTmpSlot + 2u));
                clDispatch(rawList, 1u, 1u, 1u);
                clBarrier(rawList, 1u, &uavBarrier);
                clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
                CHECK(SUCCEEDED(clClose(rawList)));
                execLists(queueUnk.Get(), 1u, execArr);
                CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 7ull)));
                CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 7ull, 5000u)));
                std::vector<uint32_t> tmpWordsB;
                readbackWords(tmpWordsB);
                for (uint32_t k = 0u; k < 16u; ++k) {
                    CHECK(tmpWordsB[0u + k] == (0x88220000u | (11u + k)));
                    CHECK(tmpWordsB[16u + k] == (0x51500000u | (7u + k)));
                }
            }
        }

        // Pass 4 (Phase 16): raw WriteShaderResourceViewX at an unaligned 12B-typed offset (+20B,
        // 20 % 12 != 0) inside an unmaterialized lazy ALLOW_UNORDERED_ACCESS CreatePlacedResourceX
        // buffer whose CPU RAM stays all zeros. DecodeBufferSrv must materialize the lazy proxy
        // and emit a 4B-aligned RAW shadow view on the live GPU-written buffer rather than falling
        // through to CPU-zero UmaBufferSlabPool.
        {
            D3D12_RESOURCE_DESC lazyDesc{};
            lazyDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            lazyDesc.Width = kSrcBytes;
            lazyDesc.Height = 1u;
            lazyDesc.DepthOrArraySize = 1u;
            lazyDesc.MipLevels = 1u;
            lazyDesc.Format = DXGI_FORMAT_UNKNOWN;
            lazyDesc.SampleDesc = {1u, 0u};
            lazyDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            lazyDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> lazyUavBuf;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(lazyUavMem),
                &lazyDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(lazyUavBuf.GetAddressOf()))) && lazyUavBuf);

            D3D12_RESOURCE_DESC rawBufDesc{};
            rawBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rawBufDesc.Width = 1024ull;
            rawBufDesc.Height = 1u;
            rawBufDesc.DepthOrArraySize = 1u;
            rawBufDesc.MipLevels = 1u;
            rawBufDesc.Format = DXGI_FORMAT_UNKNOWN;
            rawBufDesc.SampleDesc = {1u, 0u};
            rawBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            alignas(8) uint8_t rawView[64u]{};
            D3D12_SHADER_RESOURCE_VIEW_DESC rawTyped{};
            rawTyped.Format = DXGI_FORMAT_R32G32B32_UINT;
            rawTyped.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            rawTyped.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            rawTyped.Buffer = {0ull, 6u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
            const UINT64 unalignedAddr = reinterpret_cast<UINT64>(lazyUavMem) + 20ull;
            std::memcpy(rawView, &rawTyped, sizeof(rawTyped));
            std::memcpy(rawView + 0x28u, &unalignedAddr, sizeof(unalignedAddr));
            writeSrvX(rawDev, &rawBufDesc, rawView, visCpuAt(8u).ptr);

            // Dispatch 1 runs BEFORE CopyBufferRegion while lazyUavBuf is still an unmaterialized
            // lazy proxy, forcing DecodeBufferSrv through the resolved.proxy + canUnalignedRawShadow
            // path. Dispatch 2 then GPU-copies 0xFACE0000|k into lazyUavBuf (CPU RAM stays all 0)
            // and re-dispatches the exact same descriptor slot to prove it bound the live GPU buffer.
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
            clSetHeaps(rawList, 1u, &visHeapArg);
            clSetRoot(rawList, rootSig.Get());
            clSetPso(rawList, psoTyped3.Get());
            clSetTable(rawList, 0u, visGpuAt(8u));
            clSetTable(rawList, 1u, visGpuAt(1u));
            clDispatch(rawList, 1u, 1u, 1u);
            CHECK(SUCCEEDED(clClose(rawList)));
            execLists(queueUnk.Get(), 1u, execArr);
            CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 8ull)));
            CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 8ull, 5000u)));

            writeUploadPattern(0xFACE0000u);
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
            clCopyBuf(rawList, lazyUavBuf.Get(), 0ull, uploadBuf.Get(), 0ull, kSrcBytes);
            clSetHeaps(rawList, 1u, &visHeapArg);
            clSetRoot(rawList, rootSig.Get());
            clSetPso(rawList, psoTyped3.Get());
            clSetTable(rawList, 0u, visGpuAt(8u));
            clSetTable(rawList, 1u, visGpuAt(1u));
            clDispatch(rawList, 1u, 1u, 1u);
            clBarrier(rawList, 1u, &uavBarrier);
            clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
            CHECK(SUCCEEDED(clClose(rawList)));
            execLists(queueUnk.Get(), 1u, execArr);
            CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 9ull)));
            CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), 9ull, 5000u)));
            std::vector<uint32_t> pass4;
            readbackWords(pass4);
            for (uint32_t k = 0u; k < 12u; ++k) {
                CHECK(pass4[k] == (0xFACE0000u | (5u + k)));
            }
        }

        // Pass 5 (Phase 18): UmaBufferSlabPool coarse 64 KiB static page promotion + multi-page
        // (128 KiB) LargeStaticSpan covering-span reuse across sibling & cross-64KiB-boundary views.
        {
            auto writeRawBufSlice = [&](UINT slot, UINT64 byteOffset, UINT64 spanBytes) {
                D3D12_RESOURCE_DESC rbd{};
                rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rbd.Width = spanBytes;
                rbd.Height = 1u;
                rbd.DepthOrArraySize = 1u;
                rbd.MipLevels = 1u;
                rbd.Format = DXGI_FORMAT_UNKNOWN;
                rbd.SampleDesc = {1u, 0u};
                rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                alignas(8) uint8_t rawView[64u]{};
                D3D12_SHADER_RESOURCE_VIEW_DESC rsrv{};
                rsrv.Format = DXGI_FORMAT_R32_TYPELESS;
                rsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                rsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                rsrv.Buffer = {0ull, static_cast<UINT>(spanBytes / 4ull), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
                const UINT64 va = reinterpret_cast<UINT64>(staticCoalesceMem) + byteOffset;
                std::memcpy(rawView, &rsrv, sizeof(rsrv));
                std::memcpy(rawView + 0x28u, &va, sizeof(va));
                writeSrvX(rawDev, &rbd, rawView, visCpuAt(slot).ptr);
            };
            // Slots 9, 10, 11 share page 0 (slot 10 promotes page 0 to 64 KiB, slot 11 hits cover).
            // Slot 12 uploads a 128 KiB multi-page span [64K..192K), slot 13 straddles the 128K boundary.
            writeRawBufSlice(9u, 0ull, 1024ull);
            writeRawBufSlice(10u, 4096ull, 1024ull);
            writeRawBufSlice(11u, 16384ull, 1024ull);
            writeRawBufSlice(12u, 65536ull, 131072ull);
            writeRawBufSlice(13u, 65536ull + 61440ull, 8192ull);

            struct SliceExpect { UINT slot; uint32_t firstDwordIdx; UINT64 fenceTarget; };
            const SliceExpect checks[] = {
                {9u, 0u, 10ull},
                {10u, 1024u, 11ull},
                {11u, 4096u, 12ull},
                {12u, 16384u, 13ull},
                {13u, 16384u + 15360u, 14ull},
            };
            for (const auto& c : checks) {
                CHECK(SUCCEEDED(alloc->Reset()));
                CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
                clSetHeaps(rawList, 1u, &visHeapArg);
                clSetRoot(rawList, rootSig.Get());
                clSetPso(rawList, psoRaw.Get());
                clSetTable(rawList, 0u, visGpuAt(c.slot));
                clSetTable(rawList, 1u, visGpuAt(1u));
                clDispatch(rawList, 1u, 1u, 1u);
                clBarrier(rawList, 1u, &uavBarrier);
                clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
                CHECK(SUCCEEDED(clClose(rawList)));
                execLists(queueUnk.Get(), 1u, execArr);
                CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), c.fenceTarget)));
                CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), c.fenceTarget, 5000u)));
                std::vector<uint32_t> words;
                readbackWords(words);
                for (uint32_t k = 0u; k < 16u; ++k) {
                    CHECK(words[k] == (0xC0A10000u | (c.firstDwordIdx + k)));
                }
            }
        }

        clRelease(rawList);
    }

    CHECK(devRelease(rawDev) == 0u);
    CHECK(::VirtualFree(lazyUavMem, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(staticCoalesceMem, 0u, MEM_RELEASE) != FALSE);
    std::puts("PASS: real-GPU unaligned raw/raw-twin & 12B typed buffer SRV shadows read exact live source bytes");
}

// End-to-end real-GPU verification on discrete GPUs that:
// (1) GetOrCreatePlaceholderTexture (RGBA8/BC1/BC2/BC3/BC4/BC5/BC7),
// (2) ResolveNeutralDeferredTexResource (lazy unmaterialized Texture2D SRV), and
// (3) uncommitted MEM_RESERVE streaming textures (Reserved BC7 + committed RGBA8)
// all sample neutral mid-gray (~0.5, 0.5, 0.5, 1.0) so BT.601 YCbCr shaders never
// decode (0,0,0) as bright green, while committed real pixels and committed all-black
// non-streaming masks remain untouched.
static void CheckNeutralGrayGpuParity() {
    using Microsoft::WRL::ComPtr;
    const HMODULE xsMod = LoadLibraryExW(
        L"d3d12_xs.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(xsMod != nullptr);
    const auto createDevice = std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
        GetProcAddress(xsMod, "D3D12XboxCreateDevice"));
    const auto serializeRoot = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        GetProcAddress(xsMod, "D3D12SerializeVersionedRootSignature"));
    CHECK(createDevice != nullptr && serializeRoot != nullptr);

    const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = compiler
        ? std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile"))
        : nullptr;
    CHECK(compile != nullptr);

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
    std::vector<uint8_t> csBytes;
    std::vector<uint8_t> csBindlessBytes;
    {
        ComPtr<ID3DBlob> csBlob;
        ComPtr<ID3DBlob> csBindlessBlob;
        CHECK(SUCCEEDED(compile(kSampleCsSrc, sizeof(kSampleCsSrc) - 1u, nullptr, nullptr, nullptr,
                                "main", "cs_5_0", 0u, 0u, csBlob.GetAddressOf(), nullptr)) && csBlob);
        CHECK(SUCCEEDED(compile(kBindlessSampleCsSrc, sizeof(kBindlessSampleCsSrc) - 1u, nullptr, nullptr, nullptr,
                                "main", "cs_5_1", D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES, 0u,
                                csBindlessBlob.GetAddressOf(), nullptr)) && csBindlessBlob);
        csBytes.assign(
            static_cast<const uint8_t*>(csBlob->GetBufferPointer()),
            static_cast<const uint8_t*>(csBlob->GetBufferPointer()) + csBlob->GetBufferSize());
        csBindlessBytes.assign(
            static_cast<const uint8_t*>(csBindlessBlob->GetBufferPointer()),
            static_cast<const uint8_t*>(csBindlessBlob->GetBufferPointer()) + csBindlessBlob->GetBufferSize());
    }
    FreeLibrary(compiler);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* rawDev = nullptr;
    CHECK(SUCCEEDED(createDevice(nullptr, &params, __uuidof(ID3D12Device11), &rawDev)) && rawDev != nullptr);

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

    const FARPROC* devVt = *static_cast<const FARPROC* const*>(rawDev);
    const auto devRelease = std::bit_cast<ReleaseFn>(devVt[2]);
    const auto createQueue = std::bit_cast<CreateQueueFn>(devVt[0x40 / sizeof(FARPROC)]);
    const auto createAlloc = std::bit_cast<CreateAllocFn>(devVt[0x48 / sizeof(FARPROC)]);
    const auto createComputePso = std::bit_cast<CreateComputePsoFn>(devVt[0x58 / sizeof(FARPROC)]);
    const auto createDescHeap = std::bit_cast<CreateDescHeapFn>(devVt[0x70 / sizeof(FARPROC)]);
    const auto getDescInc = std::bit_cast<GetDescIncFn>(devVt[0x78 / sizeof(FARPROC)]);
    const auto createRootSig = std::bit_cast<CreateRootSigFn>(devVt[0x80 / sizeof(FARPROC)]);
    const auto createSrv = std::bit_cast<CreateSrvFn>(devVt[0x90 / sizeof(FARPROC)]);
    const auto createUav = std::bit_cast<CreateUavFn>(devVt[0x98 / sizeof(FARPROC)]);
    const auto createCommitted = std::bit_cast<CreateCommittedFn>(devVt[0xD8 / sizeof(FARPROC)]);
    const auto createPlacedX = std::bit_cast<CreatePlacedXFn>(devVt[0x160 / sizeof(FARPROC)]);
    const auto writeSrvX = std::bit_cast<WriteSrvXFn>(devVt[0x230 / sizeof(FARPROC)]);
    const auto createListX = std::bit_cast<CreateListXFn>(devVt[0x248 / sizeof(FARPROC)]);

    void* const reservePlacedPtr = ::VirtualAlloc(nullptr, 256u * 1024u, MEM_RESERVE, PAGE_NOACCESS);
    void* const reserveStreamPtr = ::VirtualAlloc(nullptr, 256u * 1024u, MEM_RESERVE, PAGE_NOACCESS);
    void* const reserveSrgbStreamPtr = ::VirtualAlloc(nullptr, 256u * 1024u, MEM_RESERVE, PAGE_NOACCESS);
    void* const commitPtr = ::VirtualAlloc(nullptr, 131072u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* const commitZeroStreamPtr = ::VirtualAlloc(nullptr, 4096u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(reservePlacedPtr != nullptr && reserveStreamPtr != nullptr &&
          reserveSrgbStreamPtr != nullptr &&
          commitPtr != nullptr && commitZeroStreamPtr != nullptr);

    D3D12_RESOURCE_DESC partialBc1Desc{};
    partialBc1Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    partialBc1Desc.Width = 512u;
    partialBc1Desc.Height = 512u;
    partialBc1Desc.DepthOrArraySize = 1u;
    partialBc1Desc.MipLevels = 10u;
    partialBc1Desc.Format = DXGI_FORMAT_BC1_UNORM;
    partialBc1Desc.SampleDesc = {1u, 0u};
    partialBc1Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    pc_compat::ScarlettTextureLayout partialBc1Layout{};
    CHECK(pc_compat::ComputeScarlettTextureLayout(partialBc1Desc, partialBc1Layout) == S_OK);
    CHECK(partialBc1Layout.firstTailMip > 0u && partialBc1Layout.firstTailMip < partialBc1Layout.mipLevels);
    CHECK(partialBc1Layout.MinResidentBytes() > 0u && partialBc1Layout.MinResidentBytes() < partialBc1Layout.totalSizeBytes);
    for (UINT m = 0u; m < partialBc1Layout.firstTailMip; ++m) {
        CHECK(partialBc1Layout.mips[m].offsetBytes >= partialBc1Layout.MinResidentBytes());
    }
    const size_t partialAllocBytes = (partialBc1Layout.totalSizeBytes + 65535u) & ~size_t{65535u};
    void* const partialCommitPtr = ::VirtualAlloc(nullptr, partialAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(partialCommitPtr != nullptr);
    {
        // Populate ONLY the packed mip tail [0 .. MinResidentBytes) with solid-red BC1 blocks
        // (RGB565 0xF800 > 0xF000, index 0 -> opaque red (255, 0, 0, 255)); leave top mips 0.
        static constexpr uint8_t kBc1Red[8u] = {0x00u, 0xF8u, 0x00u, 0xF0u, 0x00u, 0x00u, 0x00u, 0x00u};
        auto* dst = static_cast<uint8_t*>(partialCommitPtr);
        for (size_t off = 0u; off + 8u <= partialBc1Layout.MinResidentBytes(); off += 8u) {
            std::memcpy(dst + off, kBc1Red, 8u);
        }
    }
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
        auto* p = static_cast<uint8_t*>(commitPtr);
        for (size_t i = 0u; i < 65536u; i += 4u) {
            p[i + 0u] = 0xE0u;
            p[i + 1u] = 0x20u;
            p[i + 2u] = 0x40u;
            p[i + 3u] = 0xFFu;
        }
        std::memset(p + 65536u, 0, 65536u);
    }

    void* npPtr = nullptr;
    void* npPlacedPtr = nullptr;
    void* smallPtr = nullptr;
    void* bc5TailZeroPtr = nullptr;
    void* bc5UpgradeZeroTailPtr = nullptr;
    void* bc5PartialTailMipPtr = nullptr;
    void* typelessChromaZeroPtr = nullptr;

    {
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(createAlloc(rawDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    IID_PPV_ARGS(alloc.GetAddressOf()))) && alloc);
        ComPtr<ID3D12Device> desktopDev;
        CHECK(SUCCEEDED(alloc->GetDevice(IID_PPV_ARGS(desktopDev.GetAddressOf()))) && desktopDev);

        const D3D12_COMMAND_QUEUE_DESC qDesc{
            D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<IUnknown> queueUnk;
        CHECK(SUCCEEDED(createQueue(rawDev, &qDesc, __uuidof(ID3D12CommandQueue),
                                    reinterpret_cast<void**>(queueUnk.GetAddressOf()))) && queueUnk);
        const FARPROC* qVt = *reinterpret_cast<const FARPROC* const*>(queueUnk.Get());
        const auto execLists = std::bit_cast<ExecListsFn>(qVt[0x50 / sizeof(FARPROC)]);
        const auto signalQ = std::bit_cast<SignalFn>(qVt[0x80 / sizeof(FARPROC)]);

        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(desktopDev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                IID_PPV_ARGS(fence.GetAddressOf()))) && fence);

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
        ComPtr<ID3DBlob> rootBlob;
        ComPtr<ID3D12RootSignature> rootSig;
        CHECK(SUCCEEDED(serializeRoot(&rootDesc, rootBlob.GetAddressOf(), nullptr)) && rootBlob);
        CHECK(SUCCEEDED(createRootSig(rawDev, 0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                      IID_PPV_ARGS(rootSig.GetAddressOf()))) && rootSig);

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.CS = {csBytes.data(), csBytes.size()};
        ComPtr<ID3D12PipelineState> pso;
        CHECK(SUCCEEDED(createComputePso(rawDev, &psoDesc, IID_PPV_ARGS(pso.GetAddressOf()))) && pso);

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
        ComPtr<ID3DBlob> bindlessRootBlob;
        ComPtr<ID3D12RootSignature> bindlessRootSig;
        CHECK(SUCCEEDED(serializeRoot(&bindlessRootDesc, bindlessRootBlob.GetAddressOf(), nullptr)) && bindlessRootBlob);
        CHECK(SUCCEEDED(createRootSig(rawDev, 0u, bindlessRootBlob->GetBufferPointer(),
                                      bindlessRootBlob->GetBufferSize(),
                                      IID_PPV_ARGS(bindlessRootSig.GetAddressOf()))) && bindlessRootSig);
        D3D12_COMPUTE_PIPELINE_STATE_DESC bindlessPsoDesc{};
        bindlessPsoDesc.pRootSignature = bindlessRootSig.Get();
        bindlessPsoDesc.CS = {csBindlessBytes.data(), csBindlessBytes.size()};
        ComPtr<ID3D12PipelineState> bindlessPso;
        CHECK(SUCCEEDED(createComputePso(rawDev, &bindlessPsoDesc, IID_PPV_ARGS(bindlessPso.GetAddressOf()))) && bindlessPso);

        constexpr UINT64 kOutBytes = 64ull;
        ComPtr<ID3D12Resource> outBuf, rbBuf;
        const D3D12_HEAP_PROPERTIES defHp{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_HEAP_PROPERTIES rbHp{
            D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC outDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kOutBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const D3D12_RESOURCE_DESC rbDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kOutBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        CHECK(SUCCEEDED(createCommitted(rawDev, &defHp, D3D12_HEAP_FLAG_NONE, &outDesc,
                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                        IID_PPV_ARGS(outBuf.GetAddressOf()))) && outBuf);
        CHECK(SUCCEEDED(createCommitted(rawDev, &rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(rbBuf.GetAddressOf()))) && rbBuf);

        const D3D12_DESCRIPTOR_HEAP_DESC visHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        ComPtr<IUnknown> visHeapUnk;
        CHECK(SUCCEEDED(createDescHeap(rawDev, &visHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                       reinterpret_cast<void**>(visHeapUnk.GetAddressOf()))) && visHeapUnk);
        const UINT inc = getDescInc(rawDev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(inc != 0u);
        const FARPROC* visHeapVt = *reinterpret_cast<const FARPROC* const*>(visHeapUnk.Get());
        const SIZE_T visCpuStart = std::bit_cast<HeapCpuStartFn>(visHeapVt[9])(visHeapUnk.Get());
        const UINT64 visGpuStart = std::bit_cast<HeapGpuStartFn>(visHeapVt[10])(visHeapUnk.Get());
        const auto visCpuAt = [&](UINT s) noexcept { return D3D12_CPU_DESCRIPTOR_HANDLE{visCpuStart + SIZE_T{s} * inc}; };
        const auto visGpuAt = [&](UINT s) noexcept { return visGpuStart + UINT64{s} * inc; };

        D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
        outUav.Format = DXGI_FORMAT_R32_UINT;
        outUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        outUav.Buffer.FirstElement = 0u;
        outUav.Buffer.NumElements = 16u;
        createUav(rawDev, outBuf.Get(), nullptr, &outUav, visCpuAt(0u));

        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        void* rawList = nullptr;
        CHECK(SUCCEEDED(createListX(rawDev, &listDesc, alloc.Get(), nullptr,
                                    __uuidof(ID3D12GraphicsCommandList), &rawList)) && rawList != nullptr);
        const FARPROC* clVt = *static_cast<const FARPROC* const*>(rawList);
        const auto clRelease = std::bit_cast<ReleaseFn>(clVt[2]);
        const auto clClose = std::bit_cast<CloseFn>(clVt[0x48 / sizeof(FARPROC)]);
        const auto clReset = std::bit_cast<ResetListFn>(clVt[0x50 / sizeof(FARPROC)]);
        const auto clDispatch = std::bit_cast<DispatchFn>(clVt[0x70 / sizeof(FARPROC)]);
        const auto clCopyBuf = std::bit_cast<CopyBufFn>(clVt[0x78 / sizeof(FARPROC)]);
        const auto clSetPso = std::bit_cast<SetPsoFn>(clVt[0xC8 / sizeof(FARPROC)]);
        const auto clBarrier = std::bit_cast<BarrierFn>(clVt[0xD0 / sizeof(FARPROC)]);
        const auto clSetHeaps = std::bit_cast<SetHeapsFn>(clVt[0x100 / sizeof(FARPROC)]);
        const auto clSetRoot = std::bit_cast<SetComputeRootSigFn>(clVt[0x108 / sizeof(FARPROC)]);
        const auto clSetTable = std::bit_cast<SetComputeTableFn>(clVt[0x118 / sizeof(FARPROC)]);
        CHECK(SUCCEEDED(clClose(rawList)));

        auto* visHeapArg = reinterpret_cast<ID3D12DescriptorHeap*>(visHeapUnk.Get());
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = outBuf.Get();
        UINT64 fenceVal = 0ull;

        auto runSample = [&](UINT srvSlot, uint32_t outVals[7]) {
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
            clSetHeaps(rawList, 1u, &visHeapArg);
            clSetRoot(rawList, rootSig.Get());
            clSetPso(rawList, pso.Get());
            clSetTable(rawList, 0u, visGpuAt(srvSlot));
            clSetTable(rawList, 1u, visGpuAt(0u));
            clDispatch(rawList, 1u, 1u, 1u);
            clBarrier(rawList, 1u, &uavBarrier);
            clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
            CHECK(SUCCEEDED(clClose(rawList)));
            ID3D12CommandList* execArr[1]{reinterpret_cast<ID3D12CommandList*>(rawList)};
            execLists(queueUnk.Get(), 1u, execArr);
            ++fenceVal;
            CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), fenceVal)));
            CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), fenceVal, 5000u)));
            void* mapped = nullptr;
            const D3D12_RANGE rd{0u, static_cast<SIZE_T>(kOutBytes)};
            CHECK(SUCCEEDED(rbBuf->Map(0u, &rd, &mapped)) && mapped != nullptr);
            std::memcpy(outVals, mapped, sizeof(uint32_t) * 7u);
            const D3D12_RANGE noWrite{0u, 0u};
            rbBuf->Unmap(0u, &noWrite);
        };

        auto writeRawTex2dSrv = [&](UINT slot, DXGI_FORMAT resFmt, UINT width, UINT height,
                                    UINT16 mips, UINT64 titleAddr,
                                    DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN,
                                    UINT mostDetailedMip = 0u,
                                    UINT srvMipLevels = 0u) {
            D3D12_RESOURCE_DESC rdesc{};
            rdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rdesc.Width = width;
            rdesc.Height = height;
            rdesc.DepthOrArraySize = 1u;
            rdesc.MipLevels = mips;
            rdesc.Format = resFmt;
            rdesc.SampleDesc = {1u, 0u};
            rdesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            alignas(8) uint8_t rawView[64u]{};
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = (viewFmt != DXGI_FORMAT_UNKNOWN) ? viewFmt : resFmt;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            const UINT effSrvMips = (srvMipLevels != 0u) ? srvMipLevels : (static_cast<UINT>(mips) - mostDetailedMip);
            srv.Texture2D = {mostDetailedMip, effSrvMips, 0u, 0.0f};
            std::memcpy(rawView, &srv, sizeof(srv));
            std::memcpy(rawView + 0x28u, &titleAddr, sizeof(titleAddr));
            writeSrvX(rawDev, &rdesc, rawView, visCpuAt(slot).ptr);
        };

        auto assertNeutralGrayRgb = [&](const char* label, const uint32_t v[7], uint32_t expectedAlpha = 0u) {
            const bool ok =
                (v[0] >= 126u && v[0] <= 132u) &&
                (v[1] >= 126u && v[1] <= 132u) &&
                (v[2] >= 126u && v[2] <= 132u) &&
                (v[3] == expectedAlpha) &&
                (v[4] >= 124u && v[4] <= 134u) &&
                (v[5] >= 124u && v[5] <= 134u) &&
                (v[6] >= 124u && v[6] <= 134u);
            if (!ok) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[%s]: rgba=(%u,%u,%u,%u expA=%u) ycbcr=(%u,%u,%u)\n",
                             label, v[0], v[1], v[2], v[3], expectedAlpha, v[4], v[5], v[6]);
            }
            CHECK(ok);
        };

        // 1) Shared placeholder textures (unmapped MEM_FREE address) across RGBA8/BC1/BC2/BC3/BC4/BC5/BC7.
        UINT nextSlot = 1u;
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
            const UINT slot = nextSlot++;
            writeRawTex2dSrv(slot, tc.fmt, 256u, 256u, 1u, unmappedFreeVa);
            uint32_t vals[7]{};
            runSample(slot, vals);
            const uint32_t expA =
                (tc.fmt == DXGI_FORMAT_BC1_UNORM || tc.fmt == DXGI_FORMAT_BC1_UNORM_SRGB) ? 255u : 0u;
            assertNeutralGrayRgb(tc.name, vals, expA);
        }
        {
            const UINT bc4Slot = nextSlot++;
            writeRawTex2dSrv(bc4Slot, DXGI_FORMAT_BC4_UNORM, 256u, 256u, 1u, unmappedFreeVa);
            uint32_t vals[7]{};
            runSample(bc4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[placeholder_BC4]: r=%u\n", vals[0]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);

            const UINT bc5Slot = nextSlot++;
            writeRawTex2dSrv(bc5Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 1u, unmappedFreeVa);
            runSample(bc5Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[placeholder_BC5]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);
            CHECK(vals[1] >= 126u && vals[1] <= 130u);
        }

        // 2) Lazy unmaterialized CreatePlacedResourceX Texture2D SRV (ResolveNeutralDeferredTexResource)
        // sampled via unbounded SM 5.1 bindless descriptor table beyond the root-table sync prefix
        // (matching direct bindless ResourceDescriptorHeap access without force-materializing the RT).
        {
            D3D12_RESOURCE_DESC placedDesc{};
            placedDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            placedDesc.Width = 256ull;
            placedDesc.Height = 256u;
            placedDesc.DepthOrArraySize = 1u;
            placedDesc.MipLevels = 1u;
            placedDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            placedDesc.SampleDesc = {1u, 0u};
            placedDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            placedDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ComPtr<ID3D12Resource> placedTex;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reservePlacedPtr),
                &placedDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(placedTex.GetAddressOf()))) && placedTex);
            D3D12_SHADER_RESOURCE_VIEW_DESC placedSrv{};
            placedSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            placedSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            placedSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            placedSrv.Texture2D = {0u, 1u, 0u, 0.0f};
            constexpr UINT kBindlessLazySlot = 700u;
            createSrv(rawDev, placedTex.Get(), &placedSrv, visCpuAt(kBindlessLazySlot));
            CHECK(SUCCEEDED(alloc->Reset()));
            CHECK(SUCCEEDED(clReset(rawList, alloc.Get(), nullptr)));
            clSetHeaps(rawList, 1u, &visHeapArg);
            clSetRoot(rawList, bindlessRootSig.Get());
            clSetPso(rawList, bindlessPso.Get());
            clSetTable(rawList, 0u, visGpuAt(1u));
            clSetTable(rawList, 1u, visGpuAt(0u));
            clDispatch(rawList, 1u, 1u, 1u);
            clBarrier(rawList, 1u, &uavBarrier);
            clCopyBuf(rawList, rbBuf.Get(), 0ull, outBuf.Get(), 0ull, kOutBytes);
            CHECK(SUCCEEDED(clClose(rawList)));
            ID3D12CommandList* execArr[1]{reinterpret_cast<ID3D12CommandList*>(rawList)};
            execLists(queueUnk.Get(), 1u, execArr);
            ++fenceVal;
            CHECK(SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), fenceVal)));
            CHECK(SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), fenceVal, 5000u)));
            uint32_t vals[7]{};
            void* mapped = nullptr;
            const D3D12_RANGE rd{0u, static_cast<SIZE_T>(kOutBytes)};
            CHECK(SUCCEEDED(rbBuf->Map(0u, &rd, &mapped)) && mapped != nullptr);
            std::memcpy(vals, mapped, sizeof(uint32_t) * 7u);
            const D3D12_RANGE noWrite{0u, 0u};
            rbBuf->Unmap(0u, &noWrite);
            assertNeutralGrayRgb("lazy_placed_ResolveNeutralDeferredTex", vals);
        }

        // 3) Uncommitted MEM_RESERVE streaming textures (Reserved BC7 + non-Reserved RGBA8).
        {
            const UINT bc7StreamSlot = nextSlot++;
            writeRawTex2dSrv(bc7StreamSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(reserveStreamPtr));
            uint32_t vals[7]{};
            runSample(bc7StreamSlot, vals);
            assertNeutralGrayRgb("mem_reserve_BC7_reserved", vals);

            const UINT rgbaStreamSlot = nextSlot++;
            writeRawTex2dSrv(rgbaStreamSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u,
                             reinterpret_cast<UINT64>(reserveStreamPtr) + 131072ull);
            runSample(rgbaStreamSlot, vals);
            assertNeutralGrayRgb("mem_reserve_RGBA8_committed", vals);
        }

        // 4) Committed real pixels and genuine committed all-black non-streaming masks stay exact.
        {
            const UINT realSlot = nextSlot++;
            writeRawTex2dSrv(realSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u,
                             reinterpret_cast<UINT64>(commitPtr));
            uint32_t vals[7]{};
            runSample(realSlot, vals);
            CHECK(vals[0] == 0xE0u && vals[1] == 0x20u && vals[2] == 0x40u && vals[3] == 0xFFu);

            const UINT blackSlot = nextSlot++;
            writeRawTex2dSrv(blackSlot, DXGI_FORMAT_R8G8B8A8_UNORM, 32u, 32u, 1u,
                             reinterpret_cast<UINT64>(commitPtr) + 65536ull);
            runSample(blackSlot, vals);
            CHECK(vals[0] == 0u && vals[1] == 0u && vals[2] == 0u && vals[3] == 0u);
        }

        // 5) Committed (MEM_COMMIT) all-zero streaming/BC textures (Reserved multi-mip BC7,
        //    typeless BC5_TYPELESS/BC5_UNORM view hint, and non-Reserved 1-mip BC7) seed neutral gray.
        {
            uint32_t vals[7]{};
            const UINT64 zBase = reinterpret_cast<UINT64>(commitZeroStreamPtr);

            const UINT commitZeroBc7MipsSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroBc7MipsSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 9u, zBase);
            runSample(commitZeroBc7MipsSlot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC7_reserved", vals);

            const UINT commitZeroBc5TypelessSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroBc5TypelessSlot, DXGI_FORMAT_BC5_TYPELESS, 256u, 256u, 9u,
                             zBase + 262144ull, DXGI_FORMAT_BC5_UNORM);
            runSample(commitZeroBc5TypelessSlot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[mem_commit_zero_BC5_TYPELESS]: rg=(%u,%u)\n",
                             vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);
            CHECK(vals[1] >= 126u && vals[1] <= 130u);

            const UINT commitZeroBc7SingleSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroBc7SingleSlot, DXGI_FORMAT_BC7_UNORM, 256u, 256u, 1u,
                             zBase + 524288ull);
            runSample(commitZeroBc7SingleSlot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC7_1mip", vals);

            const UINT commitZeroRg8SmallSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroRg8SmallSlot, DXGI_FORMAT_R8G8_UNORM, 32u, 32u, 1u,
                             zBase + 655360ull);
            runSample(commitZeroRg8SmallSlot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[mem_commit_zero_RG8_small]: rg=(%u,%u)\n",
                             vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);
            CHECK(vals[1] >= 126u && vals[1] <= 130u);

            const UINT commitZeroBc1SmallSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroBc1SmallSlot, DXGI_FORMAT_BC1_UNORM, 32u, 32u, 1u,
                             zBase + 720896ull);
            runSample(commitZeroBc1SmallSlot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC1_small_1mip", vals, 255u);

            const UINT commitZeroRg16SmallSlot = nextSlot++;
            writeRawTex2dSrv(commitZeroRg16SmallSlot, DXGI_FORMAT_R16G16_UNORM, 32u, 32u, 1u,
                             zBase + 753664ull);
            runSample(commitZeroRg16SmallSlot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[mem_commit_zero_RG16_small]: rg=(%u,%u)\n",
                             vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);
            CHECK(vals[1] >= 126u && vals[1] <= 130u);
        }

        // 6) Committed partial-zero multi-mip BC1 streaming texture (all-zero top mips,
        //    solid-red mip tail) clamps MinLOD to the resident tail instead of exposing (0,0,0).
        {
            uint32_t vals[7]{};
            const UINT partialSlot = nextSlot++;
            writeRawTex2dSrv(partialSlot, DXGI_FORMAT_BC1_UNORM, 512u, 512u, 10u,
                             reinterpret_cast<UINT64>(partialCommitPtr));
            runSample(partialSlot, vals);
            if (!(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[partial_zero_top_mips_BC1]: rgba=(%u,%u,%u,%u)\n",
                             vals[0], vals[1], vals[2], vals[3]);
            }
            CHECK(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);
        }

        // 7) Placed non-RT/DS BC7 texture over committed all-zero RAM (UploadInitialUmaCpuContents)
        //    seeds neutral mid-gray instead of leaving (0,0,0,0) before async XCRDAPI writes arrive.
        {
            D3D12_RESOURCE_DESC placedBc7Desc{};
            placedBc7Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            placedBc7Desc.Width = 256ull;
            placedBc7Desc.Height = 256u;
            placedBc7Desc.DepthOrArraySize = 1u;
            placedBc7Desc.MipLevels = 9u;
            placedBc7Desc.Format = DXGI_FORMAT_BC7_UNORM;
            placedBc7Desc.SampleDesc = {1u, 0u};
            placedBc7Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            placedBc7Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            ComPtr<ID3D12Resource> placedBc7;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(commitZeroStreamPtr) + 786432ull,
                &placedBc7Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(placedBc7.GetAddressOf()))) && placedBc7);
            D3D12_SHADER_RESOURCE_VIEW_DESC placedBc7Srv{};
            placedBc7Srv.Format = DXGI_FORMAT_BC7_UNORM;
            placedBc7Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            placedBc7Srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            placedBc7Srv.Texture2D = {0u, 9u, 0u, 0.0f};
            const UINT placedBc7Slot = nextSlot++;
            createSrv(rawDev, placedBc7.Get(), &placedBc7Srv, visCpuAt(placedBc7Slot));
            uint32_t vals[7]{};
            runSample(placedBc7Slot, vals);
            assertNeutralGrayRgb("placed_commit_zero_BC7", vals);

            // Placed BC5_TYPELESS and BC4_TYPELESS (typeless desc, no typed view hint at creation):
            // ResolveNeutralGrayCopyFormat must default to BC5_UNORM / BC4_UNORM so placed YCbCr
            // chroma and octahedral atlases seed neutral gray instead of reading (0,0) -> neon green.
            D3D12_RESOURCE_DESC placedBc5Desc = placedBc7Desc;
            placedBc5Desc.Format = DXGI_FORMAT_BC5_TYPELESS;
            ComPtr<ID3D12Resource> placedBc5;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(commitZeroStreamPtr) + 1024ull * 1024ull,
                &placedBc5Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(placedBc5.GetAddressOf()))) && placedBc5);
            D3D12_SHADER_RESOURCE_VIEW_DESC placedBc5Srv = placedBc7Srv;
            placedBc5Srv.Format = DXGI_FORMAT_BC5_UNORM;
            const UINT placedBc5Slot = nextSlot++;
            createSrv(rawDev, placedBc5.Get(), &placedBc5Srv, visCpuAt(placedBc5Slot));
            runSample(placedBc5Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[placed_commit_zero_BC5_TYPELESS]: rg=(%u,%u)\n",
                             vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);

            D3D12_RESOURCE_DESC placedBc4Desc = placedBc7Desc;
            placedBc4Desc.Format = DXGI_FORMAT_BC4_TYPELESS;
            ComPtr<ID3D12Resource> placedBc4;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(commitZeroStreamPtr) + 1280ull * 1024ull,
                &placedBc4Desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(placedBc4.GetAddressOf()))) && placedBc4);
            D3D12_SHADER_RESOURCE_VIEW_DESC placedBc4Srv = placedBc7Srv;
            placedBc4Srv.Format = DXGI_FORMAT_BC4_UNORM;
            const UINT placedBc4Slot = nextSlot++;
            createSrv(rawDev, placedBc4.Get(), &placedBc4Srv, visCpuAt(placedBc4Slot));
            runSample(placedBc4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[placed_commit_zero_BC4_TYPELESS]: r=%u\n",
                             vals[0]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u);
        }

        // 8) Multi-pattern async neutral-gray burst: queue 8 distinct-format placed textures
        //    back-to-back without any intermediate CPU flush, then verify cross-queue GPU ordering
        //    delivers exact neutral gray for every format (zero staging overwrite or race).
        {
            struct AsyncBurstCase {
                DXGI_FORMAT resFmt;
                DXGI_FORMAT srvFmt;
                UINT channels;
                const char* label;
            };
            const AsyncBurstCase cases[] = {
                {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, 4u, "async_burst_BC7_0"},
                {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, 2u, "async_burst_BC5_TYPELESS"},
                {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, 1u, "async_burst_BC4_TYPELESS"},
                {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, 4u, "async_burst_BC1"},
                {DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, 2u, "async_burst_RG8"},
                {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, "async_burst_RGBA8"},
                {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, 4u, "async_burst_BC3"},
                {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, 4u, "async_burst_BC7_TYPELESS"},
            };
            constexpr size_t kBurstCount = sizeof(cases) / sizeof(cases[0]);
            ComPtr<ID3D12Resource> burstRes[kBurstCount];
            UINT burstSlots[kBurstCount]{};
            for (size_t i = 0u; i < kBurstCount; ++i) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                bd.Width = 64ull;
                bd.Height = 64u;
                bd.DepthOrArraySize = 1u;
                bd.MipLevels = 7u;
                bd.Format = cases[i].resFmt;
                bd.SampleDesc = {1u, 0u};
                bd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                bd.Flags = D3D12_RESOURCE_FLAG_NONE;
                const UINT64 va = reinterpret_cast<UINT64>(commitZeroStreamPtr) +
                    (1536ull + static_cast<UINT64>(i) * 256ull) * 1024ull;
                CHECK(SUCCEEDED(createPlacedX(
                    rawDev, va, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(burstRes[i].GetAddressOf()))) && burstRes[i]);
                D3D12_SHADER_RESOURCE_VIEW_DESC bsrv{};
                bsrv.Format = cases[i].srvFmt;
                bsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                bsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                bsrv.Texture2D = {0u, 7u, 0u, 0.0f};
                burstSlots[i] = nextSlot++;
                createSrv(rawDev, burstRes[i].Get(), &bsrv, visCpuAt(burstSlots[i]));
            }
            for (size_t i = 0u; i < kBurstCount; ++i) {
                uint32_t vals[7]{};
                runSample(burstSlots[i], vals);
                if (cases[i].channels == 4u) {
                    const uint32_t expA = (cases[i].resFmt == DXGI_FORMAT_BC1_UNORM) ? 255u : 0u;
                    assertNeutralGrayRgb(cases[i].label, vals, expA);
                } else if (cases[i].channels == 2u) {
                    CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
                } else {
                    CHECK(vals[0] >= 126u && vals[0] <= 130u);
                }
            }
        }

        // 9) Non-pow2 300x300 9-mip BC7 streaming texture with all-zero mip 0 and solid-red
        //    mips [1..8] (mip 1 is 150x150, non-multiple-of-4 BC): verifies neither Reserved
        //    Resource streaming nor placed non-Reserved creation exposes zero mip 0 as neon green.
        {
            D3D12_RESOURCE_DESC npDesc{};
            npDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            npDesc.Width = 300ull;
            npDesc.Height = 300u;
            npDesc.DepthOrArraySize = 1u;
            npDesc.MipLevels = 9u;
            npDesc.Format = DXGI_FORMAT_BC7_UNORM;
            npDesc.SampleDesc = {1u, 0u};
            npDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            npDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            pc_compat::ScarlettTextureLayout npLayout{};
            CHECK(pc_compat::ComputeScarlettTextureLayout(npDesc, npLayout) == S_OK);
            CHECK(!npLayout.mips[0].inMipTail && npLayout.mips[0].offsetBytes > 0u &&
                  npLayout.mips[0].offsetBytes >= npLayout.MinResidentBytes());
            const size_t npAllocBytes = (npLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
            npPtr = ::VirtualAlloc(nullptr, npAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(npPtr != nullptr);

            // BC7 Mode 6 solid red: R0=R1=127, G0=G1=0, B0=B1=0, A0=A1=127, P0=P1=1 -> (255, 1, 1, 255).
            std::array<uint8_t, 16u> bc7Red{};
            UINT bitPos = 0u;
            const auto writeBits = [&](uint32_t value, UINT count) noexcept {
                for (UINT b = 0u; b < count; ++b, ++bitPos) {
                    if ((value >> b) & 1u) {
                        bc7Red[bitPos >> 3u] = static_cast<uint8_t>(bc7Red[bitPos >> 3u] | (1u << (bitPos & 7u)));
                    }
                }
            };
            writeBits(0x40u, 7u);
            writeBits(127u, 7u); writeBits(127u, 7u);
            writeBits(0u, 7u);   writeBits(0u, 7u);
            writeBits(0u, 7u);   writeBits(0u, 7u);
            writeBits(127u, 7u); writeBits(127u, 7u);
            writeBits(1u, 1u);   writeBits(1u, 1u);

            auto* dst = static_cast<uint8_t*>(npPtr);
            for (size_t off = 0u; off + 16u <= npLayout.mips[0].offsetBytes; off += 16u) {
                std::memcpy(dst + off, bc7Red.data(), 16u);
            }

            // (a) Raw UMA streaming path (Reserved on Tier 2+, partialZeroHeadSplit fallback otherwise):
            //     must sample either solid red mip 1 or neutral gray mip 0, NEVER (0,0,0) green.
            const UINT npRawSlot = nextSlot++;
            writeRawTex2dSrv(npRawSlot, DXGI_FORMAT_BC7_UNORM, 300u, 300u, 9u,
                             reinterpret_cast<UINT64>(npPtr));
            uint32_t vals[7]{};
            runSample(npRawSlot, vals);
            const bool isRed = (vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);
            const bool isGray = (vals[0] >= 120u && vals[0] <= 136u &&
                                 vals[1] >= 120u && vals[1] <= 136u &&
                                 vals[2] >= 120u && vals[2] <= 136u);
            if (!isRed && !isGray) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[nonpow2_300_BC7_raw]: rgba=(%u,%u,%u,%u)\n",
                             vals[0], vals[1], vals[2], vals[3]);
            }
            CHECK(isRed || isGray);

            // (b) Placed resource path at a distinct VA: mip 0 must be seeded neutral gray while
            //     mips [1..8] carry solid red (never zero-overwritten).
            npPlacedPtr = ::VirtualAlloc(nullptr, npAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(npPlacedPtr != nullptr);
            std::memcpy(npPlacedPtr, npPtr, npLayout.mips[0].offsetBytes);
            ComPtr<ID3D12Resource> npPlaced;
            CHECK(SUCCEEDED(createPlacedX(
                rawDev, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(npPlacedPtr),
                &npDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(npPlaced.GetAddressOf()))) && npPlaced);
            D3D12_SHADER_RESOURCE_VIEW_DESC npSrv{};
            npSrv.Format = DXGI_FORMAT_BC7_UNORM;
            npSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            npSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            npSrv.Texture2D = {0u, 9u, 0u, 0.0f};
            const UINT npPlacedSlot = nextSlot++;
            createSrv(rawDev, npPlaced.Get(), &npSrv, visCpuAt(npPlacedSlot));
            runSample(npPlacedSlot, vals);
            assertNeutralGrayRgb("nonpow2_300_BC7_placed_mip0", vals);

            D3D12_SHADER_RESOURCE_VIEW_DESC npSrvMip1 = npSrv;
            npSrvMip1.Texture2D = {1u, 8u, 0u, 0.0f};
            const UINT npPlacedMip1Slot = nextSlot++;
            createSrv(rawDev, npPlaced.Get(), &npSrvMip1, visCpuAt(npPlacedMip1Slot));
            runSample(npPlacedMip1Slot, vals);
            CHECK(vals[0] >= 245u && vals[1] <= 10u && vals[2] <= 10u && vals[3] == 255u);

            npPlaced.Reset();
        }

        // 10) Small (< 128 KiB) multi-mip 128x128 8-mip BC7 texture with all-zero mip 0 and
        //     solid-red mips [1..7]: verifies partialZeroHeadSplit seeds neutral gray into mip 0
        //     instead of uploading (0,0,0) neon green, and a second sample preserves neutral gray.
        {
            D3D12_RESOURCE_DESC smallDesc{};
            smallDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            smallDesc.Width = 128ull;
            smallDesc.Height = 128u;
            smallDesc.DepthOrArraySize = 1u;
            smallDesc.MipLevels = 8u;
            smallDesc.Format = DXGI_FORMAT_BC7_UNORM;
            smallDesc.SampleDesc = {1u, 0u};
            smallDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            smallDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            pc_compat::ScarlettTextureLayout smallLayout{};
            CHECK(pc_compat::ComputeScarlettTextureLayout(smallDesc, smallLayout) == S_OK);
            CHECK(smallLayout.totalSizeBytes < 128u * 1024u &&
                  !smallLayout.mips[0].inMipTail && smallLayout.mips[0].offsetBytes > 0u);
            const size_t smallAllocBytes = (smallLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
            smallPtr = ::VirtualAlloc(nullptr, smallAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(smallPtr != nullptr);

            // Populate ONLY mips [1..7] [0 .. mips[0].offsetBytes) with BC7 Mode 6 solid red;
            // leave mip 0 all-zero to mimic streamed small foliage/chroma atlases.
            std::array<uint8_t, 16u> bc7Red{};
            UINT bitPos = 0u;
            const auto writeBits = [&](uint32_t value, UINT count) noexcept {
                for (UINT b = 0u; b < count; ++b, ++bitPos) {
                    if ((value >> b) & 1u) {
                        bc7Red[bitPos >> 3u] = static_cast<uint8_t>(bc7Red[bitPos >> 3u] | (1u << (bitPos & 7u)));
                    }
                }
            };
            writeBits(0x40u, 7u);
            writeBits(127u, 7u); writeBits(127u, 7u);
            writeBits(0u, 7u);   writeBits(0u, 7u);
            writeBits(0u, 7u);   writeBits(0u, 7u);
            writeBits(127u, 7u); writeBits(127u, 7u);
            writeBits(1u, 1u);   writeBits(1u, 1u);
            auto* dst = static_cast<uint8_t*>(smallPtr);
            for (size_t off = 0u; off + 16u <= smallLayout.mips[0].offsetBytes; off += 16u) {
                std::memcpy(dst + off, bc7Red.data(), 16u);
            }

            const UINT smallSlot = nextSlot++;
            writeRawTex2dSrv(smallSlot, DXGI_FORMAT_BC7_UNORM, 128u, 128u, 8u,
                             reinterpret_cast<UINT64>(smallPtr));
            uint32_t vals[7]{};
            runSample(smallSlot, vals);
            assertNeutralGrayRgb("small_multimip_zero_head_BC7_first", vals);
            runSample(smallSlot, vals);
            assertNeutralGrayRgb("small_multimip_zero_head_BC7_recheck", vals);
        }

        // 11) Phase 18: 256x256 9-mip BC5_UNORM texture with populated mip 0 (RG=255) and
        //     all-zero coarser mips/tail [1..8]: verifies HasAnyZeroOrUnreadableMipOrSlice
        //     pre-seeds neutral gray before UploadTextureNow(skipZero=true) so mip 0 reads real
        //     pixels while distant mip 4 reads neutral mid-gray RG (128,128), NEVER (0,0) green.
        {
            D3D12_RESOURCE_DESC bc5Desc{};
            bc5Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            bc5Desc.Width = 256ull;
            bc5Desc.Height = 256u;
            bc5Desc.DepthOrArraySize = 1u;
            bc5Desc.MipLevels = 9u;
            bc5Desc.Format = DXGI_FORMAT_BC5_UNORM;
            bc5Desc.SampleDesc = {1u, 0u};
            bc5Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            bc5Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            pc_compat::ScarlettTextureLayout bc5Layout{};
            CHECK(pc_compat::ComputeScarlettTextureLayout(bc5Desc, bc5Layout) == S_OK);
            CHECK(!bc5Layout.mips[0].inMipTail && bc5Layout.mips[0].offsetBytes > 0u);
            const size_t bc5AllocBytes = (bc5Layout.totalSizeBytes + 65535u) & ~size_t{65535u};
            bc5TailZeroPtr = ::VirtualAlloc(nullptr, bc5AllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(bc5TailZeroPtr != nullptr);

            // Populate ONLY mip 0 [mips[0].offsetBytes .. totalSizeBytes) with solid-max BC5 blocks.
            static constexpr uint8_t kBc5Max[16u] = {
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
            auto* dst = static_cast<uint8_t*>(bc5TailZeroPtr);
            for (size_t off = bc5Layout.mips[0].offsetBytes; off + 16u <= bc5Layout.totalSizeBytes; off += 16u) {
                std::memcpy(dst + off, kBc5Max, 16u);
            }

            const UINT bc5Mip0Slot = nextSlot++;
            const UINT bc5Mip4Slot = nextSlot++;
            writeRawTex2dSrv(bc5Mip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5TailZeroPtr), DXGI_FORMAT_UNKNOWN, 0u);
            writeRawTex2dSrv(bc5Mip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5TailZeroPtr), DXGI_FORMAT_UNKNOWN, 4u);
            uint32_t vals[7]{};
            runSample(bc5Mip0Slot, vals);
            if (!(vals[0] >= 250u && vals[1] >= 250u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_zero_tail_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 250u && vals[1] >= 250u);

            runSample(bc5Mip4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_zero_tail_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
        }

        // 12) Phase 19: Clamped-to-full streaming upgrade (TryUpgradeClampedTexture) on a
        //     256x256 9-mip BC5_UNORM texture where initially ONLY the packed tail is committed
        //     all-zero (mip 0..3 MEM_RESERVE), then mip 0..3 commit with ONLY mip 0 populated
        //     (RG=255) and mip 1..8 still all-zero: mip 0 must upgrade to RG>=250 while mip 4
        //     MUST stay neutral mid-gray RG (128,128), NEVER (0,0) neon green.
        {
            D3D12_RESOURCE_DESC upDesc{};
            upDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            upDesc.Width = 256ull;
            upDesc.Height = 256u;
            upDesc.DepthOrArraySize = 1u;
            upDesc.MipLevels = 9u;
            upDesc.Format = DXGI_FORMAT_BC5_UNORM;
            upDesc.SampleDesc = {1u, 0u};
            upDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            upDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            pc_compat::ScarlettTextureLayout upLayout{};
            CHECK(pc_compat::ComputeScarlettTextureLayout(upDesc, upLayout) == S_OK);
            CHECK(!upLayout.mips[0].inMipTail && upLayout.mips[0].offsetBytes > 0u);
            const size_t upAllocBytes = (upLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
            const size_t tailCommitBytes = (upLayout.MinResidentBytes() + 65535u) & ~size_t{65535u};
            CHECK(tailCommitBytes > 0u && tailCommitBytes < upAllocBytes);
            bc5UpgradeZeroTailPtr = ::VirtualAlloc(nullptr, upAllocBytes, MEM_RESERVE, PAGE_NOACCESS);
            CHECK(bc5UpgradeZeroTailPtr != nullptr);
            CHECK(::VirtualAlloc(bc5UpgradeZeroTailPtr, tailCommitBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);

            const UINT upInitMip4Slot = nextSlot++;
            writeRawTex2dSrv(upInitMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5UpgradeZeroTailPtr), DXGI_FORMAT_UNKNOWN, 4u);
            uint32_t vals[7]{};
            runSample(upInitMip4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_upgrade_init_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);

            // Commit top mips and populate ONLY mip 0 with solid-max BC5 blocks (leaving mip 1..8 zero).
            auto* upBase = static_cast<uint8_t*>(bc5UpgradeZeroTailPtr);
            CHECK(::VirtualAlloc(upBase + tailCommitBytes, upAllocBytes - tailCommitBytes,
                                 MEM_COMMIT, PAGE_READWRITE) != nullptr);
            static constexpr uint8_t kBc5MaxUp[16u] = {
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
            for (size_t off = upLayout.mips[0].offsetBytes; off + 16u <= upLayout.totalSizeBytes; off += 16u) {
                std::memcpy(upBase + off, kBc5MaxUp, 16u);
            }

            const UINT upPostMip0Slot = nextSlot++;
            const UINT upPostMip4Slot = nextSlot++;
            writeRawTex2dSrv(upPostMip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5UpgradeZeroTailPtr), DXGI_FORMAT_UNKNOWN, 0u);
            writeRawTex2dSrv(upPostMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5UpgradeZeroTailPtr), DXGI_FORMAT_UNKNOWN, 4u);
            runSample(upPostMip0Slot, vals);
            if (!(vals[0] >= 250u && vals[1] >= 250u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_upgrade_post_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 250u && vals[1] >= 250u);

            runSample(upPostMip4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_upgrade_post_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
        }

        // 13) Phase 20: 256x256 9-mip BC5_UNORM where mip 0 AND mip 8 (1x1 inside the shared
        //     64 KiB packed XOR mip tail) are populated with RG=255 while mip 4 (also inside
        //     that same 64 KiB packed tail) is all-zero: verifies per-mip packed-tail scanning
        //     keeps mip 4 at neutral mid-gray RG (128,128) instead of overwriting with (0,0).
        {
            D3D12_RESOURCE_DESC ptDesc{};
            ptDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            ptDesc.Width = 256ull;
            ptDesc.Height = 256u;
            ptDesc.DepthOrArraySize = 1u;
            ptDesc.MipLevels = 9u;
            ptDesc.Format = DXGI_FORMAT_BC5_UNORM;
            ptDesc.SampleDesc = {1u, 0u};
            ptDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            ptDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            pc_compat::ScarlettTextureLayout ptLayout{};
            CHECK(pc_compat::ComputeScarlettTextureLayout(ptDesc, ptLayout) == S_OK);
            CHECK(ptLayout.firstTailMip <= 4u && ptLayout.mipLevels == 9u);
            const size_t ptAllocBytes = (ptLayout.totalSizeBytes + 65535u) & ~size_t{65535u};
            bc5PartialTailMipPtr = ::VirtualAlloc(nullptr, ptAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(bc5PartialTailMipPtr != nullptr);

            static constexpr uint8_t kBc5MaxPt[16u] = {
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
            auto* ptBase = static_cast<std::byte*>(bc5PartialTailMipPtr);
            for (size_t off = ptLayout.mips[0].offsetBytes; off + 16u <= ptLayout.totalSizeBytes; off += 16u) {
                std::memcpy(ptBase + off, kBc5MaxPt, 16u);
            }
            // Also populate ONLY mip 8 (1x1 = 1 BC5 block) inside the shared 64 KiB packed tail tile.
            std::byte mip8Linear[16u]{};
            std::memcpy(mip8Linear, kBc5MaxPt, 16u);
            CHECK(pc_compat::uma_upload_detail::TransferSubresource<true>(
                ptLayout, 8u, ptBase + ptLayout.mips[8].offsetBytes,
                ptLayout.SubresourceBytes(ptLayout.mips[8]),
                mip8Linear, sizeof(mip8Linear), 16u, 1u, 1u, 16u, false, 0u,
                pc_compat::uma_upload_detail::SubresourceSource::Physical));

            const UINT ptMip0Slot = nextSlot++;
            const UINT ptMip4Slot = nextSlot++;
            writeRawTex2dSrv(ptMip0Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5PartialTailMipPtr), DXGI_FORMAT_UNKNOWN, 0u);
            writeRawTex2dSrv(ptMip4Slot, DXGI_FORMAT_BC5_UNORM, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(bc5PartialTailMipPtr), DXGI_FORMAT_UNKNOWN, 4u);
            uint32_t vals[7]{};
            runSample(ptMip0Slot, vals);
            if (!(vals[0] >= 250u && vals[1] >= 250u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_partial_tail_mip0]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 250u && vals[1] >= 250u);

            runSample(ptMip4Slot, vals);
            if (!(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[bc5_partial_tail_mip4]: rg=(%u,%u)\n", vals[0], vals[1]);
            }
            CHECK(vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u);
        }

        // 13) Phase 21: _UNORM_SRGB neutral mid-gray parity across typeless-promoted streaming
        //     textures (Reserved MEM_RESERVE with REUSE_SINGLE_TILE neutral top mips, committed-zero
        //     BC7_TYPELESS/BC7_UNORM_SRGB & BC3_UNORM_SRGB). Hardware sRGB->linear decoding must yield
        //     ~0.50 (127..131/255) instead of 0x80 -> 0.216 (which YCbCr turns into (0,190,0) green).
        {
            uint32_t vals[7]{};
            // 13a) Reserved MEM_RESERVE BC7_UNORM_SRGB (promoted internally to BC7_TYPELESS):
            //      both packed mip-tail and unmapped top-mip REUSE_SINGLE_TILE neutral tile must sample ~0.50 linear.
            const UINT64 srgbReserveVa = reinterpret_cast<UINT64>(reserveSrgbStreamPtr);
            const UINT srgbResTailSlot = nextSlot++;
            writeRawTex2dSrv(srgbResTailSlot, DXGI_FORMAT_BC7_UNORM_SRGB, 256u, 256u, 9u, srgbReserveVa);
            runSample(srgbResTailSlot, vals);
            assertNeutralGrayRgb("mem_reserve_BC7_SRGB_reserved_tail", vals);

            // Force sampling mip 0 directly via a 1-mip SRV (hits REUSE_SINGLE_TILE top mip).
            const UINT srgbResTopSlot = nextSlot++;
            writeRawTex2dSrv(srgbResTopSlot, DXGI_FORMAT_BC7_UNORM_SRGB, 256u, 256u, 9u, srgbReserveVa,
                             DXGI_FORMAT_BC7_UNORM_SRGB, 0u, 1u);
            runSample(srgbResTopSlot, vals);
            assertNeutralGrayRgb("mem_reserve_BC7_SRGB_reserved_top", vals);

            // 13b) Committed all-zero BC7/BC1/RGBA8_TYPELESS viewed as _UNORM_SRGB + BC3_UNORM_SRGB.
            const UINT64 zSrgbBase = reinterpret_cast<UINT64>(commitZeroStreamPtr) + 1048576ull;
            const UINT srgbZeroBc7Slot = nextSlot++;
            writeRawTex2dSrv(srgbZeroBc7Slot, DXGI_FORMAT_BC7_TYPELESS, 256u, 256u, 9u,
                             zSrgbBase, DXGI_FORMAT_BC7_UNORM_SRGB);
            runSample(srgbZeroBc7Slot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC7_TYPELESS_SRGB", vals);

            const UINT srgbZeroBc3Slot = nextSlot++;
            writeRawTex2dSrv(srgbZeroBc3Slot, DXGI_FORMAT_BC3_UNORM_SRGB, 256u, 256u, 1u,
                             zSrgbBase + 262144ull);
            runSample(srgbZeroBc3Slot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC3_SRGB_1mip", vals);

            const UINT srgbZeroBc1Slot = nextSlot++;
            writeRawTex2dSrv(srgbZeroBc1Slot, DXGI_FORMAT_BC1_TYPELESS, 256u, 256u, 1u,
                             zSrgbBase + 393216ull, DXGI_FORMAT_BC1_UNORM_SRGB);
            runSample(srgbZeroBc1Slot, vals);
            assertNeutralGrayRgb("mem_commit_zero_BC1_TYPELESS_SRGB", vals, 255u);

            const UINT srgbZeroRgbaSlot = nextSlot++;
            writeRawTex2dSrv(srgbZeroRgbaSlot, DXGI_FORMAT_R8G8B8A8_TYPELESS, 256u, 256u, 9u,
                             reinterpret_cast<UINT64>(commitZeroStreamPtr) + 3584ull * 1024ull,
                             DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            runSample(srgbZeroRgbaSlot, vals);
            assertNeutralGrayRgb("mem_commit_zero_RGBA8_TYPELESS_SRGB", vals);
        }

        // 14) Phase 22/24: Placed 1/2-channel typeless chroma/luma textures (R8G8_TYPELESS,
        //     R16G16_TYPELESS, R8_TYPELESS, R16_TYPELESS, BC5_TYPELESS) created on all-zero
        //     committed memory before any typed view hint must seed neutral 0x80/0x8000 mid-gray,
        //     while a deferred WriteShaderResourceViewX R8G8_TYPELESS texture with real non-zero
        //     pixels in RAM must materialize and sample its real pixels (never placeholder/green).
        {
            typelessChromaZeroPtr = ::VirtualAlloc(
                nullptr, 768u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            CHECK(typelessChromaZeroPtr != nullptr);
            const UINT64 baseVa = reinterpret_cast<UINT64>(typelessChromaZeroPtr);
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
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = 64ull;
                td.Height = 64u;
                td.DepthOrArraySize = 1u;
                td.MipLevels = 7u;
                td.Format = tc.resFmt;
                td.SampleDesc = {1u, 0u};
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                td.Flags = D3D12_RESOURCE_FLAG_NONE;
                ComPtr<ID3D12Resource> placedTex;
                CHECK(SUCCEEDED(createPlacedX(
                    rawDev, baseVa + tc.offsetBytes, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(placedTex.GetAddressOf()))) && placedTex);
                D3D12_SHADER_RESOURCE_VIEW_DESC tsrv{};
                tsrv.Format = tc.srvFmt;
                tsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                tsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                tsrv.Texture2D = {0u, 7u, 0u, 0.0f};
                const UINT slot = nextSlot++;
                createSrv(rawDev, placedTex.Get(), &tsrv, visCpuAt(slot));
                uint32_t vals[7]{};
                runSample(slot, vals);
                const bool ok = (tc.channels == 2u)
                    ? (vals[0] >= 126u && vals[0] <= 130u && vals[1] >= 126u && vals[1] <= 130u)
                    : (vals[0] >= 126u && vals[0] <= 130u);
                if (!ok) {
                    std::fprintf(stderr, "CheckNeutralGrayGpuParity[%s]: rg=(%u,%u)\n",
                                 tc.label, vals[0], vals[1]);
                }
                CHECK(ok);
            }
            // Real non-zero R8G8_TYPELESS chroma texture (constant 0xC0, 0x40 = 192, 64)
            // written via WriteShaderResourceViewX must upload and sample its exact RAM pixels.
            auto* const realChromaPtr = static_cast<uint8_t*>(typelessChromaZeroPtr) + 655360u;
            for (size_t b = 0u; b + 1u < 114688u; b += 2u) {
                realChromaPtr[b] = 0xC0u;
                realChromaPtr[b + 1u] = 0x40u;
            }
            const UINT realChromaSlot = nextSlot++;
            writeRawTex2dSrv(realChromaSlot, DXGI_FORMAT_R8G8_TYPELESS, 64u, 64u, 7u,
                             baseVa + 655360ull, DXGI_FORMAT_R8G8_UNORM);
            uint32_t realVals[7]{};
            runSample(realChromaSlot, realVals);
            if (!(realVals[0] >= 190u && realVals[0] <= 194u && realVals[1] >= 62u && realVals[1] <= 66u)) {
                std::fprintf(stderr, "CheckNeutralGrayGpuParity[deferred_real_RG8_TYPELESS]: rg=(%u,%u)\n",
                             realVals[0], realVals[1]);
            }
            CHECK(realVals[0] >= 190u && realVals[0] <= 194u && realVals[1] >= 62u && realVals[1] <= 66u);
        }

        clRelease(rawList);
    }

    CHECK(devRelease(rawDev) == 0u);
    CHECK(::VirtualFree(reservePlacedPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(reserveStreamPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(reserveSrgbStreamPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(commitPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(commitZeroStreamPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(partialCommitPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(npPlacedPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(npPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(smallPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(bc5TailZeroPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(bc5UpgradeZeroTailPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(bc5PartialTailMipPtr, 0u, MEM_RELEASE) != FALSE);
    CHECK(::VirtualFree(typelessChromaZeroPtr, 0u, MEM_RELEASE) != FALSE);
    std::puts("PASS: real-GPU neutral mid-gray placeholders, deferred textures, committed-zero/partial-zero BC streaming, and MEM_RESERVE tails eliminate YCbCr green");
}

static void CheckPhase14DecodeAndResidencyHelpers() {
    using namespace pc_compat;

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
        arrDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        ScarlettTextureLayout arrLay{};
        CHECK(ComputeScarlettTextureLayout(arrDesc, arrLay) == S_OK && arrLay.slices == 4u);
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
        CHECK(uma_upload_detail::TransferSubresource<true>(
            arrLay, coarsestMip,
            static_cast<std::byte*>(arrMem) + 2u * arrLay.arrayStrideBytes + arrLay.mips[coarsestMip].offsetBytes,
            arrLay.SubresourceBytes(arrLay.mips[coarsestMip]),
            oneBlock, sizeof(oneBlock), 16u, 1u, 1u, 16u, false, 2u,
            uma_upload_detail::SubresourceSource::Physical));
        CHECK(srv_backing::ScanPackedTailMipHasNonZeroBytesSeh(arrLay, 2u, coarsestMip, arrVa));
        CHECK(!srv_backing::ScanPackedTailMipHasNonZeroBytesSeh(arrLay, 2u, arrLay.firstTailMip, arrVa));
        CHECK(srv_backing::HasAnyZeroOrUnreadableMipOrSlice(arrLay, arrVa, 0u, arrLay.mipLevels));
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
        const auto p1 = srv_backing::QueryUmaRangeStateFastCached(bigVa, kLargeCommit);
        const auto p2 = srv_backing::QueryUmaRangeStateFastCached(bigVa + 65536ull, kLargeCommit - 65536u);
        CHECK(p1.readable && p1.state == MEM_COMMIT && p1.cpuVa == bigVa);
        CHECK(p2.readable && p2.state == MEM_COMMIT && p2.cpuVa == bigVa + 65536ull);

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

        IncrementalListSweepCursor<UINT64> cursor{};
        size_t retiredDead = 0u;
        size_t passes = 0u;
        while (retiredDead < (kDeadLast - kDeadFirst + 1ull) && passes < 12u) {
            ++passes;
            std::vector<UINT64> batch;
            batch.reserve(kPassCap);
            for (size_t i = 0u; i < kPassCap && i < lru.size(); ++i) {
                UINT64 key = 0ull;
                if (!cursor.Next(lru, key)) break;
                batch.push_back(key);
            }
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

        // Explicit edge check: AdvancePast on exact cursor target (middle and tail).
        std::list<UINT64> tiny{10ull, 20ull, 30ull};
        IncrementalListSweepCursor<UINT64> tinyCursor{};
        UINT64 out = 0ull;
        CHECK(tinyCursor.Next(tiny, out) && out == 10ull && tinyCursor.valid && *tinyCursor.pos == 20ull);
        auto it20 = std::next(tiny.begin());
        tinyCursor.AdvancePast(it20, tiny);
        tiny.erase(it20);
        CHECK(tinyCursor.valid && *tinyCursor.pos == 30ull);
        auto it30 = std::prev(tiny.end());
        tinyCursor.AdvancePast(it30, tiny);
        tiny.erase(it30);
        CHECK(!tinyCursor.valid);
        CHECK(tinyCursor.Next(tiny, out) && out == 10ull);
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
                zeroStream[0] = std::byte{0x7Fu};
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

                // COW detach of first binding keeps second binding live & untouched.
                bool unref = true, enteredKept = true;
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
                    // First dead VA detaches -> sibling VA stays live.
                    store.ReleaseBinding(hA, 32ull, bytes * 2ull, true, dropped, droppedBytes, unref, enteredKept);
                    CHECK(!unref && !enteredKept && !hB->IsShared());
                    auto stMid = store.SnapshotStats(&ownerTag);
                    CHECK(stMid.liveHostedCount == 1ull && stMid.liveBytes == bytes && stMid.keptCount == 0ull);
                    // Final dead VA detaches -> retires cleanly into kept and trims to 0 bytes.
                    store.ReleaseBinding(hB, 33ull, bytes * 2ull, true, dropped, droppedBytes, unref, enteredKept);
                    CHECK(unref && enteredKept);
                    auto stAfter = store.SnapshotStats(&ownerTag);
                    CHECK(stAfter.liveHostedCount == 0ull && stAfter.liveBytes == 0ull &&
                          stAfter.keptCount == 1ull && stAfter.keptBytes == bytes);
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
            const UINT64 uploadsBeforeReject = uploader->SnapshotStats().buffersUploaded;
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
            CHECK(uploader->SnapshotStats().buffersUploaded == uploadsBeforeReject);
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
            const UINT64 syncUploaded = syncUploader->SnapshotStats().buffersUploaded;
            CHECK(auxPool.RegisterAuxiliaryQueueWait(observeWait));
            observedQueue = nullptr;
            injectedWait = DXGI_ERROR_INVALID_CALL;
            const HRESULT syncReject = syncUploader->UploadBufferNow(*dstBufs[2].Get(),
                rejectedBytes.data(), kBufBytes, 0ull, D3D12_RESOURCE_STATE_COMMON);
            injectedWait = S_OK;
            auxPool.UnregisterAuxiliaryQueueWait(observeWait);
            CHECK(syncReject == DXGI_ERROR_INVALID_CALL);
            CHECK(syncUploader->SnapshotStats().buffersUploaded == syncUploaded);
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
            CHECK(ResolveScarlettSwizzleMode(undef1d, rdna2::describe(undef1d.Format)) == XG_SWIZZLE_MODE_LINEAR);
            ScarlettTextureLayout undefLay{};
            CHECK(ComputeScarlettTextureLayout(undef1d, undefLay) == S_OK);
            CHECK(undefLay.swizzleMode == XG_SWIZZLE_MODE_LINEAR && undefLay.pattern2d == nullptr && undefLay.totalSizeBytes == 1024u);

            const D3D12_RESOURCE_DESC std1d{
                D3D12_RESOURCE_DIMENSION_TEXTURE1D, 0ull, 256ull, 1u, 1u, 1u,
                DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE,
                D3D12_RESOURCE_FLAG_NONE};
            CHECK(ResolveScarlettSwizzleMode(std1d, rdna2::describe(std1d.Format)) == XG_SWIZZLE_MODE_64KB_S);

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

    HMODULE d3d12Mod = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> dev;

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
             CheckTextureTransferPlanGpu(dev.Get());
             return tr::CaseResult::Pass();
         }},
        {"pinned_policy_and_content_store_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Mip-on-demand overlap guard, content store lifecycle, and N06 1D/Cube/3D/HDR retirement",
         [&](const tr::CaseContext&) {
             CheckPinnedPolicyAndContentStoreGpu(dev.Get());
             return tr::CaseResult::Pass();
         }},
        {"async_immediate_uploader_gpu", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Async pooled immediate uploader with non-zero staging offsets",
         [&](const tr::CaseContext&) {
             CheckAsyncImmediateUploaderGpu(dev.Get());
             return tr::CaseResult::Pass();
         }},
        {"unaligned_raw_shadow_gpu", "gpu", nullptr, tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU unaligned raw and 12-byte typed buffer SRV shadow parity",
         wrapVoid(CheckUnalignedRawShadowGpuParity)},
        {"neutral_gray_gpu", "gpu", nullptr, tr::kDepGpu | tr::kDepDll, true, true, false,
         "Real-GPU neutral mid-gray placeholder and deferred texture sampling parity",
         wrapVoid(CheckNeutralGrayGpuParity)},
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
                std::strcmp(id, "async_immediate_uploader_gpu") == 0) {
                needsSharedDevice = true;
                break;
            }
        }
        if (!needsSharedDevice) {
            return tr::CaseResult::Pass();
        }
        d3d12Mod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto createDevice = d3d12Mod
            ? std::bit_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"))
            : nullptr;
        if (!createDevice ||
            FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf()))) ||
            !dev) {
            if (d3d12Mod) {
                FreeLibrary(d3d12Mod);
                d3d12Mod = nullptr;
            }
            return tr::CaseResult::Blocked("D3D12CreateDevice failed for shared GPU fixture");
        }
        return tr::CaseResult::Pass();
    };
    cfg.afterRun = [&](const tr::RunOptions&) -> tr::CaseResult {
        dev.Reset();
        if (d3d12Mod) {
            FreeLibrary(d3d12Mod);
            d3d12Mod = nullptr;
        }
        return tr::CaseResult::Pass();
    };

    return tr::RunSuite(cfg, cases, argc, argv);
}
