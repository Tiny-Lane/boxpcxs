#pragma once

#include "terrain_pack_instances_capture.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_resource_registry.h"

namespace pc_compat::terrain_pack_source_capture {

inline constexpr UINT kCpuSamplesPerTarget = 64u;
inline constexpr UINT64 kCpuMaxBytes = 8192ull;
inline constexpr UINT64 kStagingSliceBytes = 256ull << 10u;
inline constexpr UINT64 kStagingSubmissionBytes = 4ull << 20u;
inline constexpr UINT kStagingSlicesPerTarget = 4096u;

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

struct SavedBytes {
    size_t written = 0u;
    bool closed = false;
};

inline SavedBytes SaveBytes(const wchar_t* file, std::span<const std::byte> bytes) noexcept
{
    wchar_t path[700]{};
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    if (!directory || bytes.empty() || swprintf_s(path, L"%ls\\%ls", directory, file) <= 0) return {};
    FILE* stream = nullptr;
    if (_wfopen_s(&stream, path, L"wb") != 0 || !stream) return {};
    const size_t written = std::fwrite(bytes.data(), 1u, bytes.size(), stream);
    return {written, std::fclose(stream) == 0};
}

using Span = ScarlettResourceAddressRegistry::SpanMetadata;

inline void CaptureInputProtection(UINT target, ScarlettCaptureFrame frame,
    ID3D12GraphicsCommandList& list, UINT64 generation, UINT64 op, ID3D12Resource& native,
    UINT64 begin, UINT64 end) noexcept
{
    auto& tracker = GpuWrittenResourceTracker::Instance();
    const UINT64 epoch = tracker.ShardWriteEpoch(&native);
    const UINT64 reclaimEpoch = tracker.CpuReclaimEpoch();
    bool whole = false;
    std::vector<GpuWrittenResourceTracker::ByteRange> ranges;
    const HRESULT status = tracker.GetRangeSnapshot(&native, ranges, whole);
    const bool stable = epoch == tracker.ShardWriteEpoch(&native) && reclaimEpoch == tracker.CpuReclaimEpoch();
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    constexpr UINT maxDetails = 32u;
    UINT overlaps = 0u;
    if (SUCCEEDED(status) && stable) {
        const auto add = [&](UINT64 first, UINT64 last) {
            if (first < end && begin < last && overlaps++ < maxDetails) {
                present_capture_detail::WriteCaptureEvent(directory, target,
                    "terrain-pack-input-protection list=%p recording=%llu op=%llu recorded-present=%llu "
                    "resource=%p begin=0x%llx end=0x%llx",
                    static_cast<void*>(&list), generation, op, frame.present, static_cast<void*>(&native), first, last);
            }
        };
        if (whole) add(0ull, native.GetDesc().Width);
        else for (const auto& range : ranges) add(range.begin, range.end);
    }
    present_capture_detail::WriteCaptureEvent(directory, target,
        "terrain-pack-input-protection-summary list=%p recording=%llu op=%llu recorded-present=%llu resource=%p "
        "begin=0x%llx end=0x%llx tracker-epoch=%llu reclaim-epoch=%llu stable=%u whole=%u overlaps=%u capped=%u hr=0x%08lX",
        static_cast<void*>(&list), generation, op, frame.present, static_cast<void*>(&native), begin, end,
        epoch, reclaimEpoch, static_cast<UINT>(stable), static_cast<UINT>(whole),
        overlaps, static_cast<UINT>(overlaps > maxDetails), static_cast<DWORD>(status));
}

struct StagingConfig {
    UINT64 begin = 0ull;
    UINT64 end = 0ull;
    UINT64 binding = 0ull;
    UINT64 perTargetBytes = 64ull << 20u;
    UINT preRoll = 16u;

    bool Active() const noexcept { return end > begin; }
    const char* Mode() const noexcept { return binding ? "native" : "title"; }

