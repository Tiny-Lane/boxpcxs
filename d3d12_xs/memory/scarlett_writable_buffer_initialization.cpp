#include "scarlett_writable_buffer_initialization.h"
#include "../scarlett_command_submission.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../uma_upload/uma_upload_recorder.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>

namespace pc_compat {
namespace {

bool IsStandardBufferDesc(const D3D12_RESOURCE_DESC& desc) noexcept
{
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width != 0ull &&
           (desc.Alignment == 0ull || desc.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) &&
           desc.Height == 1u && desc.DepthOrArraySize == 1u && desc.MipLevels == 1u &&
           desc.Format == DXGI_FORMAT_UNKNOWN && desc.SampleDesc.Count == 1u &&
           desc.SampleDesc.Quality == 0u && desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
}

bool IsBufferMember(const WritableBufferFamilyMember& member, UINT64 nativeBytes) noexcept
{
    const auto& binding = member.binding;
    const auto& desc = binding.desc;
    const UINT64 logicalBytes = binding.scarlettDesc.Width;
    return binding.token != 0ull && binding.hasProxy &&
           IsStandardBufferDesc(desc) &&
           (desc.Flags == D3D12_RESOURCE_FLAG_NONE || desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
           binding.scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           binding.baseAddress >= 0x10000ull && binding.baseAddress <= UINTPTR_MAX &&
           logicalBytes != 0ull && logicalBytes <= UINTPTR_MAX - binding.baseAddress &&
           logicalBytes <= binding.backingBytes && logicalBytes <= desc.Width &&
           member.nativeOrigin < nativeBytes && logicalBytes <= nativeBytes - member.nativeOrigin;
}

bool IsMemberSlice(const WritableBufferFamilySpan& span, const WritableBufferFamilyMember& member) noexcept
{
    if (span.titleVa < member.binding.baseAddress || span.nativeOffset < member.nativeOrigin) return false;
    const UINT64 titleOffset = span.titleVa - member.binding.baseAddress;
    const UINT64 logicalBytes = member.binding.scarlettDesc.Width;
    return titleOffset == span.nativeOffset - member.nativeOrigin && titleOffset < logicalBytes &&
           span.bytes <= logicalBytes - titleOffset;
}

bool HasCompleteCpuCoverage(const WritableBufferFamilyPlan& plan) noexcept
{
    UINT64 cursor = 0ull;
    for (const auto& span : plan.cpuSpans) {
        if (span.nativeOffset != cursor || !span.bytes || span.bytes > plan.nativeBytes - cursor ||
            std::none_of(plan.members.begin(), plan.members.end(), [&](const WritableBufferFamilyMember& member) {
                return IsMemberSlice(span, member);
            })) return false;
        cursor += span.bytes;
    }
    return cursor == plan.nativeBytes;
}

struct CpuSnapshot {
    std::span<const WritableBufferFamilySpan> spans;
    std::byte* bytes;
};

HRESULT WINAPI CopyCpuSnapshot(void* context) noexcept
{
    const auto& snapshot = *static_cast<const CpuSnapshot*>(context);
    for (const auto& span : snapshot.spans) {
        const auto* source = reinterpret_cast<const void*>(static_cast<UINT_PTR>(span.titleVa));
        // The lease already resolved the direct views. Avoid the UMA copy
        // wrapper here because it can query XMem while its locks are held.
        if (!uma_upload_detail::CopyUmaBytesGuarded(source, snapshot.bytes + static_cast<size_t>(span.nativeOffset),
                                                   static_cast<SIZE_T>(span.bytes))) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
    }
    return S_OK;
}

HRESULT AllocateWritableBacking(ID3D12Device& device, D3D12_RESOURCE_DESC desc, UINT64 bytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    desc.Width = bytes;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                   D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const HRESULT hr = device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.GetAddressOf()));
    return SUCCEEDED(hr) && !out ? E_UNEXPECTED : hr;
}

struct MigrationCopy {
    ID3D12Resource* source;
    UINT64 sourceOffset;
    UINT64 destinationOffset;
    UINT64 bytes;
};

HRESULT AppendOwnedCopies(const WritableBufferFamilyMember& member,
    const ScarlettResourceAddressRegistry::ResolvedEntry& source,
    const WritableBufferMigrationReservation& reservation,
    std::vector<MigrationCopy>& copies)
{
    const UINT64 logicalBytes = member.binding.scarlettDesc.Width;
    auto* native = source.native.Get();
    if (!native || !source.proxy || source.baseAddress != member.binding.baseAddress ||
        source.backingBytes != member.binding.backingBytes || source.nativeBaseOffset != member.binding.nativeBaseOffset ||
        source.isProjectedBuffer != member.binding.isProjectedBuffer ||
        reinterpret_cast<UINT_PTR>(native) != member.binding.nativeIdentity)
        return HRESULT_FROM_WIN32(ERROR_RETRY);

    D3D12_HEAP_PROPERTIES heap{};
    const auto desc = native->GetDesc();
    if (!IsStandardBufferDesc(desc) || source.nativeBaseOffset > desc.Width ||
        logicalBytes > desc.Width - source.nativeBaseOffset ||
        FAILED(native->GetHeapProperties(&heap, nullptr)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT)
        return DXGI_ERROR_UNSUPPORTED;

    if (GpuWrittenResourceTracker::Instance().HasUnprovenMigrationOwnership(native))
        return DXGI_ERROR_UNSUPPORTED;
    std::vector<WritableBufferRange> owned;
    const HRESULT hr = reservation.GetAdmittedWrites(*native, owned);
    if (FAILED(hr)) return hr;
    const UINT64 end = source.nativeBaseOffset + logicalBytes;
    for (const auto& range : owned) {
        const UINT64 first = (std::max)(range.begin, source.nativeBaseOffset);
        const UINT64 last = (std::min)(range.end, end);
        if (first < last) copies.push_back({native, first,
            member.nativeOrigin + (first - source.nativeBaseOffset), last - first});
    }
    return S_OK;
}

HRESULT MergeOwnedCopies(std::vector<MigrationCopy>& copies) noexcept
{
    std::sort(copies.begin(), copies.end(), [](const auto& a, const auto& b) {
        return a.destinationOffset < b.destinationOffset;
    });
    size_t count = 0u;
    for (const auto copy : copies) {
        if (count) {
            auto& prev = copies[count - 1u];
            const UINT64 delta = copy.destinationOffset - prev.destinationOffset;
            if (delta <= prev.bytes && copy.source == prev.source &&
                copy.sourceOffset == prev.sourceOffset + delta) {
                prev.bytes = (std::max)(prev.bytes, delta + copy.bytes);
                continue;
            }
            // Different GPU copies can disagree on the same physical byte.
            if (delta < prev.bytes) return DXGI_ERROR_UNSUPPORTED;
        }
        copies[count++] = copy;
    }
    copies.resize(count);
    return S_OK;
}

UINT64 PackCpuGaps(std::span<const WritableBufferFamilySpan> spans, std::span<const MigrationCopy> gpuCopies,
    std::vector<WritableBufferFamilySpan>& snapshot, std::vector<MigrationCopy>& cpuCopies)
{
    UINT64 stagingBytes = 0ull;
    size_t gpuIndex = 0u;
    for (auto span : spans) {
        const UINT64 end = span.nativeOffset + span.bytes;
        UINT64 cursor = span.nativeOffset;
        while (cursor < end) {
            while (gpuIndex < gpuCopies.size() &&
                   gpuCopies[gpuIndex].destinationOffset + gpuCopies[gpuIndex].bytes <= cursor) ++gpuIndex;
            const UINT64 gpuBegin = gpuIndex < gpuCopies.size() ? gpuCopies[gpuIndex].destinationOffset : end;
            if (cursor < gpuBegin) {
                const UINT64 cpuEnd = (std::min)(end, gpuBegin);
                const UINT64 bytes = cpuEnd - cursor;
                snapshot.push_back({span.titleVa + (cursor - span.nativeOffset), stagingBytes, bytes});
                cpuCopies.push_back({nullptr, stagingBytes, cursor, bytes});
                stagingBytes += bytes;
                cursor = cpuEnd;
            } else {
                cursor = (std::min)(end, gpuBegin + gpuCopies[gpuIndex].bytes);
            }
        }
    }
    return stagingBytes;
}

HRESULT CreateCpuUpload(ID3D12Device& device, UINT64 bytes, std::span<const WritableBufferFamilySpan> spans,
    std::span<const XMemCompatPhysicalLayoutLease* const> layouts, Microsoft::WRL::ComPtr<ID3D12Resource>& out)
{
    if (!bytes) return S_OK;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                   D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(out.GetAddressOf()));
    if (FAILED(hr)) return hr;
    constexpr D3D12_RANGE noCpuRead{};
    void* mapped = nullptr;
    hr = out->Map(0u, &noCpuRead, &mapped);
    if (FAILED(hr)) return hr;
    CpuSnapshot snapshot{spans, static_cast<std::byte*>(mapped)};
    hr = mapped ? mapped_identity::WithPhysicalLayoutLeases(layouts, &CopyCpuSnapshot, &snapshot) : E_UNEXPECTED;
    const D3D12_RANGE written{0u, SUCCEEDED(hr) ? static_cast<SIZE_T>(bytes) : 0u};
    out->Unmap(0u, &written);
    return hr;
}

HRESULT WaitForCompletedSourceUses(std::span<const WritableBufferFencePoint> uses, DWORD budgetMs) noexcept
{
    const UINT64 deadline = GetTickCount64() + budgetMs;
    for (;;) {
        bool pending = false;
        for (const auto& use : uses) {
            const UINT64 completed = use.fence->GetCompletedValue();
            if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
            if (completed < use.value) {
                if (use.publicationStatus) {
                    const HRESULT hr = use.publicationStatus->load(std::memory_order_acquire);
                    if (FAILED(hr)) return hr;
                }
                pending = true;
            }
        }
        if (!pending) return S_OK;
        if (GetTickCount64() >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(1u);
    }
}

} // namespace

HRESULT InitializeWritableBufferFamily(ID3D12Device& device,
    ScarlettUmaUploader& synchronousUploader, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    if (plan.members.size() < 2u || !plan.physicalLayout || !plan.nativeBytes ||
        uma_upload::IsAsyncImmediateUploader(&synchronousUploader)) {
        return E_INVALIDARG;
    }
    if (plan.nativeBytes > ScarlettUmaUploader::kMaxSingleUploadBytes ||
        !IsStandardBufferDesc(compatibleDesc) || compatibleDesc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ||
        std::any_of(plan.members.begin(), plan.members.end(), [&](const WritableBufferFamilyMember& member) {
            return !IsBufferMember(member, plan.nativeBytes) || member.binding.hasNative || member.binding.isProjectedBuffer;
        })) return DXGI_ERROR_UNSUPPORTED;
    if (!HasCompleteCpuCoverage(plan)) return E_INVALIDARG;

    const size_t size = static_cast<size_t>(plan.nativeBytes);
    std::unique_ptr<std::byte[]> bytes(new (std::nothrow) std::byte[size]);
    if (!bytes) return E_OUTOFMEMORY;
    CpuSnapshot snapshot{plan.cpuSpans, bytes.get()};
    const XMemCompatPhysicalLayoutLease* const lease = plan.physicalLayout.get();
    HRESULT hr = mapped_identity::WithPhysicalLayoutLeases({&lease, 1u}, &CopyCpuSnapshot, &snapshot);
    if (hr != S_OK) return FAILED(hr) ? hr : E_UNEXPECTED;

    // Allocate and finish the one-time upload after releasing the XMem locks.
    Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
    hr = AllocateWritableBacking(device, compatibleDesc, plan.nativeBytes, candidate);
    if (FAILED(hr)) return hr;

    hr = synchronousUploader.UploadBufferNow(*candidate.Get(), bytes.get(), plan.nativeBytes, 0ull,
                                            D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/false);
    if (hr != S_OK) return FAILED(hr) ? hr : E_UNEXPECTED;
    out = std::move(candidate);
    return S_OK;
}

HRESULT PrepareWritableBufferReplacement(ID3D12Device& device,
    ScarlettCommandSubmission& copyQueue, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, std::span<const WritableBufferMigrationSource> sources,
    const WritableBufferMigrationReservation& reservation, Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    DWORD waitBudgetMs) noexcept
try
{
    const auto sourceCount = std::count_if(plan.members.begin(), plan.members.end(),
        [](const auto& member) { return member.binding.hasNative; });
    if (plan.members.size() < 2u || !plan.physicalLayout || sources.empty() ||
        static_cast<size_t>(sourceCount) != sources.size()) return E_INVALIDARG;
    if (!IsStandardBufferDesc(compatibleDesc) ||
        compatibleDesc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ||
        plan.nativeBytes > ScarlettUmaUploader::kMaxSingleUploadBytes ||
        std::any_of(plan.members.begin(), plan.members.end(), [&](const auto& member) {
            return !IsBufferMember(member, plan.nativeBytes);
        })) return DXGI_ERROR_UNSUPPORTED;
    if (!HasCompleteCpuCoverage(plan)) return E_INVALIDARG;
    HRESULT hr = copyQueue.WithActiveQueue([](ID3D12CommandQueue* queue) noexcept {
        return queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COPY ? S_OK : E_INVALIDARG;
    });
    if (FAILED(hr)) return hr;

    // A producer can be waiting on later title work. Keep the copy queue free
    // of that dependency so an aborted reservation can safely resume access.
    const auto priorUses = reservation.LastUses();
    hr = WaitForCompletedSourceUses(priorUses, waitBudgetMs);
    if (FAILED(hr)) return hr;

    auto& tracker = GpuWrittenResourceTracker::Instance();
    std::vector<MigrationCopy> gpuCopies;
    std::vector<UINT64> writeEpochs;
    std::vector<mapped_identity::PhysicalLayoutLease> leases{plan.physicalLayout};
    std::vector<IUnknown*> keepAlive;
    for (const auto& member : plan.members) {
        if (!member.binding.hasNative) continue;
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& candidate) {
            return candidate.binding.token == member.binding.token;
        });
        if (source == sources.end() || !source->originalLayout) return E_INVALIDARG;
        leases.push_back(source->originalLayout);
        auto* native = source->binding.native.Get();
        if (!native || !reservation.Covers(*native)) return E_INVALIDARG;
        keepAlive.push_back(native);
        writeEpochs.push_back(tracker.ShardWriteEpoch(native));
        hr = AppendOwnedCopies(member, source->binding, reservation, gpuCopies);
        if (FAILED(hr)) return hr;
    }
    hr = MergeOwnedCopies(gpuCopies);
    if (FAILED(hr)) return hr;
    if (!gpuCopies.empty() && priorUses.empty()) return E_INVALIDARG;

    std::vector<const XMemCompatPhysicalLayoutLease*> layouts;
    for (const auto& lease : leases) layouts.push_back(lease.get());
    std::vector<WritableBufferFamilySpan> snapshot;
    std::vector<MigrationCopy> cpuCopies;
    const UINT64 stagingBytes = PackCpuGaps(plan.cpuSpans, gpuCopies, snapshot, cpuCopies);
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    hr = CreateCpuUpload(device, stagingBytes, snapshot, layouts, staging);
    if (FAILED(hr)) return hr;

    Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
    hr = AllocateWritableBacking(device, compatibleDesc, plan.nativeBytes, candidate);
    if (FAILED(hr)) return hr;
    hr = TrackWritableBufferUses(*candidate.Get());
    if (FAILED(hr)) return hr;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    hr = device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(allocator.GetAddressOf()));
    if (FAILED(hr)) return hr;
    hr = device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr,
        IID_PPV_ARGS(list.GetAddressOf()));
    if (FAILED(hr)) return hr;

    // Buffers in COMMON promote for each copy and decay when the batch completes.
    for (const auto& copy : cpuCopies) list->CopyBufferRegion(candidate.Get(), copy.destinationOffset,
        staging.Get(), copy.sourceOffset, copy.bytes);
    std::vector<WritableBufferOwnershipChange> inheritedWrites;
    inheritedWrites.reserve(gpuCopies.size());
    for (const auto& copy : gpuCopies) {
        list->CopyBufferRegion(candidate.Get(), copy.destinationOffset, copy.source, copy.sourceOffset, copy.bytes);
        inheritedWrites.push_back({candidate.Get(), {copy.destinationOffset, copy.destinationOffset + copy.bytes},
            WritableBufferOwner::Gpu});
    }
    hr = list->Close();
    if (FAILED(hr)) return hr;

    const auto ownersUnchanged = [&] {
        for (size_t i = 0u; i < writeEpochs.size(); ++i) {
            auto* const native = static_cast<ID3D12Resource*>(keepAlive[i]);
            if (tracker.ShardWriteEpoch(native) != writeEpochs[i] ||
                tracker.HasUnprovenMigrationOwnership(native)) return false;
        }
        return true;
    };
    if (!ownersUnchanged()) return HRESULT_FROM_WIN32(ERROR_RETRY);
    keepAlive.push_back(allocator.Get());
    keepAlive.push_back(candidate.Get());
    if (staging) keepAlive.push_back(staging.Get());
    ID3D12CommandList* const nativeList = list.Get();
    UINT64 completion = 0ull;
    SubmissionLayoutAdmission admission{};
    admission.migration = &reservation;
    admission.writableBufferOwnership = inheritedWrites;
    hr = copyQueue.Execute(1u, &nativeList, &completion, keepAlive, /*listDevicesPrevalidated=*/false,
        /*keepAliveAlreadyDeduplicated=*/false, nullptr, nullptr, 0u, {}, leases, admission);
    if (FAILED(hr)) return hr;
    hr = copyQueue.Wait(completion);
    if (FAILED(hr)) return hr;
    if (!ownersUnchanged()) return HRESULT_FROM_WIN32(ERROR_RETRY);
    hr = mapped_identity::WithPhysicalLayoutLeases(layouts, [](void*) noexcept -> HRESULT { return S_OK; }, nullptr);
    if (FAILED(hr)) return hr;
    // Future command lists must also keep CPU refreshes off these GPU bytes.
    for (const auto& write : inheritedWrites) {
        tracker.MarkRecordedWrite(candidate.Get(), write.range.begin, write.range.end);
        if (!tracker.IsRangeWritten(candidate.Get(), write.range.begin, write.range.end - write.range.begin)) {
            return E_OUTOFMEMORY;
        }
    }
    out = std::move(candidate);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

} // namespace pc_compat
