#include "scarlett_present.h"
#include "tests/fixtures/buffer_readback_fixture.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>
#include <wrl/implements.h>

namespace {

namespace fixtures = pc_compat::test_fixtures;
using Microsoft::WRL::ComPtr;

constexpr UINT kWidth = 3u;
constexpr DXGI_FORMAT kHdr10 = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kSdr = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr UINT kMaxCode = 1023u;
constexpr std::array<UINT, 3> kUntouched{497u, 609u, 713u};

constexpr UINT PackOpaquePq(UINT red, UINT green, UINT blue)
{
    return red | (green << 10u) | (blue << 20u) | (3u << 30u);
}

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

// Drive the public Present recovery path without submitting to a GPU or DXGI.
class PresentRecoveryQueueFence final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, ID3D12CommandQueue, ID3D12Fence> {
public:
    HRESULT signalResult = S_OK;
    UINT64 completedOnSignal = 0u;
    UINT64 completed = 0u;
    UINT signalCalls = 0u;

    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* fence, UINT64 value) noexcept override
    {
        Require(fence == static_cast<ID3D12Fence*>(this) && value == 1u, "recover the failed Present marker");
        ++signalCalls;
        if (SUCCEEDED(signalResult)) completed = completedOnSignal;
        return signalResult;
    }
    UINT64 STDMETHODCALLTYPE GetCompletedValue() noexcept override { return completed; }
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64, HANDLE) noexcept override { return E_UNEXPECTED; }
    HRESULT STDMETHODCALLTYPE Signal(UINT64) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) noexcept override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) noexcept override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource*, UINT, const D3D12_TILED_RESOURCE_COORDINATE*,
        const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT, const D3D12_TILE_RANGE_FLAGS*,
        const UINT*, const UINT*, D3D12_TILE_MAPPING_FLAGS) noexcept override {}
    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*,
        ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
        D3D12_TILE_MAPPING_FLAGS) noexcept override {}
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT, ID3D12CommandList* const*) noexcept override
    {
        Require(false, "failed recovery must not submit another list");
    }
    void STDMETHODCALLTYPE SetMarker(UINT, const void*, UINT) noexcept override {}
    void STDMETHODCALLTYPE BeginEvent(UINT, const void*, UINT) noexcept override {}
    void STDMETHODCALLTYPE EndEvent() noexcept override {}
    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence*, UINT64) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64*, UINT64*) noexcept override { return E_NOTIMPL; }
    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() noexcept override { return {}; }
};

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

