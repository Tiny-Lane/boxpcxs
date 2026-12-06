#pragma once

#include "../scarlett_resource_registry.h"
#include "scarlett_mapped_identity.h"

namespace pc_compat {

struct WritableBufferTileLayout;

struct WritableBufferFamilyMember {
    ScarlettResourceAddressRegistry::SpanMetadata binding;
    UINT64 nativeOrigin;
};

struct WritableBufferFamilySpan {
    UINT64 titleVa;
    UINT64 nativeOffset;
    UINT64 bytes;
};

struct WritableBufferFamilyPlan {
    std::vector<WritableBufferFamilyMember> members;
    // Offsets address canonical storage, including when several native
    // virtual windows map to the same tile. Snapshot each byte at most once.
    std::vector<WritableBufferFamilySpan> cpuSpans;
    std::shared_ptr<const WritableBufferTileLayout> tiles;
    UINT64 storageBytes = 0ull;
    mapped_identity::PhysicalLayoutLease physicalLayout;
    UINT64 registryEpoch = 0ull;
    UINT64 mappingGeneration = 0ull;
    UINT64 nativeBytes = 0ull;
};

// Finds the connected family of a registered buffer, including deferred and
// materialized peers. S_FALSE denotes no registered sibling. The output only
// changes on S_OK. Revalidate registry identity before publishing a backing.
HRESULT PlanWritableBufferFamily(const ScarlettResourceAddressRegistry& registry,
    UINT64 seedToken, WritableBufferFamilyPlan& out) noexcept;

} // namespace pc_compat
