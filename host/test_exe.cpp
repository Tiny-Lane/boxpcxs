#include "../common/runtime_context.h"
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <thread>

namespace {
thread_local int g_tls = 31;
// Nontrivial static initialization runs at the original EXE CRT entry,
// not while the DLL-shaped image is attached.
struct Startup {
    int value = 0;
    Startup() : value(73) {}
} g_startup;
}

// A real MSVC executable (normal CRT startup), not a DLL with an entry
// renamed to look like a title. Check the native loader's OS services.
int wmain()
{
    using namespace pc_compat::runtime_context;
    const auto image = TitleImageRange();
    if (!HostQuery() || TitleModule() == ProcessModule() || !image ||
        !image.Contains(reinterpret_cast<uintptr_t>(&wmain)) || g_startup.value != 73 ||
        g_tls != 31) return 11;
    wchar_t source[32768]{};
    if (!TitlePath(source, static_cast<DWORD>(std::size(source))) ||
        !std::wcsstr(source, L"host_test_title.exe")) return 12;
    g_tls = 41;
    std::atomic<bool> ok{false};
    std::thread t([&] {
        try {
            if (g_tls != 31 || TitleImageRange().base != image.base)
                return;
            throw std::runtime_error("unwind");
        } catch (const std::runtime_error&) {
            ok.store(true);
            g_tls = 99;
        }
    });
    t.join();
    if (!ok.load() || g_tls != 41) return 13;
    std::puts("PASS native EXE CRT, imports, title identity, TLS, C++ unwind");
    // Distinct exit code verifies parent propagation and derivative cleanup.
    return 37;
}
