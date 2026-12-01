#include "exe_loader.h"
#include "pe_image.h"
#include "host_status.h"
#include <algorithm>
#include <cwchar>
#include "../common/runtime_context.h"
#include <cstdio>
#include <vector>

namespace boxpcxs::host {
namespace {
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct PreparedFile {
    std::filesystem::path path;
    ~PreparedFile() {
        if (!path.empty() && !DeleteFileW(path.c_str()))
            std::fwprintf(stderr, L"Unable to remove prepared image: %ls\n", path.c_str());
    }
};

// Every argument here is a file path or fixed mode name. Windows filenames
// cannot contain quotes; quote all paths and double trailing backslashes.
std::wstring Quote(std::wstring value)
{
    const auto end = value.find_last_not_of(L'\\');
    const size_t trailing = end == std::wstring::npos ? value.size() : value.size() - end - 1;
    return L"\"" + value + std::wstring(trailing, L'\\') + L"\"";
}
}

HMODULE TitleMapping::Load(const std::filesystem::path& source, const std::filesystem::path& original)
{
    if (!mappedPath.empty()) return nullptr;
    mappedPath = std::filesystem::absolute(source).native();
    originalPath = original.empty() ? mappedPath : std::filesystem::absolute(original).native();
    const auto loaded = LoadLibraryExW(mappedPath.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (loaded) module.store(loaded, std::memory_order_release);
    return loaded;
}

HMODULE TitleMapping::Query() const noexcept
{
    if (const auto loaded = module.load(std::memory_order_acquire)) return loaded;
    // The OS may already have registered the module during dependency attach.
    return mappedPath.empty() ? nullptr : GetModuleHandleW(mappedPath.c_str());
}

DWORD TitleMapping::QueryPath(wchar_t* buffer, DWORD capacity) const noexcept
{
    if (!buffer || !capacity || originalPath.empty() || !Query()) return 0;
    if (originalPath.size() >= capacity) {
        std::wmemcpy(buffer, originalPath.data(), capacity - 1u);
        buffer[capacity - 1u] = 0;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return capacity;
    }
    std::wmemcpy(buffer, originalPath.c_str(), originalPath.size() + 1u);
    return static_cast<DWORD>(originalPath.size());
}

int InspectImage(const std::filesystem::path& path)
{
    std::vector<uint8_t> bytes;
    PeImage image{};
    const HRESULT hr = ReadPe(path, bytes, image);
    if (FAILED(hr)) return ReportFailure(L"PE inspection", hr);
    std::printf("PE64 kind=%s entry=0x%08x image=%u sections=%u imports=%u tls=%u "
                "unwind=%u relocatable=%u signed=%u managed=%u\n",
        image.dll ? "DLL" : "EXE", image.entryRva, image.imageSize,
        unsigned(image.sectionCount), unsigned(image.hasImports), unsigned(image.hasTls),
        unsigned(image.hasUnwind), unsigned(image.relocatable),
        unsigned(image.signedImage), unsigned(image.managed));
    return 0;
}

int LaunchExecutable(const std::filesystem::path& path)
{
    const auto source = std::filesystem::absolute(path);
    std::vector<uint8_t> bytes;
    PeImage image{};
    HRESULT hr = ReadPe(source, bytes, image);
    if (SUCCEEDED(hr)) hr = PrepareExecutable(bytes, image);
    if (FAILED(hr)) return ReportFailure(L"Prepare native EXE", hr);

    // Keep the derivative beside the source so the OS resolves its regular
    // imports in the original directory. Never overwrite the source.
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(source.parent_path().c_str(), L"bpx", 0, temporary))
        return ReportFailure(L"Create prepared image", Win32Failure());
    PreparedFile prepared{temporary};
    {
        Handle file{CreateFileW(prepared.path.c_str(), GENERIC_WRITE, 0, nullptr,
                               TRUNCATE_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr)};
        if (file.value == INVALID_HANDLE_VALUE) return ReportFailure(L"Open prepared image", Win32Failure());
        size_t offset = 0;
        while (offset < bytes.size()) {
            const auto chunk = static_cast<DWORD>((std::min)(bytes.size() - offset, size_t{1 << 20}));
            DWORD written = 0;
            if (!WriteFile(file.value, bytes.data() + offset, chunk, &written, nullptr) ||
                written != chunk) return ReportFailure(L"Write prepared image", Win32Failure());
            offset += written;
        }
    }
    std::vector<uint8_t>().swap(bytes);

    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(pc_compat::runtime_context::ProcessModule(),
        executable, static_cast<DWORD>(std::size(executable)));
    if (!length || length >= std::size(executable)) return ReportFailure(L"Host path", Win32Failure());
    std::wstring command = Quote(executable) + L" run-prepared-exe " +
        Quote(source.native()) + L" " + Quote(prepared.path.native());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, source.parent_path().c_str(), &startup, &info))
        return ReportFailure(L"Start hosted executable", Win32Failure());
    Handle process{info.hProcess}, thread{info.hThread};
    // The parent owns derivative-file cleanup. CRT exit, exceptions and
    // ordinary return in the worker all lead to the same cleanup path.
    if (WaitForSingleObject(process.value, INFINITE) != WAIT_OBJECT_0)
        return ReportFailure(L"Wait for hosted executable", Win32Failure());
    DWORD code = 1;
    if (!GetExitCodeProcess(process.value, &code)) return ReportFailure(L"Read hosted exit", Win32Failure());
    return static_cast<int>(code);
}

int RunPreparedExecutable(TitleMapping& mapping, const std::filesystem::path& original,
                          const std::filesystem::path& prepared)
{
    // Validate that the derivative is exactly the header-only preparation
    // of the original image, not an unrelated module with a supplied RVA.
    std::vector<uint8_t> expected, actual;
    PeImage image{}, derived{};
    HRESULT hr = ReadPe(original, expected, image);
    if (SUCCEEDED(hr)) hr = PrepareExecutable(expected, image);
    if (SUCCEEDED(hr)) hr = ReadPe(prepared, actual, derived);
    if (FAILED(hr) || expected != actual || !derived.dll || derived.entryRva != 0)
        return ReportFailure(L"Validate prepared image", FAILED(hr) ? hr : E_INVALIDARG);
    std::vector<uint8_t>().swap(expected);
    std::vector<uint8_t>().swap(actual);
    const auto loaded = mapping.Load(prepared, original);
    if (!loaded) return ReportFailure(L"Load prepared image", Win32Failure());
    const auto range = pc_compat::runtime_context::TitleImageRange();
    const auto address = reinterpret_cast<uintptr_t>(loaded) + image.entryRva;
    MEMORY_BASIC_INFORMATION page{};
    if (!range || !range.Contains(address) ||
        VirtualQuery(reinterpret_cast<const void*>(address), &page, sizeof(page)) != sizeof(page) ||
        page.AllocationBase != loaded || page.State != MEM_COMMIT ||
        (page.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(page.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return ReportFailure(L"Validate native entry", E_FAIL);
    // Run the original EXE startup outside DllMain and the loader lock.
    // The title owns its CRT/process exit. This is not a DLL entry call.
    using Entry = void (WINAPI*)();
    reinterpret_cast<Entry>(address)();
    // A normal EXE startup terminates the process. Treat unexpected return
    // as unsupported instead of inventing a successful title exit.
    return ReportFailure(L"Native entry returned unexpectedly", E_UNEXPECTED);
}
}
