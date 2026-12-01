#include "static_tls.h"
#include "../common/runtime_context.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <vector>
#include <cstdio>

namespace boxpcxs::host {
namespace {
using pc_compat::runtime_context::ImageRange;
constexpr HRESULT BadImage = HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
constexpr size_t kInstructionBytes = 9;
constexpr size_t kStubStride = 32;
constexpr size_t kStubCount = 16;

bool Within(const ImageRange& image, uintptr_t address, size_t size) noexcept
{
    return image.Contains(address) && size <= image.size - (address - image.base);
}

bool ExecutablePage(uintptr_t address, HMODULE module) noexcept
{
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info) &&
        info.AllocationBase == module && info.State == MEM_COMMIT &&
        !(info.Protect & PAGE_GUARD) &&
        ((info.Protect & 0xffu) == PAGE_EXECUTE ||
         (info.Protect & 0xffu) == PAGE_EXECUTE_READ ||
         (info.Protect & 0xffu) == PAGE_EXECUTE_READWRITE ||
         (info.Protect & 0xffu) == PAGE_EXECUTE_WRITECOPY);
}

HRESULT ReplaceBytes(void* destination, const void* source, size_t size) noexcept
{
    DWORD old{};
    if (!VirtualProtect(destination, size, PAGE_READWRITE, &old))
        return HRESULT_FROM_WIN32(GetLastError());
    std::memcpy(destination, source, size);
    DWORD ignored{};
    if (!VirtualProtect(destination, size, old, &ignored))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

// Find a free, allocation-granularity-aligned page in the intersection of
// rel32 reach of every instruction in this image. No fixed title address.
uint8_t* AllocateNear(const ImageRange& image) noexcept
{
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    constexpr uintptr_t reach = INT32_MAX - 0x10000u;
    const uintptr_t end = image.base + image.size;
    if (image.size >= reach) return nullptr;
    const uintptr_t minApp = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
    const uintptr_t maxApp = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);
    const uintptr_t low = (std::max)(minApp, end > reach ? end - reach : minApp);
    const uintptr_t high = (std::min)(maxApp, image.base + reach);
    const uintptr_t gran = info.dwAllocationGranularity;
    if (!gran || low >= high) return nullptr;
    uintptr_t cursor = low;
    while (cursor < high) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof(region)) != sizeof(region))
            break;
        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(region.BaseAddress);
        const uintptr_t regionEnd = regionBase + region.RegionSize;
        if (regionEnd <= cursor) break;
        if (region.State == MEM_FREE) {
            const uintptr_t start = (cursor + gran - 1) / gran * gran;
            const uintptr_t limit = (std::min)(high, regionEnd);
            if (start < limit && info.dwPageSize <= limit - start) {
                if (auto* p = VirtualAlloc(reinterpret_cast<void*>(start), info.dwPageSize,
                                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                    return static_cast<uint8_t*>(p);
            }
        }
        cursor = regionEnd;
    }
    return nullptr;
}

struct LoadSite {
    uint8_t* address;
    unsigned reg;
};

// Recognize the canonical absolute GS TLS-array load emitted by the
// x64 EXE compiler, not general GS-relative accesses. RSP is not a legal
// destination for this ABI adaptation. Scan only executable code sections.
int TlsLoadRegister(const uint8_t* bytes) noexcept
{
    constexpr uint8_t tail[] = {0x25, 0x58, 0, 0, 0};
    if (bytes[0] != 0x65 || (bytes[1] != 0x48 && bytes[1] != 0x4c) ||
        bytes[2] != 0x8b || (bytes[3] & 0xc7) != 0x04 ||
        std::memcmp(bytes + 4, tail, sizeof(tail))) return -1;
    return ((bytes[3] >> 3) & 7) + ((bytes[1] & 4) ? 8 : 0);
}

// Emit a leaf helper by preserving the original load, then adjusting the
// returned array address with LEA (flags unchanged). CALL/RET preserves
// the original instruction's register behavior; no scratch registers.
void BuildStub(uint8_t* stub, const LoadSite& site, uint32_t offset) noexcept
{
    std::memcpy(stub, site.address, kInstructionBytes);
    size_t n = kInstructionBytes;
    const unsigned reg = site.reg;
    const uint8_t low = static_cast<uint8_t>(reg & 7);
    stub[n++] = static_cast<uint8_t>(0x48 | (reg >= 8 ? 0x05 : 0));
    stub[n++] = 0x8d;
    stub[n++] = static_cast<uint8_t>(0x80 | (low << 3) | low);
    if (low == 4) stub[n++] = 0x24;
    std::memcpy(stub + n, &offset, sizeof(offset));
    n += sizeof(offset);
    stub[n++] = 0xc3;
}

