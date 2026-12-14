#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include "runtime_context.h"

namespace pc_compat::iat_patch {

struct SlotRecord {
    void** slot = nullptr;
    void* original = nullptr;
    void* replacement = nullptr;
};

template <std::size_t Capacity = 64>
class PatchTable {
public:
    bool PatchSlot(void** slot, void* replacement, void** outOriginal) noexcept
    {
        if (!slot || !replacement || count_ >= Capacity) {
            return false;
        }
        void* current = *slot;
        if (!current || current == replacement) {
            return false;
        }
        DWORD oldProtect = 0;
        if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect) == 0) {
            return false;
        }
        if (outOriginal && *outOriginal == nullptr) {
            *outOriginal = current;
        }
        *slot = replacement;
        DWORD ignored = 0;
        (void)VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
        records_[count_++] = SlotRecord{slot, current, replacement};
        return true;
    }

    void RestoreAll() noexcept
    {
        while (count_ > 0) {
            const SlotRecord& rec = records_[--count_];
            if (!rec.slot || !rec.original) {
                continue;
            }
            DWORD oldProtect = 0;
            if (VirtualProtect(rec.slot, sizeof(void*), PAGE_READWRITE, &oldProtect) != 0) {
                if (*rec.slot == rec.replacement) {
                    *rec.slot = rec.original;
                }
                DWORD ignored = 0;
                (void)VirtualProtect(rec.slot, sizeof(void*), oldProtect, &ignored);
            }
        }
    }

    [[nodiscard]] bool Empty() const noexcept
    {
        return count_ == 0;
    }

    [[nodiscard]] std::size_t Count() const noexcept
    {
        return count_;
    }

private:
    SlotRecord records_[Capacity]{};
    std::size_t count_ = 0;
};

template <class DllFilter, class ImportVisitor>
inline HRESULT WalkModuleImports(HMODULE mod, DllFilter&& matchDll, ImportVisitor&& onImport) noexcept
{
    const auto image = runtime_context::QueryImageRange(mod);
    if (!image) return E_INVALIDARG;
    auto* base = reinterpret_cast<std::uint8_t*>(image.base);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return S_OK;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress && !dir.Size) return S_OK;

    const auto fits = [&](uint64_t rva, size_t bytes) noexcept {
        return rva <= image.size && bytes <= image.size - static_cast<size_t>(rva);
    };
    const auto stringAt = [&](uint64_t rva) noexcept -> const char* {
        if (!fits(rva, 1)) return nullptr;
        const auto* str = reinterpret_cast<const char*>(base + rva);
        return std::memchr(str, 0, image.size - static_cast<size_t>(rva)) ? str : nullptr;
    };
    if (!dir.VirtualAddress || !fits(dir.VirtualAddress, dir.Size)) return E_INVALIDARG;

    const auto* descriptors = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    const size_t descriptorCount = dir.Size / sizeof(*descriptors);
    // Some linkers exclude the terminating descriptor from the declared
    // directory size, so allow reading it at index == descriptorCount;
    // the fits check below still bounds every read to the image.
    for (size_t i = 0; i <= descriptorCount; ++i) {
        const uint64_t descriptorRva = uint64_t(dir.VirtualAddress) + i * sizeof(*descriptors);
        if (!fits(descriptorRva, sizeof(*descriptors))) return E_INVALIDARG;
        const auto& descriptor = descriptors[i];
        if (!descriptor.Name) return S_OK;
        // Only a terminator may lie outside the declared table.
        if (i == descriptorCount) return E_INVALIDARG;
        const auto* dllName = stringAt(descriptor.Name);
        if (!dllName) return E_INVALIDARG;
        if (!matchDll(dllName) || !descriptor.OriginalFirstThunk || !descriptor.FirstThunk) continue;
        for (size_t j = 0;; ++j) {
            const uint64_t lookup = uint64_t(descriptor.OriginalFirstThunk) + j * sizeof(IMAGE_THUNK_DATA64);
            const uint64_t slotRva = uint64_t(descriptor.FirstThunk) + j * sizeof(IMAGE_THUNK_DATA64);
            if (!fits(lookup, sizeof(IMAGE_THUNK_DATA64)) || !fits(slotRva, sizeof(IMAGE_THUNK_DATA64))) {
                return E_INVALIDARG;
            }
            const auto entry = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + lookup)->u1.AddressOfData;
            if (!entry) break;
            if (IMAGE_SNAP_BY_ORDINAL64(entry)) continue;
            if (!fits(entry, sizeof(WORD) + 1)) return E_INVALIDARG;
            const auto* fnName = stringAt(entry + sizeof(WORD));
            if (!fnName) return E_INVALIDARG;
            const HRESULT result = onImport(dllName, fnName, reinterpret_cast<void**>(base + slotRva));
            if (FAILED(result)) return result;
        }
    }
    return E_INVALIDARG;
}

} // namespace pc_compat::iat_patch
