// Headless native fixture for production RTV, depth and UAV probe footprints,
// readback and retirement. The synthetic bucket is not a PresentX event.
#include "../fixtures/buffer_readback_fixture.h"
#include "../../scarlett_present_capture.h"

#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
namespace fixtures = pc_compat::test_fixtures;
using Probe = pc_compat::ScarlettPassProbeCapture;

constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr pc_compat::ScarlettCaptureFrame kFixtureBucket{1u, 1ull};
constexpr UINT64 kFenceValue = 1ull;
constexpr wchar_t kFixtureExposureDigest[] = L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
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

void CheckBitmap(const std::filesystem::path& path, UINT mip)
{
    std::ifstream stream(path, std::ios::binary);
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

ComPtr<ID3D12Resource> SeedTexture(ID3D12Device& device, ID3D12GraphicsCommandList& commands,
    const D3D12_RESOURCE_DESC& desc, UINT subresource, std::span<const UINT> texels,
    D3D12_RESOURCE_STATES finalState, ComPtr<ID3D12Resource>& upload)
{
    const auto heap = fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> resource;
    Require(SUCCEEDED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(resource.GetAddressOf()))), "create numeric texture");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0u;
    UINT64 bytes = 0ull, rowBytes = 0ull;
    device.GetCopyableFootprints(&desc, subresource, 1u, 0ull, &fp, &rows, &rowBytes, &bytes);
    const auto& f = fp.Footprint;
    Require(bytes != UINT64_MAX && rowBytes == UINT64{f.Width} * sizeof(UINT) &&
        texels.size() == size_t{f.Width} * rows * f.Depth, "produce one exact native upload footprint");
    std::vector<std::byte> payload(static_cast<size_t>(bytes));
    for (UINT z = 0u; z < f.Depth; ++z) {
        for (UINT y = 0u; y < rows; ++y) {
            const size_t row = size_t{z} * rows + y;
            std::memcpy(payload.data() + fp.Offset + row * f.RowPitch, texels.data() + row * f.Width,
                static_cast<size_t>(rowBytes));
        }
    }
    Require(SUCCEEDED(fixtures::CreateSeededUploadBuffer(&device, payload, upload)), "seed the upload footprint");
    D3D12_TEXTURE_COPY_LOCATION source{}, target{};
    source.pResource = upload.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = fp;
    target.pResource = resource.Get();
    target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    target.SubresourceIndex = subresource;
    commands.CopyTextureRegion(&target, 0u, 0u, 0u, &source, nullptr);
    const auto restore = fixtures::TransitionBarrier(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, finalState, subresource);
    commands.ResourceBarrier(1u, &restore);
    return resource;
}

void CheckComputeRaw(const std::filesystem::path& output, const wchar_t* file, std::span<const UINT> expected)
{
    const auto raw = output / file;
    Require(std::filesystem::file_size(raw) == expected.size_bytes(), "raw data has tight native texels");
    std::vector<UINT> actual(expected.size());
    std::ifstream stream(raw, std::ios::binary);
    Require(static_cast<bool>(stream.read(reinterpret_cast<char*>(actual.data()),
                static_cast<std::streamsize>(expected.size_bytes()))) &&
            std::equal(actual.begin(), actual.end(), expected.begin()), "read exactly the selected native texels");
}