struct PatchPage {
    uintptr_t base;
    std::vector<LoadSite> sites;
};

struct CallbackSet {
    HMODULE module = nullptr;
    const uintptr_t* array = nullptr;
    uintptr_t first = 0;
    size_t count = 0;
};
constinit CallbackSet callbacks{};
constinit std::atomic<bool> attached{false};

void NotifyTitle(DWORD reason, PVOID reserved) noexcept
{
    for (size_t i = 0; i < callbacks.count; ++i) {
        const uintptr_t address = i ? callbacks.array[i] : callbacks.first;
        reinterpret_cast<PIMAGE_TLS_CALLBACK>(address)(callbacks.module, reason, reserved);
    }
}

// Windows calls this for every native thread, including driver and CRT
// workers. It owns the TLS blocks; only the deferred title notifications
// are forwarded. No allocation, locks, or module loads in the callback.
void NTAPI HostTlsNotice(PVOID, DWORD reason, PVOID reserved)
{
    if (reason == DLL_PROCESS_DETACH) {
        if (attached.exchange(false, std::memory_order_acq_rel))
            NotifyTitle(reason, reserved);
    } else if ((reason == DLL_THREAD_ATTACH || reason == DLL_THREAD_DETACH) &&
               attached.load(std::memory_order_acquire)) {
        NotifyTitle(reason, reserved);
    }
}
}

#pragma section(".CRT$XLB", read)
extern "C" {
__declspec(allocate(".CRT$XLB")) extern const PIMAGE_TLS_CALLBACK hostTlsNotice = HostTlsNotice;
}
#pragma comment(linker, "/INCLUDE:hostTlsNotice")

