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
inline void WalkModuleImports(HMODULE mod, DllFilter&& matchDll, ImportVisitor&& onImport) noexcept
{
    if (!mod) {
        return;
    }
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }
    const IMAGE_DATA_DIRECTORY& impDir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        return;
    }

    const auto* desc =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!matchDll(dllName)) {
            continue;
        }
        if (desc->OriginalFirstThunk == 0 || desc->FirstThunk == 0) {
            continue;
        }
        const auto* ilt =
            reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; ilt->u1.AddressOfData != 0; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal)) {
                continue;
            }
            const auto* importByName =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(importByName->Name);
            void** slot = reinterpret_cast<void**>(&iat->u1.Function);
            onImport(dllName, fnName, slot);
        }
    }
}

} // namespace pc_compat::iat_patch
