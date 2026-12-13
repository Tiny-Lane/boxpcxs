#include "../fixtures/device_fixture.h"
#include "graphics_mask_pair_draw.h"
#include "pilot_graphics_ir.h"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string_view>

namespace pc_compat::test_fixtures::graphics_mask_pair {
namespace {

using Microsoft::WRL::ComPtr;
namespace ir = boxpcxs::pilot::graphics;

constexpr ir::VertexProgramView kVertexProgram{
    ir::VertexInput::Position0F32x4, ir::VertexInput::Texcoord0F32x2};
constexpr std::array<ir::Instruction, 10> kPixelProgram{{
    {ir::Op::LoadInterpolant, ir::kNoValue, ir::kNoValue, 0u},
    {ir::Op::LoadInterpolant, ir::kNoValue, ir::kNoValue, 1u},
    {ir::Op::ConstF32, ir::kNoValue, ir::kNoValue, 0x3fc00000u},
    {ir::Op::AddF32, 2u, 0u},
    {ir::Op::ConstF32, ir::kNoValue, ir::kNoValue, 0x40000000u},
    {ir::Op::MulF32, 4u, 1u},
    {ir::Op::ConstF32, ir::kNoValue, ir::kNoValue, 0x3e800000u},
    {ir::Op::AddF32, 6u, 5u},
    {ir::Op::ConstF32, ir::kNoValue, ir::kNoValue, 0xbe000000u},
    {ir::Op::ConstF32, ir::kNoValue, ir::kNoValue, 0x3f800000u},
}};
constexpr std::array<ir::ValueId, 4> kRgba{3u, 7u, 8u, 9u};

constexpr UINT kSize = 32u;
constexpr UINT64 kFence = 1u;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr LUID kRtxLuid{0xC8ED7BB5ul, 0l};
constexpr D3D12_INPUT_ELEMENT_DESC kInput[]{
    {"POSITION", 0u, DXGI_FORMAT_R32G32B32A32_FLOAT, 0u, 0u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    {"TEXCOORD", 0u, DXGI_FORMAT_R32G32_FLOAT, 0u, 16u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
};
struct Vertex { float clip[4], uv[2]; };
static_assert(sizeof(Vertex) == 24u && offsetof(Vertex, uv) == 16u);
constexpr std::array<Vertex, 3> Triangle(float z)
{
    return {{{{-0.75f, -0.75f, z,       1.0f}, {0.0f, 0.0f}},
             {{ 1.50f, -1.50f, 2.0f*z, 2.0f}, {1.0f, 0.0f}},
             {{-3.00f,  3.00f, 4.0f*z, 4.0f}, {0.0f, 1.0f}}}};
}
constexpr auto kVisible = Triangle(0.5f);
constexpr auto kClipped = Triangle(-0.25f);
using HalfPixel = std::array<std::uint16_t, 4>;
constexpr HalfPixel kClearBits{0x2C00u, 0x3000u, 0x3200u, 0x3400u};
constexpr float kClear[]{0.0625f, 0.125f, 0.1875f, 0.25f};
constexpr UINT kTriangleBytes = static_cast<UINT>(sizeof(kVisible));

struct VisibleSample {
    UINT x, y;
    std::uint16_t lowerRed, lowerGreen;
};
constexpr VisibleSample kInside[]{
    // Independent perspective UV: (26,15)/121 and (42,11)/117.
    // R/G must be in the two adjacent half encodings bracketing the analytic
    // result. RED must match ALL's actual R bit for bit.
    {10u, 20u, 0x3EDCu, 0x37F7u},
    {14u, 22u, 0x3F6Fu, 0x3702u},
};

bool ExpectedStage(const ir::LoweredShader& value, ir::Stage stage,
                   std::string_view entry, std::string_view profile)
{
    return value.status == ir::Status::Ok && value.stage == stage &&
        value.entry == entry && value.profile == profile && !value.hlsl.empty() &&
        value.hlsl.back() == '\n' && value.hlsl.find('\0') == std::string::npos &&
        value.error.empty() && value.errorInstruction == ir::kNoInstruction;
}

HRESULT Step(HRESULT hr, const char* step) noexcept
{
    if (FAILED(hr)) std::fprintf(stderr, "GRAPHICS_MASK_PAIR_FAIL %s hr=0x%08lX\n",
        step, static_cast<unsigned long>(hr));
    return hr;
}

[[noreturn]] void AbortSubmitted(const char* step, HRESULT hr) noexcept
{
    (void)Step(hr, step);
    std::fflush(stderr);
    std::_Exit(2);
}

HRESULT CheckOwner(ID3D12DeviceChild& child, IUnknown* expected) noexcept
{
    ComPtr<IUnknown> owner;
    const HRESULT hr = child.GetDevice(IID_PPV_ARGS(&owner));
    return FAILED(hr) ? hr : owner.Get() == expected ? S_OK : E_INVALIDARG;
}

D3D12_RESOURCE_DESC Buffer(UINT64 bytes) noexcept
{
    return {D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
}

HRESULT MakeResource(ID3D12Device& device, D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& desc,
                     D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& resource) noexcept
{
    const D3D12_HEAP_PROPERTIES heap{
        type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    return device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource));
}

void Transition(ID3D12GraphicsCommandList& list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, 0u, before, after};
    list.ResourceBarrier(1u, &b);
}

HalfPixel Read(const void* data, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT x, UINT y) noexcept
{
    HalfPixel out{};
    const UINT64 offset = fp.Offset + UINT64{y} * fp.Footprint.RowPitch + UINT64{x} * sizeof(out);
    std::memcpy(out.data(), static_cast<const std::byte*>(data) + offset, sizeof(out));
    return out;
}

void ReportPixel(const char* variant, UINT x, UINT y, const HalfPixel& value) noexcept
{
    std::printf("GRAPHICS_MASK_CASE name=%s x=%u y=%u rgba16=%04X,%04X,%04X,%04X\n", variant, x, y,
        static_cast<unsigned>(value[0]), static_cast<unsigned>(value[1]),
        static_cast<unsigned>(value[2]), static_cast<unsigned>(value[3]));
}

bool Adjacent(std::uint16_t value, std::uint16_t lower) noexcept
{
    return value == lower || value == lower + 1u;
}

} // namespace

HRESULT BuildGraphicsMaskSources(std::string& vs, std::string& ps) noexcept
{
    vs.clear();
    ps.clear();
    if (&vs == &ps) return E_INVALIDARG;
    auto v = ir::LowerVertex(kVertexProgram);
    auto p = ir::LowerPixel({kPixelProgram, kRgba});
    if (v.status == ir::Status::AllocationFailure || p.status == ir::Status::AllocationFailure)
        return E_OUTOFMEMORY;
    if (!ExpectedStage(v, ir::Stage::Vertex, "vs_main", "vs_6_0") ||
        !ExpectedStage(p, ir::Stage::Pixel, "ps_main", "ps_6_0")) return E_FAIL;
    vs.swap(v.hlsl);
    ps.swap(p.hlsl);
    return S_OK;
}

HRESULT MakeGraphicsMaskDesc(
    ID3D12RootSignature* root, std::span<const std::uint8_t> vertex,
    std::span<const std::uint8_t> pixel, UINT8 writeMask,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& out) noexcept
{
    out = {};
    if (!root || vertex.empty() || pixel.empty() ||
        (writeMask != D3D12_COLOR_WRITE_ENABLE_ALL && writeMask != D3D12_COLOR_WRITE_ENABLE_RED))
        return E_INVALIDARG;
    out.pRootSignature = root;
    out.VS = {vertex.data(), vertex.size_bytes()};
    out.PS = {pixel.data(), pixel.size_bytes()};
    out.InputLayout = {kInput, 2u};
    out.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    out.NumRenderTargets = 1u;
    out.RTVFormats[0] = kFormat;
    out.SampleDesc = {1u, 0u};
    out.SampleMask = UINT_MAX;
    out.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    out.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    out.RasterizerState.DepthClipEnable = TRUE;
    out.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    out.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    out.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    out.DepthStencilState.FrontFace = out.DepthStencilState.BackFace = {D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    out.BlendState.RenderTarget[0] = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, writeMask};
    return S_OK;
}

HRESULT DrawGraphicsMaskPair(
    ID3D12Device* device, ID3D12RootSignature* root, ID3D12PipelineState* all,
    ID3D12PipelineState* red, MaskPairEvidence& out) noexcept
{
    out = {};
    if (!device || !root || !all || !red || all == red) return E_INVALIDARG;
    const LUID luid = device->GetAdapterLuid();
    if (luid.LowPart != kRtxLuid.LowPart || luid.HighPart != kRtxLuid.HighPart) return DXGI_ERROR_UNSUPPORTED;
    ComPtr<IUnknown> owner, allIdentity, redIdentity;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&owner));
    if (FAILED(hr)) return Step(hr, "device identity");
    hr = all->QueryInterface(IID_PPV_ARGS(&allIdentity));
    if (FAILED(hr)) return Step(hr, "ALL PSO identity");
    hr = red->QueryInterface(IID_PPV_ARGS(&redIdentity));
    if (FAILED(hr)) return Step(hr, "RED PSO identity");
    if (allIdentity.Get() == redIdentity.Get()) return Step(E_INVALIDARG, "PSO identities alias");
    for (auto* child : {static_cast<ID3D12DeviceChild*>(root), static_cast<ID3D12DeviceChild*>(all),
                        static_cast<ID3D12DeviceChild*>(red)}) {
        hr = CheckOwner(*child, owner.Get());
        if (FAILED(hr)) return Step(hr, "root/PSO actual native owner");
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT format{kFormat};
    hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    if (FAILED(hr)) return Step(hr, "FP16 format support");
    const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
    if ((format.Support1 & required) != required) return Step(DXGI_ERROR_UNSUPPORTED, "FP16 RTV");
    const D3D12_RESOURCE_DESC rtDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, kSize, kSize,
        1u, 1u, kFormat, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 4> footprints{};
    UINT rows = 0u;
    UINT64 rowBytes = 0u, nativeBytes = 0u;
    constexpr UINT64 placement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    device->GetCopyableFootprints(&rtDesc, 0u, 1u, placement, &footprints[0], &rows, &rowBytes, &nativeBytes);
    auto& fp = footprints[0].Footprint;
    if (nativeBytes == UINT64_MAX || footprints[0].Offset != placement || rows != kSize ||
        rowBytes != kSize * sizeof(HalfPixel) || fp.Format != kFormat || fp.Width != kSize ||
        fp.Height != kSize || fp.Depth != 1u || fp.RowPitch != D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
        return Step(E_FAIL, "native FP16 footprint");
    fp.RowPitch += D3D12_TEXTURE_DATA_PITCH_ALIGNMENT; // Deliberately exercise aligned, padded rows.
    const UINT64 one = UINT64{fp.RowPitch} * rows;
    const UINT64 total = placement + footprints.size() * one;
    for (UINT i = 1u; i < footprints.size(); ++i) {
        footprints[i] = footprints[0];
        footprints[i].Offset += i * one;
    }

    ComPtr<ID3D12Resource> rt, readback, vertices;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    hr = MakeResource(*device, D3D12_HEAP_TYPE_DEFAULT, rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, rt);
    if (FAILED(hr)) return Step(hr, "RT resource");
    hr = MakeResource(*device, D3D12_HEAP_TYPE_READBACK, Buffer(total), D3D12_RESOURCE_STATE_COPY_DEST, readback);
    if (FAILED(hr)) return Step(hr, "readback resource");
    hr = MakeResource(*device, D3D12_HEAP_TYPE_UPLOAD, Buffer(2u * kTriangleBytes),
        D3D12_RESOURCE_STATE_GENERIC_READ, vertices);
    if (FAILED(hr)) return Step(hr, "vertex upload resource");
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    hr = device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
    if (FAILED(hr)) return Step(hr, "RTV heap");
    const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt.Get(), nullptr, rtv);
    const D3D12_RANGE none{0u, 0u}, uploadRange{0u, 2u * kTriangleBytes};
    void* map = nullptr;
    hr = vertices->Map(0u, &none, &map);
    if (FAILED(hr) || !map) return Step(FAILED(hr) ? hr : E_FAIL, "map vertex upload");
    std::memcpy(map, kVisible.data(), kTriangleBytes);
    std::memcpy(static_cast<std::byte*>(map) + kTriangleBytes, kClipped.data(), kTriangleBytes);
    vertices->Unmap(0u, &uploadRange);

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    hr = device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) return Step(hr, "DIRECT queue");
    hr = device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&alloc));
    if (FAILED(hr)) return Step(hr, "DIRECT allocator");
    hr = device->CreateCommandList(0u, q.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr)) return Step(hr, "DIRECT list");
    hr = device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) return Step(hr, "DIRECT completion fence");
    const ScopedHandle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!event.Get()) return Step(HRESULT_FROM_WIN32(GetLastError()), "fence event");

    constexpr D3D12_VIEWPORT vp{0.0f, 0.0f, float(kSize), float(kSize), 0.0f, 1.0f};
    constexpr D3D12_RECT clip{0l, 0l, LONG(kSize), LONG(kSize)};
    list->SetGraphicsRootSignature(root);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1u, &vp);
    list->RSSetScissorRects(1u, &clip);
    list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    for (UINT i = 0u; i < footprints.size(); ++i) {
        if (i != 0u) Transition(*list.Get(), rt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                               D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ClearRenderTargetView(rtv, kClear, 0u, nullptr);
        list->SetPipelineState(i < 2u ? all : red);
        const D3D12_VERTEX_BUFFER_VIEW vb{vertices->GetGPUVirtualAddress() + (i & 1u) * kTriangleBytes,
            kTriangleBytes, static_cast<UINT>(sizeof(Vertex))};
        list->IASetVertexBuffers(0u, 1u, &vb);
        list->DrawInstanced(3u, 1u, 0u, 0u);
        Transition(*list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = rt.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dest{};
        dest.pResource = readback.Get();
        dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dest.PlacedFootprint = footprints[i];
        list->CopyTextureRegion(&dest, 0u, 0u, 0u, &source, nullptr);
    }
    hr = list->Close();
    if (FAILED(hr)) return Step(hr, "close before submit");
    hr = fence->SetEventOnCompletion(kFence, event.Get());
    if (FAILED(hr)) return Step(hr, "arm fence before submit");
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    hr = queue->Signal(fence.Get(), kFence);
    if (FAILED(hr)) AbortSubmitted("signal own DIRECT fence", hr);
    const DWORD waited = WaitForSingleObject(event.Get(), 20'000u);
    if (waited != WAIT_OBJECT_0) AbortSubmitted("wait own DIRECT fence",
        HRESULT_FROM_WIN32(waited == WAIT_FAILED ? GetLastError() : WAIT_TIMEOUT));
    const UINT64 completed = fence->GetCompletedValue();
    const HRESULT alive = device->GetDeviceRemovedReason();
    if (completed != kFence || alive != S_OK)
        AbortSubmitted("device alive and fence exactly complete", FAILED(alive) ? alive : E_FAIL);

    map = nullptr;
    const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(total)};
    hr = readback->Map(0u, &readRange, &map);
    if (FAILED(hr) || !map) return Step(FAILED(hr) ? hr : E_FAIL, "read FP16 after fence");
    bool pass = true;
    for (const auto& s : kInside) {
        const auto a = Read(map, footprints[0], s.x, s.y);
        const auto r = Read(map, footprints[2], s.x, s.y);
        ReportPixel("ALL", s.x, s.y, a);
        ReportPixel("RED", s.x, s.y, r);
        pass = pass && Adjacent(a[0], s.lowerRed) && Adjacent(a[1], s.lowerGreen) &&
            a[2] == 0xB000u && a[3] == 0x3C00u &&
            r == HalfPixel{a[0], kClearBits[1], kClearBits[2], kClearBits[3]};
    }
    const auto outsideAll = Read(map, footprints[0], 25u, 5u);
    const auto outsideRed = Read(map, footprints[2], 25u, 5u);
    ReportPixel("ALL-outside", 25u, 5u, outsideAll);
    ReportPixel("RED-outside", 25u, 5u, outsideRed);
    pass = pass && outsideAll == kClearBits && outsideRed == kClearBits;
    UINT clearPixels = 0u;
    for (UINT i : {1u, 3u}) {
        for (UINT y = 0u; y < kSize; ++y) {
            for (UINT x = 0u; x < kSize; ++x) {
                clearPixels += Read(map, footprints[i], x, y) == kClearBits ? 1u : 0u;
            }
        }
    }
    readback->Unmap(0u, &none);
    if (!pass || clearPixels != 2u * kSize * kSize) {
        std::fprintf(stderr, "GRAPHICS_MASK_PAIR_FAIL positive_or_clear negative_clear=%u/2048\n", clearPixels);
        return E_FAIL;
    }
    out = {4u, 6u, clearPixels, completed};
    std::printf("GRAPHICS_MASK_DRAW_PASS draw=4 positive_samples=6 negative_clear=%u fence=1 row_pitch=%u\n",
        clearPixels, fp.RowPitch);
    return S_OK;
}

} // namespace pc_compat::test_fixtures::graphics_mask_pair
