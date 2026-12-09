#pragma once

#include "scarlett_writable_buffer_family.h"
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace pc_compat {

inline bool IsGpuOnlyNonLocalBufferHeap(const D3D12_HEAP_PROPERTIES& heap) noexcept
{
    return heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
        heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 &&
        heap.CreationNodeMask == 1u && heap.VisibleNodeMask == 1u;
}

class ScarlettResource;
class ScarlettCommandSubmission;

// One coordinator per device registry. The materialization callback enters
// before taking any per-proxy lock.
class ColdWritableBufferFamilies final {
public:
    using PrepareBackingFn = HRESULT (*)(void* context, ID3D12Resource& backing) noexcept;

    ColdWritableBufferFamilies(ID3D12Device& device,
        std::shared_ptr<ScarlettResourceAddressRegistry> registry) noexcept;
    ~ColdWritableBufferFamilies();

    HRESULT Materialize(ScarlettResource& seed, PrepareBackingFn prepareBacking = nullptr,
        void* context = nullptr) noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    const std::shared_ptr<ScarlettResourceAddressRegistry> registry_;
    std::mutex mutex_;
    std::unique_ptr<ScarlettCommandSubmission> copyQueue_;
};

// The native backing owns the mapping lease. Callers collecting a list's
// dependencies retain the lease independently through native submission.
mapped_identity::PhysicalLayoutLease GetWritableBufferBackingLayout(ID3D12Resource& backing) noexcept;
// Returns the lease for this exact logical registration, including late joins.
// The optional flag distinguishes an ordinary buffer from a leased backing
// whose current registration did not match.
mapped_identity::PhysicalLayoutLease GetWritableBufferRegistrationLayout(
    const ScarlettResourceAddressRegistry::ResolvedEntry& binding,
    bool* hasBackingLayout = nullptr) noexcept;
bool HasWritableBufferBackingLayouts() noexcept;
bool HasJoinedWritableBufferLayouts() noexcept;
// The caller retains these native objects for the recorded batch. Collect
// leases by object identity so a new registration cannot retarget the batch.
void AppendWritableBufferBackingLayouts(std::span<IUnknown* const> retainedObjects,
    std::vector<mapped_identity::PhysicalLayoutLease>& layouts, bool joinedOnly = false);

enum class ReadbackRejectKind : uint8_t {
    None = 0u,
    Token = 1u,
    Native = 2u,
    Va = 3u,
    Pfn = 4u,
    MappingGen = 5u,
    Protect = 6u,
};

struct ReadbackPublicationTargetSnapshot {
    ID3D12Resource* titleBuffer = nullptr;
    ID3D12Resource* expectedNative = nullptr;
    UINT64 expectedToken = 0ull;
    const void* expectedTitleBacking = nullptr;
    UINT64 capturedMappingGen = 0ull;
    UINT64 capturedPfn = 0ull;
    UINT64 capturedResolvedCpu = 0ull;
    UINT64 destinationOffset = 0ull;
    UINT64 spanBytes = 0ull;
    DWORD capturedUmaRangeState = 0u;
    bool hasCapturedPfn = false;
    bool capturedPrivateNonMapped = false;
    bool hasLeasedPhysicalLayout = false;
    // Differential readbacks (compareBeforeOffset != UINT64_MAX) span untouched
    // neighbor pages that may legitimately be PAGE_READONLY; defer per-page
    // writability checks to PlacedBufferReadback::Publish() on changed bytes.
    bool deferReadOnlyCheckToPublish = false;
};

struct ReadbackPublicationValidationResult {
    bool valid = false;
    ReadbackRejectKind rejectKind = ReadbackRejectKind::None;
    const char* rejectReason = nullptr;
    UINT64 observedToken = 0ull;
    UINT64 observedMappingGen = 0ull;
    UINT64 observedPfn = 0ull;
    bool roGuardReconciled = false;
};

// Captures live proxy token, XMem mapping generation, and target VA/PFN
// identity at submission time so GPU completion can validate before writeback.
void CaptureReadbackPublicationIdentity(ReadbackPublicationTargetSnapshot& snapshot) noexcept;

// Verifies alive proxy state, binding token, target VA/PFN mapping, generation,
// and CPU protection immediately before writing GPU readback bytes into title RAM.
ReadbackPublicationValidationResult ValidateReadbackPublicationTarget(
    const ReadbackPublicationTargetSnapshot& snapshot) noexcept;

} // namespace pc_compat
