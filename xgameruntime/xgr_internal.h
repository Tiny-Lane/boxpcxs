#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>

namespace xgr {

constexpr std::size_t kStubSlots = 0x1000 / sizeof(void*);
constexpr std::size_t kTracedSlots = 128;

// Derived from SDK 261000 xgameruntime.lib g_queryApiImpl symbol.
using QueryApiFn = HRESULT (WINAPI*)(const GUID&, const GUID&, void**);

struct StubObject
{
    void** vtable;
    GUID iid;
    LONG refs;
    const char* tag;
};

// Canonical user handle object. The first three fields keep their original
// offsets because GameSave user resolution compares handle pointers with
// &g_fakeUser and reads g_fakeUser.xuid for the first slot. The remaining
// fields are guarded by the user-table mutex in xgr_user.cpp; they are never
// used to validate an unknown pointer (validation is by registry pointer
// equality), so a fabricated handle cannot cause a dereference.
// state uses XUserState values: 0 SignedIn, 1 SigningOut, 2 SignedOut.
struct FakeUserObject
{
    std::uint32_t magic;
    std::uint64_t xuid;
    std::uint64_t localId;
    std::uint32_t state = 2;
    std::uint32_t slotIndex = 0;
    LONG refCount = 0;
    std::uint32_t active = 0;
    std::uint32_t isGuest = 0;
    char gamertag[128]{};
};

struct XAsyncBlockLayout
{
    void* queue;
    void* context;
    void(WINAPI* callback)(XAsyncBlockLayout*);
    unsigned char internal[32];
};

extern FakeUserObject g_fakeUser;

// Process-local user-table query (xgr_user.cpp). The handle pointer is only
// compared with registered canonical pointers and is never dereferenced, so
// an unknown pointer is safe to classify. S_OK is returned only for
// SignedIn. SignedOutReferenced and Released both return
// HRESULT_FROM_WIN32(ERROR_NOT_FOUND), matching the existing user-table
// precedent in ValidateUserLocked (xgr_user.cpp), and remain distinguishable
// through kind. NotRegistered (including a null handle) returns E_INVALIDARG
// and leaves xuid at zero.
enum class UserHandleKind : std::uint32_t
{
    NotRegistered,
    SignedIn,
    SignedOutReferenced,
    Released,
};
std::uint64_t DefaultUserXuid() noexcept;
HRESULT LookupRegisteredUserXuid(void* handle, std::uint64_t& xuid,
                                 UserHandleKind& kind) noexcept;

inline constexpr GUID kIidAsyncApi{0x073B7DCB, 0x1FCF, 0x4030,
                                   {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};
inline constexpr GUID kIidUsers{0x01ACD177, 0x91F9, 0x4763,
                                {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
inline constexpr GUID kIidUsers2{0xCEF4FAC0, 0x7676, 0x4A94,
                                 {0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74}};
inline constexpr GUID kIidGameUi{0xEAF669DF, 0x5542, 0x4590,
                                 {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
inline constexpr GUID kIidGameUiClass{0xDFCD4649, 0x4FF8, 0x4043,
                                      {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
inline constexpr GUID kIidGameSave{0x1BFFF3AF, 0xF14A, 0x40A3,
                                   {0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9}};
inline constexpr GUID kIidGameSaveProvider{0xBBFBDCC7, 0xBFE7, 0x409B,
                                           {0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D}};
inline constexpr GUID kIidPackage{0x0B9D556E, 0xAB70, 0x43F4,
                                  {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}};
inline constexpr GUID kIidDisplayMode{0x35F07670, 0x706E, 0x4BFB,
                                      {0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3}};
inline constexpr GUID kIidNetworking{0xBF2346B2, 0x39AF, 0x4658,
                                     {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
inline constexpr GUID kIidPersistentLocalStorage{0x41A4E10C, 0x5A7E, 0x41D9,
                                                 {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};
inline constexpr GUID kIidGameAccessibility{0xD722B373, 0x8C4D, 0x4692,
                                            {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
inline constexpr GUID kIidStore{0xB09D803C, 0x2414, 0x4A05,
                                {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
inline constexpr GUID kIidStore2{0x2D42FEA5, 0xE71D, 0x4B76,
                                 {0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D}};
inline constexpr GUID kIidAnalyticsInfo{0xB884675D, 0xB738, 0x4A9C,
                                        {0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B}};

inline bool SameGuid(const GUID& a, const GUID& b) noexcept
{
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

// Runtime dispatch, environment toggles, and diagnostics (xgameruntime.cpp).
bool Enabled(const wchar_t* name) noexcept;
bool TracingEnabled() noexcept;
bool MockEnabled() noexcept;
void Trace(const char* format, ...) noexcept;
bool EnsureReal() noexcept;
QueryApiFn GetRealQueryApi() noexcept;

// Async completion and shared COM stub vtable builders (xgr_async.cpp).
// Shared typed operation contract (Agent01/02): native Begin owns a unique
// context, identity must match the Result call. Work is invoked only after
// Begin succeeds. Cleanup destroys unclaimed payload/handles; GetResult
// transfers ownership only on successful packing. No secondary payload cache.
struct LocalAsyncOperation
{
    virtual ~LocalAsyncOperation() = default;
    virtual HRESULT Run(std::size_t& resultSize) = 0;
    virtual HRESULT GetResult(void* buffer, std::size_t bufferSize) = 0;
};
HRESULT StartLocalAsyncOperation(XAsyncBlockLayout* async, const void* identity,
                                 const char* identityName,
                                 std::unique_ptr<LocalAsyncOperation> operation,
                                 bool scheduleWork = true) noexcept;
HRESULT GetLocalAsyncResult(XAsyncBlockLayout* async, const void* identity,
                            std::size_t bufferSize, void* buffer,
                            std::size_t* bufferUsed = nullptr) noexcept;
// Non-consuming typed size query for UI payloads; status-only mocks share native status.
HRESULT GetLocalAsyncResultSize(XAsyncBlockLayout* async, const void* identity,
                                std::size_t* resultSize) noexcept;
HRESULT GetLocalAsyncStatusOnly(XAsyncBlockLayout* async) noexcept;
HRESULT StartLocalStatusOperation(XAsyncBlockLayout* async, const char* identity) noexcept;
HRESULT ScheduleAsyncCompletion(XAsyncBlockLayout* async, HRESULT resultHr = S_OK,
                                std::size_t resultSize = 0) noexcept;
// Each event registration owns a duplicate through the final submission.
HRESULT DuplicateTaskQueue(void* queue, void** copy) noexcept;
void CloseTaskQueue(void* queue) noexcept;
// Submits a plain callback to a retained XTaskQueueHandle through the
// real IAsyncApi (SDK 261000 XTaskQueueSubmitCallback wrapper dispatches
// slot 0x90). Used by XUser change-event dispatch in xgr_user.cpp.
HRESULT SubmitTaskQueueCallback(void* queue, void* context,
                                void(CALLBACK* callback)(void*, bool)) noexcept;

// Fixed SDK result payloads share the same native completion and identity
// checks as the variable-size providers.
template <typename T>
HRESULT StartLocalValueResult(XAsyncBlockLayout* async, const char* identity, T value) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    struct Operation final : LocalAsyncOperation {
        T value;
        explicit Operation(T sent) noexcept : value(sent) {}
        HRESULT Run(std::size_t& size) override {
            size = sizeof(T);
            return S_OK;
        }
        HRESULT GetResult(void* buffer, std::size_t size) override {
            if (!buffer || size < sizeof(T)) return E_INVALIDARG;
            std::memcpy(buffer, &value, sizeof(T));
            return S_OK;
        }
    };
    auto operation = std::unique_ptr<Operation>(new (std::nothrow) Operation(value));
    if (!operation) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(async, identity, identity, std::move(operation), false);
}
void** AllocateTracedVtable() noexcept;
void** StubVtable() noexcept;
bool IsGameSaveHandle(const void* candidate) noexcept;
void FinalizeReadOnlyVtable(void** slots) noexcept;

// Subsystem COM vtables.
void** UiVtable() noexcept;         // xgr_gameui.cpp
void** UsersVtable() noexcept;      // xgr_user.cpp
void** Users2Vtable() noexcept;     // xgr_user.cpp
void** GameSaveVtable() noexcept;   // xgr_gamesave.cpp
void** NetworkingVtable() noexcept; // xgr_services.cpp
void** PlsVtable() noexcept;        // xgr_services.cpp
void** PackageVtable() noexcept;    // xgr_package.cpp
void** StoreVtable() noexcept;      // xgr_services.cpp
void** AnalyticsInfoVtable() noexcept; // xgr_system.cpp
void** DisplayModeVtable() noexcept;   // xgameruntime.cpp

// Main-module IAT hooks for GDK XSystemGetDeviceType / console memory reporting (xgr_system.cpp).
void InstallNativeSystemProfileOnAttach() noexcept;
void InitializeTitleHooks() noexcept;
void TraceTitleHookSummary() noexcept;

} // namespace xgr
