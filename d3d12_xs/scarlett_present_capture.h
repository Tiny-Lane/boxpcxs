#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>
#include "../debug_trace.h"
#include "scarlett_capture_frames.h"
#include "scarlett_sync_diagnostics.h"

namespace pc_compat {

// The 3D ordinal selects a capture. The PresentX interval also counts UI
// presents, so a list crossing one cannot share the captured frame's ID.
struct ScarlettCaptureFrame {
    UINT scene = 0u;
    UINT64 present = 0ull;

    bool operator==(const ScarlettCaptureFrame&) const = default;
};

namespace present_capture_detail {

inline constexpr UINT kSelectedPresentReadbackSchema = 2u;

struct SelectedPresentReadback {
    UINT64 present = 0ull;
    // Same-process diagnostic identity of the native queue that records the copy. Never dereferenced.
    uintptr_t queue = 0u;
    UINT64 sceneToken = 0ull;
};

inline void WriteCaptureEvent(const wchar_t* directory, UINT frame, const char* format, ...) noexcept
{
    wchar_t path[560]{};
    if (!directory) return;
    if (swprintf_s(path, L"%ls\\capture_f%04u.txt", directory, frame) <= 0) {
        Trace("[pc_compat][present_capture] frame=%u sidecar-path-failed", frame);
        return;
    }
    static std::mutex lock;
    std::lock_guard guard(lock);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"a") != 0 || !file) {
        Trace("[pc_compat][present_capture] frame=%u sidecar-open-failed", frame);
        return;
    }
    va_list args;
    va_start(args, format);
    const bool wrote = std::vfprintf(file, format, args) >= 0;
    va_end(args);
    const bool ended = std::fputc('\n', file) != EOF;
    const bool closed = std::fclose(file) == 0;
    if (!wrote || !ended || !closed) {
        Trace("[pc_compat][present_capture] frame=%u sidecar-write-failed", frame);
    }
}

struct ArtifactWriteResult {
    UINT64 expected = 0u;
    UINT64 written = 0u;
    UINT64 actual = 0u;
    const char* status = "invalid-footprint";

    bool Saved() const noexcept { return std::strcmp(status, "ok") == 0; }
};

inline ArtifactWriteResult WriteArtifact(const wchar_t* path, const uint8_t* header, DWORD headerBytes,
    const uint8_t* rows, UINT rowCount, UINT rowPitch, DWORD rowBytes) noexcept
{
    ArtifactWriteResult result{headerBytes + UINT64{rowCount} * rowBytes};
    if (!path || !path[0]) {
        result.status = "path";
        return result;
    }
    if (!rows || !rowCount || !rowBytes || rowBytes > rowPitch) return result;
    const HANDLE file = CreateFileW(path, GENERIC_WRITE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.status = "open-failed";
        return result;
    }
    const auto write = [&](const uint8_t* data, DWORD size) noexcept {
        DWORD count = 0u;
        const BOOL ok = WriteFile(file, data, size, &count, nullptr);
        result.written += count;
        if (!ok) result.status = "write-failed";
        else if (count != size) result.status = "short-write";
        return ok && count == size;
    };
    result.status = "ok";
    if (!headerBytes || write(header, headerBytes)) {
        if (rowPitch == rowBytes && UINT64{rowCount} * rowBytes <= UINT32_MAX) {
            write(rows, rowCount * rowBytes);
        } else {
            for (UINT y = 0u; y < rowCount; ++y) {
                if (!write(rows + UINT64{y} * rowPitch, rowBytes)) break;
            }
        }
    }
    const BOOL flushed = result.Saved() ? FlushFileBuffers(file) : FALSE;
    LARGE_INTEGER size{};
    const BOOL measured = GetFileSizeEx(file, &size);
    if (measured) result.actual = static_cast<UINT64>(size.QuadPart);
    const BOOL closed = CloseHandle(file);
    if (result.Saved()) {
        if (!flushed) result.status = "flush-failed";
        else if (!measured) result.status = "size-failed";
        else if (result.actual != result.expected) result.status = "size-mismatch";
        else if (!closed) result.status = "close-failed";
    }
    return result;
}

struct GbufferProbePoints {
    struct Point { UINT x = 0u; UINT y = 0u; };
    std::array<Point, 4u> points{};
    UINT count = 0u;
};

inline const GbufferProbePoints& ReadGbufferProbePoints() noexcept
{
    static const GbufferProbePoints configured = []() noexcept -> GbufferProbePoints {
        char text[128]{};
        const DWORD length = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_CAPTURE_GBUFFER_POINTS", text, static_cast<DWORD>(sizeof(text)));
        if (!length || length >= sizeof(text)) return {};
        GbufferProbePoints result{};
        const char* cursor = text;
        const char* const end = text + length;
        while (cursor != end && result.count < result.points.size()) {
            auto& point = result.points[result.count];
            const auto x = std::from_chars(cursor, end, point.x);
            if (x.ec != std::errc{} || x.ptr == end || *x.ptr != ',') return {};
            const auto y = std::from_chars(x.ptr + 1, end, point.y);
            if (y.ec != std::errc{}) return {};
            ++result.count;
            if (y.ptr == end) return result;
            if (*y.ptr != ';') return {};
            cursor = y.ptr + 1;
        }
        return {};
    }();
    return configured;
}

inline ArtifactWriteResult WriteTopDownBmp24(
    const wchar_t* path, UINT ow, UINT oh,
    const uint8_t* bgrRows, UINT rowStride) noexcept
{
    const UINT64 imageSize = UINT64{rowStride} * oh;
    if (!ow || !oh || !rowStride || imageSize > UINT32_MAX - 54u) return {};
    const uint32_t imgBytes = static_cast<uint32_t>(imageSize);
    const uint32_t fileBytes = 54u + imgBytes;
    uint8_t hdr[54]{};
    hdr[0] = 'B';
    hdr[1] = 'M';
    auto put32 = [&](size_t off, uint32_t v) noexcept { std::memcpy(hdr + off, &v, sizeof(v)); };
    auto put16 = [&](size_t off, uint16_t v) noexcept { std::memcpy(hdr + off, &v, sizeof(v)); };
    put32(2u, fileBytes);
    put32(10u, 54u);
    put32(14u, 40u);
    put32(18u, ow);
    put32(22u, static_cast<uint32_t>(-static_cast<int32_t>(oh)));
    put16(26u, 1u);
    put16(28u, 24u);
    put32(34u, imgBytes);
    return WriteArtifact(path, hdr, sizeof(hdr), bgrRows, 1u, imgBytes, imgBytes);
}

