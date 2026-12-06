#pragma once

#include "terrain_pack_instances_capture.h"
#include "../scarlett_resource_registry.h"

namespace pc_compat::terrain_pack_source_capture {

inline constexpr UINT kCpuSamplesPerTarget = 64u;
inline constexpr UINT kCopiesPerTarget = 64u;
inline constexpr UINT kCopiesPerSubmission = 8u;
inline constexpr UINT64 kMaxBytes = 8192ull;
inline constexpr UINT kStagingPreRoll = 8u;

inline bool Enabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_TERRAIN_PACK_SOURCE", value, 2u) == 1u && value[0] == L'1';
    }();
    return enabled && terrain_pack_capture::Directory();
}

inline bool Reserve(UINT target, std::array<std::atomic<UINT>, capture_frames::kMaxTargets>& counters,
                    UINT limit) noexcept
{
    const auto index = capture_frames::Index(target);
    if (index >= counters.size()) return false;
    auto& counter = counters[index];
    UINT used = counter.load(std::memory_order_relaxed);
    while (used < limit) {
        if (counter.compare_exchange_weak(used, used + 1u, std::memory_order_relaxed)) return true;
    }
    return false;
}

inline bool Save(const wchar_t* file, std::span<const std::byte> bytes) noexcept
{
    wchar_t path[700]{};
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    if (!directory || bytes.empty() || swprintf_s(path, L"%ls\\%ls", directory, file) <= 0) return false;
    FILE* stream = nullptr;
    if (_wfopen_s(&stream, path, L"wb") != 0 || !stream) return false;
    const bool wroteAll = std::fwrite(bytes.data(), 1u, bytes.size(), stream) == bytes.size();
    return std::fclose(stream) == 0 && wroteAll;
}

using Span = ScarlettResourceAddressRegistry::SpanMetadata;

struct TitleWindow { UINT64 begin = 0ull; UINT64 end = 0ull; };
inline TitleWindow StagingWindow() noexcept;

inline bool Contains(const Span& span, ID3D12Resource* native, UINT64 begin, UINT64 bytes) noexcept
{
    if (!span.token || !span.hasNative || span.nativeIdentity != reinterpret_cast<UINT_PTR>(native) ||
        span.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || begin < span.nativeBaseOffset) return false;
    const UINT64 relative = begin - span.nativeBaseOffset;
    return relative <= span.backingBytes && bytes <= span.backingBytes - relative &&
        span.baseAddress <= UINT64_MAX - relative && bytes <= UINT64_MAX - (span.baseAddress + relative);
}

inline const char* FindProjection(const ScarlettResourceAddressRegistry& registry,
    ID3D12Resource* native, UINT64 projectionTitleVa, UINT64 projectionToken,
    UINT64 begin, UINT64 bytes, Span& out) noexcept
{
    if (projectionTitleVa) {
        // The hint comes from the descriptor that populated the same lease,
        // including overflow-cache hits. Never select another native alias
        // if that binding has already been replaced.
        if (registry.TryPeekBufferMetadataAtAddress(native, projectionTitleVa, out, projectionToken) &&
            Contains(out, native, begin, bytes) &&
            out.baseAddress + (begin - out.nativeBaseOffset) == projectionTitleVa) return "lease-projection";
        return nullptr;
    }
    if (projectionToken) {
        struct Lookup { UINT64 token; Span& span; } lookup{projectionToken, out};
        if (registry.WithBufferAliasReadView([](const ScarlettResourceAddressRegistry::BufferAliasReadView& view,
                                               void* opaque) noexcept -> HRESULT {
                auto& q = *static_cast<Lookup*>(opaque);
                return view.TryPeekBufferRegistration(q.token, q.span) ? S_OK : S_FALSE;
            }, &lookup) == S_OK && Contains(out, native, begin, bytes)) return "lease-token";
        return nullptr;
    }
    if (registry.TryPeekUnprojectedBufferMetadata(native, out) && !out.hasOtherNativeBindings &&
        Contains(out, native, begin, bytes)) return "unique-registration";
    return nullptr;
}

