#include "xgr_internal.h"
#include "xgr_title_storage.h"

#include <XPackage.h>
#include <mutex>
#include <unordered_map>

namespace xgr {
namespace {

// Only the locally mapped base package exists. Installation and marketplace
// operations retain their unsupported return values.
HRESULT ReadPackage(std::wstring_view id, const char* requested = nullptr,
                    std::u8string* root = nullptr) noexcept
{
    try {
        std::wstring path;
        if (id.empty() || !pc_compat::detail::ReadEnvWide(L"PC_COMPAT_PACKAGE_ROOT", path))
            return HRESULT_FROM_WIN32(APPMODEL_ERROR_NO_PACKAGE);
        const std::filesystem::path packageRoot(std::move(path));
        if (!packageRoot.is_absolute()) return E_INVALIDARG;
        // Use the extended name for the host probe only. The mount path is
        // still the configured title-visible spelling, including its encoding.
        std::filesystem::path extendedRoot;
        const wchar_t* probePath = packageRoot.c_str();
        if (packageRoot.native().size() >= MAX_PATH) {
            std::error_code error;
            extendedRoot = pc_compat::ExtendedWin32FilePath(packageRoot, error);
            if (error) return HRESULT_FROM_WIN32(error.value());
            probePath = extendedRoot.c_str();
        }
        const DWORD attributes = GetFileAttributesW(probePath);
        if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
        if (requested) {
            // Local identifiers are ASCII. Reject mismatches before constructing the mount path.
            const std::string_view text(requested);
            if (text.size() != id.size()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            for (std::size_t index = 0; index < text.size(); ++index) {
                if (pc_compat::detail::AsciiLower(text[index]) !=
                    static_cast<char>(pc_compat::detail::WideAsciiLower(id[index]))) {
                    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                }
            }
        }
        if (root) *root = packageRoot.u8string();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT MatchLocalPackage(const char* requested, std::u8string* root = nullptr) noexcept
{
    if (!requested) return E_INVALIDARG;
    LocalPackageIdBuffer idBuffer;
    return ReadPackage(ReadLocalPackageId(idBuffer), requested, root);
}

HRESULT WINAPI PackageGetIdentifier(StubObject*, std::size_t size, char* buffer) noexcept
{
    if (!buffer) return E_POINTER;
    LocalPackageIdBuffer idBuffer;
    const auto id = ReadLocalPackageId(idBuffer);
    const HRESULT hr = ReadPackage(id);
    if (FAILED(hr)) return hr;
    if (size <= id.size()) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    CopyLocalPackageId(id, buffer);
    return S_OK;
}

bool WINAPI PackageIsPackaged(StubObject*) noexcept
{
    LocalPackageIdBuffer idBuffer;
    return SUCCEEDED(ReadPackage(ReadLocalPackageId(idBuffer)));
}

HRESULT WINAPI PackageFindChunkAvailability(StubObject*, const char* id, std::uint32_t count,
    XPackageChunkSelector* selectors, XPackageChunkAvailability* availability) noexcept
{
    if (!availability) return E_POINTER;
    *availability = XPackageChunkAvailability::Unavailable;
    if (count && !selectors) return E_INVALIDARG;
    const HRESULT hr = MatchLocalPackage(id);
    if (FAILED(hr)) return hr;
    *availability = XPackageChunkAvailability::Ready;
    return S_OK;
}

HRESULT WINAPI PackageGetKind(StubObject*, const char* id, XPackageKind* kind) noexcept
{
    if (!kind) return E_POINTER;
    const HRESULT hr = MatchLocalPackage(id);
    if (SUCCEEDED(hr)) *kind = XPackageKind::Game;
    return hr;
}

struct PackageMounts {
    std::mutex mutex;
    std::unordered_map<XPackageMountHandle, std::u8string> paths;
    std::uintptr_t nextHandle = 1;
};

PackageMounts& Mounts()
{
    static PackageMounts mounts;
    return mounts;
}

constexpr char kMountIdentity[] = "XPackageMountWithUi";
struct PackageMountOperation final : LocalAsyncOperation {
    std::u8string path;
    explicit PackageMountOperation(std::u8string value) : path(std::move(value)) {}

    HRESULT Run(std::size_t& size) override {
        size = sizeof(XPackageMountHandle);
        return S_OK;
    }
    HRESULT GetResult(void* buffer, std::size_t size) override {
        if (!buffer || size < sizeof(XPackageMountHandle)) return E_INVALIDARG;
        auto& mounts = Mounts();
        std::lock_guard lock(mounts.mutex);
        const auto handle = reinterpret_cast<XPackageMountHandle>(mounts.nextHandle++);
        mounts.paths.emplace(handle, std::move(path));
        *static_cast<XPackageMountHandle*>(buffer) = handle;
        return S_OK;
    }
};

HRESULT WINAPI PackageMountAsync(StubObject*, const char* id, XAsyncBlockLayout* async) noexcept
{
    std::u8string root;
    const HRESULT hr = MatchLocalPackage(id, &root);
    if (FAILED(hr)) return hr;
    auto op = std::unique_ptr<PackageMountOperation>(new (std::nothrow) PackageMountOperation(std::move(root)));
    if (!op) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(async, kMountIdentity, kMountIdentity, std::move(op), false);
}

HRESULT WINAPI PackageMountResult(StubObject*, XAsyncBlockLayout* async, XPackageMountHandle* out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    return GetLocalAsyncResult(async, kMountIdentity, sizeof(*out), out);
}

HRESULT WINAPI PackageGetMountPathSize(StubObject*, XPackageMountHandle handle, std::size_t* out) noexcept
{
    if (!out) return E_POINTER;
    *out = 0;
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    const auto it = mounts.paths.find(handle);
    if (it == mounts.paths.end()) return E_HANDLE;
    *out = it->second.size() + 1;
    return S_OK;
}

HRESULT WINAPI PackageGetMountPath(StubObject*, XPackageMountHandle handle,
                                    std::size_t size, char* buffer) noexcept
{
    if (!buffer) return E_POINTER;
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    const auto it = mounts.paths.find(handle);
    if (it == mounts.paths.end()) return E_HANDLE;
    const auto required = it->second.size() + 1;
    if (size < required) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buffer, it->second.c_str(), required);
    return S_OK;
}

void WINAPI PackageCloseMount(StubObject*, XPackageMountHandle handle) noexcept
{
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    mounts.paths.erase(handle);
}

} // namespace

void** PackageVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) return nullptr;
        // SDK 261000 xbox/lib/x64/xgameruntime.lib, XPackage dispatch wrappers.
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&PackageGetIdentifier);
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&PackageIsPackaged);
        slots[0x60 / sizeof(void*)] = reinterpret_cast<void*>(&PackageFindChunkAvailability);
        slots[0xC0 / sizeof(void*)] = reinterpret_cast<void*>(&PackageGetMountPathSize);
        slots[0xC8 / sizeof(void*)] = reinterpret_cast<void*>(&PackageGetMountPath);
        slots[0xD0 / sizeof(void*)] = reinterpret_cast<void*>(&PackageCloseMount);
        slots[0x128 / sizeof(void*)] = reinterpret_cast<void*>(&PackageMountAsync);
        slots[0x130 / sizeof(void*)] = reinterpret_cast<void*>(&PackageMountResult);
        slots[0x148 / sizeof(void*)] = reinterpret_cast<void*>(&PackageGetKind);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
