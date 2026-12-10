#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <cwchar>

namespace pc_compat::runtime_context {

// This ABI is exported by an in-process host, not by the title. Each
// compatibility DLL discovers it from the actual process executable.
// A hosted process without a mapped title MUST return nullptr, never the
// host's own image: prewarm and loader initialization are such phases.
inline constexpr char kTitleModuleExport[] = "BoxPcXsGetTitleModuleV1";
using QueryTitleModuleFn = HMODULE (WINAPI*)() noexcept;

// Optional compatibility-module entry points invoked before hosted title TLS/entry.
inline constexpr char kInitializeXMemTitleExport[] = "BoxPcXsInitializeXMemTitleV1";
inline constexpr char kInitializeXgrTitleExport[] = "BoxPcXsInitializeXgrTitleV1";
using InitializeTitleFn = void (WINAPI*)() noexcept;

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
        return base != 0 && address >= base && address - base < size;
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
        region.Type != MEM_IMAGE || (region.Protect & PAGE_GUARD) != 0 ||
        region.RegionSize < sizeof(IMAGE_DOS_HEADER)) return {};
    const DWORD access = region.Protect & 0xffu;
    if (access != PAGE_READONLY && access != PAGE_READWRITE &&
        access != PAGE_WRITECOPY && access != PAGE_EXECUTE_READ &&
        access != PAGE_EXECUTE_READWRITE && access != PAGE_EXECUTE_WRITECOPY) return {};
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
    if (size == 0 || base > (std::numeric_limits<uintptr_t>::max)() - size ||
        nt->OptionalHeader.SizeOfHeaders > size ||
        nt->OptionalHeader.SizeOfHeaders < offset + sizeof(IMAGE_NT_HEADERS64)) return {};
    // A corrupted SizeOfImage must not make unrelated allocations appear
    // to be title code. Check the mapping's final page without touching it.
    MEMORY_BASIC_INFORMATION end{};
    if (VirtualQuery(reinterpret_cast<const void*>(base + size - 1), &end, sizeof(end)) != sizeof(end) ||
        end.AllocationBase != module || end.Type != MEM_IMAGE) return {};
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

// Test-only environment mutability is a property of the process, not the
// mapped title. Centralize the rule used by the D3D12 configuration paths.
inline bool IsTestProcess() noexcept
{
    static const bool isTest = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(ProcessModule(), path, MAX_PATH);
        return len >= 9u && len < MAX_PATH &&
            _wcsicmp(path + len - 9u, L"_test.exe") == 0;
    }();
    return isTest;
}

inline DWORD TitlePath(wchar_t* buffer, DWORD capacity) noexcept
{
    using QueryPathFn = DWORD (WINAPI*)(wchar_t*, DWORD) noexcept;
    static const auto query = reinterpret_cast<QueryPathFn>(
        GetProcAddress(ProcessModule(), "BoxPcXsGetTitlePathV1"));
    if (query) return query(buffer, capacity);
    const auto title = TitleModule();
    return title ? GetModuleFileNameW(title, buffer, capacity) : 0;
}

} // namespace pc_compat::runtime_context
