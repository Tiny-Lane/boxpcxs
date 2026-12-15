#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdio>
#include <vector>

namespace pc_compat::test_fixtures {

// getUpload uses the resolver's production path with physical-key lookup disabled.
template <typename GetUpload>
bool CheckUmaVaUploadCoherency(GetUpload&& getUpload)
{
    using Microsoft::WRL::ComPtr;
    constexpr std::size_t kBytes = 1024u * 1024u;
    // Outside the old head/middle/tail checks and between the first two stripes.
    constexpr std::size_t kEditOffset = 16u * 1024u;
    constexpr auto kBefore = std::byte{0x3A};
    constexpr auto kAfter = std::byte{0xB4};
    std::vector<std::byte> source(kBytes, kBefore);
    const auto readMatches = [](ID3D12Resource* resource, std::byte expected) {
        const D3D12_RANGE read{kEditOffset, kEditOffset + 1u};
        void* mapped = nullptr;
        if (!resource || FAILED(resource->Map(0u, &read, &mapped))) return false;
        const bool matches = mapped && static_cast<const std::byte*>(mapped)[kEditOffset] == expected;
        const D3D12_RANGE noWrite{0u, 0u};
        resource->Unmap(0u, &noWrite);
        return matches;
    };
    const auto fail = [](const char* reason) {
        std::fprintf(stderr, "UMA VA upload coherence: %s\n", reason);
        return false;
    };

    ComPtr<ID3D12Resource> first, hit, refreshed;
    if (FAILED(getUpload(source.data(), source.size(), first)) || !readMatches(first.Get(), kBefore)) {
        return fail("initial upload did not contain the source byte");
    }
    if (FAILED(getUpload(source.data(), source.size(), hit)) || hit.Get() != first.Get()) {
        return fail("unchanged source missed the upload cache");
    }

    source[kEditOffset] = kAfter;
    if (FAILED(getUpload(source.data(), source.size(), refreshed)) || refreshed.Get() == first.Get() ||
        !readMatches(refreshed.Get(), kAfter) || !readMatches(first.Get(), kBefore)) {
        return fail("interior edit did not replace the snapshot or changed the prior one");
    }
    if (FAILED(getUpload(source.data(), source.size(), hit)) || hit.Get() != refreshed.Get()) {
        return fail("unchanged replacement missed the upload cache");
    }
    return true;
}

} // namespace pc_compat::test_fixtures
