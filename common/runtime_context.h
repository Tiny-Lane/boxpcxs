#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace pc_compat::runtime_context {

// This ABI is exported by an in-process host, not by the title. Each
// compatibility DLL discovers it from the actual process executable.
// A hosted process without a mapped title MUST return nullptr, never the
// host's own image: prewarm and loader initialization are such phases.
inline constexpr char kTitleModuleExport[] = "BoxPcXsGetTitleModuleV1";
using QueryTitleModuleFn = HMODULE (WINAPI*)() noexcept;

[[nodiscard]] inline HMODULE ProcessModule() noexcept
{
    return GetModuleHandleW(nullptr);
}

[[nodiscard]] inline QueryTitleModuleFn HostQuery() noexcept
{
    // The process executable and its exports never change during its lifetime.
    static const auto query = []() noexcept -> QueryTitleModuleFn {
        const HMODULE process = ProcessModule();
        return process ? reinterpret_cast<QueryTitleModuleFn>(
            GetProcAddress(process, kTitleModuleExport)) : nullptr;
    }();
    return query;
}

[[nodiscard]] inline HMODULE TitleModule() noexcept
{
    if (const auto query = HostQuery()) return query();
    // Standalone title execution uses the OS main executable. Do not apply
    // this rule to a host even if its title has not been mapped yet.
    return ProcessModule();
}

struct ImageRange {
    uintptr_t base = 0;
    size_t size = 0;
    [[nodiscard]] explicit operator bool() const noexcept { return base != 0 && size != 0; }
    [[nodiscard]] bool Contains(uintptr_t address) const noexcept {
        return address >= base && address - base < size;
    }
};

// Read only committed image headers. Callers need no guessed size/range,
// and a missing title is a legitimate state rather than a synthetic image.
[[nodiscard]] inline ImageRange QueryImageRange(HMODULE module) noexcept
{
    if (!module) return {};
    const auto base = reinterpret_cast<uintptr_t>(module);
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(module, &region, sizeof(region)) != sizeof(region) ||
        region.AllocationBase != module || region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
        region.RegionSize < sizeof(IMAGE_DOS_HEADER)) return {};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER))) return {};
    const auto offset = static_cast<size_t>(dos->e_lfanew);
    if (offset > region.RegionSize ||
        region.RegionSize - offset < sizeof(IMAGE_NT_HEADERS64)) return {};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + offset);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return {};
    const size_t size = nt->OptionalHeader.SizeOfImage;
    if (size == 0 || base > (std::numeric_limits<uintptr_t>::max)() - size) return {};
    return {base, size};
}

[[nodiscard]] inline ImageRange TitleImageRange() noexcept
{
    const HMODULE module = TitleModule();
    if (!module) return {};
    // Title mapping is pinned for its process lifetime. Keep hot audit calls
    // cheap, but do not cache the pre-mapping nullptr state.
    thread_local HMODULE cachedModule = nullptr;
    thread_local ImageRange cached{};
    if (cachedModule != module || !cached) {
        cached = QueryImageRange(module);
        cachedModule = module;
    }
    return cached;
}

inline DWORD TitlePath(wchar_t* buffer, DWORD capacity) noexcept
{
    const auto title = TitleModule();
    return title ? GetModuleFileNameW(title, buffer, capacity) : 0;
}

} // namespace pc_compat::runtime_context
