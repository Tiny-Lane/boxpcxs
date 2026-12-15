#include "scarlett_present_capture.h"
#include "scarlett_render_binding.h"

namespace pc_compat {

const wchar_t* ScarlettPresentCapture::ReadDirectory() noexcept
{
    static std::array<wchar_t, 512> path{};
    return present_capture_detail::ReadDirEnv(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR", path);
}

UINT ScarlettPresentCapture::MaxOutputWidth() noexcept
{
    static const UINT kWidth = []() noexcept -> UINT {
        wchar_t val[16]{};
        const DWORD n = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_CAPTURE_PRESENT_MAX_WIDTH", val, static_cast<DWORD>(std::size(val)));
        if (n > 0u && n < std::size(val)) {
            const unsigned long parsed = std::wcstoul(val, nullptr, 10);
            if (parsed >= 64ul && parsed <= 3840ul) {
                return static_cast<UINT>(parsed);
            }
        }
        return 1280u;
    }();
    return kWidth;
}

bool ScarlettPresentCapture::IsSupportedFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
           fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           fmt == DXGI_FORMAT_R11G11B10_FLOAT;
}

bool ScarlettPresentCapture::Record(ID3D12Device* device, ID3D12GraphicsCommandList& list,
    ID3D12Resource* source, D3D12_RESOURCE_STATES state,
    UINT frameIndex, UINT planeIndex, DXGI_FORMAT viewFormat,
    const wchar_t* selectedDir,
    present_capture_detail::SelectedPresentReadback identity,
    UINT outputColorSpace, bool hdrRoute) noexcept
{
    if (!source || (!selectedDir && !Directory())) return false;
    const auto d = source->GetDesc();
    const auto reject = [&](const char* reason, HRESULT hr) {
        if (selectedDir) {
            present_capture_detail::WriteCaptureEvent(selectedDir, frameIndex,
                "present-record present=%llu plane=%u reason=%s size=%llux%u format=%u hr=0x%08lX",
                identity.present, planeIndex, reason, d.Width, d.Height,
                static_cast<UINT>(d.Format), static_cast<DWORD>(hr));
        }
        return false;
    };
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        d.SampleDesc.Count != 1 ||
        d.Width > 8192 || d.Height > 8192) return reject("unsupported-resource", DXGI_ERROR_UNSUPPORTED);
    // Copy the native storage layout, but decode its bytes through the actual
    // typed view. A typeless resource alone cannot tell us how to read it.
    if (!IsSupportedFormat(viewFormat) ||
        !scarlett_attachment_detail::IsCompatibleRtvClearFormat(d.Format, viewFormat))
        return reject("unsupported-view", DXGI_ERROR_UNSUPPORTED);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 required = 0;
    device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &required);
    if (!required || required > 128ull * 1024 * 1024) return reject("invalid-footprint", E_BOUNDS);
    if (!buffer || bytes < required) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = required;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(buffer.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            bytes = 0;
            return reject("readback-allocation", hr);
        }
        bytes = required;
    }
    auto transition = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from == to) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {source, 0, from, to};
        list.ResourceBarrier(1, &barrier);
    };
    transition(state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list.CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    footprint = fp;
    format = viewFormat;
    frame = frameIndex;
    plane = planeIndex;
    outputDir = selectedDir ? selectedDir : Directory();
    selected = identity;
    presenterOutputColorSpace = plane == 2u ? outputColorSpace : UINT_MAX;
    presenterHdrRoute = presenterOutputColorSpace != UINT_MAX && hdrRoute;
    pending = true;
    return true;
}

