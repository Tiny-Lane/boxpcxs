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
#include <mutex>
#include <new>
#include <vector>
#include "../debug_trace.h"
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

inline void WriteCaptureEvent(const wchar_t* directory, UINT frame, const char* format, ...) noexcept
{
    wchar_t path[560]{};
    if (!directory || swprintf_s(path, L"%ls\\capture_f%04u.txt", directory, frame) <= 0) return;
    static std::mutex lock;
    std::lock_guard guard(lock);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"a") != 0 || !file) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(file, format, args);
    va_end(args);
    std::fputc('\n', file);
    std::fclose(file);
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

inline bool WriteTopDownBmp24(
    const wchar_t* path, UINT ow, UINT oh,
    const uint8_t* bgrRows, UINT rowStride) noexcept
{
    if (!path || !path[0] || !bgrRows || ow == 0u || oh == 0u || rowStride == 0u) {
        return false;
    }
    const uint32_t imgBytes = rowStride * oh;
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
    FILE* out = nullptr;
    if (_wfopen_s(&out, path, L"wb") != 0 || !out) {
        return false;
    }
    const bool ok = (std::fwrite(hdr, 1, sizeof(hdr), out) == sizeof(hdr)) &&
                    (std::fwrite(bgrRows, 1, imgBytes, out) == imgBytes);
    std::fclose(out);
    return ok;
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
    UINT64 selectedPresent = 0ull;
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
               fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
    }

    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList& list,
                ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                UINT frameIndex, UINT planeIndex,
                const wchar_t* selectedDir = nullptr, UINT64 presentIndex = 0ull) noexcept {
        if (!source || (!selectedDir && !Directory())) return false;
        const auto d = source->GetDesc();
        const auto reject = [&](const char* reason, HRESULT hr) {
            if (selectedDir) {
                present_capture_detail::WriteCaptureEvent(selectedDir, frameIndex,
                    "present-record present=%llu plane=%u reason=%s size=%llux%u format=%u hr=0x%08lX",
                    presentIndex, planeIndex, reason, d.Width, d.Height,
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
        selectedPresent = presentIndex;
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
            if (selectedPresent) {
                present_capture_detail::WriteCaptureEvent(outputDir, frame,
                    "present-readback present=%llu plane=%u map-failed", selectedPresent, plane);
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
        const int n = selectedPresent
            ? swprintf_s(path, L"%ls\\scene_f%04u_p%llu_color%u.bmp", outputDir, frame, selectedPresent, plane)
            : swprintf_s(path, L"%ls\\frame_%06u_p%u.bmp", outputDir, frame, plane);
        uint64_t black = 0, white = 0, alphaZero = 0, alphaFull = 0, zeroAlphaRgb = 0;
        uint64_t sums[4]{};
        std::vector<uint8_t> bgrBuf;
        try {
            bgrBuf.assign(static_cast<size_t>(rowStride) * oh, 0u);
        } catch (...) {
        }
        const bool isBgra = (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
        const bool is10Bit = (format == DXGI_FORMAT_R10G10B10A2_UNORM);
        for (UINT y = 0; y < oh; ++y) {
            const auto* row = base + ((UINT64(y) * h) / oh) * stride;
            uint8_t* dstRow = bgrBuf.empty() ? nullptr : (bgrBuf.data() + static_cast<size_t>(y) * rowStride);
            for (UINT x = 0; x < ow; ++x) {
                const auto* p = row + 4 * ((UINT64(x) * w) / ow);
                uint8_t r = 0u, g = 0u, b = 0u, a = 255u;
                if (is10Bit) {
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
        const bool saved = (n > 0 && !bgrBuf.empty()) &&
            present_capture_detail::WriteTopDownBmp24(path, ow, oh, bgrBuf.data(), rowStride);
        if (selectedPresent) {
            present_capture_detail::WriteCaptureEvent(outputDir, frame,
                "present-readback present=%llu plane=%u size=%ux%u format=%u saved=%u",
                selectedPresent, plane, w, h, static_cast<UINT>(format), saved ? 1u : 0u);
        }
        const D3D12_RANGE noWrite{0, 0};
        buffer->Unmap(0, &noWrite);
        buffer.Reset();
        bytes = 0;
        const double count = double(ow) * oh;
        Trace("[pc_compat][present_capture] frame=%u plane=%u size=%ux%u out=%ux%u mean=%.1f,%.1f,%.1f,%.1f black=%.3f white=%.3f alpha0=%.3f alpha255=%.3f alpha0Rgb=%.3f saved=%u",
            frame, plane, w, h, ow, oh, sums[0]/count, sums[1]/count, sums[2]/count, sums[3]/count,
            black/count, white/count, alphaZero/count, alphaFull/count, zeroAlphaRgb/count, saved ? 1u : 0u);
    }
};

// Opt-in RT0/RT1 and depth capture with the selected PresentX color image.
// Readbacks are published only once the recording and successful Present agree on frame and queue.
struct ScarlettGbufferCapture final {
    static UINT Target3dFrame() noexcept {
        static const UINT s_frame = []() noexcept -> UINT {
            wchar_t val[16]{};
            const DWORD n = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_FRAME", val, static_cast<DWORD>(std::size(val)));
            if (n > 0u && n < std::size(val)) {
                const unsigned long parsed = std::wcstoul(val, nullptr, 10);
                if (parsed >= 1ul && parsed <= 100000ul) {
                    return static_cast<UINT>(parsed);
                }
            }
            return 0u;
        }();
        return s_frame;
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
        return Target3dFrame() != 0u && OutputDir() != nullptr;
    }

    static bool TraceRecordingFrame(UINT nextScene) noexcept {
        return IsEnabled() && sync_diag::ActiveRing() &&
            (nextScene == Target3dFrame() || sync_diag::CaptureWindowActive());
    }

    static void BeginTraceArchive(ScarlettCaptureFrame frame) noexcept {
        if (!sync_diag::ActiveRing() ||
            sync_diag::CurrentCaptureWindow().started.load(std::memory_order_relaxed)) return;
        wchar_t path[560]{};
        if (swprintf_s(path, L"%ls\\capture_f%04u.sync.bin", OutputDir(), frame.scene) <= 0) return;
        LONG64 first = 0, last = 0;
        const HRESULT hr = sync_diag::StartCaptureWindow(path, first, last);
        if (hr != S_FALSE) {
            present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                "sync-archive-start present=%llu first=%lld limit=%lld hr=0x%08lX",
                frame.present, first, last, static_cast<DWORD>(hr));
        }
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
        std::mutex submitMutex;
        std::array<Microsoft::WRL::ComPtr<IUnknown>, kMaxSnapshots> submitted;
        ScarlettCaptureFrame sealedFrame{};
        bool confirmed = false;
    };

    static SelectionCounts& Counts() noexcept {
        static SelectionCounts counts;
        return counts;
    }

    static bool AcceptBinding(UINT64 width, UINT height, UINT rts,
                              bool complete, bool baseSubresource) noexcept {
        auto& counts = Counts();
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

    struct Target {
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        DXGI_FORMAT resFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        UINT64 bytes = 0ull;
        UINT rawRowBytes = 0u;
        UINT rawPixelBytes = 0u;
        const char* tag = "";
        bool isDepth = false;
        bool valid = false;
    };

    struct Lease final : public IUnknown {
        std::atomic<ULONG> refs{1u};
        std::array<Target, 3u> targets{};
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
                if (matchedSubmission && matchedPresent && retirementFence && retireVal != 0ull) {
                    const UINT64 completed = retirementFence->GetCompletedValue();
                    if (completed != UINT64_MAX && completed >= retireVal) {
                        for (auto& t : targets) {
                            if (t.valid && t.readback) {
                                SaveTarget(t);
                            }
                        }
                    } else {
                        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                            "gbuffer-readback present=%llu snap=%u fence-incomplete completed=%llu expected=%llu",
                            frame.present, snapIndex, completed, retireVal);
                    }
                } else if (!retireVal) {
                    present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                        "gbuffer-readback present=%llu snap=%u no-retirement-fence", frame.present, snapIndex);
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
            for (UINT i = 0u; i < configured.count; ++i) {
                const auto point = configured.points[i];
                const UINT64 offset = target.fp.Offset + UINT64{point.y} * fp.RowPitch +
                    UINT64{point.x} * target.rawPixelBytes;
                if (!target.rawPixelBytes || point.x >= fp.Width || point.y >= fp.Height ||
                    offset >= target.bytes || target.rawPixelBytes > target.bytes - offset) {
                    present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                        "gbuffer-point present=%llu snap=%u target=%s xy=%u,%u size=%ux%u unavailable",
                        frame.present, snapIndex, target.tag, point.x, point.y, fp.Width, fp.Height);
                    continue;
                }
                // Read the original plane-0 texel from the existing retired copy.
                // The BMP resizes and converts the values for display.
                UINT64 raw = 0ull;
                std::memcpy(&raw, mapped + offset, target.rawPixelBytes);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-point present=%llu snap=%u target=%s xy=%u,%u size=%ux%u "
                    "resourceFmt=%u footprintFmt=%u viewFmt=%u bytes=%u rawLE=0x%0*llX",
                    frame.present, snapIndex, target.tag, point.x, point.y, fp.Width, fp.Height,
                    static_cast<UINT>(target.resFmt), static_cast<UINT>(fp.Format),
                    static_cast<UINT>(target.viewFmt), target.rawPixelBytes,
                    static_cast<int>(target.rawPixelBytes * 2u), raw);
            }
        }

        void SaveRawDepth(const Target& target, const uint8_t* mapped) const noexcept {
            const auto& fp = target.fp.Footprint;
            const UINT rowBytes = target.rawRowBytes;
            const UINT64 expected = UINT64{rowBytes} * fp.Height;
            UINT64 written = 0u;
            const char* status = "invalid-footprint";
            const UINT64 span = fp.Height ? UINT64{fp.Height - 1u} * fp.RowPitch + rowBytes : 0u;
            if (rowBytes && span && target.fp.Offset <= target.bytes && span <= target.bytes - target.fp.Offset) {
                wchar_t path[560]{};
                if (swprintf_s(path, L"%ls\\gbuffer_f%04u_p%llu_s%u_depth.raw",
                        OutputDir(), frame.scene, frame.present, snapIndex) <= 0) {
                    status = "path";
                } else {
                    FILE* file = nullptr;
                    if (_wfopen_s(&file, path, L"wb") == 0 && file) {
                        // D3D12 pads the readback rows. Write the exact footprint
                        // bytes in row order and omit padding and other planes.
                        const auto* base = mapped + target.fp.Offset;
                        for (UINT y = 0u; y < fp.Height; ++y) {
                            const size_t count = std::fwrite(base + UINT64{y} * fp.RowPitch, 1u, rowBytes, file);
                            written += count;
                            if (count != rowBytes) break;
                        }
                        const bool closed = std::fclose(file) == 0;
                        status = written != expected ? "short-write" : closed ? "ok" : "close-failed";
                    } else {
                        status = "open-failed";
                    }
                }
            }
            present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                "gbuffer-depth-raw present=%llu snap=%u plane=0 size=%ux%u rowBytes=%u "
                "resourceFmt=%u footprintFmt=%u viewFmt=%u expectedBytes=%llu writtenBytes=%llu status=%s",
                frame.present, snapIndex, fp.Width, fp.Height, rowBytes, static_cast<UINT>(target.resFmt),
                static_cast<UINT>(fp.Format), static_cast<UINT>(target.viewFmt), expected, written, status);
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
                    "gbuffer-readback present=%llu snap=%u target=%s map-failed hr=0x%08lX",
                    frame.present, snapIndex, t.tag, static_cast<DWORD>(mapHr));
                return;
            }
            SaveTargetProbePoints(t, static_cast<const uint8_t*>(mapped));
            if (t.isDepth) {
                static const bool rawDepthRequested = []() noexcept {
                    wchar_t value[2]{};
                    return GetEnvironmentVariableW(
                        L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_RAW_DEPTH", value, 2u) == 1u && value[0] == L'1';
                }();
                if (rawDepthRequested) SaveRawDepth(t, static_cast<const uint8_t*>(mapped));
            }
            if (w == 0u || h == 0u || stride < w * bpp) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s invalid-bmp-footprint size=%ux%u pitch=%u bpp=%u format=%u",
                    frame.present, snapIndex, t.tag, w, h, stride, bpp, static_cast<UINT>(fpFmt));
                const D3D12_RANGE noWrite{0u, 0u};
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
                const D3D12_RANGE noWrite{0u, 0u};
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
                    if (fpFmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || fpFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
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
                const bool saved = (n > 0) &&
                    present_capture_detail::WriteTopDownBmp24(path, ow, oh, bgrBuf.data(), rowStride);
                const double cnt = double(ow) * oh;
                Trace("[pc_compat][gbuffer_capture] frame=%u snap=%u tag=%s draws=%u rts=%u size=%ux%u resFmt=%u fpFmt=%u viewFmt=%u revZ=%u sky=%.3f geom=%.3f min=%.6f max=%.6f saved=%u",
                    frame.scene, snapIndex, t.tag, draws, rtCount, w, h,
                    static_cast<UINT>(t.resFmt), static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt),
                    revZ ? 1u : 0u, skyCnt / cnt, geomCnt / cnt,
                    geomCnt ? minD : 0.0f, geomCnt ? maxD : 0.0f, saved ? 1u : 0u);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s geom=%.3f saved=%u",
                    frame.present, snapIndex, t.tag, geomCnt / cnt, saved ? 1u : 0u);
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
                const bool saved = (n > 0) &&
                    present_capture_detail::WriteTopDownBmp24(path, ow, oh, bgrBuf.data(), rowStride);
                const double cnt = double(ow) * oh;
                Trace("[pc_compat][gbuffer_capture] frame=%u snap=%u tag=%s draws=%u rts=%u size=%ux%u resFmt=%u fpFmt=%u viewFmt=%u nonzero=%.3f mean=%.1f,%.1f,%.1f saved=%u",
                    frame.scene, snapIndex, t.tag, draws, rtCount, w, h,
                    static_cast<UINT>(t.resFmt), static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt),
                    nzCnt / cnt, sums[0] / cnt, sums[1] / cnt, sums[2] / cnt, saved ? 1u : 0u);
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-readback present=%llu snap=%u target=%s nonzero=%.3f saved=%u fpFmt=%u viewFmt=%u",
                    frame.present, snapIndex, t.tag, nzCnt / cnt, saved ? 1u : 0u,
                    static_cast<UINT>(fpFmt), static_cast<UINT>(t.viewFmt));
            }
            const D3D12_RANGE noWrite{0u, 0u};
            t.readback->Unmap(0u, &noWrite);
            t.readback.Reset();
            t.valid = false;
        }
    };

    static void SealPresent(ScarlettCaptureFrame frame) noexcept {
        // Keep the bounded history even when this frame has no eligible attachment.
        BeginTraceArchive(frame);
        auto& counts = Counts();
        std::lock_guard guard(counts.submitMutex);
        // A later stamp could refer to work ordered after the color copy.
        counts.sealedFrame = frame;
    }

    static void RecordPresent(ScarlettCaptureFrame frame, ScarlettCaptureFrame confirmed,
                              ID3D12CommandQueue* queue, UINT64 plane0Token, UINT64 plane1Token,
                              HRESULT hr) noexcept {
        auto& counts = Counts();
        if (SUCCEEDED(hr) && frame == confirmed && sync_diag::ActiveRing()) {
            LONG64 archiveTail = 0, liveTail = 0, last = 0;
            if (sync_diag::FinishCaptureWindow(plane0Token, plane1Token, archiveTail, liveTail, last)) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "sync-archive-present present=%llu archived-tail=%lld live-tail=%lld limit=%lld capped=%u",
                    frame.present, archiveTail, liveTail, last, liveTail > last ? 1u : 0u);
            }
        }
        decltype(counts.submitted) submitted;
        {
            std::lock_guard guard(counts.submitMutex);
            const bool matchedPresent = SUCCEEDED(hr) && frame == confirmed && frame == counts.sealedFrame;
            counts.confirmed = counts.confirmed || matchedPresent;
            submitted.swap(counts.submitted);
            for (const auto& snapshot : submitted) {
                if (!snapshot) continue;
                auto* const lease = static_cast<Lease*>(snapshot.Get());
                const bool sameToken = !lease->submitToken || (!plane0Token && !plane1Token) ||
                    lease->submitToken == plane0Token || lease->submitToken == plane1Token;
                lease->matchedPresent = matchedPresent && lease->frame == confirmed &&
                    lease->submitQueue == queue && sameToken;
            }
        }
        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
            "present present=%llu confirmed-scene=%u confirmed-present=%llu queue=%p tokens=%llu/%llu hr=0x%08lX "
            "bindings=%u small-extent=%u fewer-than-two-targets=%u missing-attachments=%u unsupported-view=%u "
            "frame-changed=%u invalid-list=%u",
            frame.present, confirmed.scene, confirmed.present, static_cast<void*>(queue),
            plane0Token, plane1Token, static_cast<DWORD>(hr), counts.bindings.load(), counts.smallExtent.load(),
            counts.tooFewTargets.load(), counts.missingTargets.load(), counts.unsupportedView.load(),
            counts.changedFrame.load(), counts.invalidList.load());
        for (const auto& snapshot : submitted) {
            if (!snapshot) continue;
            const auto* const lease = static_cast<const Lease*>(snapshot.Get());
            if (!lease->matchedPresent) {
                present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
                    "gbuffer-present-mismatch present=%llu snap=%u submit-queue=%p submit-token=%llu",
                    lease->frame.present, lease->snapIndex, static_cast<void*>(lease->submitQueue), lease->submitToken);
            }
        }
    }

    static HRESULT RecordTargetCopy(
        ID3D12Device* dev, ID3D12GraphicsCommandList* cmd,
        ID3D12Resource* src, DXGI_FORMAT viewFmt, const char* tag, bool isDepth,
        Target& out) noexcept
    {
        if (!dev || !cmd || !src) return E_INVALIDARG;
        const auto d = src->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1u ||
            d.SampleDesc.Count != 1u || d.Width < 320u || d.Height < 180u ||
            d.Width > 8192u || d.Height > 8192u) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 req = 0ull;
        UINT rows = 0u;
        UINT64 rowBytes = 0ull;
        dev->GetCopyableFootprints(&d, 0u, 1u, 0ull, &fp, &rows, &rowBytes, &req);
        if (!req || req > 128ull * 1024ull * 1024ull) return E_BOUNDS;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = req;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1u;
        b.SampleDesc.Count = 1u;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> rb;
        const HRESULT allocHr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.GetAddressOf()));
        if (FAILED(allocHr)) return allocHr;
        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = {src, 0u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1u, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION dstLoc{}, srcLoc{};
        dstLoc.pResource = rb.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        srcLoc.pResource = src;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        cmd->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER toCommon = toSrc;
        toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmd->ResourceBarrier(1u, &toCommon);
        out.readback = std::move(rb);
        out.fp = fp;
        out.resFmt = d.Format;
        out.viewFmt = viewFmt;
        out.bytes = req;
        if (rows == fp.Footprint.Height && rowBytes <= fp.Footprint.RowPitch) {
            out.rawRowBytes = static_cast<UINT>(rowBytes);
        }
        // Match an uncompressed per-texel footprint without guessing from the view format.
        if (fp.Footprint.Width && rows == fp.Footprint.Height && rowBytes <= fp.Footprint.RowPitch &&
            rowBytes % fp.Footprint.Width == 0u && rowBytes / fp.Footprint.Width <= sizeof(UINT64)) {
            out.rawPixelBytes = static_cast<UINT>(rowBytes / fp.Footprint.Width);
        }
        out.tag = tag;
        out.isDepth = isDepth;
        out.valid = true;
        return S_OK;
    }

    static Microsoft::WRL::ComPtr<IUnknown> TryRecordOnClose(
        ID3D12Device* dev, ID3D12GraphicsCommandList* cmd,
        ScarlettCaptureFrame frame, UINT64 listIdentity, UINT64 recordingGeneration,
        UINT draws, UINT rtCount,
        ID3D12Resource* rt0, DXGI_FORMAT rt0Fmt,
        ID3D12Resource* rt1, DXGI_FORMAT rt1Fmt,
        ID3D12Resource* dsv, DXGI_FORMAT dsvFmt) noexcept
    {
        if (!IsEnabled() || frame.scene != Target3dFrame() ||
            draws == 0u || rtCount < 2u || !rt0 || !rt1 || !dsv || !dev || !cmd) {
            ++Counts().invalidList;
            return {};
        }
        // Keep one two-RT candidate without exhausting the slots used by
        // the wider material passes recorded later in this frame.
        if (rtCount == 2u) {
            static std::atomic<bool> capturedTwoRt{false};
            if (capturedTwoRt.exchange(true)) return {};
        }
        static std::atomic<UINT> s_hitsForTargetFrame{0u};
        static std::atomic<UINT> s_maxRtCountSeen{0u};
        static std::atomic<UINT> s_snapsRecorded{0u};
        const UINT hit = s_hitsForTargetFrame.fetch_add(1u, std::memory_order_relaxed) + 1u;
        bool rtCountIncreased = false;
        UINT prevMaxRt = s_maxRtCountSeen.load(std::memory_order_relaxed);
        while (rtCount > prevMaxRt) {
            if (s_maxRtCountSeen.compare_exchange_weak(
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
        const UINT snapIdx = s_snapsRecorded.fetch_add(1u, std::memory_order_relaxed);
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
        const HRESULT rt0Hr = RecordTargetCopy(dev, cmd, rt0, rt0Fmt, "rt0", false, lease->targets[0]);
        const HRESULT rt1Hr = rt1 != rt0
            ? RecordTargetCopy(dev, cmd, rt1, rt1Fmt, "rt1", false, lease->targets[1])
            : E_INVALIDARG;
        const HRESULT depthHr = RecordTargetCopy(dev, cmd, dsv, dsvFmt, "depth", true, lease->targets[2]);
        // The native list and recording generation join this snapshot to the
        // indirect input/execution events in the existing sync ring.
        present_capture_detail::WriteCaptureEvent(OutputDir(), frame.scene,
            "gbuffer-record present=%llu snap=%u native-list=%p list-id=%llu recording=%llu "
            "draws=%u rts=%u rt0=0x%08lX rt1=0x%08lX depth=0x%08lX rt0-resource=%p rt1-resource=%p depth-resource=%p",
            frame.present, snapIdx, static_cast<void*>(cmd), listIdentity, recordingGeneration,
            draws, rtCount, static_cast<DWORD>(rt0Hr), static_cast<DWORD>(rt1Hr), static_cast<DWORD>(depthHr),
            static_cast<void*>(rt0), static_cast<void*>(rt1), static_cast<void*>(dsv));
        if (FAILED(rt0Hr) && FAILED(rt1Hr) && FAILED(depthHr)) {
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
        auto& counts = Counts();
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
                counts.submitted[lease->snapIndex] = leaseUnk;
            }
            if (lease->retirementFence.Get() != fence) lease->retirementFence = fence;
            lease->retirementValue.store(value, std::memory_order_release);
        }
        present_capture_detail::WriteCaptureEvent(OutputDir(), lease->frame.scene,
            "gbuffer-submit present=%llu snap=%u submit-scene=%u submit-present=%llu queue=%p token=%llu sealed=%u matched=%u",
            lease->frame.present, lease->snapIndex, submitFrame.scene, submitFrame.present,
            static_cast<void*>(queue), titleToken, sealed ? 1u : 0u, matchedSubmission ? 1u : 0u);
    }
};

} // namespace pc_compat
