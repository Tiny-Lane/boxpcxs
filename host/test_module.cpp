#include "../common/runtime_context.h"
#include <thread>
#include <atomic>
#include <cstdio>

namespace {
HMODULE g_module = nullptr;
thread_local unsigned g_tls = 17;
std::atomic<bool> g_attach{false};
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        // Windows owns loader attach and static TLS allocation.
        g_attach.store(g_tls == 17 && pc_compat::runtime_context::TitleModule() == module,
                       std::memory_order_release);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int WINAPI BoxPcXsTitleMainV1(int argc, wchar_t**)
{
    using namespace pc_compat::runtime_context;
    const auto range = TitleImageRange();
    const auto main = ProcessModule();
    if (!HostQuery() || TitleModule() != g_module || main == g_module ||
        !range || !range.Contains(reinterpret_cast<uintptr_t>(&BoxPcXsTitleMainV1)) ||
        range.Contains(reinterpret_cast<uintptr_t>(main)) || !g_attach.load() || argc < 1)
        return 1;

    g_tls = 23;
    std::atomic<bool> threadOk{false};
    std::thread worker([&] {
        const auto threadRange = TitleImageRange();
        threadOk.store(g_tls == 17 && TitleModule() == g_module &&
            threadRange.base == range.base && threadRange.size == range.size);
        g_tls = 42;
    });
    worker.join();
    if (!threadOk.load() || g_tls != 23) return 2;
    std::puts("PASS hosted module identity, loader attach, image bounds and independent thread TLS");
    return 0;
}