inline float HalfToFloat(uint16_t h) noexcept
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float v = static_cast<float>(mant) * (1.0f / 16777216.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

inline float UnpackUFloat(uint32_t raw, uint32_t mantBits) noexcept
{
    const uint32_t exp = raw >> mantBits;
    const uint32_t mant = raw & ((1u << mantBits) - 1u);
    if (exp == 31u) return 0.0f;
    if (exp == 0u) return static_cast<float>(mant) / static_cast<float>(1u << (mantBits + 14u));
    const uint32_t bits = ((exp + 112u) << 23u) | (mant << (23u - mantBits));
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

inline uint8_t ToneMapToU8(float v) noexcept
{
    if (!std::isfinite(v) || v <= 0.0f) return 0u;
    const float tm = v / (1.0f + v);
    const float srgb = std::sqrtf(tm);
    const int iv = static_cast<int>(srgb * 255.0f + 0.5f);
    return static_cast<uint8_t>((std::min)((std::max)(iv, 0), 255));
}

inline const wchar_t* ReadDirEnv(const wchar_t* envName, std::array<wchar_t, 512>& buf) noexcept
{
    DWORD n = GetEnvironmentVariableW(envName, buf.data(), static_cast<DWORD>(buf.size()));
    if (!n || n >= buf.size()) {
        buf[0] = 0;
        return nullptr;
    }
    while (n > 0u && (buf[n - 1u] == L'\\' || buf[n - 1u] == L'/')) {
        buf[--n] = 0;
    }
    if (n > 0u) {
        static_cast<void>(CreateDirectoryW(buf.data(), nullptr));
        return buf.data();
    }
    return nullptr;
}

} // namespace present_capture_detail

// Opt-in lock-screen-proof GPU backbuffer capture. Each readback buffer belongs
// to a presenter slot and is consumed only after that slot's GPU fence retires.
// Controlled by PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR (and optional
// PC_COMPAT_D3D12_CAPTURE_PRESENT_MAX_WIDTH, default 1280). Zero overhead when unset.
struct ScarlettPresentCapture {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 bytes = 0;
    UINT frame = 0;
    UINT plane = 0;
    const wchar_t* outputDir = nullptr; // Process-lifetime capture configuration.
    present_capture_detail::SelectedPresentReadback selected{};
    // Output route recorded with the P2 copy, not queried after GPU retirement.
    // This is presenter state, not proof of the display's applied color space.
    UINT presenterOutputColorSpace = UINT_MAX;
    bool presenterHdrRoute = false;
    bool pending = false;

    static const wchar_t* Directory() noexcept {
        static const wchar_t* s_dir = []() noexcept -> const wchar_t* {
            static std::array<wchar_t, 512> s_buf{};
            return present_capture_detail::ReadDirEnv(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR", s_buf);
        }();
        return s_dir;
    }

    static UINT MaxOutputWidth() noexcept {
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

    static bool IsSupportedFormat(DXGI_FORMAT fmt) noexcept {
        return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
               fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
               fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
               fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               fmt == DXGI_FORMAT_R11G11B10_FLOAT;
    }

    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList& list,
                ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                UINT frameIndex, UINT planeIndex,
                const wchar_t* selectedDir = nullptr,
                present_capture_detail::SelectedPresentReadback identity = {},
                UINT outputColorSpace = UINT_MAX, bool hdrRoute = false) noexcept {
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
            !IsSupportedFormat(d.Format) || d.SampleDesc.Count != 1 ||
            d.Width > 8192 || d.Height > 8192) return reject("unsupported-resource", DXGI_ERROR_UNSUPPORTED);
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
        format = d.Format;
        frame = frameIndex;
        plane = planeIndex;
        outputDir = selectedDir ? selectedDir : Directory();
        selected = identity;
        presenterOutputColorSpace = plane == 2u ? outputColorSpace : UINT_MAX;
        presenterHdrRoute = presenterOutputColorSpace != UINT_MAX && hdrRoute;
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
        const bool isBgra = (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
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
                    b = p[0]; g = p[1]; r = p[2]; a = p[3];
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
};

// Opt-in RT0/RT1 and native DSV plane capture with selected PresentX color images.
// Readbacks are published only once the recording and successful Present agree on frame and queue.
struct ScarlettGbufferCapture final {
    static bool IsTarget3dFrame(UINT scene) noexcept {
        return capture_frames::Index(scene) < capture_frames::kMaxTargets;
    }

    static const wchar_t* OutputDir() noexcept {
        static const wchar_t* s_dir = []() noexcept -> const wchar_t* {
            static std::array<wchar_t, 512> s_buf{};
            const wchar_t* d = present_capture_detail::ReadDirEnv(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR", s_buf);
            return d ? d : ScarlettPresentCapture::Directory();
        }();
        return s_dir;
    }

    static bool IsEnabled() noexcept {
        return capture_frames::First() != 0u && OutputDir() != nullptr;
    }

    static bool RawDepthRequested() noexcept {
        static const bool requested = []() noexcept {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_RAW_DEPTH", value, 2u) == 1u && value[0] == L'1';
        }();
        return requested;
    }

    static bool TraceRecordingFrame(UINT nextScene) noexcept {
        return IsEnabled() && sync_diag::ActiveRing() &&
            (IsTarget3dFrame(nextScene) || sync_diag::CaptureWindowActive());
    }

    static void BeginArchiveForTarget(UINT targetScene, ScarlettCaptureFrame source) noexcept {
        const UINT index = capture_frames::Index(targetScene);
        const wchar_t* const directory = OutputDir();
        if (index >= capture_frames::kMaxTargets || !directory || !sync_diag::ActiveRing() ||
            sync_diag::CurrentCaptureWindow(index).started.load(std::memory_order_relaxed)) return;
        wchar_t path[560]{};
        if (swprintf_s(path, L"%ls\\capture_f%04u.sync.bin", directory, targetScene) <= 0) return;
        LONG64 first = 0, last = 0;
        const HRESULT hr = sync_diag::StartCaptureWindow(index, path, first, last);
        if (hr != S_FALSE) {
            present_capture_detail::WriteCaptureEvent(directory, targetScene,
                "sync-archive-start present=%llu first=%lld limit=%lld hr=0x%08lX beginScene=%u targetScene=%u",
                source.present, first, last, static_cast<DWORD>(hr), source.scene, targetScene);
        }
    }

    static void BeginTraceArchive(ScarlettCaptureFrame frame) noexcept {
        BeginArchiveForTarget(frame.scene, frame);
    }

    static constexpr UINT kMaxSnapshots = 6u;

    // Accumulate rejected bindings without per-draw file I/O on the selected frame.
    struct SelectionCounts {
        std::atomic<UINT> bindings{0u};
        std::atomic<UINT> smallExtent{0u};
        std::atomic<UINT> tooFewTargets{0u};
        std::atomic<UINT> missingTargets{0u};
        std::atomic<UINT> unsupportedView{0u};
        std::atomic<UINT> changedFrame{0u};
        std::atomic<UINT> invalidList{0u};
        std::atomic<bool> capturedTwoRt{false};
        std::atomic<UINT> hits{0u};
        std::atomic<UINT> maxRtCount{0u};
        std::atomic<UINT> snapsRecorded{0u};
        std::mutex submitMutex;
        std::array<Microsoft::WRL::ComPtr<IUnknown>, kMaxSnapshots> submitted;
        ScarlettCaptureFrame sealedFrame{};
        bool confirmed = false;
    };

    static SelectionCounts& Counts(UINT scene) noexcept {
        static std::array<SelectionCounts, capture_frames::kMaxTargets + 1u> counters{};
        return counters[capture_frames::Index(scene)];
    }

    static bool AcceptBinding(UINT scene, UINT64 width, UINT height, UINT rts,
                              bool complete, bool baseSubresource) noexcept {
        auto& counts = Counts(scene);
        ++counts.bindings;
        if (width < 640u || height < 360u) {
            ++counts.smallExtent;
            return false;
        }
        if (rts < 2u) {
            ++counts.tooFewTargets;
            return false;
        }
        if (!complete) {
            ++counts.missingTargets;
            return false;
        }
        if (!baseSubresource) {
            ++counts.unsupportedView;
            return false;
        }
        return true;
    }

    struct DsvView {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT mipSlice = 0u;
        UINT firstArraySlice = 0u;
        UINT arraySize = 1u;
        D3D12_DSV_FLAGS flags = D3D12_DSV_FLAG_NONE;
        SIZE_T handle = 0u;

        bool operator==(const DsvView&) const = default;
    };

    static bool HasStencil(const DsvView& view) noexcept {
        return view.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
               view.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
    }

    static UINT DsvSubresource(const D3D12_RESOURCE_DESC& desc, const DsvView& view, UINT plane) noexcept {
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1u ||
            view.mipSlice >= desc.MipLevels || view.firstArraySlice >= desc.DepthOrArraySize ||
            plane > 1u || (plane == 1u && !HasStencil(view))) return UINT_MAX;
        const UINT remaining = desc.DepthOrArraySize - view.firstArraySlice;
        const UINT slices = view.arraySize == UINT_MAX ? remaining : view.arraySize;
        // One native copy covers one array slice. Do not silently capture the
        // first slice of a multi-slice DSV and misidentify it as the whole view.
        if (slices != 1u) return UINT_MAX;
        return view.mipSlice + (view.firstArraySlice + plane * desc.DepthOrArraySize) * desc.MipLevels;
    }

    struct Target {
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        DXGI_FORMAT resFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        UINT64 bytes = 0ull;
        UINT rawRowBytes = 0u;
        UINT rawPixelBytes = 0u;
        UINT plane = 0u;
        UINT subresource = UINT_MAX;
        const char* tag = "";
        bool isDepth = false;
    };

    struct Lease final : public IUnknown {
        std::atomic<ULONG> refs{1u};
        std::array<Target, 4u> targets{};
        Microsoft::WRL::ComPtr<ID3D12Fence> retirementFence;
        std::atomic<UINT64> retirementValue{0ull};
        ScarlettCaptureFrame frame{};
        UINT snapIndex = 0u;
        UINT draws = 0u;
        UINT rtCount = 0u;
        bool matchedSubmission = false;
        bool matchedPresent = false;
        ID3D12CommandQueue* submitQueue = nullptr; // Identity only; never dereferenced.
        UINT64 submitToken = 0ull;

        static const char* SnapshotTime() noexcept {
            return "command-list-close";
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() noexcept override {
            return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        ULONG STDMETHODCALLTYPE Release() noexcept override {
            const ULONG rem = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (rem == 0u) {
                const UINT64 retireVal = retirementValue.load(std::memory_order_acquire);
                const UINT64 completed = retirementFence ? retirementFence->GetCompletedValue() : 0ull;
                const char* status = "ok";
                if (!retireVal || !retirementFence) status = "no-retirement-fence";
                else if (!matchedSubmission) status = "submit-mismatch";
                else if (!matchedPresent) status = "present-mismatch";
                else if (completed == UINT64_MAX) status = "device-removed";
                else if (completed < retireVal) status = "fence-incomplete";
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-retire present=%llu snap=%u completed=%llu expected=%llu status=%s snapshot=%s "
                    "queue=%p token=%llu fence=%p",
                    frame.present, snapIndex, completed, retireVal, status, SnapshotTime(),
                    static_cast<void*>(submitQueue), submitToken, static_cast<void*>(retirementFence.Get()));
                if (matchedSubmission && matchedPresent && retirementFence && retireVal &&
                    completed != UINT64_MAX && completed >= retireVal) {
                    for (auto& t : targets) {
                        if (t.readback) SaveTarget(t);
                    }
                }
                delete this;
            }
            return rem;
        }

        static UINT BytesPerPixel(DXGI_FORMAT fmt) noexcept {
            switch (fmt) {
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
            case DXGI_FORMAT_R16G16B16A16_UNORM:
            case DXGI_FORMAT_R16G16B16A16_SNORM:
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            case DXGI_FORMAT_R32G8X24_TYPELESS:
                return 8u;
            case DXGI_FORMAT_R16_UNORM:
            case DXGI_FORMAT_D16_UNORM:
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_R16_FLOAT:
            case DXGI_FORMAT_R8G8_UNORM:
            case DXGI_FORMAT_R8G8_TYPELESS:
                return 2u;
            case DXGI_FORMAT_R8_TYPELESS:
            case DXGI_FORMAT_R8_UNORM:
            case DXGI_FORMAT_R8_UINT:
            case DXGI_FORMAT_R8_SNORM:
            case DXGI_FORMAT_R8_SINT:
                return 1u;
            default:
                return 4u;
            }
        }

        void SaveTargetProbePoints(const Target& target, const uint8_t* mapped) const noexcept {
            const auto& configured = present_capture_detail::ReadGbufferProbePoints();
            const auto& fp = target.fp.Footprint;
            const char* const time = SnapshotTime();
            for (UINT i = 0u; i < configured.count; ++i) {
                const auto point = configured.points[i];
                const UINT64 offset = target.fp.Offset + UINT64{point.y} * fp.RowPitch +
                    UINT64{point.x} * target.rawPixelBytes;
                if (!target.rawPixelBytes || point.x >= fp.Width || point.y >= fp.Height ||
                    offset >= target.bytes || target.rawPixelBytes > target.bytes - offset) {
                    present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                        "gbuffer-point present=%llu snap=%u target=%s xy=%u,%u size=%ux%u unavailable snapshot=%s",
                        frame.present, snapIndex, target.tag, point.x, point.y, fp.Width, fp.Height, time);
                    continue;
                }
                // Read the original plane texel from the retired copy.
                // The BMP resizes and converts the values for display.
                UINT64 raw = 0ull;
                std::memcpy(&raw, mapped + offset, target.rawPixelBytes);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-point present=%llu snap=%u target=%s xy=%u,%u size=%ux%u "
                    "resourceFmt=%u footprintFmt=%u viewFmt=%u bytes=%u rawLE=0x%0*llX snapshot=%s plane=%u",
                    frame.present, snapIndex, target.tag, point.x, point.y, fp.Width, fp.Height,
                    static_cast<UINT>(target.resFmt), static_cast<UINT>(fp.Format),
                    static_cast<UINT>(target.viewFmt), target.rawPixelBytes,
                    static_cast<int>(target.rawPixelBytes * 2u), raw, time, target.plane);
            }
        }

        void SaveRawPlane(const Target& target, const uint8_t* mapped) const noexcept {
            const auto& fp = target.fp.Footprint;
            const UINT rowBytes = target.rawRowBytes;
            present_capture_detail::ArtifactWriteResult artifact{UINT64{rowBytes} * fp.Height};
            const UINT64 span = fp.Height ? UINT64{fp.Height - 1u} * fp.RowPitch + rowBytes : 0u;
            if (rowBytes && span && target.fp.Offset <= target.bytes && span <= target.bytes - target.fp.Offset) {
                wchar_t path[560]{};
                const int n = swprintf_s(path, L"%ls\\gbuffer_f%04u_p%llu_s%u_%hs.raw",
                    OutputDir(), frame.scene, frame.present, snapIndex, target.tag);
                // The file contains only native plane bytes, in original row
                // order, without D3D12 alignment padding or other planes.
                artifact = present_capture_detail::WriteArtifact(n > 0 ? path : nullptr, nullptr, 0u,
                    mapped + target.fp.Offset, fp.Height, fp.RowPitch, rowBytes);
            }
            present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                "gbuffer-%s-raw present=%llu snap=%u plane=%u size=%ux%u rowBytes=%u "
                "resourceFmt=%u footprintFmt=%u viewFmt=%u expectedBytes=%llu writtenBytes=%llu status=%s "
                "actualBytes=%llu subresource=%u snapshot=%s pixelBytes=%u pitch=%u",
                target.tag, frame.present, snapIndex, target.plane,
                fp.Width, fp.Height, rowBytes, static_cast<UINT>(target.resFmt),
                static_cast<UINT>(fp.Format), static_cast<UINT>(target.viewFmt),
                artifact.expected, artifact.written, artifact.status, artifact.actual,
                target.subresource, SnapshotTime(), target.rawPixelBytes, fp.RowPitch);
        }

        void SaveTarget(Target& t) noexcept {
            const UINT w = t.fp.Footprint.Width;
            const UINT h = t.fp.Footprint.Height;
            const UINT stride = t.fp.Footprint.RowPitch;
            const DXGI_FORMAT fpFmt = t.fp.Footprint.Format;
            const UINT bpp = BytesPerPixel(fpFmt);
            D3D12_RANGE range{0u, static_cast<SIZE_T>(t.bytes)};
            void* mapped = nullptr;
            const HRESULT mapHr = t.readback->Map(0u, &range, &mapped);
            if (FAILED(mapHr) || !mapped) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s map-failed hr=0x%08lX snapshot=%s",
                    frame.present, snapIndex, t.tag, static_cast<DWORD>(mapHr), SnapshotTime());
                return;
            }
            const D3D12_RANGE noWrite{0u, 0u};
            SaveTargetProbePoints(t, static_cast<const uint8_t*>(mapped));
            if (RawDepthRequested()) {
                SaveRawPlane(t, static_cast<const uint8_t*>(mapped));
            }
            if (t.plane != 0u) {
                t.readback->Unmap(0u, &noWrite);
                return;
            }
            const UINT64 rowSize = UINT64{w} * bpp;
            const UINT64 span = h ? UINT64{h - 1u} * stride + rowSize : 0u;
            if (!w || !h || rowSize > t.rawRowBytes ||
                t.fp.Offset > t.bytes || span > t.bytes - t.fp.Offset) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s invalid-bmp-footprint size=%ux%u pitch=%u bpp=%u format=%u",
                    frame.present, snapIndex, t.tag, w, h, stride, bpp, static_cast<UINT>(fpFmt));
                t.readback->Unmap(0u, &noWrite);
                return;
            }
            const auto* base = static_cast<const uint8_t*>(mapped) + t.fp.Offset;
            const UINT ow = (std::min)(w, ScarlettPresentCapture::MaxOutputWidth());
            const UINT oh = (std::max)(1u, static_cast<UINT>((UINT64{h} * ow) / w));
            const UINT rowStride = (ow * 3u + 3u) & ~3u;
            std::vector<uint8_t> bgrBuf;
            try {
                bgrBuf.assign(static_cast<size_t>(rowStride) * oh, 0u);
            } catch (...) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s status=allocation-failed",
                    frame.present, snapIndex, t.tag);
                t.readback->Unmap(0u, &noWrite);
                return;
            }
            wchar_t path[560]{};
            const int n = swprintf_s(path, L"%ls\\gbuffer_f%04u_p%llu_s%u_%hs.bmp",
                OutputDir(), frame.scene, frame.present, snapIndex, t.tag);
            if (t.isDepth) {
                auto sampleDepth = [&](const uint8_t* p) noexcept -> float {
                    if (fpFmt == DXGI_FORMAT_R16_UNORM || fpFmt == DXGI_FORMAT_D16_UNORM ||
                        fpFmt == DXGI_FORMAT_R16_TYPELESS) {
                        uint16_t u = 0u;
                        std::memcpy(&u, p, sizeof(u));
                        return static_cast<float>(u) / 65535.0f;
                    }
                    // D24S8 and D32S8 can share an R32_TYPELESS footprint.
                    // The written DSV identifies the encoding of its depth plane.
                    if (t.viewFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                        fpFmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || fpFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                        fpFmt == DXGI_FORMAT_R24G8_TYPELESS) {
                        uint32_t u = 0u;
                        std::memcpy(&u, p, sizeof(u));
                        return static_cast<float>(u & 0xFFFFFFu) / 16777215.0f;
                    }
                    float z = 0.0f;
                    std::memcpy(&z, p, sizeof(z));
                    return std::isfinite(z) ? z : 0.0f;
                };
                uint64_t zeroCnt = 0ull, oneCnt = 0ull;
                for (UINT y = 0u; y < oh; y += 4u) {
                    const auto* row = base + ((UINT64(y) * h) / oh) * stride;
                    for (UINT x = 0u; x < ow; x += 4u) {
                        const float z = sampleDepth(row + static_cast<size_t>((UINT64(x) * w) / ow) * bpp);
                        if (z <= 1e-7f) ++zeroCnt;
                        else if (z >= 1.0f - 1e-6f) ++oneCnt;
                    }
                }
                const bool revZ = (zeroCnt >= oneCnt);
                uint64_t skyCnt = 0ull, geomCnt = 0ull;
                float minD = 1.0f, maxD = 0.0f;
                for (UINT y = 0u; y < oh; ++y) {
                    const auto* row = base + ((UINT64(y) * h) / oh) * stride;
                    uint8_t* dstRow = bgrBuf.data() + static_cast<size_t>(y) * rowStride;
                    for (UINT x = 0u; x < ow; ++x) {
                        const float z = sampleDepth(row + static_cast<size_t>((UINT64(x) * w) / ow) * bpp);
                        const float d = revZ ? z : (1.0f - z);
                        uint8_t v = 0u;
                        if (d <= 1e-7f) {
                            ++skyCnt;
                        } else {
                            ++geomCnt;
                            if (d < minD) minD = d;
                            if (d > maxD) maxD = d;
                            const float boosted = 32.0f + std::log2f(1.0f + d * 1024.0f) * 22.3f;
                            const int iv = static_cast<int>(boosted + 0.5f);
                            v = static_cast<uint8_t>((std::min)((std::max)(iv, 32), 255));
                        }
                        dstRow[3u * x + 0u] = v;
                        dstRow[3u * x + 1u] = v;
                        dstRow[3u * x + 2u] = v;
                    }
                }
                const auto artifact = present_capture_detail::WriteTopDownBmp24(
                    n > 0 ? path : nullptr, ow, oh, bgrBuf.data(), rowStride);
                const bool saved = artifact.Saved();
                const double cnt = double(ow) * oh;
                Trace("[pc_compat][gbuffer_capture] frame=%u snap=%u tag=%s draws=%u rts=%u size=%ux%u resFmt=%u fpFmt=%u viewFmt=%u revZ=%u sky=%.3f geom=%.3f min=%.6f max=%.6f saved=%u",
                    frame.scene, snapIndex, t.tag, draws, rtCount, w, h,
                    static_cast<UINT>(t.resFmt), static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt),
                    revZ ? 1u : 0u, skyCnt / cnt, geomCnt / cnt,
                    geomCnt ? minD : 0.0f, geomCnt ? maxD : 0.0f, saved ? 1u : 0u);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s geom=%.3f saved=%u "
                    "expectedBytes=%llu writtenBytes=%llu actualBytes=%llu status=%s",
                    frame.present, snapIndex, t.tag, geomCnt / cnt, saved ? 1u : 0u,
                    artifact.expected, artifact.written, artifact.actual, artifact.status);
            } else {
                const DXGI_FORMAT ef = (t.viewFmt != DXGI_FORMAT_UNKNOWN) ? t.viewFmt : fpFmt;
                const bool isBgra = (ef == DXGI_FORMAT_B8G8R8A8_UNORM || ef == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                const bool is10Bit = (ef == DXGI_FORMAT_R10G10B10A2_UNORM);
                const bool is111110 = (ef == DXGI_FORMAT_R11G11B10_FLOAT);
                const bool isF16 = (ef == DXGI_FORMAT_R16G16B16A16_FLOAT || fpFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
                const bool isU16 = (ef == DXGI_FORMAT_R16G16B16A16_UNORM || ef == DXGI_FORMAT_R16G16B16A16_SNORM);
                const bool isRg8 = (ef == DXGI_FORMAT_R8G8_UNORM || bpp == 2u);
                uint64_t nzCnt = 0ull;
                uint64_t sums[3]{};
                for (UINT y = 0u; y < oh; ++y) {
                    const auto* row = base + ((UINT64(y) * h) / oh) * stride;
                    uint8_t* dstRow = bgrBuf.data() + static_cast<size_t>(y) * rowStride;
                    for (UINT x = 0u; x < ow; ++x) {
                        const auto* p = row + static_cast<size_t>((UINT64(x) * w) / ow) * bpp;
                        uint8_t r = 0u, g = 0u, b = 0u;
                        if (bpp == 1u) {
                            // Display the single-channel attachment as diagnostic
                            // grayscale, using the view to interpret signed values.
                            UINT gray = p[0];
                            if (ef == DXGI_FORMAT_R8_SINT) {
                                gray ^= 0x80u;
                            } else if (ef == DXGI_FORMAT_R8_SNORM) {
                                const UINT biased = (std::max)(1u, gray ^ 0x80u);
                                gray = ((biased - 1u) * 255u + 127u) / 254u;
                            }
                            r = g = b = static_cast<uint8_t>(gray);
                        } else if (isF16 && bpp == 8u) {
                            uint16_t h4[4]{};
                            std::memcpy(h4, p, sizeof(h4));
                            r = present_capture_detail::ToneMapToU8(present_capture_detail::HalfToFloat(h4[0]));
                            g = present_capture_detail::ToneMapToU8(present_capture_detail::HalfToFloat(h4[1]));
                            b = present_capture_detail::ToneMapToU8(present_capture_detail::HalfToFloat(h4[2]));
                        } else if (isU16 && bpp == 8u) {
                            uint16_t u4[4]{};
                            std::memcpy(u4, p, sizeof(u4));
                            r = static_cast<uint8_t>(u4[0] >> 8u);
                            g = static_cast<uint8_t>(u4[1] >> 8u);
                            b = static_cast<uint8_t>(u4[2] >> 8u);
                        } else if (is111110) {
                            uint32_t pk = 0u;
                            std::memcpy(&pk, p, sizeof(pk));
                            r = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat(pk & 0x7FFu, 6u));
                            g = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat((pk >> 11u) & 0x7FFu, 6u));
                            b = present_capture_detail::ToneMapToU8(present_capture_detail::UnpackUFloat((pk >> 22u) & 0x3FFu, 5u));
                        } else if (is10Bit) {
                            uint32_t pk = 0u;
                            std::memcpy(&pk, p, sizeof(pk));
                            r = static_cast<uint8_t>((pk & 0x3FFu) >> 2u);
                            g = static_cast<uint8_t>(((pk >> 10u) & 0x3FFu) >> 2u);
                            b = static_cast<uint8_t>(((pk >> 20u) & 0x3FFu) >> 2u);
                        } else if (isRg8) {
                            r = p[0]; g = p[1]; b = 0u;
                        } else if (isBgra) {
                            b = p[0]; g = p[1]; r = p[2];
                        } else {
                            r = p[0]; g = p[1]; b = p[2];
                        }
                        if (bpp == 1u ? p[0] != 0u : (r > 2u || g > 2u || b > 2u)) ++nzCnt;
                        sums[0] += r; sums[1] += g; sums[2] += b;
                        dstRow[3u * x + 0u] = b;
                        dstRow[3u * x + 1u] = g;
                        dstRow[3u * x + 2u] = r;
                    }
                }
                const auto artifact = present_capture_detail::WriteTopDownBmp24(
                    n > 0 ? path : nullptr, ow, oh, bgrBuf.data(), rowStride);
                const bool saved = artifact.Saved();
                const double cnt = double(ow) * oh;
                Trace("[pc_compat][gbuffer_capture] frame=%u snap=%u tag=%s draws=%u rts=%u size=%ux%u resFmt=%u fpFmt=%u viewFmt=%u nonzero=%.3f mean=%.1f,%.1f,%.1f saved=%u",
                    frame.scene, snapIndex, t.tag, draws, rtCount, w, h,
                    static_cast<UINT>(t.resFmt), static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt),
                    nzCnt / cnt, sums[0] / cnt, sums[1] / cnt, sums[2] / cnt, saved ? 1u : 0u);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s nonzero=%.3f saved=%u fpFmt=%u viewFmt=%u "
                    "expectedBytes=%llu writtenBytes=%llu actualBytes=%llu status=%s",
                    frame.present, snapIndex, t.tag, nzCnt / cnt, saved ? 1u : 0u,
                    static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt),
                    artifact.expected, artifact.written, artifact.actual, artifact.status);
            }
            t.readback->Unmap(0u, &noWrite);
            t.readback.Reset();
        }
    };

    static void SealPresent(ScarlettCaptureFrame frame) noexcept {
        // Keep the bounded history even when this frame has no eligible attachment.
        BeginTraceArchive(frame);
        auto& counts = Counts(frame.scene);
        std::lock_guard guard(counts.submitMutex);
        // A later stamp could refer to work ordered after the color copy.
        counts.sealedFrame = frame;
    }

    static void RecordPresent(ScarlettCaptureFrame frame, ScarlettCaptureFrame confirmed,
                              ID3D12CommandQueue* queue, UINT64 plane0Token, UINT64 plane1Token,
                              HRESULT hr) noexcept {
        const UINT index = capture_frames::Index(frame.scene);
        if (index >= capture_frames::kMaxTargets) return;
        auto& counts = Counts(frame.scene);
        if (SUCCEEDED(hr) && frame == confirmed && sync_diag::ActiveRing()) {
            LONG64 archiveTail = 0, liveTail = 0, last = 0;
            if (sync_diag::FinishCaptureWindow(index, plane0Token, plane1Token, archiveTail, liveTail, last)) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "sync-archive-present present=%llu archived-tail=%lld live-tail=%lld limit=%lld capped=%u",
                    frame.present, archiveTail, liveTail, last, liveTail > last ? 1u : 0u);
            }
        }
        decltype(counts.submitted) submitted;
        bool matchedPresent = false;
        {
            std::lock_guard guard(counts.submitMutex);
            matchedPresent = SUCCEEDED(hr) && frame == confirmed && frame == counts.sealedFrame;
            counts.confirmed = counts.confirmed || matchedPresent;
            submitted.swap(counts.submitted);
            for (const auto& snapshot : submitted) {
                if (!snapshot) continue;
                auto* const lease = static_cast<Lease*>(snapshot.Get());
                const bool tokenKnown = lease->submitToken && (plane0Token || plane1Token);
                const bool sameToken = lease->submitToken == plane0Token || lease->submitToken == plane1Token;
                lease->matchedPresent = matchedPresent && lease->frame == confirmed &&
                    lease->submitQueue == queue && (!tokenKnown || sameToken);
            }
        }
        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
            "present present=%llu confirmed-scene=%u confirmed-present=%llu queue=%p tokens=%llu/%llu hr=0x%08lX "
            "bindings=%u small-extent=%u fewer-than-two-targets=%u missing-attachments=%u unsupported-view=%u "
            "frame-changed=%u invalid-list=%u present-readback-schema=%u",
            frame.present, confirmed.scene, confirmed.present, static_cast<void*>(queue),
            plane0Token, plane1Token, static_cast<DWORD>(hr), counts.bindings.load(), counts.smallExtent.load(),
            counts.tooFewTargets.load(), counts.missingTargets.load(), counts.unsupportedView.load(),
            counts.changedFrame.load(), counts.invalidList.load(), present_capture_detail::kSelectedPresentReadbackSchema);
        for (const auto& snapshot : submitted) {
            if (!snapshot) continue;
            const auto* const lease = static_cast<const Lease*>(snapshot.Get());
            const bool tokenKnown = lease->submitToken && (plane0Token || plane1Token);
            const bool sameToken = tokenKnown &&
                (lease->submitToken == plane0Token || lease->submitToken == plane1Token);
            present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                "gbuffer-present-%s present=%llu snap=%u submit-queue=%p submit-token=%llu "
                "snapshot=%s frame-match=%u queue-match=%u token-known=%u token-match=%u",
                lease->matchedPresent ? "match" : "mismatch", lease->frame.present, lease->snapIndex,
                static_cast<void*>(lease->submitQueue), lease->submitToken, lease->SnapshotTime(),
                static_cast<UINT>(matchedPresent && lease->frame == confirmed),
                static_cast<UINT>(lease->submitQueue == queue), static_cast<UINT>(tokenKnown),
                static_cast<UINT>(sameToken));
        }
    }

    static HRESULT DescribeTarget(
        ID3D12Device& dev, const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT viewFmt,
        const char* tag, bool isDepth, UINT subresource, UINT plane, Target& out) noexcept
    {
        if (subresource == UINT_MAX || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.SampleDesc.Count != 1u || (!isDepth && desc.DepthOrArraySize != 1u)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (isDepth) {
            if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return DXGI_ERROR_UNSUPPORTED;
            D3D12_FEATURE_DATA_FORMAT_INFO info{desc.Format, 0u};
            const HRESULT hr = dev.CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info));
            if (FAILED(hr)) return hr;
            if (plane >= info.PlaneCount) return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 req = 0ull;
        UINT rows = 0u;
        UINT64 rowBytes = 0ull;
        dev.GetCopyableFootprints(&desc, subresource, 1u, 0ull, &fp, &rows, &rowBytes, &req);
        if (!req || req > 128ull * 1024ull * 1024ull) return E_BOUNDS;
        if (fp.Footprint.Width < 320u || fp.Footprint.Height < 180u ||
            fp.Footprint.Width > 8192u || fp.Footprint.Height > 8192u ||
            fp.Footprint.Depth != 1u || rows != fp.Footprint.Height || !rowBytes ||
            rowBytes > fp.Footprint.RowPitch || fp.Offset > req ||
            UINT64{rows - 1u} * fp.Footprint.RowPitch + rowBytes > req - fp.Offset) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        // The stencil plane's native footprint holds one byte per texel on
        // D32S8 and D24S8. Reject a different layout before emitting barriers.
        if (isDepth && plane == 1u && rowBytes != fp.Footprint.Width) return DXGI_ERROR_UNSUPPORTED;
        out.fp = fp;
        out.resFmt = desc.Format;
        out.viewFmt = viewFmt;
        out.bytes = req;
        out.rawRowBytes = static_cast<UINT>(rowBytes);
        if (rowBytes % fp.Footprint.Width == 0u && rowBytes / fp.Footprint.Width <= sizeof(UINT64)) {
            out.rawPixelBytes = static_cast<UINT>(rowBytes / fp.Footprint.Width);
        }
        out.plane = plane;
        out.subresource = subresource;
        out.tag = tag;
        out.isDepth = isDepth;
        return S_OK;
    }

    static HRESULT AllocateTarget(ID3D12Device& dev, Target& target) noexcept {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = target.bytes;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1u;
        b.SampleDesc.Count = 1u;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return dev.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(target.readback.GetAddressOf()));
    }

    static void RecordTargetCopy(ID3D12GraphicsCommandList& cmd, ID3D12Resource& src,
                                 const Target& target, D3D12_RESOURCE_STATES state) noexcept {
        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = {&src, target.subresource, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd.ResourceBarrier(1u, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION dstLoc{}, srcLoc{};
        dstLoc.pResource = target.readback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = target.fp;
        srcLoc.pResource = &src;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = target.subresource;
        cmd.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER restore = toSrc;
        restore.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        restore.Transition.StateAfter = state;
        cmd.ResourceBarrier(1u, &restore);
    }

    static HRESULT RecordCloseTarget(ID3D12Device& dev, ID3D12GraphicsCommandList& cmd,
        ID3D12Resource& src, const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT viewFmt,
        const char* tag, bool isDepth, UINT subresource, UINT plane, Target& out) noexcept
    {
        HRESULT hr = DescribeTarget(dev, desc, viewFmt, tag, isDepth, subresource, plane, out);
        if (SUCCEEDED(hr)) hr = AllocateTarget(dev, out);
        // The caller restores managed attachments before entering this hook.
        if (SUCCEEDED(hr)) RecordTargetCopy(cmd, src, out, D3D12_RESOURCE_STATE_COMMON);
        return hr;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordOnClose(
        ID3D12Device* dev, ID3D12GraphicsCommandList* cmd,
        ScarlettCaptureFrame frame, UINT64 listIdentity, UINT64 recordingGeneration,
        UINT draws, UINT rtCount,
        ID3D12Resource* rt0, DXGI_FORMAT rt0Fmt,
        ID3D12Resource* rt1, DXGI_FORMAT rt1Fmt,
        ID3D12Resource* dsv, const DsvView& dsvView) noexcept
    {
        if (!IsEnabled() || !IsTarget3dFrame(frame.scene)) return {};
        auto& counts = Counts(frame.scene);
        if (draws == 0u || rtCount < 2u || !rt0 || !rt1 || !dsv || !dev || !cmd) {
            ++counts.invalidList;
            return {};
        }
        // Keep one two-RT candidate without exhausting the slots used by
        // the wider material passes recorded later in this frame.
        if (rtCount == 2u && counts.capturedTwoRt.exchange(true)) return {};
        const UINT hit = counts.hits.fetch_add(1u, std::memory_order_relaxed) + 1u;
        bool rtCountIncreased = false;
        UINT prevMaxRt = counts.maxRtCount.load(std::memory_order_relaxed);
        while (rtCount > prevMaxRt) {
            if (counts.maxRtCount.compare_exchange_weak(
                    prevMaxRt, rtCount, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                rtCountIncreased = true;
                break;
            }
        }
        const bool scheduledHit =
            (hit == 1u || hit == 4u || hit == 8u || hit == 14u || hit == 22u || hit == 32u);
        if (!scheduledHit && !rtCountIncreased) {
            return {};
        }
        const UINT snapIdx = counts.snapsRecorded.fetch_add(1u, std::memory_order_relaxed);
        if (snapIdx >= kMaxSnapshots) {
            return {};
        }

        auto* lease = new (std::nothrow) Lease();
        if (!lease) {
            present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                "gbuffer-record present=%llu snap=%u reason=lease-allocation", frame.present, snapIdx);
            return {};
        }
        lease->frame = frame;
        lease->snapIndex = snapIdx;
        lease->draws = draws;
        lease->rtCount = rtCount;
        const auto dsvDesc = dsv->GetDesc();
        const UINT depthSubresource = DsvSubresource(dsvDesc, dsvView, 0u);
        const UINT stencilSubresource = DsvSubresource(dsvDesc, dsvView, 1u);
        const bool stencilRequested = RawDepthRequested() && HasStencil(dsvView);
        const HRESULT rt0Hr = RecordCloseTarget(*dev, *cmd, *rt0, rt0->GetDesc(),
            rt0Fmt, "rt0", false, 0u, 0u, lease->targets[0]);
        const HRESULT rt1Hr = rt1 != rt0
            ? RecordCloseTarget(*dev, *cmd, *rt1, rt1->GetDesc(),
                rt1Fmt, "rt1", false, 0u, 0u, lease->targets[1])
            : E_INVALIDARG;
        const HRESULT depthHr = RecordCloseTarget(*dev, *cmd, *dsv, dsvDesc,
            dsvView.format, "depth", true, depthSubresource, 0u, lease->targets[2]);
        const HRESULT stencilHr = stencilRequested
            ? RecordCloseTarget(*dev, *cmd, *dsv, dsvDesc,
                dsvView.format, "stencil", true, stencilSubresource, 1u, lease->targets[3])
            : S_FALSE;
        // The native list and recording generation join this snapshot to the
        // indirect input/execution events in the existing sync ring.
        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
            "gbuffer-record present=%llu snap=%u native-list=%p list-id=%llu recording=%llu "
            "draws=%u rts=%u rt0=0x%08lX rt1=0x%08lX depth=0x%08lX rt0-resource=%p rt1-resource=%p depth-resource=%p "
            "stencil=0x%08lX snapshot=command-list-close dsvMip=%u dsvFirstArray=%u dsvArraySize=%u "
            "dsvFlags=%u dsvResourceFmt=%u dsvViewFmt=%u depthSubresource=%u stencilSubresource=%u "
            "dsvHandle=0x%llX dsvResourceMips=%u dsvResourceArraySize=%u stencilRequested=%u",
            frame.present, snapIdx, static_cast<void*>(cmd), listIdentity, recordingGeneration,
            draws, rtCount, static_cast<DWORD>(rt0Hr), static_cast<DWORD>(rt1Hr), static_cast<DWORD>(depthHr),
            static_cast<void*>(rt0), static_cast<void*>(rt1), static_cast<void*>(dsv),
            static_cast<DWORD>(stencilHr), dsvView.mipSlice, dsvView.firstArraySlice, dsvView.arraySize,
            static_cast<UINT>(dsvView.flags), static_cast<UINT>(dsvDesc.Format), static_cast<UINT>(dsvView.format),
            depthSubresource, stencilSubresource, static_cast<UINT64>(dsvView.handle),
            static_cast<UINT>(dsvDesc.MipLevels), static_cast<UINT>(dsvDesc.DepthOrArraySize),
            static_cast<UINT>(stencilRequested));
        if (FAILED(rt0Hr) && FAILED(rt1Hr) && FAILED(depthHr) && stencilHr != S_OK) {
            delete lease;
            return {};
        }
        Microsoft::WRL::ComPtr<IUnknown> out;
        out.Attach(lease);
        return out;
    }

    static void StampLeaseFence(IUnknown* leaseUnk, ID3D12Fence* fence, UINT64 value,
                                ScarlettCaptureFrame submitFrame, ID3D12CommandQueue* queue,
                                UINT64 titleToken) noexcept {
        if (!leaseUnk || !fence || value == 0ull) return;
        auto* lease = static_cast<Lease*>(leaseUnk);
        auto& counts = Counts(lease->frame.scene);
        bool matchedSubmission = false;
        bool sealed = false;
        {
            std::lock_guard guard(counts.submitMutex);
            sealed = lease->frame == counts.sealedFrame;
            matchedSubmission = !sealed && !counts.confirmed && queue &&
                lease->retirementValue.load(std::memory_order_relaxed) == 0ull && lease->frame == submitFrame;
            lease->matchedSubmission = matchedSubmission;
            if (matchedSubmission) {
                lease->submitQueue = queue;
                lease->submitToken = titleToken;
                // The submission can retire before PresentX confirms its frame.
                if (lease->snapIndex < kMaxSnapshots) {
                    counts.submitted[lease->snapIndex] = leaseUnk;
                }
            }
            if (lease->retirementFence.Get() != fence) lease->retirementFence = fence;
            lease->retirementValue.store(value, std::memory_order_release);
        }
        present_capture_detail::WriteCaptureEvent(OutputDir(), lease->frame.scene,
            "gbuffer-submit present=%llu snap=%u submit-scene=%u submit-present=%llu queue=%p token=%llu sealed=%u matched=%u "
            "snapshot=%s fence=%p value=%llu",
            lease->frame.present, lease->snapIndex, submitFrame.scene, submitFrame.present,
            static_cast<void*>(queue), titleToken, sealed ? 1u : 0u, matchedSubmission ? 1u : 0u,
            lease->SnapshotTime(), static_cast<void*>(fence), value);
    }
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F55}
inline constexpr GUID kScarlettPassProbeLeaseIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x55u},
};

