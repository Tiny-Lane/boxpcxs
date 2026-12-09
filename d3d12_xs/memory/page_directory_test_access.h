#pragma once

#include "scarlett_page_directory_internal.h"

namespace pc_compat {

// Precise test-only access to the actual page-directory state and algorithms.
// Production uses PrepareForDispatch / PrepareSubmissionUpload.
struct PageDirectoryTestAccess {
    // Eager (non-lazy) initialization for tests that map or register pages
    // directly without a slot-memory consumer materializing the directory.
    [[nodiscard]] static HRESULT Initialize(ScarlettTranslatedPageDirectory& directory,
        ID3D12Device* device,
        std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
        std::shared_ptr<ScarlettAddressRangeTable> addressRanges = {},
        ScarlettWriteWatchJournal* writeWatchJournal = nullptr,
        const ScarlettTranslatedPageDirectory::Config& config = {}) noexcept
    {
        return directory.InstallConfig(device, std::move(resourceRegistry),
            std::move(addressRanges), writeWatchJournal, config, /*lazy=*/false);
    }

    [[nodiscard]] static bool LookupPageEntry(const ScarlettTranslatedPageDirectory& directory,
        uint64_t pageIndex, translated_shader_cache::PageDirectoryEntry& outEntry) noexcept
    {
        outEntry = {};
        if (!directory.impl_ || pageIndex >= ScarlettTranslatedPageDirectory::kDirectoryPages) {
            return false;
        }
        auto& m = *directory.impl_;
        std::lock_guard<std::mutex> lock(m.mutex);
        if (!m.initialized || !m.directoryShadow) {
            return false;
        }
        outEntry = m.directoryShadow[pageIndex];
        return translated_shader_cache::DecodePageDirectoryCopyIndex(outEntry.copyIndexAndFlags) != 0u;
    }

    [[nodiscard]] static Microsoft::WRL::ComPtr<ID3D12Resource> ArenaResource(
        const ScarlettTranslatedPageDirectory& directory, uint64_t pageIndex) noexcept
    {
        if (!directory.impl_) {
            return {};
        }
        auto& m = *directory.impl_;
        std::lock_guard<std::mutex> lock(m.mutex);
        const auto it = m.heldArenaPages.find(pageIndex);
        if (it == m.heldArenaPages.end()) {
            return {};
        }
        return m.arenas[it->second.arenaIndex].gpuBuffer;
    }

    [[nodiscard]] static bool MapPage(ScarlettTranslatedPageDirectory& directory, uint64_t pageIndex,
        bool allowArenaFallback = true) noexcept
    try
    {
        if (!directory.impl_) {
            return false;
        }
        auto& m = *directory.impl_;
        std::unique_lock<std::mutex> lock(m.mutex);
        return m.MapPageWithLock(lock, pageIndex, allowArenaFallback);
    }
    catch (...) {
        return false;
    }

    [[nodiscard]] static bool UnmapArenaPage(
        ScarlettTranslatedPageDirectory& directory, uint64_t pageIndex) noexcept
    try
    {
        if (!directory.impl_) {
            return false;
        }
        auto& m = *directory.impl_;
        std::lock_guard<std::mutex> lock(m.mutex);
        if (!m.initialized || pageIndex >= ScarlettTranslatedPageDirectory::kClampSentinelPage) {
            return false;
        }
        return m.ReclaimArenaPageLocked(pageIndex);
    }
    catch (...) {
        return false;
    }

    static uint32_t RefreshArenaPages(ScarlettTranslatedPageDirectory& directory, uint64_t firstPage,
        uint64_t endPageExclusive, uint64_t frameIndex) noexcept
    try
    {
        if (!directory.impl_ || firstPage >= endPageExclusive) {
            return 0u;
        }
        auto& m = *directory.impl_;
        std::unique_lock<std::mutex> lock(m.mutex);
        if (!m.initialized || m.shuttingDown) {
            return 0u;
        }
        const uint64_t clampedEnd = (std::min)(
            endPageExclusive, uint64_t{ScarlettTranslatedPageDirectory::kClampSentinelPage});
        if (firstPage >= clampedEnd) {
            return 0u;
        }
        std::vector<uint64_t> pages;
        pages.reserve(static_cast<size_t>((std::min)(clampedEnd - firstPage, uint64_t{256ull})));
        for (uint64_t page = firstPage; page < clampedEnd; ++page) {
            if (m.heldArenaPages.find(page) != m.heldArenaPages.end()) {
                pages.push_back(page);
            }
        }
        return m.RefreshArenaPagesBatch(lock, pages, frameIndex, false);
    }
    catch (...) {
        return 0u;
    }
};

} // namespace pc_compat
