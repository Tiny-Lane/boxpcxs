#include "../common/runtime_context.h"
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <intrin.h>

namespace {
thread_local int g_tls = 31;
// Nontrivial static initialization runs at the original EXE CRT entry,
// not while the DLL-shaped image is attached.
struct Startup {
    int value = 0;
    Startup() : value(73) {}
} g_startup;

volatile LONG g_processAttach = 0;
volatile LONG g_threadAttach = 0;
volatile LONG g_threadDetach = 0;
DWORD g_attachThread = 0;
bool g_attachTlsOk = false;

// This intentionally models the EXE fixed slot-zero ABI, unlike ordinary
// compiler-generated TLS reads which also consult the image's _tls_index.
__declspec(noinline) uintptr_t FixedTlsBlock()
{
    return *reinterpret_cast<const uintptr_t*>(__readgsqword(0x58));
}

bool TlsBlockContainsValue(HMODULE module)
{
    const auto image = pc_compat::runtime_context::QueryImageRange(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image.base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(image.base + dir.VirtualAddress);
    const auto block = FixedTlsBlock();
    const auto value = reinterpret_cast<uintptr_t>(&g_tls);
    return block && value >= block &&
        value - block < tls->EndAddressOfRawData - tls->StartAddressOfRawData + tls->SizeOfZeroFill &&
        g_tls == 31;
}
}

extern "C" void NTAPI FixtureTlsNotice(PVOID module, DWORD reason, PVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_attachThread = GetCurrentThreadId();
        g_attachTlsOk = TlsBlockContainsValue(static_cast<HMODULE>(module));
        InterlockedIncrement(&g_processAttach);
    } else if (reason == DLL_THREAD_ATTACH) {
        InterlockedIncrement(&g_threadAttach);
    } else if (reason == DLL_THREAD_DETACH) {
        InterlockedIncrement(&g_threadDetach);
    } else if (reason == DLL_PROCESS_DETACH) {
        // CRT stdout may be torn down at this point. Use the OS handle
        // directly to verify the actual process notification.
        constexpr char marker[] = "PASS title TLS process detach\r\n";
        DWORD written{};
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), marker, sizeof(marker) - 1, &written, nullptr);
    }
}

#pragma section(".CRT$XLB", read)
extern "C" {
__declspec(allocate(".CRT$XLB")) extern const PIMAGE_TLS_CALLBACK fixtureTlsHook = FixtureTlsNotice;
}
#pragma comment(linker, "/INCLUDE:fixtureTlsHook")

// A real MSVC executable (normal CRT startup), not a DLL with an entry
// renamed to look like a title. Check the native loader's OS services.
int wmain(int argc, wchar_t** argv)
{
    using namespace pc_compat::runtime_context;
    const auto host = GetModuleHandleW(L"boxpcxs-host.exe");
    if (!host) return 11;
    const auto query = reinterpret_cast<QueryTitleModuleFn>(GetProcAddress(host, kTitleModuleExport));
    if (!query) return 11;
    const auto title = query();
    const auto image = QueryImageRange(title);
    if (!title || title == host || GetModuleHandleW(nullptr) != title ||
        GetModuleHandleA(nullptr) != title || !image ||
        !image.Contains(reinterpret_cast<uintptr_t>(&wmain)) || g_startup.value != 73 ||
        g_tls != 31) return 11;
    wchar_t source[32768]{};
    char sourceA[32768]{};
    SetLastError(ERROR_INVALID_DATA);
    if (!GetModuleFileNameW(nullptr, source, static_cast<DWORD>(std::size(source))) ||
        GetLastError() != ERROR_SUCCESS ||
        !std::wcsstr(source, L"host_test_title.exe") ||
        !GetModuleFileNameA(title, sourceA, static_cast<DWORD>(std::size(sourceA))) ||
        GetLastError() != ERROR_SUCCESS ||
        !std::strstr(sourceA, "host_test_title.exe") ||
        !std::wcsstr(GetCommandLineW(), L"host_test_title.exe") ||
        !std::strstr(GetCommandLineA(), "host_test_title.exe")) return 12;
    if (argc > 1) {
        if (argc != 5 || std::wcscmp(argv[1], L"--host-fixture") != 0 ||
            std::wcscmp(argv[2], L"a b") != 0 || std::wcscmp(argv[3], L"a\"b\\") != 0 ||
            *argv[4] != L'\0' || !std::wcsstr(GetCommandLineW(), L"\"a b\"") ||
            !std::strstr(GetCommandLineA(), "\"a b\"")) return 13;
        std::puts("PASS title arguments with whitespace, quotes, trailing backslash and empty value");
    }
    ULONG_PTR low{}, high{};
    GetCurrentThreadStackLimits(&low, &high);
    MEMORY_BASIC_INFORMATION stack{};
    if (!VirtualQuery(&stack, &stack, sizeof(stack)) ||
        high - reinterpret_cast<uintptr_t>(stack.AllocationBase) < 2u * 1024u * 1024u) return 16;
    std::puts("PASS title-scoped module/command identity and PE stack reservation");
    if (g_processAttach != 1 || !g_attachTlsOk || g_attachThread != GetCurrentThreadId() ||
        !TlsBlockContainsValue(title)) return 17;
    using ModuleFn = HMODULE (WINAPI*)(LPCWSTR);
    const auto nativeModule = reinterpret_cast<ModuleFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetModuleHandleW"));
    if (!nativeModule || nativeModule(nullptr) != host) return 18;
    std::puts("PASS fixed slot-zero TLS and deferred process attach on title thread");
    g_tls = 41;
    std::atomic<bool> ok{false};
    std::thread t([&] {
        try {
            if (g_tls != 31 || QueryImageRange(query()).base != image.base ||
                GetModuleHandleW(nullptr) != title || !TlsBlockContainsValue(title) ||
                g_threadAttach == 0)
                return;
            throw std::runtime_error("unwind");
        } catch (const std::runtime_error&) {
            ok.store(true);
            g_tls = 99;
        }
    });
    t.join();
    if (!ok.load() || g_tls != 41 || g_threadDetach == 0) return 13;
    std::puts("PASS native worker TLS attach/detach forwarding");
    std::puts("PASS native EXE CRT, imports, title identity, TLS, C++ unwind");
    // Exercise the system graphics loader after the EXE's CRT startup,
    // not only a title-free warm worker. No guest code or hooks are needed.
    using Microsoft::WRL::ComPtr;
    const auto dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi || !d3d) return 14;
    using FactoryFn = HRESULT (WINAPI*)(REFIID, void**);
    using DeviceFn = HRESULT (WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto createFactory = reinterpret_cast<FactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    const auto createDevice = reinterpret_cast<DeviceFn>(GetProcAddress(d3d, "D3D12CreateDevice"));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> device;
    if (!createFactory || !createDevice ||
        FAILED(createFactory(IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf()))))
        return 15;
    device.Reset();
    factory.Reset();
    FreeLibrary(d3d);
    FreeLibrary(dxgi);
    std::puts("PASS hosted EXE native DXGI factory and D3D12 hardware device");
    // Distinct exit code verifies parent propagation and derivative cleanup.
    return 37;
}
