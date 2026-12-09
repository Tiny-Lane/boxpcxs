// Headless native fixture for the production Close probe's RTV mip selection,
// readback and retirement. The synthetic bucket is not a PresentX event.
#include "../d3d12_xs/tests/fixtures/buffer_readback_fixture.h"
#include "../d3d12_xs/scarlett_present_capture.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
namespace fixtures = pc_compat::test_fixtures;
using Probe = pc_compat::ScarlettPassProbeCapture;

constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr pc_compat::ScarlettCaptureFrame kFixtureBucket{1u, 1ull};
constexpr UINT64 kFenceValue = 1ull;
constexpr std::array<UINT, 2> kWidth{1280u, 640u};
constexpr std::array<UINT, 2> kHeight{720u, 360u};
constexpr float kClear[2][4]{{1.f, 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f, 1.f}};
constexpr unsigned char kRgba[2][4]{{255u, 0u, 0u, 255u}, {0u, 255u, 0u, 255u}};
constexpr unsigned char kBgr[2][3]{{0u, 0u, 255u}, {0u, 255u, 0u}};

void Require(bool condition, const char* label)
{
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", label);
    // On an unexpected driver error after submission do not release objects
    // while their completion is unproven. The short child owns all of them.
    std::exit(1);
}

void CheckRawReadback(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc,
                      IUnknown& untypedLease, UINT mip)
{
    ComPtr<IUnknown> leaseRef;
    void* raw = nullptr;
    Require(SUCCEEDED(untypedLease.QueryInterface(pc_compat::kScarlettPassProbeLeaseIid, &raw)) && raw,
            "QI production ProbeLease");
    auto* probeLease = static_cast<Probe::ProbeLease*>(raw);
    leaseRef.Attach(probeLease);
    const auto& target = probeLease->targets[0];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0u;
    UINT64 rowBytes = 0ull, total = 0ull;
    device.GetCopyableFootprints(&desc, mip, 1u, 0ull, &fp, &rows, &rowBytes, &total);
    const auto& pf = target.fp.Footprint;
    Require(target.readback && target.subresource == mip && target.bytes == total &&
            target.fp.Offset == fp.Offset && pf.Format == fp.Footprint.Format &&
            pf.Width == fp.Footprint.Width && pf.Height == fp.Footprint.Height &&
            pf.Depth == fp.Footprint.Depth && pf.RowPitch == fp.Footprint.RowPitch &&
            pf.Width == kWidth[mip] && pf.Height == kHeight[mip] && pf.Depth == 1u &&
            rows == pf.Height && rowBytes == UINT64{pf.Width} * 4ull &&
            rowBytes <= pf.RowPitch && target.fp.Offset < target.bytes &&
            UINT64{rows - 1u} * pf.RowPitch + rowBytes <= target.bytes - target.fp.Offset,
            "production readback uses the real selected mip's footprint");
    const D3D12_RANGE readRange{static_cast<SIZE_T>(target.fp.Offset), static_cast<SIZE_T>(total)};
    void* mapped = nullptr;
    Require(SUCCEEDED(target.readback->Map(0u, &readRange, &mapped)) && mapped,
            "map completed readback only");
    const auto* start = static_cast<const unsigned char*>(mapped) + static_cast<size_t>(target.fp.Offset);
    bool exact = true;
    for (UINT row = 0; row < pf.Height && exact; ++row) {
        const auto* pixels = start + size_t{row} * pf.RowPitch;
        for (UINT col = 0; col < pf.Width && exact; ++col)
            exact = std::memcmp(pixels + size_t{col} * 4u, kRgba[mip], 4u) == 0;
    }
    const D3D12_RANGE noWrite{};
    target.readback->Unmap(0u, &noWrite);
    Require(exact, "all actual RGBA texels match the selected mip");
    std::printf("raw mip=%u size=%ux%u pitch=%u bytes=%llu exact RGBA\n",
                mip, pf.Width, pf.Height, pf.RowPitch, static_cast<unsigned long long>(total));
}

void CheckBitmap(const std::filesystem::path& output, UINT mip)
{
    const auto name = std::wstring(L"pass_f0001_p1_s0") + std::to_wstring(mip) + L"_sdr_rt.bmp";
    std::ifstream stream(output / name, std::ios::binary);
    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{};
    Require(static_cast<bool>(stream.read(reinterpret_cast<char*>(&file), sizeof(file))) &&
            static_cast<bool>(stream.read(reinterpret_cast<char*>(&info), sizeof(info))) &&
            file.bfType == 0x4d42u && file.bfOffBits >= sizeof(file) + sizeof(info) &&
            info.biSize == sizeof(info) && info.biWidth == static_cast<LONG>(kWidth[mip]) &&
            info.biHeight == -static_cast<LONG>(kHeight[mip]) &&
            info.biPlanes == 1u && info.biBitCount == 24u && info.biCompression == BI_RGB,
            "retirement wrote a complete top-down bitmap with expected mip dimensions");
    const size_t rowBytes = (size_t{kWidth[mip]} * 3u + 3u) & ~size_t{3u};
    std::vector<char> scanline(rowBytes);
    stream.seekg(static_cast<std::streamoff>(file.bfOffBits));
    for (UINT y = 0; y < kHeight[mip]; ++y) {
        Require(static_cast<bool>(stream.read(scanline.data(), static_cast<std::streamsize>(rowBytes))),
                "bitmap row present");
        for (UINT x = 0; x < kWidth[mip]; ++x)
            Require(std::memcmp(scanline.data() + size_t{x} * 3u, kBgr[mip], 3u) == 0,
                    "bitmap contains the expected whole-mip color");
    }
}