HRESULT BindExecutableTls(HMODULE module) noexcept
try
{
    const auto image = pc_compat::runtime_context::QueryImageRange(module);
    if (!image) return BadImage;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image.base + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_TLS) return S_OK;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!dir.VirtualAddress) return S_OK;
    if (dir.Size < sizeof(IMAGE_TLS_DIRECTORY64) ||
        !Within(image, image.base + dir.VirtualAddress, sizeof(IMAGE_TLS_DIRECTORY64))) return BadImage;
    const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(image.base + dir.VirtualAddress);
    if (!Within(image, tls->AddressOfIndex, sizeof(uint32_t))) return BadImage;
    auto* indexAddress = reinterpret_cast<uint32_t*>(tls->AddressOfIndex);
    const uint32_t index = *indexAddress;
    if (!index) {
        std::puts("HOST_STATIC_TLS index=0 sites=0");
        return S_OK;
    }
    if (index > uint32_t(INT32_MAX) / sizeof(void*)) return BadImage;
    const uint32_t offset = index * sizeof(void*);
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const uintptr_t pageSize = system.dwPageSize;

    std::vector<PatchPage> pages;
    size_t total = 0;
    std::array<LoadSite, kStubCount> representative{};
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (unsigned s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        const auto& section = sections[s];
        if ((section.Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE)) !=
            (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE)) continue;
        const size_t size = (std::min)(section.Misc.VirtualSize, section.SizeOfRawData);
        auto* code = reinterpret_cast<uint8_t*>(image.base + section.VirtualAddress);
        if (!Within(image, reinterpret_cast<uintptr_t>(code), size)) return BadImage;
        for (size_t pos = 0; pos + kInstructionBytes <= size; ++pos) {
            const int reg = TlsLoadRegister(code + pos);
            if (reg < 0) continue;
            if (reg == 4) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
            LoadSite site{code + pos, static_cast<unsigned>(reg)};
            representative[reg] = site;
            const uintptr_t address = reinterpret_cast<uintptr_t>(site.address);
            const uintptr_t page = address / pageSize * pageSize;
            if (!ExecutablePage(address, module) ||
                !ExecutablePage(address + kInstructionBytes - 1, module)) return BadImage;
            if (pages.empty() || pages.back().base != page) pages.push_back({page, {}});
            pages.back().sites.push_back(site);
            ++total;
            pos += kInstructionBytes - 1;
        }
    }
    if (!total) {
        // No canonical load to redirect: keep the real index intact for
        // code that already uses a regular dynamically indexed TLS ABI.
        std::printf("HOST_STATIC_TLS index=%u sites=0\n", index);
        return S_OK;
    }
    auto* stubs = AllocateNear(image);
    if (!stubs) return E_OUTOFMEMORY;
    // A successful binding pins the helpers until process exit. Before
    // publishing any call sites, verify all targets can be encoded.
    for (const auto& page : pages) for (const auto& site : page.sites) {
        const auto target = reinterpret_cast<intptr_t>(stubs + site.reg * kStubStride);
        const auto next = reinterpret_cast<intptr_t>(site.address + 5);
        const auto distance = target - next;
        if (distance < INT32_MIN || distance > INT32_MAX) {
            VirtualFree(stubs, 0, MEM_RELEASE);
            return BadImage;
        }
    }
    for (size_t i = 0; i < representative.size(); ++i)
        if (representative[i].address) BuildStub(stubs + i * kStubStride, representative[i], offset);
    DWORD old{};
    if (!VirtualProtect(stubs, kStubCount * kStubStride, PAGE_EXECUTE_READ, &old) ||
        !FlushInstructionCache(GetCurrentProcess(), stubs, kStubCount * kStubStride)) {
        const DWORD error = GetLastError();
        VirtualFree(stubs, 0, MEM_RELEASE);
        return HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
    }
    // No title callbacks/entry are running yet. Use the existing page
    // protections individually, including the occasional cross-page load.
    for (const auto& page : pages) {
        DWORD original{};
        if (!VirtualProtect(reinterpret_cast<void*>(page.base), pageSize, PAGE_READWRITE, &original))
            return HRESULT_FROM_WIN32(GetLastError());
        for (const auto& site : page.sites) {
            uint8_t patch[kInstructionBytes] = {0xe8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
            const auto delta = static_cast<int32_t>(reinterpret_cast<intptr_t>(stubs + site.reg * kStubStride) -
                                                   reinterpret_cast<intptr_t>(site.address + 5));
            std::memcpy(patch + 1, &delta, sizeof(delta));
            const size_t first = (std::min)(kInstructionBytes,
                static_cast<size_t>(page.base + pageSize - reinterpret_cast<uintptr_t>(site.address)));
            std::memcpy(site.address, patch, first);
            if (first < kInstructionBytes) {
                const HRESULT hr = ReplaceBytes(site.address + first, patch + first, kInstructionBytes - first);
                if (FAILED(hr)) return hr;
            }
        }
        DWORD ignored{};
        if (!VirtualProtect(reinterpret_cast<void*>(page.base), pageSize, original, &ignored))
            return HRESULT_FROM_WIN32(GetLastError());
    }
    if (!FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(image.base), image.size))
        return HRESULT_FROM_WIN32(GetLastError());
    // All canonical array reads in this image now see the array starting at
    // its own slot. Its CRT's additional index calculation must add zero.
    const uint32_t zero = 0;
    const HRESULT hr = ReplaceBytes(indexAddress, &zero, sizeof(zero));
    if (FAILED(hr)) return hr;
    std::printf("HOST_STATIC_TLS index=%u sites=%zu\n", index, total);
    std::fflush(stdout);
    return S_OK;
}
catch (...) { return E_FAIL; }

HRESULT AttachExecutableTls(HMODULE module, const DeferredTls& deferred) noexcept
{
    if (!deferred.callbackArrayRva) return S_OK;
    const auto image = pc_compat::runtime_context::QueryImageRange(module);
    auto* array = reinterpret_cast<uintptr_t*>(image.base + deferred.callbackArrayRva);
    const uintptr_t first = image.base + deferred.firstCallbackRva;
    if (!Within(image, reinterpret_cast<uintptr_t>(array), sizeof(*array)) ||
        *array != 0 || !ExecutablePage(first, module)) return BadImage;
    size_t count = 1;
    for (; Within(image, reinterpret_cast<uintptr_t>(array + count), sizeof(*array)); ++count) {
        if (!array[count]) break;
        if (!ExecutablePage(array[count], module)) return BadImage;
    }
    if (!Within(image, reinterpret_cast<uintptr_t>(array + count), sizeof(*array))) return BadImage;

    if (attached.load(std::memory_order_acquire) || callbacks.module)
        return E_UNEXPECTED;
    callbacks = {module, array, first, count};
    // The mapped array stays terminated permanently. Restoring it after
    // mapping does not update all Windows loader bookkeeping and can lose
    // thread notices. Forward through the host's own OS TLS callback.
    NotifyTitle(DLL_PROCESS_ATTACH, nullptr);
    attached.store(true, std::memory_order_release);
    std::printf("HOST_TLS_ATTACH callbacks=%zu\n", count);
    std::fflush(stdout);
    return S_OK;
}
}