// Opt-in per-pass GPU readback probe for C05 black-screen / HDR / FSR forensics.
// Controlled by PC_COMPAT_D3D12_PASS_PROBE_FRAMES (up to 16 comma-separated
// scene ordinals) and optional PC_COMPAT_D3D12_PASS_PROBE_DIR (falling back to
// G-Buffer/Present capture dir). Only configured scenes can allocate readbacks.
struct ScarlettPassProbeCapture final {
    static constexpr UINT kMaxTargetFrames = 16u;
    static constexpr UINT kExternalProbeSlots = 2u;
    static constexpr UINT kCloseProbeSlots = 10u;
    static constexpr UINT kSmallComputeSlots = 2u;
    static constexpr UINT kVolumeComputeSlots = 2u;
    static constexpr UINT kFirstComputeSlot = kCloseProbeSlots + kExternalProbeSlots;
    static constexpr UINT kExposureProbeSlot = kFirstComputeSlot + kSmallComputeSlots + kVolumeComputeSlots;
    static constexpr UINT kExposureProbeSlots = 2u;
    static constexpr UINT kMaxProbesPerFrame = kExposureProbeSlot + kExposureProbeSlots;
    enum class ProbeKind { Close, External, SmallCompute, VolumeCompute, Exposure };

    using ShaderDigest = std::array<uint8_t, 32u>;

