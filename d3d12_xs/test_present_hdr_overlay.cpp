#include "scarlett_present.h"
#include "tests/fixtures/buffer_readback_fixture.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

namespace fixtures = pc_compat::test_fixtures;
using Microsoft::WRL::ComPtr;

constexpr UINT kWidth = 3u;
constexpr DXGI_FORMAT kHdr10 = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kSdr = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr UINT kMaxCode = 1023u;
constexpr std::array<UINT, 3> kUntouched{497u, 609u, 713u};

void Require(bool passed, const char* label)
{
    if (!passed) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        std::exit(1);
    }
}

void RequireOk(HRESULT hr, const char* label)
{
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: %s (0x%08lX)\n", label, static_cast<unsigned long>(hr));
        std::exit(1);
    }
}

// Independent ST 2084 reference. The last sample starts with a quantized
// background, so decode its real R10 code before applying the expected blend.
double EncodePq(double nits)
{
    const double p = std::pow(nits / 10000.0, 2610.0 / 16384.0);
    return std::pow((3424.0 / 4096.0 + 2413.0 / 128.0 * p) / (1.0 + 2392.0 / 128.0 * p), 2523.0 / 32.0);
}

double DecodePq(double code)
{
    const double p = std::pow(code / kMaxCode, 32.0 / 2523.0);
    return 10000.0 * std::pow((p - 3424.0 / 4096.0) / (2413.0 / 128.0 - 2392.0 / 128.0 * p), 16384.0 / 2610.0);
}

UINT PqCode(double nits)
{
    return static_cast<UINT>(std::lround(EncodePq(nits) * kMaxCode));
}

float UnormCode(UINT code)
{
    return static_cast<float>(code) / static_cast<float>(kMaxCode);
}

void CheckNeutral(UINT pixel, UINT expected, const char* label)
{
    for (UINT channel = 0u; channel < 3u; ++channel) {
        const UINT actual = (pixel >> (10u * channel)) & kMaxCode;
        Require(std::abs(static_cast<int>(actual) - static_cast<int>(expected)) <= 1, label);
    }
    Require((pixel >> 30u) == 3u, "maintain opaque scanout alpha");
}

ComPtr<ID3D12Resource> CreateRtvTexture(ID3D12Device& device, DXGI_FORMAT format = kHdr10)
{
    const auto desc = fixtures::Texture2DDesc(kWidth, 1u, format, 1u, 1u,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto heap = fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    RequireOk(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(texture.GetAddressOf())), "create Present fixture");
    return texture;
}

using SdrPixels = std::array<UINT, kWidth>;

constexpr UINT EncodeGray8(UINT rgb, UINT alpha = 255u)
{
    return rgb * 0x010101u | (alpha << 24u);
}

void SeedSdrPixels(ID3D12GraphicsCommandList& commands, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const SdrPixels& pixels)
{
    for (UINT x = 0u; x < pixels.size(); ++x) {
        const D3D12_RECT pixel{static_cast<LONG>(x), 0, static_cast<LONG>(x + 1u), 1};
        const float rgb = static_cast<float>(pixels[x] & 255u) / 255.0f;
        const float alpha = static_cast<float>(pixels[x] >> 24u) / 255.0f;
        const float color[4]{rgb, rgb, rgb, alpha};
        commands.ClearRenderTargetView(rtv, color, 1u, &pixel);
    }
}

} // namespace