    const char* Coverage(UINT64 token, UINT64 title, UINT64 native, UINT64 bytes) const noexcept
    {
        if (!Active()) return "disabled";
        if (binding && token != binding) return "outside-binding";
        const UINT64 start = binding ? native : title;
        if (start > UINT64_MAX - bytes || start >= end || start + bytes <= begin) return "outside-window";
        return start >= begin && start + bytes <= end ? "full-window" : "partial-window";
    }
};

inline const StagingConfig& StagingSettings() noexcept;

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

    // Join this recording to the earlier title writeback on the same thread.
    LARGE_INTEGER sampleTime{};
    QueryPerformanceCounter(&sampleTime);
    const DWORD threadId = GetCurrentThreadId();
    auto state = "unresolved-binding";
    const auto* view = lease && lease->BaseIndex() == tableIndex ? lease->PublishedTypedSrvZero() : nullptr;
    terrain_pack_capture::View resolved{};
    Span span{};
    const char* origin = "none";
    UINT64 title = 0ull, cpu = 0ull;
    UINT64 viewBytes = 0ull, copiedBytes = 0ull;
    const char* staging = "unresolved-projection";
    const auto& stagingConfig = StagingSettings();
    wchar_t file[128]{};
    if (registry && view && view->desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto& desc = view->desc;
        terrain_pack_capture::ResolveView(resolved, view->resource, desc.Buffer.FirstElement, desc.Buffer.NumElements,
            desc.Buffer.StructureByteStride, desc.Format, desc.Buffer.Flags, "typed-srv");
        if (resolved.end > resolved.begin) {
            CaptureInputProtection(target, frame, list, generation, op, *resolved.resource.Get(),
                resolved.begin, resolved.end);
            viewBytes = resolved.end - resolved.begin;
            const auto* match = FindProjection(*registry, resolved.resource.Get(), view->projectionTitleVa,
                view->projectionToken, resolved.begin, viewBytes, span);
            state = "ambiguous-or-stale-projection";
            if (match) {
                origin = match;
                title = span.baseAddress + (resolved.begin - span.nativeBaseOffset);
                staging = stagingConfig.Coverage(span.token, title, resolved.begin, viewBytes);
                std::array<std::byte, kCpuMaxBytes> data{};
                const auto bytes = static_cast<size_t>((std::min)(viewBytes, kCpuMaxBytes));
                state = "cpu-source-unreadable";
                if (read(title, data.data(), bytes, cpu)) {
                    state = "projection-changed-during-read";
                    if (registry->IsNativeBindingCurrent(resolved.resource.Get(), span.token)) {
                        state = "file-failed";
                        if (swprintf_s(file, L"pack_source_f%04u_p%llu_l%016llx_g%llu_op%llu.bin", target, frame.present,
                                static_cast<UINT64>(reinterpret_cast<UINT_PTR>(&list)), generation, op) > 0) {
                            const auto saved = SaveBytes(file, std::span(data.data(), bytes));
                            copiedBytes = saved.written;
                            if (saved.closed && copiedBytes == bytes) state = bytes == viewBytes ? "saved" : "partial";
                            else if (copiedBytes) state = "short-write";
                        }
                    }
                }
            }
        }
    }
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), target,
        "terrain-pack-cpu-source list=%p recording=%llu op=%llu recorded-scene=%u recorded-present=%llu "
        "phase=before-table-refresh qpc=%llu tid=%lu heap-index=%u resource=%p begin=0x%llx end=0x%llx format=%u "
        "title=0x%llx title-base=0x%llx native-base=0x%llx token=0x%llx cpu-alias=0x%llx "
        "projection=%s staging=%s staging-mode=%s staging-binding=0x%llx staging-begin=0x%llx staging-end=0x%llx "
        "view-bytes=%llu bytes=%llu state=%s file=%ls",
        static_cast<void*>(&list), generation, op, frame.scene, frame.present,
        static_cast<UINT64>(sampleTime.QuadPart), threadId, tableIndex,
        static_cast<void*>(resolved.resource.Get()), resolved.begin, resolved.end, static_cast<UINT>(resolved.format),
        title, span.baseAddress, span.nativeBaseOffset, span.token, cpu, origin, staging,
        stagingConfig.Mode(), stagingConfig.binding, stagingConfig.begin, stagingConfig.end, viewBytes, copiedBytes,
        state, copiedBytes ? file : L"none");
}