void ScarlettPresentCapture::WriteReadback() noexcept
{
    pending = false;
    const UINT w = footprint.Footprint.Width, h = footprint.Footprint.Height;
    const UINT stride = footprint.Footprint.RowPitch;
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    void* mapped = nullptr;
    if (FAILED(buffer->Map(0, &range, &mapped)) || !mapped) {
        if (selected.present) {
            present_capture_detail::WriteCaptureEvent(outputDir, frame,
                "present-readback present=%llu plane=%u map-failed "
                "present-readback-schema=%u scene=%u queue=0x%llx scene-token=%llu",
                selected.present, plane, present_capture_detail::kSelectedPresentReadbackSchema, frame,
                static_cast<unsigned long long>(selected.queue), selected.sceneToken);
        }
        buffer.Reset();
        bytes = 0;
        return;
    }
    const auto* base = static_cast<const uint8_t*>(mapped) + footprint.Offset;
    const UINT ow = (std::min)(w, MaxOutputWidth());
    const UINT oh = (std::max)(1u, static_cast<UINT>((UINT64{h} * ow) / (std::max)(w, 1u)));
    const UINT rowStride = (ow * 3u + 3u) & ~3u;
    wchar_t path[560]{};
    const int n = selected.present
        ? swprintf_s(path, L"%ls\\scene_f%04u_p%llu_color%u.bmp", outputDir, frame, selected.present, plane)
        : swprintf_s(path, L"%ls\\frame_%06u_p%u.bmp", outputDir, frame, plane);
    uint64_t black = 0, white = 0, alphaZero = 0, alphaFull = 0, zeroAlphaRgb = 0, nonFinite = 0;
    uint64_t sums[4]{};
    uint8_t maxRgb[3]{};
    std::vector<uint8_t> bgrBuf;
    try {
        bgrBuf.assign(static_cast<size_t>(rowStride) * oh, 0u);
    } catch (...) {
    }
    const bool isBgrx = format == DXGI_FORMAT_B8G8R8X8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    const bool isBgra = isBgrx || format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const bool is10Bit = (format == DXGI_FORMAT_R10G10B10A2_UNORM);
    const bool isFp16 = (format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool is111110 = (format == DXGI_FORMAT_R11G11B10_FLOAT);
    const UINT bpp = isFp16 ? 8u : 4u;
    for (UINT y = 0; y < oh; ++y) {
        const auto* row = base + ((UINT64(y) * h) / oh) * stride;
        uint8_t* dstRow = bgrBuf.empty() ? nullptr : (bgrBuf.data() + static_cast<size_t>(y) * rowStride);
        for (UINT x = 0; x < ow; ++x) {
            const auto* p = row + UINT64(bpp) * ((UINT64(x) * w) / ow);
            uint8_t r = 0u, g = 0u, b = 0u, a = 255u;
            if (isFp16) {
                uint16_t h4[4]{};
                std::memcpy(h4, p, sizeof(h4));
                const float fr = present_capture_detail::HalfToFloat(h4[0]);
                const float fg = present_capture_detail::HalfToFloat(h4[1]);
                const float fb = present_capture_detail::HalfToFloat(h4[2]);
                const float fa = present_capture_detail::HalfToFloat(h4[3]);
                if (!std::isfinite(fr) || !std::isfinite(fg) || !std::isfinite(fb)) ++nonFinite;
                r = present_capture_detail::ToneMapToU8(fr);
                g = present_capture_detail::ToneMapToU8(fg);
                b = present_capture_detail::ToneMapToU8(fb);
                a = std::isfinite(fa) ? static_cast<uint8_t>((std::min)((std::max)(static_cast<int>(fa * 255.0f + 0.5f), 0), 255)) : 255u;
            } else if (is111110) {
                uint32_t packed = 0u;
                std::memcpy(&packed, p, sizeof(packed));
                const uint32_t rRaw = packed & 0x7FFu;
                const uint32_t gRaw = (packed >> 11u) & 0x7FFu;
                const uint32_t bRaw = (packed >> 22u) & 0x3FFu;
                if ((rRaw >> 6u) == 31u || (gRaw >> 6u) == 31u || (bRaw >> 5u) == 31u) ++nonFinite;
                r = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat(rRaw, 6u));
                g = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat(gRaw, 6u));
                b = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat(bRaw, 5u));
            } else if (is10Bit) {
                uint32_t packed = 0u;
                std::memcpy(&packed, p, sizeof(packed));
                r = static_cast<uint8_t>((packed & 0x3FFu) >> 2u);
                g = static_cast<uint8_t>(((packed >> 10u) & 0x3FFu) >> 2u);
                b = static_cast<uint8_t>(((packed >> 20u) & 0x3FFu) >> 2u);
                a = static_cast<uint8_t>(((packed >> 30u) & 0x3u) * 85u);
            } else if (isBgra) {
                b = p[0]; g = p[1]; r = p[2]; a = isBgrx ? 255u : p[3];
            } else {
                r = p[0]; g = p[1]; b = p[2]; a = p[3];
            }
            sums[0] += r; sums[1] += g; sums[2] += b; sums[3] += a;
            if (r > maxRgb[0]) maxRgb[0] = r;
            if (g > maxRgb[1]) maxRgb[1] = g;
            if (b > maxRgb[2]) maxRgb[2] = b;
            black += r <= 2 && g <= 2 && b <= 2;
            white += r >= 253 && g >= 253 && b >= 253;
            alphaZero += a == 0;
            alphaFull += a == 255;
            zeroAlphaRgb += a == 0 && (r || g || b);
            if (dstRow) {
                dstRow[3u * x + 0u] = b;
                dstRow[3u * x + 1u] = g;
                dstRow[3u * x + 2u] = r;
            }
        }
    }
    const auto artifact = present_capture_detail::WriteTopDownBmp24(
        n > 0 ? path : nullptr, ow, oh, bgrBuf.empty() ? nullptr : bgrBuf.data(), rowStride);
    const bool saved = artifact.Saved();
    if (selected.present) {
        present_capture_detail::WriteCaptureEvent(outputDir, frame,
            "present-readback present=%llu plane=%u size=%ux%u format=%u saved=%u max=%u,%u,%u nonFinite=%llu "
            "expectedBytes=%llu writtenBytes=%llu actualBytes=%llu status=%s "
            "preview=%ux%u preview-encoding=rgb8-preview presenter-output-cs=%u presenter-hdr-route=%u "
            "present-readback-schema=%u scene=%u queue=0x%llx scene-token=%llu",
            selected.present, plane, w, h, static_cast<UINT>(format), saved ? 1u : 0u,
            static_cast<UINT>(maxRgb[0]), static_cast<UINT>(maxRgb[1]), static_cast<UINT>(maxRgb[2]),
            static_cast<unsigned long long>(nonFinite),
            artifact.expected, artifact.written, artifact.actual, artifact.status,
            ow, oh, presenterOutputColorSpace, presenterHdrRoute ? 1u : 0u,
            present_capture_detail::kSelectedPresentReadbackSchema, frame,
            static_cast<unsigned long long>(selected.queue), selected.sceneToken);
    }
    const D3D12_RANGE noWrite{0, 0};
    buffer->Unmap(0, &noWrite);
    buffer.Reset();
    bytes = 0;
    const double count = double(ow) * oh;
    Trace("[pc_compat][present_capture] frame=%u plane=%u size=%ux%u out=%ux%u mean=%.1f,%.1f,%.1f,%.1f black=%.3f white=%.3f alpha0=%.3f alpha255=%.3f alpha0Rgb=%.3f saved=%u max=%u,%u,%u nonFinite=%llu",
        frame, plane, w, h, ow, oh, sums[0]/count, sums[1]/count, sums[2]/count, sums[3]/count,
        black/count, white/count, alphaZero/count, alphaFull/count, zeroAlphaRgb/count, saved ? 1u : 0u,
        static_cast<UINT>(maxRgb[0]), static_cast<UINT>(maxRgb[1]), static_cast<UINT>(maxRgb[2]),
        static_cast<unsigned long long>(nonFinite));
}

} // namespace pc_compat