namespace pc_compat {

struct ScarlettHdr10OverlayTestAccess {
    static SdrPixels ReadRenderedPixels(ID3D12Device& device, fixtures::CommandQueueFixture& gpu,
        ID3D12Resource& output, D3D12_RESOURCE_STATES outputState)
    {
        const auto outputDesc = output.GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 readbackBytes = 0u;
        device.GetCopyableFootprints(&outputDesc, 0u, 1u, 0u, &footprint, nullptr, nullptr, &readbackBytes);
        ComPtr<ID3D12Resource> readback;
        RequireOk(fixtures::CreateCommittedBuffer(&device, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, readbackBytes, readback), "create scanout readback");
        auto& commands = *gpu.List();
        ScarlettPresenter::Transition(commands, &output, outputState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = &output;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commands.CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        RequireOk(gpu.SubmitAndWait(), "retire composition before readback");
        SdrPixels pixels{};
        RequireOk(fixtures::ReadbackBufferBytes(readback.Get(), static_cast<size_t>(footprint.Offset),
            pixels.data(), sizeof(pixels)), "read actual scanout pixels");
        return pixels;
    }

    static std::array<UINT, kWidth> DrawAndReadback(ID3D12Device& device, fixtures::CommandQueueFixture& gpu)
    {
        ScarlettPresenter present;
        present.width_ = kWidth;
        present.height_ = 1u;
        RequireOk(present.PrepareCommands(gpu.Queue()), "prepare production present command runtime");
        RequireOk(present.EnsureComposeRuntime(kHdr10), "prepare ordinary title compose");
        RequireOk(present.PrepareHdr10Overlay(), "prepare production HDR10 overlay");

        const auto title = CreateRtvTexture(device);
        const auto output = CreateRtvTexture(device);
        const auto titleRtv = present.BackbufferRtv(1u);
        const auto outputRtv = present.BackbufferRtv(0u);
        device.CreateRenderTargetView(title.Get(), nullptr, titleRtv);
        device.CreateRenderTargetView(output.Get(), nullptr, outputRtv);

        RequireOk(gpu.BeginRecording(), "begin native GPU commands");
        auto& commands = *gpu.List();
        constexpr D3D12_RECT kLeft{0, 0, 1, 1};
        constexpr D3D12_RECT kCenter{1, 0, 2, 1};
        constexpr D3D12_RECT kRight{2, 0, 3, 1};
        const float black[4]{0.0f, 0.0f, 0.0f, 1.0f};
        const float middle[4]{UnormCode(kUntouched[0]), UnormCode(kUntouched[1]), UnormCode(kUntouched[2]), 1.0f};
        const float gray = UnormCode(PqCode(400.0));
        const float background[4]{gray, gray, gray, 1.0f};
        commands.ClearRenderTargetView(titleRtv, black, 1u, &kLeft);
        commands.ClearRenderTargetView(titleRtv, middle, 1u, &kCenter);
        commands.ClearRenderTargetView(titleRtv, background, 1u, &kRight);
        present.Transition(commands, title.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ScarlettPresenter::ComposeTransferParams titleTransfer{};
        titleTransfer.src0Mode = ScarlettPresenter::kSrcTransferHdr10Pq2020;
        titleTransfer.dstMode = ScarlettPresenter::kDstTransferHdr10Pq2020;
        present.RecordComposePass(commands, 0u, outputRtv, title.Get(), title->GetDesc(),
            nullptr, {}, {}, titleTransfer);

        auto outputState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        const auto layerRtv = present.BeginHdr10Overlay(commands, output.Get(), outputState);
        // Seed the premultiplied scRGB that the F1 linear blend produces.
        // The final production pass and all texture reads run on the GPU.
        const float white200AtHalf[4]{1.25f, 1.25f, 1.25f, 0.5f};
        const float white300AtQuarter[4]{0.9375f, 0.9375f, 0.9375f, 0.25f};
        commands.ClearRenderTargetView(layerRtv, white200AtHalf, 1u, &kLeft);
        commands.ClearRenderTargetView(layerRtv, white300AtQuarter, 1u, &kRight);
        present.EndHdr10Overlay(commands, output.Get(), outputState, outputRtv, true);
        const auto pixels = ReadRenderedPixels(device, gpu, *output.Get(), outputState);
        present.ReleaseHdr10Overlay(true);
        return pixels;
    }

    static void VerifyStudioRange(ID3D12Device& device, fixtures::CommandQueueFixture& gpu)
    {
        ScarlettPresenter present;
        present.width_ = kWidth;
        present.height_ = 1u;
        RequireOk(present.PrepareCommands(gpu.Queue()), "prepare Studio commands");
        RequireOk(present.EnsureComposeRuntime(kSdr), "prepare Studio compose");
        constexpr auto full = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        constexpr auto studio = DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;

        const auto draw = [&](const char* label, const SdrPixels& scene, DXGI_COLOR_SPACE_TYPE sceneSpace,
                             const SdrPixels* overlay, DXGI_COLOR_SPACE_TYPE overlaySpace, const SdrPixels& expected) {
            const auto title = CreateRtvTexture(device, kSdr);
            const auto output = CreateRtvTexture(device, kSdr);
            const auto ui = overlay ? CreateRtvTexture(device, kSdr) : ComPtr<ID3D12Resource>{};
            const auto outputRtv = present.BackbufferRtv(0u);
            const auto titleRtv = present.BackbufferRtv(1u);
            device.CreateRenderTargetView(output.Get(), nullptr, outputRtv);
            device.CreateRenderTargetView(title.Get(), nullptr, titleRtv);

            RequireOk(gpu.BeginRecording(), "begin Studio commands");
            auto& commands = *gpu.List();
            SeedSdrPixels(commands, titleRtv, scene);
            present.Transition(commands, title.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (ui) {
                const auto uiRtv = present.BackbufferRtv(2u);
                device.CreateRenderTargetView(ui.Get(), nullptr, uiRtv);
                SeedSdrPixels(commands, uiRtv, *overlay);
                present.Transition(commands, ui.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }

            const auto transfer = present.ComputeComposeTransferParams(kSdr, sceneSpace,
                ui ? kSdr : DXGI_FORMAT_UNKNOWN, overlaySpace, kSdr, full, false);
            if (sceneSpace == studio) Require(transfer.directCopyBlockedByColorSpace, "Studio scene needs conversion");
            present.RecordComposePass(commands, 0u, outputRtv, title.Get(), title->GetDesc(),
                ui.Get(), ui ? ui->GetDesc() : D3D12_RESOURCE_DESC{}, {}, transfer);
            const auto actual = ReadRenderedPixels(device, gpu, *output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            std::printf("%s %s RGBA codes: %08X %08X %08X\n", actual == expected ? "PASS" : "FAIL", label,
                actual[0], actual[1], actual[2]);
            Require(actual == expected, label);
        };

        constexpr SdrPixels range{EncodeGray8(16), EncodeGray8(235), EncodeGray8(126)};
        constexpr SdrPixels expanded{EncodeGray8(0), EncodeGray8(255), EncodeGray8(128)};
        constexpr SdrPixels black{EncodeGray8(0), EncodeGray8(0), EncodeGray8(0)};
        constexpr SdrPixels white{EncodeGray8(255), EncodeGray8(255), EncodeGray8(255)};
        constexpr SdrPixels transparentFull{};
        constexpr SdrPixels transparentStudio{EncodeGray8(16, 0), EncodeGray8(16, 0), EncodeGray8(16, 0)};
        constexpr SdrPixels alphaStudio{EncodeGray8(16, 128), EncodeGray8(16, 0), EncodeGray8(16, 255)};
        constexpr SdrPixels alphaExpected{EncodeGray8(187), EncodeGray8(255), EncodeGray8(0)};
        draw("Studio blit", range, studio, nullptr, full, expanded);
        draw("Studio scene with transparent full-range UI", range, studio, &transparentFull, full, expanded);
        draw("opaque Studio UI over full-range black", black, full, &range, studio, expanded);
        draw("full-range scene with transparent Studio UI", range, full, &transparentStudio, studio, range);
        draw("Studio RGB expansion preserves alpha", white, full, &alphaStudio, studio, alphaExpected);
        draw("full-range control", range, full, &transparentFull, full, range);
    }
};

} // namespace pc_compat

int main()
{
    fixtures::NativeDeviceFixture native;
    RequireOk(native.Initialize(), "create native D3D12 device");
    fixtures::CommandQueueFixture gpu;
    RequireOk(gpu.Initialize(native.Device()), "create graphics queue");
    const auto pixels = pc_compat::ScarlettHdr10OverlayTestAccess::DrawAndReadback(*native.Device(), gpu);
    CheckNeutral(pixels[0], PqCode(100.0), "50% 200-nit white on black mixes to 100 nits");
    const UINT unchanged = kUntouched[0] | (kUntouched[1] << 10u) | (kUntouched[2] << 20u) | (3u << 30u);
    Require(pixels[1] == unchanged, "transparent F1 layer preserves the title's exact 10-bit RGB and alpha");
    const double nits = DecodePq(PqCode(400.0)) * 0.75 + 300.0 * 0.25;
    CheckNeutral(pixels[2], PqCode(nits), "25% 300-nit white blends over a bright PQ scene in linear light");
    std::printf("PASS: HDR10 overlay R10 pixels %08X %08X %08X\n", pixels[0], pixels[1], pixels[2]);
    pc_compat::ScarlettHdr10OverlayTestAccess::VerifyStudioRange(*native.Device(), gpu);
    return 0;
}