template <size_t Count>
inline bool ReadUnsignedSettings(const char* name, std::array<UINT64, Count>& values) noexcept
{
    char text[96]{};
    const DWORD length = GetEnvironmentVariableA(name, text, static_cast<DWORD>(sizeof(text)));
    if (!length || length >= sizeof(text)) return false;
    const char* first = text;
    const char* const end = text + length;
    for (size_t field = 0u; field < Count; ++field) {
        const char* const last = std::find(first, end, ',');
        if (last == first || (last == end) != (field + 1u == Count)) return false;
        const bool hex = last - first > 2 && first[0] == '0' && (first[1] == 'x' || first[1] == 'X');
        const auto result = std::from_chars(first + (hex ? 2 : 0), last, values[field], hex ? 16 : 10);
        if (result.ec != std::errc{} || result.ptr != last) return false;
        first = last == end ? end : last + 1u;
    }
    return true;
}

inline const StagingConfig& StagingSettings() noexcept
{
    static const StagingConfig settings = []() noexcept {
        StagingConfig s{};
        if (!Enabled()) return s;
        std::array<UINT64, 3u> native{};
        std::array<UINT64, 2u> title{};
        if (ReadUnsignedSettings("PC_COMPAT_D3D12_TERRAIN_PACK_STAGING_NATIVE", native) &&
            native[0] && native[1] < native[2]) {
            s.binding = native[0];
            s.begin = native[1];
            s.end = native[2];
        } else if (ReadUnsignedSettings("PC_COMPAT_D3D12_TERRAIN_PACK_STAGING_TITLE", title) &&
                   title[0] >= 0x10000ull && title[1] && title[1] <= UINT64_MAX - title[0]) {
            s.begin = title[0];
            s.end = title[0] + title[1];
        }
        if (s.Active()) {
            std::array<UINT64, 1u> value{};
            if (ReadUnsignedSettings("PC_COMPAT_D3D12_TERRAIN_PACK_STAGING_PREROLL", value) && value[0] <= 32u) {
                s.preRoll = static_cast<UINT>(value[0]);
            }
            if (ReadUnsignedSettings("PC_COMPAT_D3D12_TERRAIN_PACK_STAGING_TARGET_MIB", value) &&
                value[0] >= 1u && value[0] <= 128u) {
                s.perTargetBytes = value[0] << 20u;
            }
        }
        return s;
    }();
    return settings;
}

inline UINT StagingTargetMask(UINT scene) noexcept
{
    const auto& settings = StagingSettings();
    if (!scene || !settings.Active() || !ScarlettGbufferCapture::IsEnabled()) return 0u;
    UINT mask = 0u;
    const auto& targets = capture_frames::Targets();
    for (UINT i = 0u; i < targets.size(); ++i) {
        if (targets[i] >= scene && targets[i] - scene <= settings.preRoll) mask |= 1u << i;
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
    UINT64 copyDestinationOffset = 0ull;
    UINT64 copySourceOffset = 0ull;
    UINT64 copyBytes = 0ull;
    UINT64 overlapBytes = 0ull;
    UINT64 sliceOffset = 0ull;
    UINT bytes = 0u;
    UINT copyIndex = 0u;
    UINT sliceIndex = 0u;
    UINT domain = 0u;
    UINT targetMask = 0u;
    HRESULT readStatus = E_PENDING;
    std::vector<std::byte> data;
};

struct StagingBatch {
    UINT scene = 0u;
    UINT64 bytes = 0ull;
    std::vector<StagingCopy> copies;
};

enum class LimitReason : UINT { SubmissionBytes, TargetBytes, TargetSlices, Allocation };

inline void NoteLimit(UINT targetIndex, UINT scene, UINT64 destination, UINT64 offset,
                      UINT64 wanted, UINT64 remaining, LimitReason reason) noexcept
{
    static std::array<std::atomic<UINT>, capture_frames::kMaxTargets> warned{};
    const UINT bit = 1u << static_cast<UINT>(reason);
    if ((warned[targetIndex].fetch_or(bit, std::memory_order_relaxed) & bit) != 0u) return;
    constexpr const char* reasons[]{"submission-byte-cap", "target-byte-cap", "target-slice-cap", "allocation"};
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), capture_frames::Targets()[targetIndex],
        "terrain-pack-staging-limit scene=%u dst=0x%llx offset=0x%llx wanted=%llu remaining=%llu reason=%s",
        scene, destination, offset, wanted, remaining, reasons[static_cast<UINT>(reason)]);
}