template <typename Read>
inline void CaptureCpu(UINT target, ScarlettCaptureFrame frame, ID3D12GraphicsCommandList& list,
                       UINT64 generation, UINT64 op, UINT tableIndex,
                       const ScarlettDescriptorBridge::DynamicTableLease* lease,
                       const ScarlettResourceAddressRegistry* registry, Read&& read) noexcept
{
    if (!target || !Enabled()) return;
    static std::array<std::atomic<UINT>, capture_frames::kMaxTargets> counters{};
    if (!Reserve(target, counters, kCpuSamplesPerTarget)) return;

    auto state = "unresolved-binding";
    const auto* view = lease && lease->BaseIndex() == tableIndex ? lease->PublishedTypedSrvZero() : nullptr;
    terrain_pack_capture::View resolved{};
    Span span{};
    const char* origin = "none";
    UINT64 title = 0ull, cpu = 0ull;
    UINT64 viewBytes = 0ull, copiedBytes = 0ull;
    const char* staging = "unresolved-projection";
    wchar_t file[128]{};
    if (registry && view && view->desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto& desc = view->desc;
        terrain_pack_capture::ResolveView(resolved, view->resource, desc.Buffer.FirstElement, desc.Buffer.NumElements,
            desc.Buffer.StructureByteStride, desc.Format, desc.Buffer.Flags, "typed-srv");
        if (resolved.end > resolved.begin) {
            viewBytes = resolved.end - resolved.begin;
            const auto* match = FindProjection(*registry, resolved.resource.Get(), view->projectionTitleVa,
                view->projectionToken, resolved.begin, viewBytes, span);
            state = "ambiguous-or-stale-projection";
            if (match) {
                origin = match;
                title = span.baseAddress + (resolved.begin - span.nativeBaseOffset);
                const auto window = StagingWindow();
                staging = !window.begin ? "disabled" :
                    title >= window.begin && title + viewBytes <= window.end ? "full-title-window" :
                    title < window.end && title + viewBytes > window.begin ? "partial-title-window" : "outside-title-window";
                std::array<std::byte, kMaxBytes> data{};
                const auto bytes = static_cast<size_t>((std::min)(viewBytes, kMaxBytes));
                state = "cpu-source-unreadable";
                if (read(title, data.data(), bytes, cpu)) {
                    state = "projection-changed-during-read";
                    if (registry->IsNativeBindingCurrent(resolved.resource.Get(), span.token)) {
                        state = "file-failed";
                        if (swprintf_s(file, L"pack_source_f%04u_p%llu_l%016llx_g%llu_op%llu.bin", target, frame.present,
                                static_cast<UINT64>(reinterpret_cast<UINT_PTR>(&list)), generation, op) > 0 &&
                            Save(file, std::span(data.data(), bytes))) {
                            copiedBytes = bytes;
                            state = bytes == viewBytes ? "saved" : "partial";
                        }
                    }
                }
            }
        }
    }
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), target,
        "terrain-pack-cpu-source list=%p recording=%llu op=%llu recorded-scene=%u recorded-present=%llu "
        "phase=before-table-refresh heap-index=%u resource=%p begin=0x%llx end=0x%llx format=%u "
        "title=0x%llx title-base=0x%llx native-base=0x%llx token=0x%llx cpu-alias=0x%llx "
        "projection=%s staging=%s view-bytes=%llu bytes=%llu state=%s file=%ls",
        static_cast<void*>(&list), generation, op, frame.scene, frame.present, tableIndex,
        static_cast<void*>(resolved.resource.Get()), resolved.begin, resolved.end, static_cast<UINT>(resolved.format),
        title, span.baseAddress, span.nativeBaseOffset, span.token, cpu, origin, staging, viewBytes, copiedBytes,
        state, copiedBytes ? file : L"none");
}

inline TitleWindow StagingWindow() noexcept
{
    static const TitleWindow window = []() noexcept -> TitleWindow {
        if (!Enabled()) return {};
        char text[64]{};
        const DWORD length = GetEnvironmentVariableA("PC_COMPAT_D3D12_TERRAIN_PACK_STAGING_TITLE", text, sizeof(text));
        if (!length || length >= sizeof(text)) return {};
        const char* const end = text + length;
        const char* comma = std::find(static_cast<const char*>(text), end, ',');
        if (comma == end) return {};
        const auto parse = [](const char* first, const char* last, UINT64& value) noexcept {
            const bool hex = last - first > 2 && first[0] == '0' && (first[1] == 'x' || first[1] == 'X');
            const auto result = std::from_chars(first + (hex ? 2 : 0), last, value, hex ? 16 : 10);
            return result.ec == std::errc{} && result.ptr == last;
        };
        UINT64 begin = 0u, bytes = 0u;
        if (!parse(text, comma, begin) || !parse(comma + 1, end, bytes) || begin < 0x10000ull ||
            !bytes || bytes > kMaxBytes || bytes > UINT64_MAX - begin) return {};
        return {begin, begin + bytes};
    }();
    return window;
}

inline UINT StagingTargetMask(UINT scene) noexcept
{
    if (!scene || !StagingWindow().begin || !ScarlettGbufferCapture::IsEnabled()) return 0u;
    UINT mask = 0u;
    const auto& targets = capture_frames::Targets();
    for (UINT i = 0u; i < targets.size(); ++i) {
        if (targets[i] >= scene && targets[i] - scene <= kStagingPreRoll) mask |= 1u << i;
    }
    return mask;
}

struct StagingCopy {
    UINT64 title = 0ull;
    UINT64 token = 0ull;
    UINT64 nativeDestination = 0ull;
    UINT64 nativeSource = 0ull;
    UINT64 destinationOffset = 0ull;
    UINT64 sourceOffset = 0ull;
    UINT bytes = 0u;
    UINT copyIndex = 0u;
    UINT domain = 0u;
    UINT targetMask = 0u;
    HRESULT readStatus = E_PENDING;
    std::array<std::byte, kMaxBytes> data{};
};

struct StagingBatch {
    UINT scene = 0u;
    std::vector<StagingCopy> copies;
};

