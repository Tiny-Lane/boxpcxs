#include "exe_loader.h"
#include "pe_image.h"
#include "host_status.h"
#include "title_identity.h"
#include "static_tls.h"
#include <algorithm>
#include <cwchar>
#include "../common/runtime_context.h"
#include "../common/title_hooks_abi.h"
#include <cstdio>

namespace boxpcxs::host {
namespace {
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct PreparedFile {
    std::filesystem::path path;
    ~PreparedFile() {
        if (path.empty()) return;
        // Retry briefly on transient post-exit image-unmap or AV scan locks.
        constexpr DWORD kRetryDelaysMs[] = {10, 20, 30, 50, 50, 50, 100, 100, 100};
        if (DeleteFileW(path.c_str())) return;
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) return;
        for (const DWORD delay : kRetryDelaysMs) {
            if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) break;
            Sleep(delay);
            if (DeleteFileW(path.c_str())) return;
            err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) return;
        }
        std::fwprintf(stderr, L"Unable to remove prepared image: %ls (error=%lu)\n",
                      path.c_str(), static_cast<unsigned long>(err));
    }
};

}

std::wstring QuoteWindowsArgument(std::wstring_view argument)
{
    std::wstring quoted = L"\"";
    size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        // Windows CRT quoting treats runs of backslashes differently before a quote.
        quoted.append(ch == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        quoted.push_back(ch);
        backslashes = 0;
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

void InitializeTitleRuntime() noexcept
{
    using namespace pc_compat::runtime_context;
    const auto initialize = [](const wchar_t* dll, const char* exportName) noexcept {
        if (const HMODULE module = GetModuleHandleW(dll)) {
            if (const auto init = reinterpret_cast<InitializeTitleFn>(GetProcAddress(module, exportName))) {
                init();
            }
        }
    };
    initialize(L"xmem.dll", kInitializeXMemTitleExport);
    initialize(L"xgameruntime.dll", kInitializeXgrTitleExport);

    const HMODULE ffx = GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    const auto registerFfx = ffx ? reinterpret_cast<PfnPcCompatFfxRegisterTitleHooks>(
        GetProcAddress(ffx, "PcCompatFfxRegisterTitleHooks")) : nullptr;
    if (registerFfx) {
        if (const auto* hooks = BoxPcXsLoadTitleHooksFromEnv(); hooks && hooks->ffx) {
            (void)registerFfx(hooks->ffx);
        }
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
    SetLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(originalPath.size());
}

int InspectImage(const std::filesystem::path& path)
{
    MappedPeFile mapped;
    PeImage image{};
    HRESULT hr = mapped.Open(path);
    if (SUCCEEDED(hr)) hr = InspectPe(mapped.Bytes(), image);
    if (FAILED(hr)) return ReportFailure(L"PE inspection", hr);
    std::printf("PE64 kind=%s entry=0x%08x image=%u sections=%u imports=%u tls=%u "
                "unwind=%u relocatable=%u signed=%u managed=%u\n",
        image.dll ? "DLL" : "EXE", image.entryRva, image.imageSize,
        unsigned(image.sectionCount), unsigned(image.hasImports), unsigned(image.hasTls),
        unsigned(image.hasUnwind), unsigned(image.relocatable),
        unsigned(image.signedImage), unsigned(image.managed));
    return 0;
}

namespace {

int WritePreparedFile(std::span<const uint8_t> bytes, const PreparedPlan& plan,
                      const std::filesystem::path& destination)
{
    PreparedFile rollback{};
    {
        Handle file{CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        if (file.value == INVALID_HANDLE_VALUE) return ReportFailure(L"Create prepared image", Win32Failure());
        rollback.path = destination;
        // Pre-size the file to let NTFS allocate a contiguous extent before streaming writes.
        LARGE_INTEGER targetSize{};
        targetSize.QuadPart = static_cast<LONGLONG>(bytes.size());
        // Pre-sizing is an allocation hint only; the write position must be
        // rewound unconditionally so a failed hint cannot leave a zero hole.
        (void)(SetFilePointerEx(file.value, targetSize, nullptr, FILE_BEGIN) &&
            SetEndOfFile(file.value));
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(file.value, zero, nullptr, FILE_BEGIN))
            return ReportFailure(L"Seek prepared image", Win32Failure());
        const auto writeSpan = [&](const uint8_t* ptr, size_t length) -> bool {
            size_t writtenTotal = 0;
            while (writtenTotal < length) {
                const auto chunk = static_cast<DWORD>((std::min)(length - writtenTotal, size_t{4u << 20}));
                DWORD written = 0;
                if (!WriteFile(file.value, ptr + writtenTotal, chunk, &written, nullptr) ||
                    written != chunk) return false;
                writtenTotal += written;
            }
            return true;
        };
        size_t cursor = 0;
        for (size_t i = 0; i < plan.count; ++i) {
            const auto& p = plan.patches[i];
            if (p.offset > cursor && !writeSpan(bytes.data() + cursor, p.offset - cursor))
                return ReportFailure(L"Write prepared image", Win32Failure());
            if (!writeSpan(p.bytes.data(), p.size))
                return ReportFailure(L"Write prepared image", Win32Failure());
            cursor = p.offset + p.size;
        }
        if (cursor < bytes.size() && !writeSpan(bytes.data() + cursor, bytes.size() - cursor)) {
            return ReportFailure(L"Write prepared image", Win32Failure());
        }
    }
    rollback.path.clear(); // Ownership transferred to the caller.
    return 0;
}

std::filesystem::path UniquePreparedPath(const std::filesystem::path& source)
{
    // Generate a unique bpx-*.tmp filename beside the source without the MAX_PATH
    // limit or create+delete+recreate round-trip of GetTempFileNameW.
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    const DWORD pid = GetCurrentProcessId();
    for (unsigned attempt = 0; attempt < 16u; ++attempt) {
        wchar_t name[64]{};
        std::swprintf(name, std::size(name), L"bpx-%lx-%llx-%u.tmp",
                      static_cast<unsigned long>(pid),
                      static_cast<unsigned long long>(qpc.QuadPart), attempt);
        const auto candidate = source.parent_path() / name;
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    }
    return {};
}

} // namespace

int PrepareExecutableFile(const std::filesystem::path& source, const std::filesystem::path& destination)
{
    // Keep ordinary import resolution in the original image's directory.
    if (std::filesystem::absolute(source).parent_path() !=
        std::filesystem::absolute(destination).parent_path())
        return ReportFailure(L"Prepared image directory", E_INVALIDARG);
    MappedPeFile mapped;
    PeImage image{};
    PreparedPlan plan{};
    HRESULT hr = mapped.Open(source);
    if (SUCCEEDED(hr)) hr = PlanPreparedExecutable(mapped.Bytes(), image, plan);
    if (FAILED(hr)) return ReportFailure(L"Prepare native EXE", hr);
    return WritePreparedFile(mapped.Bytes(), plan, destination);
}

int LaunchExecutable(const std::filesystem::path& path, TitleArguments arguments)
{
    const auto source = std::filesystem::absolute(path);
    const auto temporary = UniquePreparedPath(source);
    if (temporary.empty())
        return ReportFailure(L"Create prepared image name", HRESULT_FROM_WIN32(ERROR_FILE_EXISTS));
    if (const int status = PrepareExecutableFile(source, temporary)) return status;
    PreparedFile prepared{temporary};

    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(pc_compat::runtime_context::ProcessModule(),
        executable, static_cast<DWORD>(std::size(executable)));
    if (!length || length >= std::size(executable)) return ReportFailure(L"Host path", Win32Failure());
    std::wstring command = QuoteWindowsArgument(executable) + L" run-prepared-exe " +
        QuoteWindowsArgument(source.native()) + L" " + QuoteWindowsArgument(prepared.path.native());
    if (!arguments.empty()) {
        command.append(L" --");
        for (const auto* argument : arguments) {
            command.append(L" ").append(QuoteWindowsArgument(argument));
        }
    }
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
                          const std::filesystem::path& preparedPath, TitleArguments arguments, bool reuse)
{
    // The managed cache path is adjacent to the staged title, so native imports
    // see the same directory. Keep both read locks through LoadLibraryExW.
    const auto prepared = reuse ? std::filesystem::path(original.native() + L".boxpcxs-host.tmp") : preparedPath;
    PeImage image{};
    MappedPeFile origFile, prepFile;
    HRESULT hr = origFile.Open(original);
    if (FAILED(hr)) return ReportFailure(L"Open original image", hr);
    const DWORD attributes = GetFileAttributesW(prepared.c_str());
    if (reuse && attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return ReportFailure(L"Prepared image cache requires a regular file", E_INVALIDARG);
    hr = prepFile.Open(prepared);
    if (SUCCEEDED(hr)) hr = ValidatePreparedExecutable(origFile.Bytes(), prepFile.Bytes(), image);
    if (FAILED(hr)) {
        if (!reuse) return ReportFailure(L"Validate prepared image", hr);
        prepFile.Close();
        PreparedPlan plan{};
        hr = PlanPreparedExecutable(origFile.Bytes(), image, plan);
        if (FAILED(hr)) return ReportFailure(L"Prepare native EXE", hr);
        const auto temporary = UniquePreparedPath(original);
        if (temporary.empty())
            return ReportFailure(L"Create prepared image name", HRESULT_FROM_WIN32(ERROR_FILE_EXISTS));
        if (const int status = WritePreparedFile(origFile.Bytes(), plan, temporary)) return status;
        PreparedFile rollback{temporary};
        if (!MoveFileExW(temporary.c_str(), prepared.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return ReportFailure(L"Publish prepared image cache", Win32Failure());
        rollback.path.clear();
        hr = prepFile.Open(prepared);
        // Publication changes the path's file object. Verify the opened object
        // and keep it locked until the loader has consumed that same path.
        if (SUCCEEDED(hr)) hr = ValidatePreparedExecutable(origFile.Bytes(), prepFile.Bytes(), image);
        if (FAILED(hr)) return ReportFailure(L"Validate published image cache", hr);
    }
    std::puts("HOST_TITLE_LOAD_BEGIN"); std::fflush(stdout);
    const auto loaded = mapping.Load(prepared, original);
    if (!loaded) return ReportFailure(L"Load prepared image", Win32Failure());
    prepFile.Close();
    origFile.Close();
    const auto range = pc_compat::runtime_context::TitleImageRange();
    const auto address = reinterpret_cast<uintptr_t>(loaded) + image.entryRva;
    MEMORY_BASIC_INFORMATION page{};
    if (!range || !range.Contains(address) ||
        VirtualQuery(reinterpret_cast<const void*>(address), &page, sizeof(page)) != sizeof(page) ||
        page.AllocationBase != loaded || page.State != MEM_COMMIT ||
        (page.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(page.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return ReportFailure(L"Validate native entry", E_FAIL);
    if (FAILED(hr = BindExecutableTls(loaded)))
        return ReportFailure(L"Bind title static TLS", hr);
    if (FAILED(hr = BindTitleIdentityImports(mapping, arguments)))
        return ReportFailure(L"Bind title identity", hr);
    InitializeTitleRuntime();
    // Start on a separate native thread with the stack reservation from the
    // original PE. Windows provides its TEB and TLS storage. The prepared
    // image deferred its process-attach list; deliver it once here before
    // entry; later notices come from the host's native TLS callback.
    const SIZE_T stack = static_cast<SIZE_T>(image.stackReserve);
    std::printf("HOST_TITLE_ENTRY base=%p rva=0x%08x stack=%zu\n",
        static_cast<void*>(loaded), image.entryRva, stack); std::fflush(stdout);
    struct TitleStart {
        HMODULE module;
        uintptr_t entry;
        DeferredTls callbacks;
    } start{loaded, address, image.deferredTls};
    Handle thread{CreateThread(nullptr, stack, [](LPVOID parameter) -> DWORD {
        const auto& start = *static_cast<TitleStart*>(parameter);
        const HRESULT attach = AttachExecutableTls(start.module, start.callbacks);
        if (FAILED(attach)) return ReportFailure(L"Attach title TLS", attach);
        using Entry = DWORD (WINAPI*)(LPVOID);
        return reinterpret_cast<Entry>(start.entry)(nullptr);
    }, &start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)};
    if (!thread.value) return ReportFailure(L"Start title main thread", Win32Failure());
    if (WaitForSingleObject(thread.value, INFINITE) != WAIT_OBJECT_0)
        return ReportFailure(L"Wait title main thread", Win32Failure());
    DWORD exitCode = 1;
    if (!GetExitCodeThread(thread.value, &exitCode))
        return ReportFailure(L"Read title main result", Win32Failure());
    return static_cast<int>(exitCode);
}
}
