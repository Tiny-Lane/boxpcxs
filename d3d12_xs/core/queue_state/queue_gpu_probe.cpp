#include "queue_state_internal.h"

#include <bit>
#include <cmath>

namespace pc_compat::d3d12_internal {
namespace {

float HalfBitsToFloat(uint16_t h) noexcept
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t f = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            f = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0u) { m <<= 1u; --e; }
            m &= 0x03FFu;
            f = sign | (e << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        f = sign | 0x7F800000u | (mant << 13u);
    } else {
        f = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
    }
    return std::bit_cast<float>(f);
}

} // namespace

void ScarlettCommandQueue::MaybeRunScene3DGpuProbe(
    ScarlettCommandQueue* self, UINT frameNum, ID3D12Resource* presentSrc) noexcept
{
    if (!self || !self->activePassShared || !self->desktop || queue_state_detail::IsDeviceRemovedObserved()) {
        return;
    }
    const bool captureSceneImages = frameNum == 18u || frameNum == 30u || frameNum == 60u;
    if (!captureSceneImages && frameNum != 1u && frameNum != 18u && frameNum != 25u &&
        frameNum != 30u && frameNum != 120u) {
        return;
    }
    auto appendProbeFile = [](const char* line) noexcept {
        if (!line || !*line) {
            return;
        }
        wchar_t telPath[1024]{};
        const DWORD tlen = GetEnvironmentVariableW(
            L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
        if (tlen == 0u || tlen >= std::size(telPath) - 24u) {
            return;
        }
        wchar_t probePath[1056]{};
        std::swprintf(probePath, std::size(probePath), L"%ls.gpu_probe.txt", telPath);
        HANDLE fh = CreateFileW(
            probePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fh, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
            CloseHandle(fh);
        }
    };
    ComPtr<ID3D12Device> device;
    if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return;
    }
    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
    DXGI_FORMAT f0 = DXGI_FORMAT_UNKNOWN, f1 = DXGI_FORMAT_UNKNOWN, f2 = DXGI_FORMAT_UNKNOWN, fd = DXGI_FORMAT_UNKNOWN;
    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
    DXGI_FORMAT hdrFmt = DXGI_FORMAT_UNKNOWN, ldrFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> hdr = self->activePassShared->SnapshotHdrSceneTarget(&hdrFmt);
    ComPtr<ID3D12Resource> ldr = self->activePassShared->SnapshotLdrTonemapTarget(&ldrFmt);
    ComPtr<ID3D12Resource> uiRt = self->activePassShared->SnapshotOffscreenTarget();
    ComPtr<ID3D12Resource> upscaleInput, upscaleOutput;
    self->activePassShared->SnapshotUpscaleProbeTargets(upscaleInput, upscaleOutput);

    auto probeOne = [&](const char* name, ID3D12Resource* res) noexcept {
        if (!res) {
            char line[160]{};
            std::snprintf(line, sizeof(line), "[pc_compat][gpu_probe] f=%u %s=null\r\n", frameNum, name);
            appendProbeFile(line);
            pc_compat::Trace("[pc_compat][gpu_probe] %s=null", name);
            return;
        }
        const D3D12_RESOURCE_DESC desc = res->GetDesc();
        UINT commonTag = 0u;
        UINT tagBytes = sizeof(commonTag);
        const bool restoresCommon = SUCCEEDED(res->GetPrivateData(
            kScarlettClearRestoreCommon, &tagBytes, &commonTag)) && commonTag != 0u;
        if (!restoresCommon || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.SampleDesc.Count != 1u) {
            char line[192]{};
            std::snprintf(line, sizeof(line),
                "[pc_compat][gpu_probe] f=%u %s=%p skipped common=%u dimension=%u samples=%u\r\n",
                frameNum, name, res, restoresCommon ? 1u : 0u,
                static_cast<UINT>(desc.Dimension), desc.SampleDesc.Count);
            appendProbeFile(line);
            return;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0u;
        UINT64 rowSize = 0u, totalBytes = 0u;
        device->GetCopyableFootprints(&desc, 0u, 1u, 0ull, &fp, &numRows, &rowSize, &totalBytes);
        if (totalBytes == 0u || numRows == 0u) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p (%llux%u fmt=%u) footprint_fail",
                             name, res, static_cast<unsigned long long>(desc.Width), desc.Height,
                             static_cast<UINT>(desc.Format));
            return;
        }
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = rbHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = totalBytes;
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rb;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf())))) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p create_fail", name, res);
            return;
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = rb.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = res;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = res;
        toCopy.Transition.Subresource = 0u;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1u, &toCopy);
        cmd->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER toCommon = toCopy;
        toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmd->ResourceBarrier(1u, &toCommon);
        if (FAILED(cmd->Close())) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p close_fail", name, res);
            return;
        }
        pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(self->desktop.Get());
        ID3D12CommandList* lists[] = {cmd.Get()};
        IUnknown* keepAlive[] = {res, rb.Get(), alloc.Get()};
        UINT64 completionValue = 0u;
        const HRESULT execHr = self->submission.Execute(1u, lists, &completionValue, keepAlive);
        if (FAILED(execHr)) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p exec_fail=0x%08lX", name, res, static_cast<DWORD>(execHr));
            return;
        }
        const auto fence = self->submission.ReferenceCompletionFence();
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        DWORD waitResult = WAIT_FAILED;
        if (fence && event && SUCCEEDED(fence->SetEventOnCompletion(completionValue, event))) {
            waitResult = WaitForSingleObject(event, 5000u);
        }
        if (event) {
            CloseHandle(event);
        }
        const UINT64 completed = fence ? fence->GetCompletedValue() : 0u;
        if (completed < completionValue || completed == UINT64_MAX) {
            char line[160]{};
            std::snprintf(line, sizeof(line),
                "[pc_compat][gpu_probe] f=%u %s incomplete wait=%lu\r\n", frameNum, name, waitResult);
            appendProbeFile(line);
            return;
        }
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, static_cast<SIZE_T>(totalBytes)};
        if (FAILED(rb->Map(0u, &rr, &mapped)) || !mapped) {
            return;
        }
        const auto* base = static_cast<const uint8_t*>(mapped) + fp.Offset;
        const UINT w = fp.Footprint.Width;
        const UINT h = fp.Footprint.Height;
        const UINT pitch = fp.Footprint.RowPitch;
        const DXGI_FORMAT pf = fp.Footprint.Format;
        const SIZE_T pixelBytes = static_cast<SIZE_T>(rowSize / w);
        UINT64 nz = 0, nanCnt = 0, infCnt = 0, eq0 = 0, gt0 = 0, eq1 = 0, gt10 = 0, sampled = 0;
        float maxV = -1e30f, minV = 1e30f;
        double sumV = 0.0;
        float ctr[3]{}, top[3]{};
        const UINT stepY = (h >= 256u) ? 4u : 1u;
        const UINT stepX = (w >= 256u) ? 4u : 1u;
        auto readRgb = [&](UINT x, UINT y, float out[3], bool& isNan, bool& isInf) {
            isNan = false;
            isInf = false;
            const uint8_t* row = base + static_cast<SIZE_T>(y) * pitch;
            if (pf == DXGI_FORMAT_R16G16B16A16_FLOAT || pf == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                const auto* p = reinterpret_cast<const uint16_t*>(row + static_cast<SIZE_T>(x) * 8u);
                out[0] = HalfBitsToFloat(p[0]);
                out[1] = HalfBitsToFloat(p[1]);
                out[2] = HalfBitsToFloat(p[2]);
                isNan = std::isnan(out[0]) || std::isnan(out[1]) || std::isnan(out[2]);
                isInf = std::isinf(out[0]) || std::isinf(out[1]) || std::isinf(out[2]);
            } else if (pf == DXGI_FORMAT_R10G10B10A2_UNORM || pf == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
                const uint32_t v = *reinterpret_cast<const uint32_t*>(row + static_cast<SIZE_T>(x) * 4u);
                out[0] = static_cast<float>(v & 0x3FFu) / 1023.0f;
                out[1] = static_cast<float>((v >> 10u) & 0x3FFu) / 1023.0f;
                out[2] = static_cast<float>((v >> 20u) & 0x3FFu) / 1023.0f;
            } else if (pf == DXGI_FORMAT_R11G11B10_FLOAT) {
                const uint32_t v = *reinterpret_cast<const uint32_t*>(row + static_cast<SIZE_T>(x) * 4u);
                out[0] = HalfBitsToFloat(static_cast<uint16_t>((v & 0x7FFu) << 4u));
                out[1] = HalfBitsToFloat(static_cast<uint16_t>(((v >> 11u) & 0x7FFu) << 4u));
                out[2] = HalfBitsToFloat(static_cast<uint16_t>(((v >> 22u) & 0x3FFu) << 5u));
                isNan = std::isnan(out[0]) || std::isnan(out[1]) || std::isnan(out[2]);
                isInf = std::isinf(out[0]) || std::isinf(out[1]) || std::isinf(out[2]);
            } else if (pf == DXGI_FORMAT_R32_FLOAT || pf == DXGI_FORMAT_R32_TYPELESS ||
                       pf == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || pf == DXGI_FORMAT_D32_FLOAT ||
                       pf == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || pf == DXGI_FORMAT_R32G8X24_TYPELESS) {
                const float d = *reinterpret_cast<const float*>(row + static_cast<SIZE_T>(x) * pixelBytes);
                out[0] = out[1] = out[2] = d;
                isNan = std::isnan(d);
                isInf = std::isinf(d);
            } else {
                const uint8_t* p = row + static_cast<SIZE_T>(x) * pixelBytes;
                out[0] = static_cast<float>(p[0]) / 255.0f;
                out[1] = static_cast<float>(p[pixelBytes > 1u ? 1u : 0u]) / 255.0f;
                out[2] = static_cast<float>(p[pixelBytes > 2u ? 2u : 0u]) / 255.0f;
            }
        };
        for (UINT y = 0u; y < h; y += stepY) {
            for (UINT x = 0u; x < w; x += stepX) {
                float rgb[3]{};
                bool isNan = false, isInf = false;
                readRgb(x, y, rgb, isNan, isInf);
                ++sampled;
                if (isNan) { ++nanCnt; continue; }
                if (isInf) { ++infCnt; continue; }
                const float v = (std::max)({rgb[0], rgb[1], rgb[2]});
                sumV += static_cast<double>(v);
                if (v > 1e-6f) ++nz;
                if (v <= 1e-6f) ++eq0;
                if (v > 1e-6f) ++gt0;
                if (v >= 0.999f) ++eq1;
                if (v >= 10.0f) ++gt10;
                if (v > maxV) maxV = v;
                if (v < minV) minV = v;
            }
        }
        bool dummyNan = false, dummyInf = false;
        readRgb(w / 2u, h / 2u, ctr, dummyNan, dummyInf);
        readRgb(w / 2u, h / 10u, top, dummyNan, dummyInf);
        if (captureSceneImages &&
            (std::strcmp(name, "GB0") == 0 || std::strcmp(name, "GB1") == 0 ||
             std::strcmp(name, "DSV") == 0 || std::strcmp(name, "HDR") == 0 ||
             std::strcmp(name, "LDR") == 0 || std::strcmp(name, "PRES") == 0) &&
            w > 0u && h > 0u) {
            wchar_t telPath[1024]{};
            const DWORD tlen = GetEnvironmentVariableW(
                L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 64u));
            if (tlen > 0u && tlen < std::size(telPath) - 64u) {
                wchar_t ppmPath[1120]{};
                std::swprintf(ppmPath, std::size(ppmPath), L"%ls.probe_f%u_%hs.ppm", telPath, frameNum, name);
                const UINT outW = (w >= 640u) ? 640u : w;
                const UINT outH = (h >= 360u) ? 360u : h;
                const bool isDsv = (std::strcmp(name, "DSV") == 0);
                const bool isHdr = (std::strcmp(name, "HDR") == 0);
                char hdrBuf[64]{};
                const int hdrLen = std::snprintf(hdrBuf, sizeof(hdrBuf), "P6\n%u %u\n255\n", outW, outH);
                if (hdrLen > 0) {
                    std::vector<uint8_t> rgbBuf(static_cast<SIZE_T>(outW) * static_cast<SIZE_T>(outH) * 3u);
                    for (UINT oy = 0u; oy < outH; ++oy) {
                        const UINT sy = (oy * h) / outH;
                        for (UINT ox = 0u; ox < outW; ++ox) {
                            const UINT sx = (ox * w) / outW;
                            float rgb[3]{};
                            bool nFlag = false, iFlag = false;
                            readRgb(sx, sy, rgb, nFlag, iFlag);
                            uint8_t* dst = rgbBuf.data() + (static_cast<SIZE_T>(oy) * outW + ox) * 3u;
                            for (UINT c = 0u; c < 3u; ++c) {
                                float v = (nFlag || iFlag) ? 0.0f : rgb[c];
                                if (v < 0.0f) v = 0.0f;
                                if (isDsv) {
                                    v = v * 10.0f;
                                    if (v > 1.0f) v = 1.0f;
                                } else if (isHdr) {
                                    const float g = v * 4.0f;
                                    v = g / (1.0f + g);
                                    v = std::pow(v, 1.0f / 2.2f);
                                }
                                if (v > 1.0f) v = 1.0f;
                                dst[c] = static_cast<uint8_t>(v * 255.0f + 0.5f);
                            }
                        }
                    }
                    HANDLE fh = CreateFileW(
                        ppmPath, GENERIC_WRITE, FILE_SHARE_READ,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (fh != INVALID_HANDLE_VALUE) {
                        DWORD written = 0u;
                        WriteFile(fh, hdrBuf, static_cast<DWORD>(hdrLen), &written, nullptr);
                        WriteFile(fh, rgbBuf.data(), static_cast<DWORD>(rgbBuf.size()), &written, nullptr);
                        CloseHandle(fh);
                    }
                }
            }
        }
        const D3D12_RANGE nw{0u, 0u};
        rb->Unmap(0u, &nw);
        const UINT64 finiteCnt = (sampled > nanCnt + infCnt) ? (sampled - nanCnt - infCnt) : 0ull;
        const double meanV = (finiteCnt > 0ull) ? (sumV / static_cast<double>(finiteCnt)) : 0.0;
        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "[pc_compat][gpu_probe] f=%u %s=%p (%ux%u descF=%u fpF=%u) samp=%llu nz=%llu nan=%llu inf=%llu eq0=%llu eq1=%llu gt10=%llu mean=%.5f min=%.5f max=%.5f ctr=(%.3f,%.3f,%.3f) top=(%.3f,%.3f,%.3f)\r\n",
            frameNum, name, res, w, h, static_cast<UINT>(desc.Format), static_cast<UINT>(pf),
            static_cast<unsigned long long>(sampled), static_cast<unsigned long long>(nz),
            static_cast<unsigned long long>(nanCnt), static_cast<unsigned long long>(infCnt),
            static_cast<unsigned long long>(eq0), static_cast<unsigned long long>(eq1),
            static_cast<unsigned long long>(gt10), meanV,
            minV, maxV, ctr[0], ctr[1], ctr[2], top[0], top[1], top[2]);
        appendProbeFile(line);
        pc_compat::Trace("%s", line);
    };
    probeOne("GB0", gb0.Get());
    probeOne("GB1", gb1.Get());
    probeOne("DSV", gbDsv.Get());
    probeOne("HDR", hdr.Get());
    probeOne("LDR", ldr.Get());
    probeOne("UPSCALE_IN", upscaleInput.Get());
    if (!upscaleOutput || (upscaleOutput != hdr && upscaleOutput != ldr)) {
        probeOne("UPSCALE_OUT", upscaleOutput.Get());
    } else {
        appendProbeFile(upscaleOutput == hdr ? "[pc_compat][gpu_probe] UPSCALE_OUT=HDR\r\n"
                                            : "[pc_compat][gpu_probe] UPSCALE_OUT=LDR\r\n");
    }
    probeOne("UI_RT", uiRt.Get());
    probeOne("PRES", presentSrc);
}

} // namespace pc_compat::d3d12_internal