inline UINT ReserveStaging(UINT targetMask, UINT scene, UINT64 destination, UINT64 offset, UINT64 bytes) noexcept
{
    // PrepareUpload is serialized by the UMA prologue hub. Reserve bytes and
    // file count together under that lock, before allocating or mapping.
    struct Used { UINT64 bytes = 0ull; UINT slices = 0u; };
    static std::array<Used, capture_frames::kMaxTargets> usage{};
    const UINT64 limit = StagingSettings().perTargetBytes;
    UINT accepted = 0u;
    for (UINT i = 0u; i < usage.size(); ++i) {
        const UINT bit = 1u << i;
        if (!(targetMask & bit)) continue;
        auto& used = usage[i];
        if (bytes > limit - used.bytes) {
            NoteLimit(i, scene, destination, offset, bytes, limit - used.bytes, LimitReason::TargetBytes);
        } else if (used.slices == kStagingSlicesPerTarget) {
            NoteLimit(i, scene, destination, offset, bytes, 0ull, LimitReason::TargetSlices);
        } else {
            used.bytes += bytes;
            ++used.slices;
            accepted |= bit;
        }
    }
    return accepted;
}

inline void CaptureStaging(std::shared_ptr<StagingBatch>& batch, UINT targetMask, UINT scene, UINT copyIndex,
                           ID3D12Resource& destination, UINT64 destinationOffset,
                           ID3D12Resource& source, UINT64 sourceOffset,
                           UINT64 title, UINT64 token, UINT64 bytes, UINT domain) noexcept
{
    if (!targetMask || !token) return;
    const auto& settings = StagingSettings();
    if (settings.binding && token != settings.binding) return;
    const UINT64 start = settings.binding ? destinationOffset : title;
    if ((!settings.binding && !title) || start > UINT64_MAX - bytes) return;
    const UINT64 begin = (std::max)(settings.begin, start);
    const UINT64 end = (std::min)(settings.end, start + bytes);
    if (end <= begin) return;
    const UINT64 native = reinterpret_cast<UINT_PTR>(&destination);
    const UINT64 bias = begin - start;
    const UINT64 requested = end - begin;
    const UINT64 available = kStagingSubmissionBytes - (batch ? batch->bytes : 0ull);
    const UINT64 toCopy = (std::min)(requested, available);
    const auto noteBatchGap = [&](UINT64 copied, LimitReason reason) noexcept {
        for (UINT i = 0u; i < capture_frames::kMaxTargets; ++i) {
            if (targetMask & (1u << i)) {
                NoteLimit(i, scene, native, destinationOffset + bias + copied, requested - copied, 0ull, reason);
            }
        }
    };
    if (toCopy < requested) noteBatchGap(toCopy, LimitReason::SubmissionBytes);
    if (!toCopy) return;

    // Map a matching source at most once even when the overlap is split for
    // publication. No allocation or Map occurs for rejected ranges.
    struct Mapping {
        ID3D12Resource& source;
        void* data = nullptr;
        HRESULT status = E_PENDING;
        bool active = false;
        ~Mapping() {
            if (active) {
                constexpr D3D12_RANGE written{};
                source.Unmap(0u, &written);
            }
        }
    } map{source};
    UINT64 offset = 0ull;
    try {
        for (UINT slice = 0u; offset < toCopy; ++slice) {
            const UINT64 length = (std::min)(toCopy - offset, kStagingSliceBytes);
            const UINT accepted = ReserveStaging(targetMask, scene, native, destinationOffset + bias + offset, length);
            if (accepted) {
                if (!batch) {
                    batch = std::make_shared<StagingBatch>();
                    batch->scene = scene;
                }
                if (map.status == E_PENDING) {
                    const D3D12_RANGE read{static_cast<SIZE_T>(sourceOffset + bias),
                        static_cast<SIZE_T>(sourceOffset + bias + toCopy)};
                    map.status = source.Map(0u, &read, &map.data);
                    map.active = SUCCEEDED(map.status);
                    if (map.active && !map.data) map.status = E_FAIL;
                }
                StagingCopy copy{};
                copy.title = title && title <= UINT64_MAX - (bias + offset) ? title + bias + offset : 0u;
                copy.token = token;
                copy.nativeDestination = native;
                copy.nativeSource = reinterpret_cast<UINT_PTR>(&source);
                copy.destinationOffset = destinationOffset + bias + offset;
                copy.sourceOffset = sourceOffset + bias + offset;
                copy.copyDestinationOffset = destinationOffset;
                copy.copySourceOffset = sourceOffset;
                copy.copyBytes = bytes;
                copy.overlapBytes = requested;
                copy.sliceOffset = offset;
                copy.bytes = static_cast<UINT>(length);
                copy.copyIndex = copyIndex;
                copy.sliceIndex = slice;
                copy.domain = domain;
                copy.targetMask = accepted;
                copy.readStatus = map.status;
                if (SUCCEEDED(copy.readStatus)) {
                    const auto* first = static_cast<const std::byte*>(map.data) + copy.sourceOffset;
                    copy.data.assign(first, first + copy.bytes);
                }
                batch->copies.push_back(std::move(copy));
                batch->bytes += length;
            }
            offset += length;
        }
    } catch (...) {
        // Diagnostic allocation pressure cannot change the native upload.
        noteBatchGap(offset, LimitReason::Allocation);
    }
}

