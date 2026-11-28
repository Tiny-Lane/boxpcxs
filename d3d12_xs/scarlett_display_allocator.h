#pragma once

#include <windows.h>
#include <array>
#include <cstdint>
#include <cstring>

namespace pc_compat {

// This title build registers a display allocation callback for the startup
// render targets. Dispatch through the title's allocator so it owns the
// allocation and updates its arena cursor.
inline HRESULT ReserveScarlettDisplayMemory(SIZE_T bytes, void** memory) noexcept
{
    constexpr DWORD buildTimestamp = 0x6AF783D4;
    constexpr DWORD imageSize = 0x0B06D000;
    constexpr DWORD allocatorRva = 0x04DEB430;
    constexpr DWORD displayCallbackRva = 0x056A2A60;
    constexpr DWORD displayAllocatorHeadRva = 0x06843770;
    constexpr DWORD displayArenaBaseRva = 0x075E6FF0;
    constexpr DWORD displayAttributes = 0x00808000;
    constexpr SIZE_T allocationAlignment = 65536;
    using Allocate = void* (WINAPI*)(SIZE_T, DWORD);
    struct CallbackEntry {
        const void* callback;
        const SIZE_T* arena;
        UINT64 thread;
        const CallbackEntry* previous;
    };
    constexpr std::array<unsigned char, 24> allocatorEntry{
        0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0x48, 0x01, 0x00, 0x00,
        0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0xE8, 0xD9, 0xD1, 0xFF, 0xFF, 0x48
    };
    *memory = nullptr;
    const auto image = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return E_NOTIMPL;
    }
    const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.TimeDateStamp != buildTimestamp ||
        pe->OptionalHeader.SizeOfImage != imageSize ||
        std::memcmp(image + allocatorRva, allocatorEntry.data(), allocatorEntry.size()) != 0) {
        return E_NOTIMPL;
    }

    const auto head = *reinterpret_cast<const CallbackEntry* const*>(image + displayAllocatorHeadRva);
    CallbackEntry entry{};
    std::array<SIZE_T, 2> arena{};
    if (!ReadProcessMemory(GetCurrentProcess(), head, &entry, sizeof(entry), nullptr) ||
        entry.callback != image + displayCallbackRva ||
        !ReadProcessMemory(GetCurrentProcess(), entry.arena, arena.data(), sizeof(arena), nullptr)) {
        return E_NOTIMPL;
    }
    const SIZE_T arenaBase = *reinterpret_cast<const SIZE_T*>(image + displayArenaBaseRva);
    if (arena[0] < arenaBase || arena[0] - arenaBase > arena[1]) {
        return E_UNEXPECTED;
    }
    const SIZE_T remaining = arena[1] - (arena[0] - arenaBase);
    if (!bytes || bytes > remaining || (bytes % allocationAlignment) != 0) {
        return E_OUTOFMEMORY;
    }

    const auto allocate = reinterpret_cast<Allocate>(const_cast<unsigned char*>(image + allocatorRva));
    *memory = allocate(bytes, displayAttributes);
    return *memory ? S_OK : E_OUTOFMEMORY;
}

} // namespace pc_compat