void CheckNumericSidecar(const std::filesystem::path& output)
{
    std::ifstream stream(output / L"pass_probe_f0001.txt");
    std::string row;
    bool depth = false, exposure = false, rgb9e5 = false, array = false, volume = false, writer = false;
    while (std::getline(stream, row)) {
        if (row.find(" saved=1 ") == std::string::npos) continue;
        if (row.find(" tag=gb_depth size=1x1 ") != std::string::npos) {
            const auto value = row.find(" mean=");
            Require(value != std::string::npos && std::fabs(std::stod(row.substr(value + 6u)) - 0.25) < 1e-6,
                "D24 depth is decoded as UNORM24 instead of R32 float or stencil");
            depth = true;
        } else if (row.find(" tag=fsr_in size=1x1 ") != std::string::npos) {
            rgb9e5 = row.find(" mean=0.25,0.5,1 ") != std::string::npos;
        } else if (row.find(" tag=fsr_out size=1x1 ") != std::string::npos) {
            const auto value = row.find(" mean=");
            Require(value != std::string::npos && std::fabs(std::stod(row.substr(value + 6u)) - 1e-7) < 1e-13,
                "1x1 float statistics retain small nonzero exposure values");
            exposure = true;
        } else if (row.find(" tag=uav_small size=1x1 ") != std::string::npos) {
            array = row.find(" mean=4047700873,4047700873,4047700873 ") != std::string::npos &&
                row.find(" binding-token=11 write-epoch=12 shader=0x42 ") != std::string::npos &&
                row.ends_with(" raw-saved=1 raw-bytes=4 subresource=1");
        } else if (row.find(" tag=uav_volume size=2x2 ") != std::string::npos) {
            volume = row.find(" source-depth=3 source-z=2 pixel-bytes=4 ") != std::string::npos &&
                row.ends_with(" raw-saved=1 raw-bytes=16 subresource=0");
        } else if (row.find(" tag=exposure_rt size=1x1 ") != std::string::npos) {
            writer = row.find(" mean=0.0078125,0.25,4 ") != std::string::npos &&
                row.find(" binding-token=31 write-epoch=0 shader=0xefcdab8967452301 writer-op=47 ") != std::string::npos &&
                row.find(" shader-sha=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef ") != std::string::npos &&
                row.ends_with(" raw-saved=1 raw-bytes=16 subresource=1");
        }
    }
    Require(depth && exposure && rgb9e5 && array && volume && writer, "numeric sidecars identify all completed samples");
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    Require(argc <= 2, "usage: test_pass_probe_rtv_mip_gpu [empty private output directory]");
    const bool ownsOutput = argc == 1;
    std::filesystem::path output;
    if (ownsOutput) {
        // Parallel gate runs own separate directories. Keep the files if an
        // assertion fails, and clean them after all readback checks pass.
        output = std::filesystem::temp_directory_path() /
            (L"boxpcxs_pass_probe_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
             std::to_wstring(GetTickCount64()));
        Require(std::filesystem::create_directory(output), "create private gate capture directory");
    } else {
        output = std::filesystem::absolute(argv[1]);
    }
    std::printf("pass probe captures: %ls\n", output.c_str());
    Require(std::filesystem::is_directory(output) && std::filesystem::is_empty(output),
            "private capture directory must already exist and be empty");
    Require(SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", L"1") &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", output.c_str()) &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXTERNAL", L"1") &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE", L"1") &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE_SHADER", kFixtureExposureDigest) &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_GRAPHICS_SHADER", kFixtureExposureDigest) &&
            SetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_MAX_WIDTH", L"1280"),
            "process-local headless probe configuration");
    Require(Probe::WantsExposureTarget(), "targeted exposure probe is opt-in");
    Require(!Probe::ParseExposureDigest(kFixtureExposureDigest, 63u) &&
            !Probe::ParseExposureDigest(L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdeg", 64u),
            "short and non-hex caller digests are rejected");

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
    dh.NumDescriptors = 3u;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Require(SUCCEEDED(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(rtvHeap.GetAddressOf()))),
            "native RTV slots for both mips and the typeless target");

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

    // Red in BGRA storage catches an accidental RGBA decoder. The typeless
    // texture and its view must survive through the same fence as the probes.
    const auto bgraDesc = fixtures::Texture2DDesc(kWidth[0], kHeight[0], DXGI_FORMAT_B8G8R8A8_TYPELESS,
        1u, 1u, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12Resource> bgra;
    Require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bgraDesc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(bgra.GetAddressOf()))), "typeless BGRA target");
    D3D12_RENDER_TARGET_VIEW_DESC bgraView{};
    bgraView.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgraView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE bgraHandle{start + 2u * stride};
    device->CreateRenderTargetView(bgra.Get(), &bgraView, bgraHandle);
    commands->ClearRenderTargetView(bgraHandle, kClear[0], 0u, nullptr);
    pc_compat::ScarlettPresentCapture capture;
    const auto recordBgra = [&](DXGI_FORMAT viewFormat) {
        return capture.Record(device, *commands.Get(), bgra.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            1u, 0u, viewFormat, output.c_str());
    };
    Require(!recordBgra(DXGI_FORMAT_UNKNOWN) && !recordBgra(bgraDesc.Format) && !recordBgra(kFormat) &&
        !capture.pending && !capture.buffer, "reject missing, typeless or cross-family views before allocating");
    Require(recordBgra(bgraView.Format) && capture.pending && capture.format == bgraView.Format,
        "record the typed BGRA view of a typeless texture");

    const UINT rgbWord = (16u << 27u) | (256u << 18u) | (128u << 9u) | 64u;
    const UINT exposureWord = std::bit_cast<UINT>(1e-7f);
    const UINT arrayWord = 4047700873u;
    const std::array<UINT, 12> volumeWords{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u};
    auto volumeDesc = fixtures::Texture2DDesc(2u, 2u, DXGI_FORMAT_R32_UINT, 1u, 3u,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    volumeDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    std::array<ComPtr<ID3D12Resource>, 4> uploads;
    const auto rgb = SeedTexture(*device, *commands.Get(),
        fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_R9G9B9E5_SHAREDEXP), 0u, {&rgbWord, 1u},
        D3D12_RESOURCE_STATE_COMMON, uploads[0]);
    const auto exposure = SeedTexture(*device, *commands.Get(),
        fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_R32_FLOAT), 0u, {&exposureWord, 1u},
        D3D12_RESOURCE_STATE_COMMON, uploads[1]);
    const auto array = SeedTexture(*device, *commands.Get(),
        fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_R32_UINT, 1u, 2u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
        1u, {&arrayWord, 1u}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uploads[2]);
    const auto volume = SeedTexture(*device, *commands.Get(), volumeDesc, 0u, volumeWords,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uploads[3]);

    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    ComPtr<ID3D12Resource> depth;
    const auto depthDesc = fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_D24_UNORM_S8_UINT,
        1u, 1u, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dh.NumDescriptors = 1u;
    Require(SUCCEEDED(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(dsvHeap.GetAddressOf()))) &&
            SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(depth.GetAddressOf()))),
        "a genuine single-texel D24S8 depth target");
    const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
    commands->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 165u, 0u, nullptr);
    const auto depthRest = fixtures::TransitionBarrier(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
    commands->ResourceBarrier(1u, &depthRest);

    constexpr std::array<float, 4> exposureClear{0.0078125f, 0.25f, 4.f, 1.5f};
    ComPtr<ID3D12Resource> exposureRtv;
    ComPtr<ID3D12DescriptorHeap> exposureHeap;
    const auto exposureDesc = fixtures::Texture2DDesc(2u, 2u, DXGI_FORMAT_R32G32B32A32_FLOAT,
        2u, 1u, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Require(SUCCEEDED(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(exposureHeap.GetAddressOf()))) &&
            SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &exposureDesc,
                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(exposureRtv.GetAddressOf()))),
        "typed exposure RTV with decoy 2x2 mip0 and actual 1x1 mip1");
    D3D12_RENDER_TARGET_VIEW_DESC exposureView{};
    exposureView.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    exposureView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    exposureView.Texture2D.MipSlice = 1u;
    const auto exposureHandle = exposureHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(exposureRtv.Get(), &exposureView, exposureHandle);
    commands->ClearRenderTargetView(exposureHandle, exposureClear.data(), 0u, nullptr);
    Probe::ProbeTarget genericTarget{};
    Require(Probe::RecordOneTarget(*device, *commands.Get(), *exposureRtv.Get(), exposureView.Format,
                "generic", false, 1u, genericTarget) == DXGI_ERROR_UNSUPPORTED && !genericTarget.readback,
        "FP32x4 must not enter an ordinary probe or record a barrier from the wrong state");
    const auto fixtureShader = *Probe::ExposureDigest();
    auto wrongShader = fixtureShader;
    wrongShader.back() ^= 1u;
    Require(!Probe::TryRecordExposureTarget(*device, *commands.Get(), kFixtureBucket, *exposureRtv.Get(),
                exposureView.Format, 1u, 31ull, wrongShader, 47u, commands.Get()) &&
            !Probe::TryRecordExposureTarget(*device, *commands.Get(), kFixtureBucket, *exposureRtv.Get(),
                exposureView.Format, 0u, 31ull, fixtureShader, 47u, commands.Get()),
        "reject a similar shader hash or the wrong RTV mip before consuming the exposure slot");

    std::array<ComPtr<IUnknown>, 6> numericLeases{
        Probe::TryRecordExternalUpscale(device, commands.Get(), kFixtureBucket, rgb.Get(), exposure.Get(), DXGI_FORMAT_R32_FLOAT),
        Probe::TryRecordClosePass(device, commands.Get(), kFixtureBucket, 0u, 2u,
            exposure.Get(), DXGI_FORMAT_R32_FLOAT, 0u, depth.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT, 0u),
        Probe::TryRecordComputeTarget(*device, *commands.Get(), kFixtureBucket, *array.Get(), DXGI_FORMAT_R32_UINT,
            1u, 0u, false, 11ull, 12ull, 0x42ull),
        Probe::TryRecordComputeTarget(*device, *commands.Get(), kFixtureBucket, *volume.Get(), DXGI_FORMAT_R32_UINT,
            0u, 2u, true, 21ull, 22ull, 0x43ull),
        // Write an actual RTV clear for this fixture. The writer ID is a
        // synthetic tuple, so the test does not claim a title draw or PresentX.
        Probe::TryRecordExposureTarget(*device, *commands.Get(), kFixtureBucket, *exposureRtv.Get(),
            exposureView.Format, 1u, 31ull, fixtureShader, 47u, commands.Get()),
        // A second exposure write in the same frame uses the next exposure slot.
        Probe::TryRecordExposureTarget(*device, *commands.Get(), kFixtureBucket, *exposureRtv.Get(),
            exposureView.Format, 1u, 31ull, fixtureShader, 47u, commands.Get()),
    };
    Require(std::all_of(numericLeases.begin(), numericLeases.end(), [](const auto& lease) { return lease != nullptr; }),
        "record each small, depth, array and volume probe");

    constexpr std::array<float, 4> selectedAfterClear{0.125f, 2.f, 8.f, 1.f};
    Require(!Probe::TryRecordSelectedGraphicsBefore(*device, *commands.Get(), kFixtureBucket,
                *exposureRtv.Get(), exposureView.Format, 1u, 31ull, wrongShader, 48u, commands.Get()),
        "selected graphics capture rejects a different full SHA");
    auto selected = Probe::TryRecordSelectedGraphicsBefore(*device, *commands.Get(), kFixtureBucket,
        *exposureRtv.Get(), exposureView.Format, 1u, 31ull, fixtureShader, 48u, commands.Get());
    Require(selected && selected->probeSeq == 18u, "selected draw reserves independent paired slot");
    commands->ClearRenderTargetView(exposureHandle, selectedAfterClear.data(), 0u, nullptr);
    Require(Probe::RecordSelectedGraphicsAfter(*device, *commands.Get(), *selected.Get()) &&
        !Probe::RecordSelectedGraphicsAfter(*device, *commands.Get(), *selected.Get()) &&
        selected->targets[0].sourceObject == selected->targets[1].sourceObject &&
        selected->targets[0].writerDigest == selected->targets[1].writerDigest &&
        selected->targets[0].writerOp == selected->targets[1].writerOp &&
        selected->targets[0].subresource == selected->targets[1].subresource,
        "one lease records two distinct copies of the same RTV identity around a native write");
    Require(SUCCEEDED(commands->Close()), "native list closes");
    ID3D12CommandList* const lists[]{commands.Get()};
    queue->ExecuteCommandLists(1u, lists);
    Require(SUCCEEDED(queue->Signal(fence.Get(), kFenceValue)), "signal actual native completion");
    for (const auto& lease : leases) {
        // Zero title token / submit bucket: never assert a successful PresentX.
        Require(Probe::TryStampFence(lease.Get(), fence.Get(), kFenceValue, {}, queue.Get()),
                "stamp actual queue and retired submission value on each lease");
    }
    for (const auto& lease : numericLeases) {
        Require(Probe::TryStampFence(lease.Get(), fence.Get(), kFenceValue, {}, queue.Get()),
            "stamp actual queue and retired submission value on numeric lease");
    }
    Require(Probe::TryStampFence(selected.Get(), fence.Get(), kFenceValue, {}, queue.Get()),
        "paired snapshot has one actual submission fence");
    Require(SUCCEEDED(fixtures::WaitForNativeFence(fence.Get(), kFenceValue, 10000u, nullptr, device)) &&
            fence->GetCompletedValue() == kFenceValue,
            "single real native fence safely covers both copies");

    for (UINT mip = 0u; mip < 2u; ++mip) {
        CheckRawReadback(*device, color->GetDesc(), *leases[mip].Get(), mip);
        leases[mip].Reset();
        const auto name = std::wstring(L"pass_f0001_p1_s0") + std::to_wstring(mip) + L"_sdr_rt.bmp";
        CheckBitmap(output / name, mip);
    }
    capture.Consume();
    CheckBitmap(output / L"frame_000001_p0.bmp", 0u);
    CheckSidecar(output);
    std::puts("PASS: native red mip0 and green mip1 probe copied and retired on one real fence");
    for (auto& lease : numericLeases) lease.Reset();
    CheckComputeRaw(output, L"pass_f0001_p1_s12_uav_small.raw", {&arrayWord, 1u});
    CheckComputeRaw(output, L"pass_f0001_p1_s14_uav_volume.raw", std::span{volumeWords}.last(4u));
    const auto rtvWords = std::bit_cast<std::array<UINT, 4>>(exposureClear);
    CheckComputeRaw(output, L"pass_f0001_p1_s16_exposure_rt.raw", rtvWords);
    CheckComputeRaw(output, L"pass_f0001_p1_s17_exposure_rt.raw", rtvWords);
    CheckNumericSidecar(output);
    selected.Reset();
    CheckComputeRaw(output, L"pass_f0001_p1_s18_draw_rt_before.raw", rtvWords);
    CheckComputeRaw(output, L"pass_f0001_p1_s18_draw_rt_after.raw",
        std::bit_cast<std::array<UINT, 4>>(selectedAfterClear));
    std::puts("PASS: native 1x1 float, RGB9E5, D24S8, R32_UINT array, selected volume slice and exact paired draw-target bytes");
    if (ownsOutput) {
        std::error_code cleanupError;
        std::filesystem::remove_all(output, cleanupError);
        Require(!cleanupError, "clean private gate capture directory");
    }
    return 0;
}
