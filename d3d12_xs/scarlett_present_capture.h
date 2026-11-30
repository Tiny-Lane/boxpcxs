#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include "../debug_trace.h"

namespace pc_compat {

// Opt-in bounded diagnostic. Each buffer belongs to the presenter slot and is
// consumed only after that slot's submission fence completes. No runtime fallback.
struct ScarlettPresentCapture {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    UINT frame = 0;
    UINT plane = 0;
    bool pending = false;

    static const wchar_t* Directory() noexcept {
        static const auto path = [] {
            std::array<wchar_t, MAX_PATH> p{};
            const DWORD n = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR", p.data(),
                static_cast<DWORD>(p.size()));
            if (!n || n >= p.size()) p[0] = 0;
            return p;
        }();
        return path[0] ? path.data() : nullptr;
    }

    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList& list,
                ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                UINT frameIndex, UINT planeIndex) noexcept {
        if (!source || !Directory()) return false;
        const auto d = source->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            d.Format != DXGI_FORMAT_R8G8B8A8_UNORM || d.SampleDesc.Count != 1 ||
            d.Width > 8192 || d.Height > 8192) return false;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 required = 0;
        device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &required);
        if (!required || required > 128ull * 1024 * 1024) return false;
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
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(buffer.ReleaseAndGetAddressOf())))) {
                bytes = 0;
                return false;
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
        frame = frameIndex;
        plane = planeIndex;
        pending = true;
        return true;
    }

    void Consume() noexcept {
        if (!pending || !buffer) return;
        pending = false;
        const UINT w = footprint.Footprint.Width, h = footprint.Footprint.Height;
        const UINT stride = footprint.Footprint.RowPitch;
        D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
        void* mapped = nullptr;
        if (FAILED(buffer->Map(0, &range, &mapped)) || !mapped) {
            buffer.Reset();
            bytes = 0;
            return;
        }
        const auto* base = static_cast<const uint8_t*>(mapped) + footprint.Offset;
        // Store a small raw RGB+alpha thumbnail; no gamma correction or HUD.
        const UINT ow = (std::min)(w, 480u);
        const UINT oh = (std::max)(1u, h * ow / w);
        wchar_t path[MAX_PATH]{};
        const int n = swprintf_s(path, L"%ls\\frame_%06u_p%u.tga", Directory(), frame, plane);
        FILE* out = nullptr;
        if (n > 0) _wfopen_s(&out, path, L"wb");
        uint64_t black = 0, white = 0, alphaZero = 0, alphaFull = 0, zeroAlphaRgb = 0;
        uint64_t sums[4]{};
        uint8_t hdr[18]{};
        hdr[2] = 2; hdr[12] = uint8_t(ow); hdr[13] = uint8_t(ow >> 8);
        hdr[14] = uint8_t(oh); hdr[15] = uint8_t(oh >> 8);
        hdr[16] = 32; hdr[17] = 0x28;
        if (out) std::fwrite(hdr, 1, sizeof(hdr), out);
        std::array<uint8_t, 480 * 4> outputRow{};
        for (UINT y = 0; y < oh; ++y) {
            const auto* row = base + ((UINT64(y) * h) / oh) * stride;
            for (UINT x = 0; x < ow; ++x) {
                const auto* p = row + 4 * ((UINT64(x) * w) / ow);
                for (UINT c = 0; c < 4; ++c) sums[c] += p[c];
                black += p[0] <= 2 && p[1] <= 2 && p[2] <= 2;
                white += p[0] >= 253 && p[1] >= 253 && p[2] >= 253;
                alphaZero += p[3] == 0;
                alphaFull += p[3] == 255;
                zeroAlphaRgb += p[3] == 0 && (p[0] || p[1] || p[2]);
                outputRow[4*x] = p[2];
                outputRow[4*x+1] = p[1];
                outputRow[4*x+2] = p[0];
                outputRow[4*x+3] = p[3];
            }
            if (out) std::fwrite(outputRow.data(), 4, ow, out);
        }
        if (out) std::fclose(out);
        const D3D12_RANGE noWrite{0, 0};
        buffer->Unmap(0, &noWrite);
        // Each sample is spaced beyond the presenter ring. Retire the large
        // readback allocation rather than carrying it for the rest of play.
        buffer.Reset();
        bytes = 0;
        const double count = double(ow) * oh;
        Trace("[pc_compat][present_capture] frame=%u plane=%u size=%ux%u mean=%.1f,%.1f,%.1f,%.1f black=%.3f white=%.3f alpha0=%.3f alpha255=%.3f alpha0Rgb=%.3f saved=%u",
            frame, plane, w, h, sums[0]/count, sums[1]/count, sums[2]/count, sums[3]/count,
            black/count, white/count, alphaZero/count, alphaFull/count, zeroAlphaRgb/count, out != nullptr);
    }
};

} // namespace pc_compat
