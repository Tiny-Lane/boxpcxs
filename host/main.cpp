#include "../common/runtime_context.h"
#include "exe_loader.h"
#include "host_status.h"

#include <cstdio>
#include <filesystem>
#include <string>

namespace {

using namespace boxpcxs::host;
// Process-lifetime mapping: hosted code can query the context from TLS
// detach callbacks after the host CRT has started shutting down.
TitleMapping* g_title = nullptr;

using TitleEntry = int (WINAPI*)(int, wchar_t**);
using PrewarmEntry = HRESULT (WINAPI*)(const wchar_t*) noexcept;

int RunModule(const std::filesystem::path& path, int argc, wchar_t** argv)
{
    // This first loader accepts modules that implement the explicit hosted
    // entry ABI. A Windows EXE is not a DLL and is not executable by simply
    // calling its raw entry address; the EXE preparation layer is separate.
    if (_wcsicmp(path.extension().c_str(), L".dll") != 0)
        return ReportFailure(L"Expected a hosted title DLL", E_INVALIDARG);
    const auto module = g_title->Load(path);
    if (!module) return ReportFailure(L"LoadLibraryExW", Win32Failure());
    const auto image = pc_compat::runtime_context::TitleImageRange();
    if (!image || image.base != reinterpret_cast<uintptr_t>(module))
        return ReportFailure(L"Title image registration", E_FAIL);
    const auto entry = reinterpret_cast<TitleEntry>(
        GetProcAddress(module, "BoxPcXsTitleMainV1"));
    if (!entry) return ReportFailure(L"BoxPcXsTitleMainV1", Win32Failure());
    InitializeTitleRuntime();
    // Keep the module mapped for the process lifetime. A title may still
    // have TLS destructors or worker threads after its entry returns.
    return entry(argc, argv);
}

int WarmPipelines(const std::filesystem::path& pack, const std::filesystem::path& manifest,
                  const char* exportName, const wchar_t* operation, bool listing = false)
{
    if (pc_compat::runtime_context::TitleModule())
        return ReportFailure(L"Warm mode requires a title-free host", E_UNEXPECTED);
    const auto absolutePack = std::filesystem::absolute(pack);
    const auto absoluteManifest = std::filesystem::absolute(manifest);
    if (!std::filesystem::is_regular_file(absolutePack) ||
        (!listing && !std::filesystem::is_regular_file(absoluteManifest)))
        return ReportFailure(L"Pack or manifest", HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
    if (!SetEnvironmentVariableW(L"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK", absolutePack.c_str()))
        return ReportFailure(L"Select shader pack", Win32Failure());
    // Only load the compatibility DLL beside this executable. No search in
    // the current directory and no mapping of a game or content files.
    wchar_t exe[32768]{};
    const DWORD len = GetModuleFileNameW(pc_compat::runtime_context::ProcessModule(), exe,
        static_cast<DWORD>(std::size(exe)));
    if (!len || len >= std::size(exe)) return ReportFailure(L"Host path", Win32Failure());
    const auto dll = std::filesystem::path(exe).parent_path() / L"d3d12_xs.dll";
    const auto module = LoadLibraryExW(dll.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) return ReportFailure(L"d3d12_xs.dll", Win32Failure());
    const auto warm = reinterpret_cast<PrewarmEntry>(GetProcAddress(module, exportName));
    if (!warm) return ReportFailure(L"Host prewarm export", Win32Failure());
    const HRESULT hr = warm(absoluteManifest.c_str());
    // The prewarm export has joined compiler workers and released the device
    // before returning. Leave the compatibility module resident until exit.
    return FAILED(hr) ? ReportFailure(operation, hr) : 0;
}

} // namespace

extern "C" __declspec(dllexport) HMODULE WINAPI BoxPcXsGetTitleModuleV1() noexcept
{
    return g_title ? g_title->Query() : nullptr;
}

extern "C" __declspec(dllexport) DWORD WINAPI BoxPcXsGetTitlePathV1(
    wchar_t* buffer, DWORD capacity) noexcept
{
    return g_title ? g_title->QueryPath(buffer, capacity) : 0;
}

int wmain(int argc, wchar_t** argv)
try
{
    // Do not register a destructor for the context. The OS owns both
    // the pinned module and this small allocation until process exit.
    g_title = new TitleMapping;
    if (argc >= 3 && _wcsicmp(argv[1], L"play-module") == 0)
        return RunModule(argv[2], argc - 2, argv + 2);
    if (argc == 3 && _wcsicmp(argv[1], L"inspect") == 0)
        return InspectImage(argv[2]);
    const auto titleArguments = [&](int first) {
        if (first < argc && std::wcscmp(argv[first], L"--") == 0) ++first;
        return TitleArguments(argv + first, static_cast<size_t>(argc - first));
    };
    if (argc >= 3 && _wcsicmp(argv[1], L"play-exe") == 0)
        return LaunchExecutable(argv[2], titleArguments(3));
    if (argc == 4 && _wcsicmp(argv[1], L"prepare-exe") == 0)
        return PrepareExecutableFile(argv[2], argv[3]);
    if (argc >= 4 && _wcsicmp(argv[1], L"run-prepared-exe") == 0) {
        if (std::wcscmp(argv[2], L"--reuse") == 0)
            return RunPreparedExecutable(*g_title, argv[3], {}, titleArguments(4), true);
        return RunPreparedExecutable(*g_title, argv[2], argv[3], titleArguments(4));
    }
    if (argc == 4 && _wcsicmp(argv[1], L"warm") == 0)
        return WarmPipelines(argv[2], argv[3], "BoxPcXsPrewarmComputeV1", L"Compute prewarm");
    if (argc == 4 && _wcsicmp(argv[1], L"warm-gfx") == 0)
        return WarmPipelines(argv[2], argv[3], "BoxPcXsPrewarmGraphicsV1", L"Graphics prewarm");
    if (argc == 4 && _wcsicmp(argv[1], L"warm-list") == 0)
        return WarmPipelines(argv[2], argv[3], "BoxPcXsListPrewarmPackV1", L"Prewarm pack listing", true);
    std::fwprintf(stderr, L"Usage: boxpcxs-host play-module <title.dll> [args...]\n"
                         L"       boxpcxs-host inspect <image.exe|image.dll>\n"
                         L"       boxpcxs-host play-exe <native.exe> [-- args...]\n"
                         L"       boxpcxs-host run-prepared-exe --reuse <native.exe> [-- args...]\n"
                         L"       boxpcxs-host warm <pack.pcshp> <targets.txt>\n"
                         L"       boxpcxs-host warm-gfx <pack.pcshp> <targets.txt>\n"
                         L"       boxpcxs-host warm-list <pack.pcshp> <output.txt>\n");
    return 2;
}
catch (const std::exception& e) {
    std::fprintf(stderr, "Host: %s\n", e.what());
    return 1;
}