    struct FrameConfig {
        std::array<UINT, kMaxTargetFrames> frames{};
        UINT count = 0u;
    };

    static const FrameConfig& Targets() noexcept {
        static const FrameConfig cfg = []() noexcept -> FrameConfig {
            FrameConfig out{};
            wchar_t raw[256]{};
            const DWORD len = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", raw, static_cast<DWORD>(std::size(raw)));
            if (!len || len >= std::size(raw)) return out;
            const wchar_t* cur = raw;
            while (*cur != L'\0' && out.count < kMaxTargetFrames) {
                while (*cur == L' ' || *cur == L'\t' || *cur == L',') ++cur;
                if (*cur == L'\0') break;
                wchar_t* end = nullptr;
                const unsigned long v = std::wcstoul(cur, &end, 10);
                if (end == cur) break;
                if (v > 0ul && v <= 1000000ul) {
                    bool dup = false;
                    for (UINT i = 0u; i < out.count; ++i) {
                        if (out.frames[i] == static_cast<UINT>(v)) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) out.frames[out.count++] = static_cast<UINT>(v);
                }
                cur = end;
            }
            return out;
        }();
        return cfg;
    }

    static const wchar_t* OutputDir() noexcept {
        static const wchar_t* s_dir = []() noexcept -> const wchar_t* {
            static std::array<wchar_t, 512> s_buf{};
            const wchar_t* d = present_capture_detail::ReadDirEnv(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", s_buf);
            if (d) return d;
            return ScarlettGbufferCapture::OutputDir();
        }();
        return s_dir;
    }

    static bool IsEnabled() noexcept {
        return Targets().count != 0u && OutputDir() != nullptr;
    }

    static UINT FrameSlot(UINT scene) noexcept {
        if (scene == 0u) return kMaxTargetFrames;
        const auto& cfg = Targets();
        for (UINT i = 0u; i < cfg.count; ++i) {
            if (cfg.frames[i] == scene) return i;
        }
        return kMaxTargetFrames;
    }

    static bool IsTarget3dFrame(UINT scene) noexcept {
        return IsEnabled() && FrameSlot(scene) < kMaxTargetFrames;
    }

    static bool WantsComputeTargets() noexcept {
        static const bool enabled = []() noexcept {
            wchar_t raw[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_COMPUTE", raw,
                static_cast<DWORD>(std::size(raw))) == 1u && raw[0] == L'1';
        }();
        return enabled && IsEnabled();
    }

    static std::optional<ShaderDigest> ParseExposureDigest(const wchar_t* raw, size_t length) noexcept {
        ShaderDigest result{};
        if (!raw || length != 2u * result.size()) return std::nullopt;
        const auto hex = [](wchar_t c) noexcept -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return -1;
        };
        for (size_t i = 0u; i < result.size(); ++i) {
            const int high = hex(raw[2u * i]);
            const int low = hex(raw[2u * i + 1u]);
            if (high < 0 || low < 0) return std::nullopt;
            result[i] = static_cast<uint8_t>((high << 4) | low);
        }
        return result;
    }