void CheckSidecar(const std::filesystem::path& output)
{
    std::ifstream stream(output / L"pass_probe_f0001.txt");
    std::array<unsigned, 2> retired{}, saved{};
    std::string line;
    while (std::getline(stream, line)) {
        for (UINT mip = 0u; mip < 2u; ++mip) {
            const auto number = std::to_string(mip);
            const auto size = std::to_string(kWidth[mip]) + "x" + std::to_string(kHeight[mip]);
            if (line.starts_with("probe-retire schema=2 scene=1 seq=" + number + " present=1 ")) {
                Require(line.find("submissions=1 submit-scene=0 submit-present=0 ") != std::string::npos &&
                        line.find(" token=0 ") != std::string::npos &&
                        line.ends_with(" value=1 completed=1"),
                        "same real retirement fence, no claimed title Present");
                ++retired[mip];
            }
            if (line.starts_with("seq=" + number + " schema=2 scene=1 present=1 phase=command-list-close ")) {
                Require(line.find("tag=sdr_rt size=" + size + " ") != std::string::npos &&
                        line.find(" saved=1 ") != std::string::npos &&
                        line.ends_with(" subresource=" + number),
                        "production sidecar identifies this mip and saved bitmap");
                ++saved[mip];
            }
        }
    }
    Require(retired == std::array{1u, 1u} && saved == std::array{1u, 1u},
            "both independent probes were published once after fence retirement");
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    Require(argc == 2, "usage: test_pass_probe_rtv_mip_gpu <empty private output directory>");
    const std::filesystem::path output = std::filesystem::absolute(argv[1]);
    Require(std::filesystem::is_directory(output) && std::filesystem::is_empty(output),
            "private capture directory must already exist and be empty");
    Require(SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", L"1") &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", output.c_str()) &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_MAX_WIDTH", L"1280"),
            "process-local headless probe configuration");

    fixtures::NativeDeviceFixture native;
    Require(SUCCEEDED(native.Initialize()), "create genuine native D3D12 fixture");
    auto* device = native.Device();
    const auto adapter = device->GetAdapterLuid();
    std::printf("native adapter LUID=%08lX:%08lX, headless mono-color RTV mip fixture; no PresentX\n",
                static_cast<unsigned long>(adapter.HighPart), static_cast<unsigned long>(adapter.LowPart));

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Require(SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(queue.GetAddressOf()))) &&
            SUCCEEDED(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(allocator.GetAddressOf()))) &&
            SUCCEEDED(device->CreateCommandList(0u, q.Type, allocator.Get(), nullptr,
                                                IID_PPV_ARGS(commands.GetAddressOf()))) &&
            SUCCEEDED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))),
            "ordinary direct queue, allocator, list, fence");

    const auto colorDesc = fixtures::Texture2DDesc(kWidth[0], kHeight[0], kFormat, 2u, 1u,
                                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto heap = fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> color;
    Require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &colorDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(color.GetAddressOf()))),
            "two-mip RGBA8 render-target texture");
    D3D12_DESCRIPTOR_HEAP_DESC dh{};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    dh.NumDescriptors = 2u;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Require(SUCCEEDED(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(rtvHeap.GetAddressOf()))),
            "two native RTV slots");

    std::array<ComPtr<IUnknown>, 2> leases;
    const SIZE_T start = rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT stride = device->GetDescriptorHandleIncrementSize(dh.Type);
    for (UINT mip = 0u; mip < 2u; ++mip) {
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = kFormat;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipSlice = mip;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv{start + size_t{mip} * stride};
        device->CreateRenderTargetView(color.Get(), &view, rtv);
        const UINT sub = Probe::CloseColorSubresource(color->GetDesc(),
                    view.Texture2D.MipSlice, view.Texture2D.PlaneSlice, 0u, 1u);
        Require(sub == mip, "production selected the native RTV's mip");
        auto barrier = fixtures::TransitionBarrier(color.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET, sub);
        commands->ResourceBarrier(1u, &barrier);
        commands->ClearRenderTargetView(rtv, kClear[mip], 0u, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        commands->ResourceBarrier(1u, &barrier);
        leases[mip] = Probe::TryRecordClosePass(device, commands.Get(), kFixtureBucket,
                                      0u, 1u, color.Get(), view.Format, sub, nullptr, DXGI_FORMAT_UNKNOWN, UINT_MAX);
        Require(leases[mip] != nullptr, "production probe recorded a readback");
    }

    Require(SUCCEEDED(commands->Close()), "native list closes");
    ID3D12CommandList* const lists[]{commands.Get()};
    queue->ExecuteCommandLists(1u, lists);
    Require(SUCCEEDED(queue->Signal(fence.Get(), kFenceValue)), "signal actual native completion");
    for (const auto& lease : leases) {
        // Zero title token / submit bucket: never assert a successful PresentX.
        Require(Probe::TryStampFence(lease.Get(), fence.Get(), kFenceValue, {}, queue.Get()),
                "stamp actual queue and retired submission value on each lease");
    }
    Require(SUCCEEDED(fixtures::WaitForNativeFence(fence.Get(), kFenceValue, 10000u, nullptr, device)) &&
            fence->GetCompletedValue() == kFenceValue,
            "single real native fence safely covers both copies");

    for (UINT mip = 0u; mip < 2u; ++mip) {
        CheckRawReadback(*device, color->GetDesc(), *leases[mip].Get(), mip);
        leases[mip].Reset();
        CheckBitmap(output, mip);
    }
    CheckSidecar(output);
    std::puts("PASS: native red mip0 and green mip1 probe copied and retired on one real fence");
    return 0;
}
