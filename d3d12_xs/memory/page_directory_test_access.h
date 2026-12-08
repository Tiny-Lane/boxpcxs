#pragma once

#include "scarlett_translated_page_directory.h"

namespace pc_compat {

// Test-only accessors for internal page-directory state that should not be
// exposed on the public production API of ScarlettTranslatedPageDirectory.
struct PageDirectoryTestAccess {
    [[nodiscard]] static Microsoft::WRL::ComPtr<ID3D12Resource> ArenaResource(
        const ScarlettTranslatedPageDirectory& directory,
        uint64_t pageIndex) noexcept
    {
        return directory.QueryArenaResource(pageIndex);
    }
};

} // namespace pc_compat