    static const std::optional<ShaderDigest>& ExposureDigest() noexcept {
        static const auto configured = []() noexcept -> std::optional<ShaderDigest> {
            wchar_t raw[65]{};
            const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE_SHADER", raw,
                static_cast<DWORD>(std::size(raw)));
            return ParseExposureDigest(raw, len);
        }();
        return configured;
    }

    static bool IsExposureShader(const ShaderDigest& shader) noexcept {
        const auto& configured = ExposureDigest();
        return configured && shader == *configured;
    }

    static bool WantsExposureTarget() noexcept {
        static const bool enabled = []() noexcept {
            wchar_t raw[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE", raw,
                static_cast<DWORD>(std::size(raw))) == 1u && raw[0] == L'1' && ExposureDigest().has_value();
        }();
        return enabled && IsEnabled();
    }

    static UINT ReserveProbe(ScarlettCaptureFrame frame, ProbeKind kind) noexcept {
        const UINT slot = FrameSlot(frame.scene);
        if (!frame.present || slot >= kMaxTargetFrames || !OutputDir()) return kMaxProbesPerFrame;

        // Diagnostics have independent budgets. Compute targets cannot consume
        // the existing scene's close or external-pair slots.
        struct Counters {
            std::atomic<UINT> close{0u};
            std::atomic<UINT> external{0u};
            std::atomic<UINT> smallCompute{0u};
            std::atomic<UINT> volumeCompute{0u};
            std::atomic<UINT> exposure{0u};
        };
        static std::array<Counters, kMaxTargetFrames> counters{};
        auto& counter = counters[slot];
        std::atomic<UINT>* used = &counter.close;
        UINT first = 0u, limit = kCloseProbeSlots;
        switch (kind) {
        case ProbeKind::Close: break;
        case ProbeKind::External:
            used = &counter.external;
            first = kCloseProbeSlots;
            limit = kExternalProbeSlots;
            break;
        case ProbeKind::SmallCompute:
            used = &counter.smallCompute;
            first = kFirstComputeSlot;
            limit = kSmallComputeSlots;
            break;
        case ProbeKind::VolumeCompute:
            used = &counter.volumeCompute;
            first = kFirstComputeSlot + kSmallComputeSlots;
            limit = kVolumeComputeSlots;
            break;
        case ProbeKind::Exposure:
            used = &counter.exposure;
            first = kExposureProbeSlot;
            limit = kExposureProbeSlots;
            break;
        }
        UINT next = used->load(std::memory_order_relaxed);
        while (next < limit) {
            if (used->compare_exchange_weak(next, next + 1u, std::memory_order_relaxed)) {
                return first + next;
            }
        }
        return kMaxProbesPerFrame;
    }

    // PASS_PROBE-only captures use the same PresentX interval as recorded
    // probes. The G-buffer path writes its own confirmation when selected.
    static void RecordPresent(ScarlettCaptureFrame frame, ScarlettCaptureFrame confirmed,
        ID3D12CommandQueue* queue, UINT64 plane0Token, UINT64 plane1Token, HRESULT hr) noexcept {
        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
            "present present=%llu confirmed-scene=%u confirmed-present=%llu queue=%p tokens=%llu/%llu hr=0x%08lX "
            "present-readback-schema=%u",
            frame.present, confirmed.scene, confirmed.present, static_cast<void*>(queue),
            plane0Token, plane1Token, static_cast<DWORD>(hr), present_capture_detail::kSelectedPresentReadbackSchema);
    }

    static void WriteProbeLine(const wchar_t* directory, UINT scene, const char* fmt, ...) noexcept {
        if (!directory) return;
        wchar_t path[560]{};
        if (swprintf_s(path, L"%ls\\pass_probe_f%04u.txt", directory, scene) <= 0) return;
        static std::mutex s_lock;
        std::lock_guard guard(s_lock);
        FILE* f = nullptr;
        if (_wfopen_s(&f, path, L"a") != 0 || !f) return;
        va_list args;
        va_start(args, fmt);
        static_cast<void>(std::vfprintf(f, fmt, args));
        va_end(args);
        static_cast<void>(std::fputc('\n', f));
        static_cast<void>(std::fclose(f));
    }

    static void WriteExposureRejected(ScarlettCaptureFrame frame, const char* reason,
        const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT view, UINT mip,
        UINT state = UINT_MAX, HRESULT hr = S_OK, UINT64 shaderLo = 0ull) noexcept {
        const UINT index = FrameSlot(frame.scene);
        static std::array<std::atomic<bool>, kMaxTargetFrames> reported{};
        if (index >= kMaxTargetFrames || reported[index].exchange(true, std::memory_order_relaxed)) return;
        WriteProbeLine(OutputDir(), frame.scene,
            "exposure-reject scene=%u present=%llu reason=%s base-size=%llux%u layers=%u mips=%u "
            "sample-count=%u native-format=%u view-format=%u mip=%u state=0x%X hr=0x%08lX shader=0x%016llX",
            frame.scene, frame.present, reason, desc.Width, desc.Height, static_cast<UINT>(desc.DepthOrArraySize),
            static_cast<UINT>(desc.MipLevels), desc.SampleDesc.Count, static_cast<UINT>(desc.Format),
            static_cast<UINT>(view), mip, state, static_cast<DWORD>(hr),
            static_cast<unsigned long long>(shaderLo));
    }

    // Records each distinct non-matching shader digest once per scene (cap 8)
    // so the actual exposure-writer digest can be identified from the probe
    // output instead of guessing it from historical artifacts.
    static void WriteExposureMismatch(ScarlettCaptureFrame frame, const D3D12_RESOURCE_DESC& desc,
        DXGI_FORMAT view, UINT mip, UINT64 shaderLo) noexcept {
        const UINT index = FrameSlot(frame.scene);
        if (index >= kMaxTargetFrames) return;
        static constexpr UINT kMismatchCap = 8u;
        static std::array<std::atomic<UINT>, kMaxTargetFrames> counts{};
        static std::array<std::array<std::atomic<UINT64>, kMismatchCap>, kMaxTargetFrames> seen{};
        for (UINT i = 0u; i < kMismatchCap; ++i) {
            if (seen[index][i].load(std::memory_order_relaxed) == shaderLo &&
                shaderLo != 0ull) {
                return;
            }
        }
        const UINT slot = counts[index].fetch_add(1u, std::memory_order_relaxed);
        if (slot >= kMismatchCap) return;
        seen[index][slot].store(shaderLo, std::memory_order_relaxed);
        WriteProbeLine(OutputDir(), frame.scene,
            "exposure-mismatch scene=%u present=%llu base-size=%llux%u native-format=%u view-format=%u mip=%u shader=0x%016llX",
            frame.scene, frame.present, desc.Width, desc.Height,
            static_cast<UINT>(desc.Format), static_cast<UINT>(view), mip,
            static_cast<unsigned long long>(shaderLo));
    }

    struct ProbeTarget {
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        Microsoft::WRL::ComPtr<ID3D12Resource> retainedExposureSource;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        uintptr_t sourceObject = 0u; // Diagnostic identity only, never dereferenced.
        DXGI_FORMAT resFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        UINT64 bytes = 0ull;
        UINT64 sourceBindingToken = 0ull;
        // The write epoch is recorded only by translated-compute UAV probes (their callers register the write before querying the tracker);
        // exposure, close and external probe sources do not enter this generation system, so zero means not applicable.
        UINT64 sourceWriteEpoch = 0ull;
        UINT64 shader = 0ull;
        ShaderDigest writerDigest{};
        uintptr_t writerPso = 0u;
        UINT writerOp = UINT_MAX;
        UINT subresource = 0u;
        UINT pixelBytes = 0u;
        UINT sourceDepth = 1u;
        UINT sourceZ = 0u;
        const char* tag = "";
        bool isDepth = false;
    };

    struct ProbeLease final : public IUnknown {
        std::atomic<ULONG> refs{1u};
        std::array<ProbeTarget, 2u> targets{};
        Microsoft::WRL::ComPtr<ID3D12Fence> retirementFence;
        std::atomic<UINT64> retirementValue{0ull};
        // Replaying a recording overwrites the same readback. Report it as
        // ambiguous rather than attributing that image to any one submission.
        std::mutex stampMutex;
        UINT stampCount = 0u;
        ScarlettCaptureFrame submitFrame{};
        uintptr_t submitQueue = 0u;
        UINT64 submitToken = 0ull, listId = 0ull, recording = 0ull;
        uintptr_t nativeList = 0u;
        const char* phase = "";
        ScarlettCaptureFrame frame{};
        UINT probeSeq = 0u;
        UINT draws = 0u;
        UINT rtCount = 0u;

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (IsEqualIID(iid, kScarlettPassProbeLeaseIid) || IsEqualIID(iid, __uuidof(IUnknown))) {
                *out = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() noexcept override {
            return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        ULONG STDMETHODCALLTYPE Release() noexcept override {
            const ULONG rem = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (rem == 0u) {
                const UINT64 retireVal = retirementValue.load(std::memory_order_acquire);
                const UINT64 completed = retirementFence ? retirementFence->GetCompletedValue() : 0ull;
                // Last COM reference: all calls stamping this lease have released
                // their QI reference. No file writes occur on the submission path.
                WriteProbeLine(OutputDir(), frame.scene,
                    "probe-retire schema=2 scene=%u seq=%u present=%llu phase=%s native-list=0x%llx list-id=%llu recording=%llu "
                    "submissions=%u submit-scene=%u submit-present=%llu queue=0x%llx token=%llu "
                    "fence=%p value=%llu completed=%llu",
                    frame.scene, probeSeq, frame.present, phase, static_cast<unsigned long long>(nativeList), listId, recording,
                    stampCount, submitFrame.scene, submitFrame.present, static_cast<unsigned long long>(submitQueue),
                    submitToken, static_cast<void*>(retirementFence.Get()), retireVal, completed);
                if (retirementFence && retireVal && completed != UINT64_MAX && completed >= retireVal) {
                    for (auto& t : targets) {
                        if (t.readback) SaveProbeTarget(t);
                    }
                }
                delete this;
            }
            return rem;
        }

        void SaveProbeTarget(ProbeTarget& t) noexcept {
            const UINT w = t.fp.Footprint.Width;
            const UINT h = t.fp.Footprint.Height;
            const UINT stride = t.fp.Footprint.RowPitch;
            const DXGI_FORMAT fpFmt = t.fp.Footprint.Format;
            const DXGI_FORMAT ef = (t.viewFmt != DXGI_FORMAT_UNKNOWN) ? t.viewFmt : fpFmt;
            D3D12_RANGE range{0u, static_cast<SIZE_T>(t.bytes)};
            void* mapped = nullptr;
            if (FAILED(t.readback->Map(0u, &range, &mapped)) || !mapped) {
                t.readback.Reset();
                return;
            }
            const auto* base = static_cast<const uint8_t*>(mapped) + t.fp.Offset;
            present_capture_detail::ArtifactWriteResult raw{};
            if (probeSeq >= kFirstComputeSlot) {
                wchar_t path[560]{};
                const int n = swprintf_s(path, L"%ls\\pass_f%04u_p%llu_s%02u_%hs.raw",
                    OutputDir(), frame.scene, frame.present, probeSeq, t.tag);
                // Store the selected slice's native texel words without row padding.
                raw = present_capture_detail::WriteArtifact(n > 0 ? path : nullptr, nullptr, 0u,
                    base, h, stride, w * t.pixelBytes);
            }
            const UINT ow = (std::min)(w, ScarlettPresentCapture::MaxOutputWidth());
            const UINT oh = (std::max)(1u, static_cast<UINT>((UINT64{h} * ow) / (std::max)(w, 1u)));
            const UINT rowStride = (ow * 3u + 3u) & ~3u;
            std::vector<uint8_t> bgrBuf;
            try {
                bgrBuf.assign(static_cast<size_t>(rowStride) * oh, 0u);
            } catch (...) {
            }

            const bool isFp32x4 = ef == DXGI_FORMAT_R32G32B32A32_FLOAT;
            const bool isFp16x4 = (ef == DXGI_FORMAT_R16G16B16A16_FLOAT || ef == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                                   fpFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || fpFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS);
            const bool is111110 = (ef == DXGI_FORMAT_R11G11B10_FLOAT || fpFmt == DXGI_FORMAT_R11G11B10_FLOAT);
            const bool is10Bit = (ef == DXGI_FORMAT_R10G10B10A2_UNORM || ef == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                                  fpFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
            const bool isBgra = (ef == DXGI_FORMAT_B8G8R8A8_UNORM || ef == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                                 fpFmt == DXGI_FORMAT_B8G8R8A8_UNORM || fpFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
            const bool isRgb9e5 = ef == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
                (ef == DXGI_FORMAT_R32_UINT && t.resFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
            const bool isUint = ef == DXGI_FORMAT_R32_UINT && !isRgb9e5;
            // Native D24S8 and D32S8 can return the same R32_TYPELESS footprint.
            const bool isD24 = t.isDepth && (IsDepth24(ef) || IsDepth24(t.resFmt) || IsDepth24(fpFmt));
            const bool isR32F = !isD24 && !isRgb9e5 && !isUint &&
                (ef == DXGI_FORMAT_R32_FLOAT || ef == DXGI_FORMAT_D32_FLOAT ||
                 fpFmt == DXGI_FORMAT_R32_FLOAT || fpFmt == DXGI_FORMAT_R32_TYPELESS ||
                 fpFmt == DXGI_FORMAT_D32_FLOAT || fpFmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
                 fpFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || fpFmt == DXGI_FORMAT_R32G8X24_TYPELESS);
            const bool isD16 = (fpFmt == DXGI_FORMAT_R16_UNORM || fpFmt == DXGI_FORMAT_D16_UNORM ||
                                fpFmt == DXGI_FORMAT_R16_TYPELESS);
            const UINT bpp = t.pixelBytes;

            double sum[3]{};
            constexpr double infinity = std::numeric_limits<double>::infinity();
            double minV[3]{infinity, infinity, infinity};
            double maxV[3]{-infinity, -infinity, -infinity};
            uint64_t nzCnt = 0ull, zeroCnt = 0ull, ditherLowCnt = 0ull;
            uint64_t nanCnt = 0ull, infCnt = 0ull, negCnt = 0ull;
            const bool isNumeric = isFp32x4 || isFp16x4 || is111110 || isR32F || isD24 || isD16 || isRgb9e5 || isUint;

            for (UINT y = 0u; y < oh; ++y) {
                const auto* row = base + ((UINT64(y) * h) / oh) * stride;
                uint8_t* dstRow = bgrBuf.empty() ? nullptr : (bgrBuf.data() + static_cast<size_t>(y) * rowStride);
                for (UINT x = 0u; x < ow; ++x) {
                    const auto* p = row + UINT64(bpp) * ((UINT64(x) * w) / ow);
                    float c[3]{0.0f, 0.0f, 0.0f};
                    uint8_t u8[3]{0u, 0u, 0u};
                    UINT rawUint = 0u;
                    if (isFp32x4) {
                        // The raw sidecar preserves all four native channels.
                        std::memcpy(c, p, sizeof(c));
                        for (UINT k = 0u; k < 3u; ++k) u8[k] = present_capture_detail::ToneMapToU8(c[k]);
                    } else if (isFp16x4) {
                        uint16_t h4[4]{};
                        std::memcpy(h4, p, sizeof(h4));
                        c[0] = present_capture_detail::HalfToFloat(h4[0]);
                        c[1] = present_capture_detail::HalfToFloat(h4[1]);
                        c[2] = present_capture_detail::HalfToFloat(h4[2]);
                        u8[0] = present_capture_detail::ToneMapToU8(c[0]);
                        u8[1] = present_capture_detail::ToneMapToU8(c[1]);
                        u8[2] = present_capture_detail::ToneMapToU8(c[2]);
                    } else if (is111110) {
                        uint32_t pk = 0u;
                        std::memcpy(&pk, p, sizeof(pk));
                        const uint32_t rr = pk & 0x7FFu;
                        const uint32_t gg = (pk >> 11u) & 0x7FFu;
                        const uint32_t bb = (pk >> 22u) & 0x3FFu;
                        const bool rBad = (rr >> 6u) == 31u;
                        const bool gBad = (gg >> 6u) == 31u;
                        const bool bBad = (bb >> 5u) == 31u;
                        c[0] = rBad ? ((rr & 0x3Fu) ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                                    : present_capture_detail::UnpackUFloat(rr, 6u);
                        c[1] = gBad ? ((gg & 0x3Fu) ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                                    : present_capture_detail::UnpackUFloat(gg, 6u);
                        c[2] = bBad ? ((bb & 0x1Fu) ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                                    : present_capture_detail::UnpackUFloat(bb, 5u);
                        u8[0] = present_capture_detail::ToneMapToU8(c[0]);
                        u8[1] = present_capture_detail::ToneMapToU8(c[1]);
                        u8[2] = present_capture_detail::ToneMapToU8(c[2]);
                    } else if (isRgb9e5) {
                        UINT packed = 0u;
                        std::memcpy(&packed, p, sizeof(packed));
                        const float scale = std::ldexp(1.0f, static_cast<int>(packed >> 27u) - 24);
                        for (UINT k = 0u; k < 3u; ++k) {
                            c[k] = static_cast<float>((packed >> (9u * k)) & 0x1ffu) * scale;
                            u8[k] = present_capture_detail::ToneMapToU8(c[k]);
                        }
                    } else if (isUint) {
                        std::memcpy(&rawUint, p, sizeof(rawUint));
                        c[0] = c[1] = c[2] = static_cast<float>(rawUint);
                        u8[0] = u8[1] = u8[2] = static_cast<uint8_t>((std::min)(rawUint, 255u));
                    } else if (isR32F || isD24) {
                        float d = 0.0f;
                        if (isD24) {
                            UINT packed = 0u;
                            std::memcpy(&packed, p, sizeof(packed));
                            d = static_cast<float>(packed & 0x00ffffffu) / 16777215.0f;
                        } else {
                            std::memcpy(&d, p, sizeof(d));
                        }
                        c[0] = c[1] = c[2] = d;
                        const uint8_t g = std::isfinite(d)
                            ? static_cast<uint8_t>(std::clamp(d, 0.0f, 1.0f) * 255.0f + 0.5f)
                            : 0u;
                        u8[0] = u8[1] = u8[2] = g;
                    } else if (isD16) {
                        uint16_t d16 = 0u;
                        std::memcpy(&d16, p, sizeof(d16));
                        const float df = static_cast<float>(d16) / 65535.0f;
                        c[0] = c[1] = c[2] = df;
                        u8[0] = u8[1] = u8[2] = static_cast<uint8_t>(d16 >> 8u);
                    } else if (is10Bit) {
                        uint32_t pk = 0u;
                        std::memcpy(&pk, p, sizeof(pk));
                        u8[0] = static_cast<uint8_t>((pk & 0x3FFu) >> 2u);
                        u8[1] = static_cast<uint8_t>(((pk >> 10u) & 0x3FFu) >> 2u);
                        u8[2] = static_cast<uint8_t>(((pk >> 20u) & 0x3FFu) >> 2u);
                        c[0] = static_cast<float>(u8[0]);
                        c[1] = static_cast<float>(u8[1]);
                        c[2] = static_cast<float>(u8[2]);
                    } else if (isBgra) {
                        u8[2] = p[0]; u8[1] = p[1]; u8[0] = p[2];
                        c[0] = static_cast<float>(u8[0]);
                        c[1] = static_cast<float>(u8[1]);
                        c[2] = static_cast<float>(u8[2]);
                    } else {
                        u8[0] = p[0]; u8[1] = p[1]; u8[2] = p[2];
                        c[0] = static_cast<float>(u8[0]);
                        c[1] = static_cast<float>(u8[1]);
                        c[2] = static_cast<float>(u8[2]);
                    }

                    bool anyNan = false, anyInf = false, anyNeg = false;
                    for (int k = 0; k < 3; ++k) {
                        if (std::isnan(c[k])) anyNan = true;
                        else if (std::isinf(c[k])) anyInf = true;
                        else {
                            if (c[k] < 0.0f) anyNeg = true;
                            const double value = isUint ? static_cast<double>(rawUint) : static_cast<double>(c[k]);
                            sum[k] += value;
                            if (value < minV[k]) minV[k] = value;
                            if (value > maxV[k]) maxV[k] = value;
                        }
                    }
                    if (anyNan) ++nanCnt;
                    if (anyInf) ++infCnt;
                    if (anyNeg) ++negCnt;
                    if (isNumeric) {
                        const bool isNz = !anyNan && !anyInf &&
                            (c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f);
                        if (isNz) ++nzCnt;
                        else if (!anyNan && !anyInf) ++zeroCnt;
                    } else {
                        if (u8[0] > 2u || u8[1] > 2u || u8[2] > 2u) ++nzCnt;
                        else ++ditherLowCnt;
                        if (u8[0] == 0u && u8[1] == 0u && u8[2] == 0u) ++zeroCnt;
                    }
                    if (dstRow) {
                        dstRow[3u * x + 0u] = u8[2];
                        dstRow[3u * x + 1u] = u8[1];
                        dstRow[3u * x + 2u] = u8[0];
                    }
                }
            }
            const D3D12_RANGE noWrite{0u, 0u};
            t.readback->Unmap(0u, &noWrite);
            t.readback.Reset();

            wchar_t bmpPath[560]{};
            const int pn = swprintf_s(bmpPath, L"%ls\\pass_f%04u_p%llu_s%02u_%hs.bmp",
                                      OutputDir(), frame.scene, frame.present, probeSeq, t.tag);
            const auto art = present_capture_detail::WriteTopDownBmp24(
                pn > 0 ? bmpPath : nullptr, ow, oh, bgrBuf.empty() ? nullptr : bgrBuf.data(), rowStride);
            const double cnt = static_cast<double>(UINT64(ow) * oh);
            const double validCnt = (cnt > static_cast<double>(nanCnt + infCnt))
                ? (cnt - static_cast<double>(nanCnt + infCnt)) : 1.0;
            const double m0 = std::isfinite(minV[0]) ? minV[0] : 0.0;
            const double m1 = std::isfinite(minV[1]) ? minV[1] : 0.0;
            const double m2 = std::isfinite(minV[2]) ? minV[2] : 0.0;
            const double x0 = std::isfinite(maxV[0]) ? maxV[0] : 0.0;
            const double x1 = std::isfinite(maxV[1]) ? maxV[1] : 0.0;
            const double x2 = std::isfinite(maxV[2]) ? maxV[2] : 0.0;
            Trace("[pc_compat][pass_probe] scene=%u presentx-interval=%llu seq=%u tag=%s size=%ux%u resFmt=%u viewFmt=%u draws=%u rts=%u "
                  "nz=%.4f zero=%.4f ditherLow=%.4f nan=%llu inf=%llu neg=%llu "
                  "mean=%.4f,%.4f,%.4f min=%.4f,%.4f,%.4f max=%.4f,%.4f,%.4f saved=%u",
                  frame.scene, frame.present, probeSeq, t.tag, w, h, static_cast<UINT>(t.resFmt), static_cast<UINT>(t.viewFmt),
                  draws, rtCount, nzCnt / cnt, zeroCnt / cnt, ditherLowCnt / cnt,
                  static_cast<unsigned long long>(nanCnt), static_cast<unsigned long long>(infCnt),
                  static_cast<unsigned long long>(negCnt),
                  sum[0] / validCnt, sum[1] / validCnt, sum[2] / validCnt,
                  m0, m1, m2, x0, x1, x2, art.Saved() ? 1u : 0u);
            char shaderText[65]{'-'};
            if (t.writerOp != UINT_MAX) {
                constexpr char digits[] = "0123456789abcdef";
                for (size_t i = 0u; i < t.writerDigest.size(); ++i) {
                    const auto byte = t.writerDigest[i];
                    shaderText[2u * i] = digits[byte >> 4u];
                    shaderText[2u * i + 1u] = digits[byte & 15u];
                }
            }
            WriteProbeLine(OutputDir(), frame.scene,
                "seq=%u schema=2 scene=%u present=%llu phase=%s tag=%s size=%ux%u resFmt=%u fpFmt=%u viewFmt=%u draws=%u rts=%u "
                "nz=%.4f zero=%.4f ditherLow=%.4f nan=%llu inf=%llu neg=%llu "
                "mean=%.10g,%.10g,%.10g min=%.10g,%.10g,%.10g max=%.10g,%.10g,%.10g saved=%u "
                "source-resource=0x%llx binding-token=%llu write-epoch=%llu shader=0x%llx "
                "writer-op=%u writer-pso=0x%llx shader-sha=%s source-depth=%u source-z=%u pixel-bytes=%u "
                "raw-saved=%u raw-bytes=%llu subresource=%u",
                probeSeq, frame.scene, frame.present, phase, t.tag, w, h, static_cast<UINT>(t.resFmt),
                static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt), draws, rtCount,
                nzCnt / cnt, zeroCnt / cnt, ditherLowCnt / cnt,
                static_cast<unsigned long long>(nanCnt), static_cast<unsigned long long>(infCnt),
                static_cast<unsigned long long>(negCnt),
                sum[0] / validCnt, sum[1] / validCnt, sum[2] / validCnt,
                m0, m1, m2, x0, x1, x2, art.Saved() ? 1u : 0u,
                static_cast<unsigned long long>(t.sourceObject), t.sourceBindingToken, t.sourceWriteEpoch,
                t.shader, t.writerOp, static_cast<unsigned long long>(t.writerPso), shaderText, t.sourceDepth, t.sourceZ,
                t.pixelBytes, raw.Saved() ? 1u : 0u,
                raw.actual, t.subresource);
        }
    };

    static bool TryStampFence(IUnknown* unk, ID3D12Fence* fence, UINT64 value,
        ScarlettCaptureFrame submitFrame = {}, ID3D12CommandQueue* queue = nullptr, UINT64 titleToken = 0ull,
        UINT64 listId = 0ull, UINT64 recording = 0ull) noexcept {
        if (!unk) return false;
        void* raw = nullptr;
        if (FAILED(unk->QueryInterface(kScarlettPassProbeLeaseIid, &raw)) || !raw) {
            return false;
        }
        auto* lease = static_cast<ProbeLease*>(raw);
        {
            std::lock_guard guard(lease->stampMutex);
            ++lease->stampCount;
            lease->submitFrame = submitFrame;
            lease->submitQueue = reinterpret_cast<uintptr_t>(queue);
            lease->submitToken = titleToken;
            lease->listId = listId;
            lease->recording = recording;
            if (fence && value != 0ull) {
                if (lease->retirementFence.Get() != fence) lease->retirementFence = fence;
                lease->retirementValue.store(value, std::memory_order_release);
            }
        }
        lease->Release();
        return true;
    }

    static bool IsSupportedProbeFormat(DXGI_FORMAT fmt) noexcept {
        switch (fmt) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return true;
        default:
            return false;
        }
    }

    static bool IsDepth24(DXGI_FORMAT fmt) noexcept {
        return fmt == DXGI_FORMAT_D24_UNORM_S8_UINT || fmt == DXGI_FORMAT_R24G8_TYPELESS ||
            fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }

    static bool ProbePixelSizeMatches(DXGI_FORMAT format, UINT pixelBytes, bool isDepth) noexcept {
        switch (format) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            return pixelBytes == 16u;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return pixelBytes == 8u;
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return pixelBytes == 2u;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return isDepth && (pixelBytes == 4u || pixelBytes == 8u);
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return isDepth && pixelBytes == 4u;
        default:
            return pixelBytes == 4u;
        }
    }

    static HRESULT RecordOneTarget(
        ID3D12Device& dev, ID3D12GraphicsCommandList& cmd,
        ID3D12Resource& src, DXGI_FORMAT viewFmt,
        const char* tag, bool isDepth, UINT subresource, ProbeTarget& out,
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON, UINT z = 0u) noexcept
    {
        const auto desc = src.GetDesc();
        const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const UINT slices = volume ? 1u : desc.DepthOrArraySize;
        if ((!volume && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
            desc.SampleDesc.Count != 1u || subresource >= UINT{desc.MipLevels} * slices ||
            (isDepth && (volume || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0)) ||
            (!volume && z != 0u)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const DXGI_FORMAT format = viewFmt == DXGI_FORMAT_UNKNOWN ? desc.Format : viewFmt;
        // FP32x4 is the real exposure writer's native RTV. Keep it out of
        // general Close, external and compute scans; only one selected texel
        // from the separately gated exposure draw may use the wider layout.
        const bool exposureFp32x4 = format == DXGI_FORMAT_R32G32B32A32_FLOAT &&
            state == D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (!IsSupportedProbeFormat(format) && !exposureFp32x4) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 req = 0ull;
        UINT rows = 0u;
        UINT64 rowBytes = 0ull;
        dev.GetCopyableFootprints(&desc, subresource, 1u, 0ull, &fp, &rows, &rowBytes, &req);
        const auto& shape = fp.Footprint;
        if (!req || req == UINT64_MAX || !shape.Width || !rows || !rowBytes ||
            shape.Width > 8192u || shape.Height > 8192u || rows != shape.Height ||
            rowBytes > shape.RowPitch || rowBytes % shape.Width != 0u || z >= shape.Depth ||
            (exposureFp32x4 && (shape.Width != 1u || shape.Height != 1u)) ||
            !ProbePixelSizeMatches(format, static_cast<UINT>(rowBytes / shape.Width), isDepth)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const UINT64 sliceEnd = fp.Offset + UINT64{rows - 1u} * shape.RowPitch + rowBytes;
        if (sliceEnd > req || sliceEnd > 128ull * 1024ull * 1024ull) return DXGI_ERROR_UNSUPPORTED;
        // Copy only the selected W slice of a volume. For depth/stencil we
        // always copy the complete depth-plane subresource without a box.
        const UINT sourceDepth = shape.Depth;
        const D3D12_BOX box{0u, 0u, z, shape.Width, shape.Height, z + 1u};
        fp.Footprint.Depth = 1u;
        req = sliceEnd;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = req;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1u;
        b.SampleDesc.Count = 1u;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const HRESULT hr = dev.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(out.readback.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return hr;
        out.fp = fp;
        out.resFmt = desc.Format;
        out.viewFmt = viewFmt;
        out.bytes = req;
        out.subresource = subresource;
        out.pixelBytes = static_cast<UINT>(rowBytes / shape.Width);
        out.sourceDepth = sourceDepth;
        out.sourceZ = z;
        out.sourceObject = reinterpret_cast<uintptr_t>(&src);
        out.tag = tag;
        out.isDepth = isDepth;

        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = {&src, subresource, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd.ResourceBarrier(1u, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION dstLoc{}, srcLoc{};
        dstLoc.pResource = out.readback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        srcLoc.pResource = &src;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = subresource;
        cmd.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, volume ? &box : nullptr);
        std::swap(toSrc.Transition.StateBefore, toSrc.Transition.StateAfter);
        cmd.ResourceBarrier(1u, &toSrc);
        return S_OK;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordComputeTarget(
        ID3D12Device& dev, ID3D12GraphicsCommandList& cmd, ScarlettCaptureFrame frame,
        ID3D12Resource& resource, DXGI_FORMAT format, UINT subresource, UINT z, bool volume,
        UINT64 bindingToken, UINT64 writeEpoch, UINT64 shader) noexcept
    {
        const UINT seq = ReserveProbe(frame, volume ? ProbeKind::VolumeCompute : ProbeKind::SmallCompute);
        if (seq == kMaxProbesPerFrame) return {};
        auto* lease = new (std::nothrow) ProbeLease();
        if (!lease) return {};
        lease->frame = frame;
        lease->probeSeq = seq;
        lease->nativeList = reinterpret_cast<uintptr_t>(&cmd);
        lease->phase = "translated-compute-post";
        auto& target = lease->targets[0];
        if (FAILED(RecordOneTarget(dev, cmd, resource, format, volume ? "uav_volume" : "uav_small",
                false, subresource, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, z))) {
            delete lease;
            return {};
        }
        target.sourceBindingToken = bindingToken;
        target.sourceWriteEpoch = writeEpoch;
        target.shader = shader;
        Microsoft::WRL::ComPtr<IUnknown> out;
        out.Attach(lease);
        return out;
    }

    static bool IsExposureMip(const D3D12_RESOURCE_DESC& desc, UINT mip) noexcept {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1u &&
            desc.SampleDesc.Count == 1u && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
            mip < desc.MipLevels && mip < 32u && (desc.Width >> mip) <= 1u && (desc.Height >> mip) <= 1u;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordExposureTarget(
        ID3D12Device& dev, ID3D12GraphicsCommandList& cmd, ScarlettCaptureFrame frame,
        ID3D12Resource& resource, DXGI_FORMAT format, UINT mip, UINT64 bindingToken,
        const ShaderDigest& shader, UINT writerOp, const void* writerPso) noexcept
    {
        if (!IsExposureShader(shader) || !writerPso || !IsExposureMip(resource.GetDesc(), mip)) return {};
        const UINT seq = ReserveProbe(frame, ProbeKind::Exposure);
        if (seq == kMaxProbesPerFrame) {
            WriteExposureRejected(frame, "probe-limit", resource.GetDesc(), format, mip,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
            return {};
        }
        auto* lease = new (std::nothrow) ProbeLease();
        if (!lease) return {};
        lease->frame = frame;
        lease->probeSeq = seq;
        lease->nativeList = reinterpret_cast<uintptr_t>(&cmd);
        lease->phase = "exposure-draw-post";
        auto& target = lease->targets[0];
        // The title can switch attachments before submission. Retain this
        // exact native RTV through the same fence that protects its readback.
        target.retainedExposureSource = &resource;
        const HRESULT hr = RecordOneTarget(dev, cmd, resource, format, "exposure_rt", false, mip,
            target, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (FAILED(hr)) {
            WriteExposureRejected(frame, "native-copy", resource.GetDesc(), format, mip,
                D3D12_RESOURCE_STATE_RENDER_TARGET, hr);
            delete lease;
            return {};
        }
        target.sourceBindingToken = bindingToken;
        std::memcpy(&target.shader, shader.data(), sizeof(target.shader));
        target.writerDigest = shader;
        target.writerOp = writerOp;
        target.writerPso = reinterpret_cast<uintptr_t>(writerPso);
        Microsoft::WRL::ComPtr<IUnknown> out;
        out.Attach(lease);
        return out;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordExternalUpscale(
        ID3D12Device* dev, ID3D12GraphicsCommandList* cmd, ScarlettCaptureFrame frame,
        ID3D12Resource* colorIn, ID3D12Resource* outputOut, DXGI_FORMAT outputFmt,
        bool reactiveMask = false) noexcept
    {
        // A single texture cannot provide two distinct diagnostic samples.
        if (!dev || !cmd || !colorIn || !outputOut || colorIn == outputOut) return {};
        const UINT seq = ReserveProbe(frame, ProbeKind::External);
        if (seq == kMaxProbesPerFrame) return {};
        auto* lease = new (std::nothrow) ProbeLease();
        if (!lease) return {};
        lease->frame = frame;
        lease->probeSeq = seq;
        lease->nativeList = reinterpret_cast<uintptr_t>(cmd);
        lease->phase = reactiveMask ? "external-reactive-post" : "external-upscale-post";
        const HRESULT hr0 = RecordOneTarget(*dev, *cmd, *colorIn, DXGI_FORMAT_UNKNOWN,
            reactiveMask ? "fsr_reactive_in" : "fsr_in", false, 0u, lease->targets[0]);
        const HRESULT hr1 = RecordOneTarget(*dev, *cmd, *outputOut, outputFmt,
            reactiveMask ? "fsr_reactive_out" : "fsr_out", false, 0u, lease->targets[1]);
        if (FAILED(hr0) && FAILED(hr1)) {
            delete lease;
            return {};
        }
        Microsoft::WRL::ComPtr<IUnknown> out;
        out.Attach(lease);
        return out;
    }

    static UINT CloseColorSubresource(const D3D12_RESOURCE_DESC& desc, UINT mipSlice, UINT planeSlice,
        UINT firstArraySlice, UINT arraySize) noexcept {
        // Capture the first selected array slice of a plane-zero RTV. The
        // actual view's mip and slice determine the native subresource.
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.SampleDesc.Count != 1u ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0u ||
            mipSlice >= desc.MipLevels || mipSlice >= 32u || planeSlice != 0u ||
            firstArraySlice >= desc.DepthOrArraySize || arraySize == 0u ||
            (arraySize != UINT_MAX && arraySize > UINT{desc.DepthOrArraySize} - firstArraySlice) ||
            (desc.Width >> mipSlice) < 640u || (desc.Height >> mipSlice) < 360u) {
            return UINT_MAX;
        }
        return mipSlice + firstArraySlice * desc.MipLevels;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordClosePass(
        ID3D12Device* dev, ID3D12GraphicsCommandList* cmd, ScarlettCaptureFrame frame,
        UINT draws, UINT rtCount, ID3D12Resource* rt0, DXGI_FORMAT rt0Fmt, UINT colorSubresource,
        ID3D12Resource* dsv, DXGI_FORMAT dsvFmt, UINT depthSubresource) noexcept
    {
        if (!dev || !cmd || !rt0 || colorSubresource == UINT_MAX) return {};
        const UINT seq = ReserveProbe(frame, ProbeKind::Close);
        if (seq == kMaxProbesPerFrame) return {};
        auto* lease = new (std::nothrow) ProbeLease();
        if (!lease) return {};
        lease->frame = frame;
        lease->probeSeq = seq;
        lease->nativeList = reinterpret_cast<uintptr_t>(cmd);
        lease->phase = "command-list-close";
        lease->draws = draws;
        lease->rtCount = rtCount;
        const bool isHdr = (rt0Fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || rt0Fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                            rt0Fmt == DXGI_FORMAT_R11G11B10_FLOAT || rt0Fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
        const char* tag0 = (rtCount >= 2u) ? "gb_rt0" : (isHdr ? "hdr_rt" : "sdr_rt");
        HRESULT hr0 = RecordOneTarget(*dev, *cmd, *rt0, rt0Fmt, tag0, false, colorSubresource, lease->targets[0]);
        HRESULT hr1 = (dsv && depthSubresource != UINT_MAX && rtCount >= 2u)
            ? RecordOneTarget(*dev, *cmd, *dsv, dsvFmt, "gb_depth", true, depthSubresource, lease->targets[1])
            : E_POINTER;
        if (FAILED(hr0) && FAILED(hr1)) {
            delete lease;
            return {};
        }
        Microsoft::WRL::ComPtr<IUnknown> out;
        out.Attach(lease);
        return out;
    }
};

} // namespace pc_compat