inline void PublishStaging(const StagingBatch& batch, ID3D12GraphicsCommandList* list,
                           ID3D12CommandQueue* queue, ID3D12Fence* fence,
                           UINT64 value, UINT64 frameToken) noexcept
{
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    const auto& targets = capture_frames::Targets();
    for (const auto& copy : batch.copies) {
        wchar_t file[174]{};
        SavedBytes saved{};
        // One immutable file serves every target interested in this slice.
        if (SUCCEEDED(copy.readStatus) && swprintf_s(file,
                L"pack_staging_t%llu_f%016llx_v%llu_c%u_s%u.bin", frameToken,
                static_cast<UINT64>(reinterpret_cast<UINT_PTR>(fence)), value, copy.copyIndex, copy.sliceIndex) > 0) {
            saved = SaveBytes(file, copy.data);
        }
        const char* state = saved.closed && saved.written == copy.bytes ? "saved" :
            saved.written ? "short-write" : "unavailable";
        for (UINT i = 0u; i < targets.size(); ++i) {
            if (!(copy.targetMask & (1u << i))) continue;
            const UINT target = targets[i];
            present_capture_detail::WriteCaptureEvent(directory, target,
                "terrain-pack-staging list=%p scene=%u queue=%p fence-object=%p fence=%llu token=%llu copy-index=%u slice=%u "
                "dst=0x%llx dst-offset=0x%llx src=0x%llx src-offset=0x%llx title=0x%llx binding=0x%llx domain=%u "
                "copy-dst-offset=0x%llx copy-src-offset=0x%llx copy-bytes=%llu overlap-bytes=%llu slice-offset=%llu "
                "bytes=%u written-bytes=%zu source-stage=submitted-upload-slice state=%s map-hr=0x%08lx file=%ls",
                static_cast<void*>(list), batch.scene, static_cast<void*>(queue), static_cast<void*>(fence),
                value, frameToken, copy.copyIndex, copy.sliceIndex, copy.nativeDestination, copy.destinationOffset,
                copy.nativeSource, copy.sourceOffset, copy.title, copy.token, copy.domain,
                copy.copyDestinationOffset, copy.copySourceOffset, copy.copyBytes, copy.overlapBytes, copy.sliceOffset,
                copy.bytes, saved.written, state, static_cast<unsigned long>(copy.readStatus), saved.written ? file : L"none");
        }
    }
}

} // namespace pc_compat::terrain_pack_source_capture
