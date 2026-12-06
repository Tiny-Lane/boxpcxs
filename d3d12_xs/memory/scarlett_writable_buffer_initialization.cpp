#include "scarlett_writable_buffer_initialization.h"
#include "scarlett_writable_buffer_family.h"
#include "../uma_upload/uma_upload_recorder.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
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

bool IsDeferredBufferMember(const WritableBufferFamilyMember& member, UINT64 nativeBytes) noexcept
{
    const auto& binding = member.binding;
    const auto& desc = binding.desc;
    const UINT64 logicalBytes = binding.scarlettDesc.Width;
    return binding.token != 0ull && binding.hasProxy && !binding.hasNative && !binding.isProjectedBuffer &&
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
            return !IsDeferredBufferMember(member, plan.nativeBytes);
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
    auto desc = compatibleDesc;
    desc.Width = plan.nativeBytes;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                   D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
    hr = device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                       nullptr, IID_PPV_ARGS(candidate.GetAddressOf()));
    if (FAILED(hr) || !candidate) return FAILED(hr) ? hr : E_UNEXPECTED;

    hr = synchronousUploader.UploadBufferNow(*candidate.Get(), bytes.get(), plan.nativeBytes, 0ull,
                                            D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/false);
    if (hr != S_OK) return FAILED(hr) ? hr : E_UNEXPECTED;
    out = std::move(candidate);
    return S_OK;
}

} // namespace pc_compat