inline void CaptureStaging(std::shared_ptr<StagingBatch>& batch, UINT targetMask, UINT scene, UINT copyIndex,
                           ID3D12Resource& destination, UINT64 destinationOffset,
                           ID3D12Resource& source, UINT64 sourceOffset,
                           UINT64 title, UINT64 token, UINT64 bytes, UINT domain) noexcept
{
    if (!targetMask || !token || title > UINT64_MAX - bytes) return;
    const auto window = StagingWindow();
    const UINT64 begin = (std::max)(window.begin, title);
    const UINT64 end = (std::min)(window.end, title + bytes);
    if (end <= begin) return;
    static std::array<std::atomic<UINT>, capture_frames::kMaxTargets> counters{};
    static std::array<std::atomic<bool>, capture_frames::kMaxTargets> warned{};
    const auto& targets = capture_frames::Targets();
    const bool submissionFull = batch && batch->copies.size() >= kCopiesPerSubmission;
    UINT accepted = 0u;
    for (UINT i = 0u; i < targets.size(); ++i) {
        const UINT bit = 1u << i;
        if (!(targetMask & bit)) continue;
        if (!submissionFull && Reserve(targets[i], counters, kCopiesPerTarget)) {
            accepted |= bit;
        } else if (!warned[i].exchange(true, std::memory_order_relaxed)) {
            present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), targets[i],
                "terrain-pack-staging-limit scene=%u title=0x%llx bytes=%llu reason=%s",
                scene, begin, end - begin, submissionFull ? "submission-cap" : "target-cap");
        }
    }
    if (!accepted) return;

    try {
        if (!batch) {
            batch = std::make_shared<StagingBatch>();
            batch->scene = scene;
        }
        auto& copy = batch->copies.emplace_back();
        const UINT64 bias = begin - title;
        copy.title = begin;
        copy.token = token;
        copy.nativeDestination = reinterpret_cast<UINT_PTR>(&destination);
        copy.nativeSource = reinterpret_cast<UINT_PTR>(&source);
        copy.destinationOffset = destinationOffset + bias;
        copy.sourceOffset = sourceOffset + bias;
        copy.bytes = static_cast<UINT>(end - begin);
        copy.copyIndex = copyIndex;
        copy.domain = domain;
        copy.targetMask = accepted;
        // Inspect the exact UPLOAD slice referenced by the actual native copy.
        // The prologue already holds this slab alive and its offset is unique.
        const D3D12_RANGE read{static_cast<SIZE_T>(copy.sourceOffset),
            static_cast<SIZE_T>(copy.sourceOffset + copy.bytes)};
        void* mapped = nullptr;
        copy.readStatus = source.Map(0u, &read, &mapped);
        if (SUCCEEDED(copy.readStatus)) {
            if (mapped) {
                std::memcpy(copy.data.data(), static_cast<const std::byte*>(mapped) + copy.sourceOffset, copy.bytes);
            } else {
                copy.readStatus = E_FAIL;
            }
            const D3D12_RANGE written{};
            source.Unmap(0u, &written);
        }
    } catch (...) {
        // Diagnostic allocation pressure cannot change the native upload.
    }
}

inline void PublishStaging(const StagingBatch& batch, ID3D12GraphicsCommandList* list,
                           ID3D12CommandQueue* queue, ID3D12Fence* fence,
                           UINT64 value, UINT64 frameToken) noexcept
{
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    const auto& targets = capture_frames::Targets();
    for (const auto& copy : batch.copies) {
        for (UINT i = 0u; i < targets.size(); ++i) {
            if (!(copy.targetMask & (1u << i))) continue;
            const UINT target = targets[i];
            wchar_t file[174]{};
            const bool saved = SUCCEEDED(copy.readStatus) && swprintf_s(file,
                L"pack_staging_f%04u_t%llu_f%016llx_v%llu_c%u.bin", target, frameToken,
                static_cast<UINT64>(reinterpret_cast<UINT_PTR>(fence)), value, copy.copyIndex) > 0 &&
                Save(file, std::span(copy.data.data(), copy.bytes));
            present_capture_detail::WriteCaptureEvent(directory, target,
                "terrain-pack-staging list=%p scene=%u queue=%p fence-object=%p fence=%llu token=%llu copy-index=%u "
                "dst=0x%llx dst-offset=0x%llx src=0x%llx src-offset=0x%llx title=0x%llx binding=0x%llx domain=%u "
                "bytes=%u source-stage=submitted-upload-slice state=%s map-hr=0x%08lx file=%ls",
                static_cast<void*>(list), batch.scene, static_cast<void*>(queue), static_cast<void*>(fence),
                value, frameToken, copy.copyIndex, copy.nativeDestination, copy.destinationOffset, copy.nativeSource,
                copy.sourceOffset, copy.title, copy.token, copy.domain, copy.bytes,
                saved ? "saved" : "unavailable", static_cast<unsigned long>(copy.readStatus), saved ? file : L"none");
        }
    }
}

} // namespace pc_compat::terrain_pack_source_capture
