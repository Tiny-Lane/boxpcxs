#include <windows.h>
#include "../common/iat_patch.h"

#include <cstdio>
#include <filesystem>
#include <string_view>

extern "C" __declspec(dllexport) HMODULE WINAPI BoxPcXsGetTitleModuleV1() noexcept
{
    // Exercise the hosted initializer with this fixture as its title image.
    return GetModuleHandleW(nullptr);
}

namespace {

constexpr wchar_t kModuleName[] = L"Bink2Scarlett.dll";
constexpr char kRelativePath[] = "fixtures\\Bink2Scarlett.dll";

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); \
            return 1; \
        } \
    } while (0)

int CheckAffinity(HMODULE bink, const std::filesystem::path& expectedPath, bool widened)
{
    CHECK(bink != nullptr && GetModuleHandleW(kModuleName) == bink);
    wchar_t modulePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(bink, modulePath, MAX_PATH);
    CHECK(length != 0 && length < MAX_PATH && std::filesystem::equivalent(modulePath, expectedPath));

    const auto request = reinterpret_cast<DWORD_PTR(WINAPI*)(DWORD_PTR)>(
        GetProcAddress(bink, "RequestFixtureAffinity"));
    const auto restore = reinterpret_cast<decltype(&::SetThreadAffinityMask)>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadAffinityMask"));
    CHECK(request && restore);

    DWORD_PTR allowed = 0;
    DWORD_PTR system = 0;
    CHECK(GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) && allowed != 0);
    const DWORD_PTR single = allowed & (~allowed + 1u);
    const DWORD_PTR before = request(single);
    CHECK(before != 0);
    GROUP_AFFINITY actual{};
    const BOOL queried = GetThreadGroupAffinity(GetCurrentThread(), &actual);
    CHECK(restore(GetCurrentThread(), before) != 0);
    CHECK(queried && actual.Mask == (widened ? allowed : single));
    return 0;
}

bool UseKernelBaseLoaderImports()
{
    // A default desktop test links through Kernel32. Exercise both native
    // targets by binding two of its imports like a libraryloader API-set title.
    const auto base = GetModuleHandleW(L"KernelBase.dll");
    if (!base) return false;
    pc_compat::iat_patch::PatchTable<2> slots;
    unsigned qualified = 0;
    const HRESULT hr = pc_compat::iat_patch::WalkModuleImports(
        GetModuleHandleW(nullptr), [](const char*) noexcept { return true; },
        [&](const char*, const char* name, void** slot) noexcept -> HRESULT {
            const std::string_view fn{name};
            if (fn == "LoadLibraryW" || fn == "LoadLibraryExA") {
                auto* address = reinterpret_cast<void*>(GetProcAddress(base, name));
                if (!address || (*slot != address && !slots.PatchSlot(slot, address, nullptr))) {
                    return E_FAIL;
                }
                ++qualified;
            }
            return S_OK;
        });
    return SUCCEEDED(hr) && qualified == 2;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    CHECK(argc == 1 || (argc == 2 && std::wstring_view(argv[1]) == L"--preloaded"));
    const bool preloaded = argc == 2;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_XGR_NO_AFFINITY_HOOKS", L"0"));
    CHECK(GetModuleHandleW(kModuleName) == nullptr);
    const auto path = std::filesystem::absolute(kRelativePath);

    HMODULE bink = nullptr;
    if (preloaded) {
        bink = LoadLibraryW(path.c_str());
        CHECK(CheckAffinity(bink, path, false) == 0);
    } else {
        CHECK(UseKernelBaseLoaderImports());
    }

    const auto runtime = LoadLibraryW(L"xgameruntime.dll");
    CHECK(runtime != nullptr);
    const auto initialize = reinterpret_cast<void(WINAPI*)()>(
        GetProcAddress(runtime, "BoxPcXsInitializeXgrTitleV1"));
    CHECK(initialize != nullptr);
    initialize();

    if (preloaded) {
        CHECK(CheckAffinity(bink, path, true) == 0);
        CHECK(FreeLibrary(bink) && GetModuleHandleW(kModuleName) == nullptr);
        bink = LoadLibraryW(path.c_str());
        CHECK(CheckAffinity(bink, path, true) == 0);
        CHECK(FreeLibrary(bink) && GetModuleHandleW(kModuleName) == nullptr);
    } else {
        const auto missing = path.parent_path() / L"missing_bink_fixture.dll";
        CHECK(LoadLibraryExW(missing.c_str(), nullptr, 0) == nullptr);
        CHECK(GetLastError() == ERROR_MOD_NOT_FOUND);

        const auto data = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
        CHECK(data != nullptr && GetModuleHandleW(kModuleName) == nullptr);
        CHECK(FreeLibrary(data));
        const auto unresolved = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        CHECK(unresolved != nullptr && GetModuleHandleW(kModuleName) == unresolved);
        CHECK(FreeLibrary(unresolved) && GetModuleHandleW(kModuleName) == nullptr);

        // Verify all four direct title loader entries and reload the same file
        // between calls. The returned module must already use widened affinity.
        const auto verifyLoad = [&](HMODULE loaded) {
            return CheckAffinity(loaded, path, true) == 0 &&
                   FreeLibrary(loaded) && GetModuleHandleW(kModuleName) == nullptr;
        };
        CHECK(verifyLoad(LoadLibraryA(kRelativePath)));
        CHECK(verifyLoad(LoadLibraryW(path.c_str())));
        CHECK(verifyLoad(LoadLibraryExA(kRelativePath, nullptr, 0)));
        CHECK(verifyLoad(LoadLibraryExW(path.c_str(), nullptr, 0)));
    }
    std::printf("PASS Bink affinity (%s)\n", preloaded ? "preloaded" : "delayed and reloaded");
    return 0;
}