ComPtr<ID3D12Resource> CreateRtvTexture(ID3D12Device& device, DXGI_FORMAT format = kHdr10,
    UINT width = kWidth, UINT height = 1u)
{
    const auto desc = fixtures::Texture2DDesc(width, height, format, 1u, 1u,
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
    static void VerifyRecoveryErrors()
    {
        const auto verify = [](HRESULT retryResult, UINT64 completed, HRESULT expected,
                              UINT64 queuedMarker, UINT64 retainedMarker, const char* label) {
            const auto mockHold = Microsoft::WRL::Make<PresentRecoveryQueueFence>();
            auto* const mock = mockHold.Get();
            Require(mock != nullptr, "make synthetic Present queue and fence");
            auto* const queue = static_cast<ID3D12CommandQueue*>(mock);
            mock->signalResult = retryResult;
            mock->completedOnSignal = completed;

            ScarlettPresenter presenter;
            presenter.queue_ = queue;
            presenter.fence_ = static_cast<ID3D12Fence*>(mock);
            presenter.queueStatus_ = E_FAIL;
            UINT planeMask = UINT_MAX;
            auto& telemetry = GetScarlettPresentPlaneTelemetry();
            const auto failures = telemetry.preSubmitFailures.load(std::memory_order_relaxed);
            const auto noOps = telemetry.headlessNoOps.load(std::memory_order_relaxed);
            const auto result = presenter.Present(queue, 0u, nullptr, nullptr,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON, &planeMask);
            Require(result == expected, label);
            Require(mock->signalCalls == 1u && planeMask == 0u, "recovery publishes no planes");
            Require(presenter.lastSignaledFenceValue_ == queuedMarker &&
                presenter.copySlots_[0].fenceValue == retainedMarker,
                "unretired copy keeps its marker");
            Require(telemetry.preSubmitFailures.load(std::memory_order_relaxed) ==
                failures + (FAILED(expected) ? 1u : 0u), "account for the recovery error");
            Require(telemetry.headlessNoOps.load(std::memory_order_relaxed) ==
                noOps + (SUCCEEDED(expected) ? 1u : 0u), "only completed recovery reaches presentation");

            // Let the presenter destructor retire the synthetic marker safely.
            mock->signalResult = S_OK;
            mock->completed = mock->completedOnSignal = 1u;
        };
        verify(S_OK, UINT64_MAX, DXGI_ERROR_DEVICE_REMOVED, 1u, 1u,
            "return the retirement error even after the replacement signal succeeds");
        verify(E_ACCESSDENIED, 0u, E_ACCESSDENIED, 0u, 0u, "return the actual recovery signal error");
        verify(S_OK, 1u, S_OK, 1u, 0u, "successful recovery retires the slot and can present");
        std::puts("PASS: Present recovery preserves signal and retirement errors");
    }

    static void ReadRenderedPixels(ID3D12Device& device, fixtures::CommandQueueFixture& gpu,
        ID3D12Resource& output, D3D12_RESOURCE_STATES outputState, std::span<UINT> pixels)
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
        const size_t width = static_cast<size_t>(outputDesc.Width);
        Require(pixels.size() == width * outputDesc.Height, "destination matches scanout extent");
        const D3D12_RANGE readRange{static_cast<SIZE_T>(footprint.Offset), static_cast<SIZE_T>(readbackBytes)};
        void* mapped = nullptr;
        RequireOk(readback->Map(0u, &readRange, &mapped), "map scanout readback");
        Require(mapped != nullptr, "read actual scanout pixels");
        const auto* firstRow = static_cast<const std::byte*>(mapped) + footprint.Offset;
        for (size_t row = 0; row < outputDesc.Height; ++row) {
            std::memcpy(pixels.data() + row * width, firstRow + row * footprint.Footprint.RowPitch,
                width * sizeof(UINT));
        }
        constexpr D3D12_RANGE noWrite{};
        readback->Unmap(0u, &noWrite);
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
        SdrPixels pixels{};
        ReadRenderedPixels(device, gpu, *output.Get(), outputState, pixels);
        present.ReleaseHdr10Overlay(true);
        return pixels;
    }

    static void VerifyTransparentTitlePlane(ID3D12Device& device, fixtures::CommandQueueFixture& gpu)
    {
        ScarlettPresenter present;
        present.width_ = kWidth;
        present.height_ = 1u;
        present.swapchainHdrActive_ = true;
        constexpr float whiteNits = 160.0f;
        present.outputColor_.color = {true, true, whiteNits};
        RequireOk(present.PrepareCommands(gpu.Queue()), "prepare title plane commands");
        RequireOk(present.EnsureComposeRuntime(kHdr10), "prepare two-plane HDR10 compose");

        const auto title = CreateRtvTexture(device);
        const auto overlay = CreateRtvTexture(device, kSdr);
        const auto output = CreateRtvTexture(device);
        const auto outputRtv = present.BackbufferRtv(0u);
        const auto titleRtv = present.BackbufferRtv(1u);
        const auto overlayRtv = present.BackbufferRtv(2u);
        device.CreateRenderTargetView(output.Get(), nullptr, outputRtv);
        device.CreateRenderTargetView(title.Get(), nullptr, titleRtv);
        device.CreateRenderTargetView(overlay.Get(), nullptr, overlayRtv);

        RequireOk(gpu.BeginRecording(), "begin title two-plane commands");
        auto& commands = *gpu.List();
        const float blue[4]{0.0f, 0.0f, 1.0f, 0.0f};
        const float center[4]{UnormCode(kUntouched[0]), UnormCode(kUntouched[1]), UnormCode(kUntouched[2]), 0.0f};
        constexpr D3D12_RECT centerRect{1, 0, 2, 1};
        commands.ClearRenderTargetView(titleRtv, blue, 0u, nullptr);
        commands.ClearRenderTargetView(titleRtv, center, 1u, &centerRect);
        // Pure PQ blue detects low-code leakage in an unnecessary gamut
        // round trip. The center's transparent RGB must contribute nothing.
        constexpr SdrPixels ui{0u, EncodeGray8(255, 0), EncodeGray8(255)};
        SeedSdrPixels(commands, overlayRtv, ui);
        present.Transition(commands, title.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        present.Transition(commands, overlay.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        constexpr auto pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        constexpr auto sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        const auto transfer = present.ComputeComposeTransferParams(kHdr10, pq, kSdr, sdr, kHdr10, pq, true);
        present.RecordComposePass(commands, 0u, outputRtv, title.Get(), title->GetDesc(),
            overlay.Get(), overlay->GetDesc(), {}, transfer);

        SdrPixels pixels{};
        ReadRenderedPixels(device, gpu, *output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, pixels);
        std::printf("Title two-plane HDR10 R10 pixels: %08X %08X %08X\n", pixels[0], pixels[1], pixels[2]);
        Require(pixels[0] == PackOpaquePq(0u, 0u, kMaxCode), "transparent title overlay preserves saturated PQ exactly");
        Require(pixels[1] == PackOpaquePq(kUntouched[0], kUntouched[1], kUntouched[2]),
            "transparent title overlay contributes no RGB and retains opaque scanout");
        CheckNeutral(pixels[2], PqCode(whiteNits), "opaque title UI white uses the HDR output reference white");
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
            SdrPixels actual{};
            ReadRenderedPixels(device, gpu, *output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, actual);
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

    static void VerifyWindowAspect(ID3D12Device& device, fixtures::CommandQueueFixture& gpu)
    {
        constexpr LONG width = 320;
        constexpr LONG height = 180;
        ScarlettPresenter present;
        present.width_ = width;
        present.height_ = height;
        RequireOk(present.PrepareCommands(gpu.Queue()), "prepare window aspect commands");
        RequireOk(present.EnsureComposeRuntime(kSdr), "prepare window aspect composition");

        const auto draw = [&](const char* label, UINT clientWidth, UINT clientHeight,
                             const ScarlettViewRect* sceneRect, const ScarlettViewRect* overlayRect,
                             D3D12_RECT expectedScene, D3D12_RECT expectedOverlay) {
            const auto scene = CreateRtvTexture(device, kSdr, width, height);
            const auto output = CreateRtvTexture(device, kSdr, width, height);
            const auto overlay = overlayRect ? CreateRtvTexture(device, kSdr, 40u, 60u) : ComPtr<ID3D12Resource>{};
            const auto outputRtv = present.BackbufferRtv(0u);
            const auto sceneRtv = present.BackbufferRtv(1u);
            device.CreateRenderTargetView(output.Get(), nullptr, outputRtv);
            device.CreateRenderTargetView(scene.Get(), nullptr, sceneRtv);
            RequireOk(gpu.BeginRecording(), "begin window aspect commands");
            auto& commands = *gpu.List();
            constexpr float sentinel[4]{1.0f, 0.0f, 1.0f, 1.0f};
            constexpr float white[4]{1.0f, 1.0f, 1.0f, 1.0f};
            commands.ClearRenderTargetView(outputRtv, sentinel, 0u, nullptr);
            commands.ClearRenderTargetView(sceneRtv, white, 0u, nullptr);
            constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            constexpr auto target = D3D12_RESOURCE_STATE_RENDER_TARGET;
            present.Transition(commands, scene.Get(), target, read);
            if (overlay) {
                const auto overlayRtv = present.BackbufferRtv(2u);
                device.CreateRenderTargetView(overlay.Get(), nullptr, overlayRtv);
                constexpr float red[4]{1.0f, 0.0f, 0.0f, 1.0f};
                commands.ClearRenderTargetView(overlayRtv, red, 0u, nullptr);
                present.Transition(commands, overlay.Get(), target, read);
            }

            ScarlettPresentPlane planes[2]{};
            planes[0].destinationRect = sceneRect;
            planes[1].destinationRect = overlayRect;
            const auto sceneDesc = scene->GetDesc();
            const auto overlayDesc = overlay ? overlay->GetDesc() : D3D12_RESOURCE_DESC{};
            const auto rects = present.ResolvePresentRects(planes, overlay ? 2u : 1u, scene.Get(), sceneDesc,
                overlay.Get(), overlayDesc, width, height, clientWidth, clientHeight);
            present.RecordComposePass(commands, 0u, outputRtv, scene.Get(), sceneDesc,
                overlay.Get(), overlayDesc, rects, {});

            std::vector<UINT> pixels(width * height);
            ReadRenderedPixels(device, gpu, *output.Get(), target, pixels);
            const auto contains = [](D3D12_RECT rect, LONG x, LONG y) {
                return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
            };
            for (LONG y = 0; y < height; ++y) {
                for (LONG x = 0; x < width; ++x) {
                    UINT expected = 0xFF000000u;
                    if (contains(expectedOverlay, x, y)) {
                        expected = 0xFF0000FFu;
                    } else if (contains(expectedScene, x, y)) {
                        expected = 0xFFFFFFFFu;
                    }
                    const UINT actual = pixels[static_cast<size_t>(y) * width + static_cast<size_t>(x)];
                    if (actual != expected) {
                        std::fprintf(stderr, "FAIL: %s at (%ld, %ld) expected=%08X actual=%08X\n",
                            label, x, y, expected, actual);
                        std::exit(1);
                    }
                }
            }
            std::printf("PASS: %s\n", label);
        };

        constexpr ScarlettViewRect full{0.0f, 0.0f, 1.0f, 1.0f};
        constexpr ScarlettViewRect sceneSubRect{0.125f, 0.0f, 0.875f, 1.0f};
        constexpr ScarlettViewRect overlaySubRect{0.5f, 0.0f, 0.75f, 1.0f};
        draw("matching window uses the full canvas", 640u, 360u, nullptr, nullptr, {0, 0, width, height}, {});
        // These backbuffer bounds reproduce 60-pixel bars at 1920x1200 after HWND stretch.
        draw("16:10 window letterboxes the default destination", 1920u, 1200u,
            nullptr, nullptr, {0, 9, width, 171}, {});
        draw("wide window pillarboxes an explicit full destination", 400u, 180u,
            &full, nullptr, {32, 0, 288, height}, {});
        draw("scene and overlay retain explicit destinations in one fitted canvas", 1920u, 1200u,
            &sceneSubRect, &overlaySubRect, {40, 9, 280, 171}, {160, 9, 240, 171});
    }
};

} // namespace pc_compat

int main()
{
    pc_compat::ScarlettHdr10OverlayTestAccess::VerifyRecoveryErrors();
    fixtures::NativeDeviceFixture native;
    RequireOk(native.Initialize(), "create native D3D12 device");
    fixtures::CommandQueueFixture gpu;
    RequireOk(gpu.Initialize(native.Device()), "create graphics queue");
    const auto pixels = pc_compat::ScarlettHdr10OverlayTestAccess::DrawAndReadback(*native.Device(), gpu);
    CheckNeutral(pixels[0], PqCode(100.0), "50% 200-nit white on black mixes to 100 nits");
    const UINT unchanged = PackOpaquePq(kUntouched[0], kUntouched[1], kUntouched[2]);
    Require(pixels[1] == unchanged, "transparent F1 layer preserves the title's exact 10-bit RGB and alpha");
    const double nits = DecodePq(PqCode(400.0)) * 0.75 + 300.0 * 0.25;
    CheckNeutral(pixels[2], PqCode(nits), "25% 300-nit white blends over a bright PQ scene in linear light");
    std::printf("PASS: HDR10 overlay R10 pixels %08X %08X %08X\n", pixels[0], pixels[1], pixels[2]);
    pc_compat::ScarlettHdr10OverlayTestAccess::VerifyTransparentTitlePlane(*native.Device(), gpu);
    pc_compat::ScarlettHdr10OverlayTestAccess::VerifyStudioRange(*native.Device(), gpu);
    pc_compat::ScarlettHdr10OverlayTestAccess::VerifyWindowAspect(*native.Device(), gpu);
    return 0;
}
