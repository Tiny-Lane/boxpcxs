#include "xgr_internal.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <XUser.h>

namespace xgr {

// First slot identity is preserved exactly. GameSave storage resolves a
// null handle or a handle equal to &g_fakeUser to g_fakeUser.xuid under
// __gs_namespaces/<uid>/, so changing this value would orphan existing saves.
FakeUserObject g_fakeUser{0x55534552u, 0x000901F012345678ULL, 0x0000000100000001ULL};

namespace {

// ---------------------------------------------------------------------------
// Virtual Xbox users (IUsers: 01ACD177 / IUsers2: CEF4FAC0).
//
// Prevents System32 xgameruntime from invoking GamingServices / Xal sign-in
// UI by presenting already signed-in adult Xbox Live profiles. Multiple
// profiles coexist in a process-local table; slot 0 keeps the historical
// identity above so existing GameSave namespaces remain reachable.
//
// Slot offsets below were verified against the SDK 261000
// xgameruntime.lib wrappers (each wrapper loads the interface object and
// calls [rax + offset]); they are not inferred from XUser.h declaration
// order. Verified offsets include Compare 0x28, GetMaxUsers 0x30,
// AddByIdWithUi 0x128/0x130, IsSignOutPresent 0x178, SignOut 0x180/0x188,
// RegisterForChangeEvent 0x108 and UnregisterForChangeEvent 0x110.
//
// Deterministic slot derivation (restart-stable, zero-based slot index i):
//   XUID     = 0x000901F012345678 + i
//   LocalId  = 0x0000000100000001 + i
//   Gamertag = "Player" for i == 0, otherwise "Player" + decimal(i + 1)
// Collisions with an already active slot increment only the colliding
// numeric identifier until it is unique among active slots.
// Optional per-slot environment overrides, read at slot creation:
//   PC_COMPAT_XUSER_SLOT<i>_XUID       (decimal, or hex with 0x prefix)
//   PC_COMPAT_XUSER_SLOT<i>_LOCAL_ID   (decimal, or hex with 0x prefix)
//   PC_COMPAT_XUSER_SLOT<i>_GAMERTAG   (UTF-8 text, truncated to fit)
// ---------------------------------------------------------------------------

constexpr std::uint32_t kUserMagic = 0x55534552u;
constexpr std::uint64_t kFirstXuid = 0x000901F012345678ULL;
constexpr std::uint64_t kFirstLocalId = 0x0000000100000001ULL;
// Process-table capacity returned by XUserGetMaxUsers (slot 0x30). Slots are
// reused after sign-out or final close, so this bounds simultaneous slots,
// not the cumulative number of sign-ins over the process lifetime.
constexpr std::uint32_t kMaxLocalUsers = 16;
constexpr std::uint32_t kStateSignedIn = 0;
constexpr std::uint32_t kStateSigningOut = 1;
constexpr std::uint32_t kStateSignedOut = 2;

HRESULT HrNotFound() noexcept
{
    // Existing repository precedent: UsersFindById/FindByLocalId unknown IDs.
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

struct FakeTokenAndSignatureData
{
    std::size_t tokenSize;
    std::size_t signatureSize;
    const char* token;
    const char* signature;
};

constexpr char kFakeTokenStr[] = "XBL3.0 x=1234567890;offline_pc_compat_token";
constexpr char kFakeSigStr[] = "offline_pc_compat_signature";
constexpr std::size_t kTokSigBufBytes =
    sizeof(FakeTokenAndSignatureData) + sizeof(kFakeTokenStr) + sizeof(kFakeSigStr);
constexpr char kAddUserIdentity[] = "XUserAdd";
constexpr char kAddByIdIdentity[] = "XUserAddByIdWithUi";
constexpr char kSignOutIdentity[] = "XUserSignOut";
constexpr char kResolvePrivilegeIdentity[] = "XUserResolvePrivilegeWithUi";
constexpr char kTokenIdentity[] = "XUserGetTokenAndSignature";
constexpr char kGamerPictureIdentity[] = "XUserGetGamerPicture";

struct ChangeRegistration
{
    std::uint64_t token;
    void* queue{};
    void* context;
    XUserChangeEventCallback* callback;
    bool removed{};
    unsigned running{};
    std::condition_variable idle;

    ~ChangeRegistration() { CloseTaskQueue(queue); }
};

struct UserTable
{
    std::mutex mutex;
    // Canonical slot objects in slot-index order. Objects are retained after
    // final close as tombstones (active == 0) so stale handle values are
    // recognised by pointer equality without dereferencing unknown pointers,
    // and slots can be reused deterministically. Slot 0 is &g_fakeUser.
    std::vector<FakeUserObject*> users{&g_fakeUser};
    bool defaultAcquired{};
    std::vector<std::shared_ptr<ChangeRegistration>> registrations;
    std::uint64_t nextToken{1};
    bool slot0Ready{false};
};

UserTable& Table() noexcept
{
    static auto* table = new UserTable();
    return *table;
}

bool ReadSlotEnvU64(std::uint32_t slot, const wchar_t* suffix, std::uint64_t& out) noexcept
{
    try {
        const std::wstring name =
            L"PC_COMPAT_XUSER_SLOT" + std::to_wstring(slot) + suffix;
        wchar_t buffer[64]{};
        const DWORD length = GetEnvironmentVariableW(name.c_str(), buffer, _countof(buffer));
        if (length == 0 || length >= _countof(buffer)) return false;
        wchar_t* end = nullptr;
        if (buffer[0] < L'0' || buffer[0] > L'9') return false;
        errno = 0;
        const int base = buffer[0] == L'0' && (buffer[1] == L'x' || buffer[1] == L'X') ? 16 : 10;
        const auto value = std::wcstoull(buffer, &end, base);
        if (!value || errno == ERANGE) return false;
        if (end == buffer || *end != L'\0') return false;
        out = static_cast<std::uint64_t>(value);
        return true;
    } catch (...) {
        return false;
    }
}

bool ReadSlotEnvGamertag(std::uint32_t slot, char* buffer, std::size_t bufferSize) noexcept
{
    try {
        const std::wstring name =
            L"PC_COMPAT_XUSER_SLOT" + std::to_wstring(slot) + L"_GAMERTAG";
        wchar_t wide[128]{};
        const DWORD length = GetEnvironmentVariableW(name.c_str(), wide, _countof(wide));
        if (length == 0 || length >= _countof(wide)) return false;
        char utf8[sizeof(wide) * 2]{};
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide,
            static_cast<int>(length), utf8, sizeof(utf8), nullptr, nullptr);
        if (bytes <= 0) return false;
        auto copy = std::min<std::size_t>(static_cast<std::size_t>(bytes), bufferSize - 1);
        // Never leave the trailing code point half-encoded.
        while (copy && (utf8[copy] & 0xc0) == 0x80) --copy;
        std::memcpy(buffer, utf8, copy);
        buffer[copy] = 0;
        return copy != 0;
    } catch (...) {
        return false;
    }
}

void CopyTag(char* dst, const char* src) noexcept
{
    strcpy_s(dst, 128, src);
}

// Applies slot-0 defaults and environment overrides to g_fakeUser exactly
// once, before slot 0 is allocated or matched by a Find call.
void EnsureSlot0IdentityLocked() noexcept
{
    auto& table = Table();
    if (table.slot0Ready) return;
    table.slot0Ready = true;
    g_fakeUser.magic = kUserMagic;
    g_fakeUser.slotIndex = 0;
    std::uint64_t value = 0;
    if (ReadSlotEnvU64(0, L"_XUID", value)) g_fakeUser.xuid = value;
    if (ReadSlotEnvU64(0, L"_LOCAL_ID", value)) g_fakeUser.localId = value;
    if (!ReadSlotEnvGamertag(0, g_fakeUser.gamertag, sizeof(g_fakeUser.gamertag))) {
        CopyTag(g_fakeUser.gamertag, "Player");
    }
}

void IdentityForSlotLocked(std::uint32_t slot, bool hasRequestedXuid,
                           std::uint64_t requestedXuid, std::uint64_t& xuid,
                           std::uint64_t& localId, char* tag, std::size_t tagSize) noexcept
{
    xuid = kFirstXuid + slot;
    localId = kFirstLocalId + slot;
    if (slot == 0) {
        CopyTag(tag, "Player");
    } else {
        char derived[32]{};
        std::snprintf(derived, sizeof(derived), "Player%u", slot + 1);
        CopyTag(tag, derived);
    }
    std::uint64_t overrideValue = 0;
    if (ReadSlotEnvU64(slot, L"_XUID", overrideValue)) xuid = overrideValue;
    if (ReadSlotEnvU64(slot, L"_LOCAL_ID", overrideValue)) localId = overrideValue;
    (void)ReadSlotEnvGamertag(slot, tag, tagSize);
    if (hasRequestedXuid) xuid = requestedXuid;
}

FakeUserObject* FindRegisteredLocked(void* handle) noexcept
{
    for (FakeUserObject* user : Table().users) {
        if (user == handle) return user;
    }
    return nullptr;
}

bool HasActiveXuidLocked(std::uint64_t xuid, const FakeUserObject* exclude) noexcept
{
    for (const FakeUserObject* user : Table().users) {
        if (user != exclude && user->xuid == xuid) return true;
    }
    return false;
}

bool HasActiveLocalIdLocked(std::uint64_t localId, const FakeUserObject* exclude) noexcept
{
    for (const FakeUserObject* user : Table().users) {
        if (user != exclude && user->localId == localId) return true;
    }
    return false;
}

void MakeUniqueLocked(const FakeUserObject* self, std::uint64_t& xuid,
                      std::uint64_t& localId) noexcept
{
    while (!xuid || HasActiveXuidLocked(xuid, self)) ++xuid;
    while (!localId || HasActiveLocalIdLocked(localId, self)) ++localId;
}

void ReleaseRefLocked(FakeUserObject* user) noexcept
{
    if (user->refCount > 0) --user->refCount;
    if (user->refCount == 0) {
        user->active = 0;
        user->state = kStateSignedOut;
    }
}

void ReleaseUserRef(FakeUserObject* user) noexcept
{
    if (!user) return;
    std::lock_guard lock(Table().mutex);
    ReleaseRefLocked(user);
}

// Validates a handle by registry pointer equality only; an unknown pointer
// is never dereferenced. Returns E_INVALIDARG for null/unknown handles and
// HrNotFound() for a known slot whose final reference was closed. When
// requireSignedIn is set, a signed-out handle also returns HrNotFound().
HRESULT ValidateUserLocked(void* handle, bool requireSignedIn,
                           FakeUserObject** out) noexcept
{
    *out = nullptr;
    if (!handle) return E_INVALIDARG;
    FakeUserObject* user = FindRegisteredLocked(handle);
    if (!user) return E_INVALIDARG;
    if (user->active == 0 || user->refCount == 0) return HrNotFound();
    if (requireSignedIn && user->state != kStateSignedIn) return HrNotFound();
    *out = user;
    return S_OK;
}

// Pending work holds only a weak reference. Removal cancels it without
// requiring a manual queue to drain, and avoids a registration/queue cycle.
struct ChangeDispatchContext
{
    std::weak_ptr<ChangeRegistration> registration;
    XUserLocalId localId;
    XUserChangeEvent event;
};

struct ActiveChange
{
    ChangeRegistration* registration;
    ActiveChange* parent;
};
thread_local ActiveChange* currentChange{};

void DeliverChange(ChangeRegistration& reg, XUserLocalId localId, XUserChangeEvent event)
{
    {
        std::lock_guard lock(Table().mutex);
        if (reg.removed) return;
        ++reg.running;
    }
    ActiveChange active{&reg, currentChange};
    currentChange = &active;
    reg.callback(reg.context, localId, event);
    currentChange = active.parent;
    std::lock_guard lock(Table().mutex);
    if (--reg.running == 0) reg.idle.notify_all();
}

void CALLBACK DispatchChangeTrampoline(void* contextVoid, bool canceled)
{
    std::unique_ptr<ChangeDispatchContext> dispatch(static_cast<ChangeDispatchContext*>(contextVoid));
    if (canceled) return;
    if (auto reg = dispatch->registration.lock()) {
        DeliverChange(*reg, dispatch->localId, dispatch->event);
    }
}

void DispatchChange(std::uint64_t localIdValue, std::uint32_t eventValue) noexcept
{
    std::vector<std::shared_ptr<ChangeRegistration>> snapshot;
    try {
        std::lock_guard lock(Table().mutex);
        snapshot = Table().registrations;
    } catch (...) {
        return;
    }
    const XUserLocalId localId{localIdValue};
    const auto event = static_cast<XUserChangeEvent>(eventValue);
    for (const auto& reg : snapshot) {
        if (!reg->queue) {
            DeliverChange(*reg, localId, event);
            continue;
        }
        auto* dispatch = new (std::nothrow) ChangeDispatchContext{reg, localId, event};
        if (!dispatch) continue;
        const HRESULT hr = SubmitTaskQueueCallback(reg->queue, dispatch, &DispatchChangeTrampoline);
        if (FAILED(hr)) {
            delete dispatch;
            if (TracingEnabled()) Trace("Users::change-event submit failed hr=0x%08lX", DWORD(hr));
        }
    }
}

HRESULT CreateSlotLocked(std::uint32_t slot, bool hasRequestedXuid,
                         std::uint64_t requestedXuid, FakeUserObject** out,
                         bool* transitioned) noexcept
{
    *out = nullptr;
    *transitioned = false;
    auto* user = new (std::nothrow) FakeUserObject();
    if (!user) return E_OUTOFMEMORY;
    std::uint64_t xuid = 0;
    std::uint64_t localId = 0;
    char tag[128]{};
    IdentityForSlotLocked(slot, hasRequestedXuid, requestedXuid, xuid, localId, tag,
                          sizeof(tag));
    MakeUniqueLocked(user, xuid, localId);
    user->magic = kUserMagic;
    user->xuid = xuid;
    user->localId = localId;
    user->state = kStateSignedIn;
    user->slotIndex = slot;
    user->refCount = 1;
    user->active = 1;
    user->isGuest = 0;
    CopyTag(user->gamertag, tag);
    try {
        Table().users.push_back(user);
    } catch (...) {
        delete user;
        return E_OUTOFMEMORY;
    }
    *out = user;
    *transitioned = true;
    return S_OK;
}

void ReviveLocked(FakeUserObject* user, bool* transitioned) noexcept
{
    if (user == &g_fakeUser) Table().defaultAcquired = true;
    *transitioned = (user->state != kStateSignedIn || user->active == 0);
    if (user->active != 0 && user->refCount > 0) {
        ++user->refCount;
    } else {
        user->refCount = 1;
    }
    user->active = 1;
    user->state = kStateSignedIn;
}

// Plain Add preference: lowest signed-out active slot, then lowest released
// slot (identity kept), then the lowest never-used slot. AddByIdWithUi with
// an unknown XUID prefers a never-used slot with that XUID, then a released
// slot re-identified to that XUID; it never hijacks a signed-out slot whose
// handle is still held. Exceeding kMaxLocalUsers fails with E_OUTOFMEMORY,
// following the fixed-capacity precedent in xgr_async.cpp.
HRESULT AllocateUserLocked(bool byId, std::uint64_t requestedXuid,
                           FakeUserObject** out, bool* transitioned) noexcept
{
    *out = nullptr;
    *transitioned = false;
    auto& table = Table();
    // Reserve slot zero even when an explicit non-default XUID signs
    // in first. Its identity owns the null GameSave namespace for life.
    EnsureSlot0IdentityLocked();
    if (byId) {
        for (FakeUserObject* user : table.users) {
            if (user->xuid == requestedXuid) {
                if (user->state == kStateSigningOut) return HrNotFound();
                ReviveLocked(user, transitioned);
                *out = user;
                return S_OK;
            }
        }
        if (table.users.size() < kMaxLocalUsers) {
            return CreateSlotLocked(static_cast<std::uint32_t>(table.users.size()),
                                    true, requestedXuid, out, transitioned);
        }
        for (FakeUserObject* user : table.users) {
            if (user == &g_fakeUser || user->active != 0) continue;
            std::uint64_t xuid = 0;
            std::uint64_t localId = 0;
            char tag[128]{};
            IdentityForSlotLocked(user->slotIndex, true, requestedXuid, xuid, localId, tag,
                                  sizeof(tag));
            MakeUniqueLocked(user, xuid, localId);
            user->xuid = xuid;
            user->localId = localId;
            CopyTag(user->gamertag, tag);
            ReviveLocked(user, transitioned);
            *out = user;
            return S_OK;
        }
        return E_OUTOFMEMORY;
    }
    for (FakeUserObject* user : table.users) {
        if (user->active != 0 && user->state == kStateSignedOut) {
            ReviveLocked(user, transitioned);
            *out = user;
            return S_OK;
        }
    }
    for (FakeUserObject* user : table.users) {
        if (user->active == 0) {
            ReviveLocked(user, transitioned);
            *out = user;
            return S_OK;
        }
    }
    if (table.users.size() >= kMaxLocalUsers) return E_OUTOFMEMORY;
    return CreateSlotLocked(static_cast<std::uint32_t>(table.users.size()), false, 0, out,
                            transitioned);
}

struct AddUserOperation final : LocalAsyncOperation {
    FakeUserObject* user{};
    bool byId;
    std::uint64_t requestedXuid;
    bool transferred{false};
    AddUserOperation(bool explicitId, std::uint64_t id) noexcept
        : byId(explicitId), requestedXuid(id)
    {
    }
    ~AddUserOperation() override
    {
        // The reserved reference is released only when GetResult did not
        // transfer ownership to the caller.
        if (user && !transferred) ReleaseUserRef(user);
    }
    HRESULT Run(std::size_t& resultSize) override
    {
        // Commit only after XAsyncBegin accepted the block. A failed Begin
        // must not sign a referenced, previously signed-out profile back in.
        bool dispatchSignedIn = false;
        std::uint64_t localId = 0;
        {
            std::lock_guard lock(Table().mutex);
            const HRESULT hr = AllocateUserLocked(byId, requestedXuid, &user, &dispatchSignedIn);
            if (FAILED(hr)) return hr;
            localId = user->localId;
        }
        resultSize = sizeof(user);
        if (dispatchSignedIn) {
            DispatchChange(localId, static_cast<std::uint32_t>(XUserChangeEvent::SignedInAgain));
        }
        return S_OK;
    }
    HRESULT GetResult(void* buffer, std::size_t size) override
    {
        if (!buffer || size < sizeof(user)) return E_INVALIDARG;
        std::memcpy(buffer, &user, sizeof(user));
        transferred = true;
        return S_OK;
    }
};

struct SignOutOperation final : LocalAsyncOperation {
    FakeUserObject* user;
    explicit SignOutOperation(FakeUserObject* sent) noexcept : user(sent) {}
    ~SignOutOperation() override { ReleaseUserRef(user); }
    HRESULT Run(std::size_t& resultSize) override
    {
        resultSize = 0;
        std::uint64_t localId = 0;
        {
            std::lock_guard lock(Table().mutex);
            if (user->state != kStateSignedIn) return HrNotFound();
            user->state = kStateSigningOut;
            localId = user->localId;
        }
        DispatchChange(localId, static_cast<std::uint32_t>(XUserChangeEvent::SigningOut));
        {
            std::lock_guard lock(Table().mutex);
            user->state = kStateSignedOut;
        }
        DispatchChange(localId, static_cast<std::uint32_t>(XUserChangeEvent::SignedOut));
        // Cleanup may run after GetResult. The operation no longer needs
        // its reference once both events have been published.
        ReleaseUserRef(user);
        user = nullptr;
        return S_OK;
    }
    HRESULT GetResult(void*, std::size_t) override { return E_NOTIMPL; }
};

HRESULT StartAddOperation(XAsyncBlockLayout* async, const char* identity, bool byId,
                          std::uint64_t requestedXuid) noexcept
{
    auto operation = std::unique_ptr<AddUserOperation>(
        new (std::nothrow) AddUserOperation(byId, requestedXuid));
    if (!operation) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(async, identity, identity, std::move(operation), false);
}

struct TokenResultOperation final : LocalAsyncOperation {
    HRESULT Run(std::size_t& resultSize) override {
        resultSize = kTokSigBufBytes;
        return S_OK;
    }
    HRESULT GetResult(void* buffer, std::size_t size) override {
        if (!buffer || size < kTokSigBufBytes) return E_INVALIDARG;
        char* token = static_cast<char*>(buffer) + sizeof(FakeTokenAndSignatureData);
        char* signature = token + sizeof(kFakeTokenStr);
        std::memcpy(token, kFakeTokenStr, sizeof(kFakeTokenStr));
        std::memcpy(signature, kFakeSigStr, sizeof(kFakeSigStr));
        const FakeTokenAndSignatureData result{sizeof(kFakeTokenStr), sizeof(kFakeSigStr), token, signature};
        std::memcpy(buffer, &result, sizeof(result));
        return S_OK;
    }
};

std::uint64_t WINAPI UsersDuplicateHandle(StubObject*, void* handle, void** outUser)
{
    if (!outUser) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outUser = nullptr;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    ++user->refCount;
    *outUser = user;
    return S_OK;
}

std::uint64_t WINAPI UsersCloseHandle(StubObject*, void* handle)
{
    // XUserCloseHandle is void in the SDK, so an unknown or already-closed
    // handle cannot report failure here; only a registered live slot's
    // reference count is decremented.
    if (!handle) return S_OK;
    std::lock_guard lock(Table().mutex);
    if (FakeUserObject* user = FindRegisteredLocked(handle)) {
        ReleaseRefLocked(user);
    }
    return S_OK;
}

// The SDK 261000 XUserCompare wrapper returns the internal slot's eax
// directly as int32_t and passes no output pointer, so comparison is by
// user identity (XUID, then LocalId) and unknown handles compare by pointer
// value without being dereferenced. Null sorts before any handle.
std::int32_t WINAPI UsersCompare(StubObject*, void* u1, void* u2)
{
    if (u1 == u2) return 0;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* a = FindRegisteredLocked(u1);
    FakeUserObject* b = FindRegisteredLocked(u2);
    if (a && b) {
        if (a->xuid != b->xuid) return a->xuid < b->xuid ? -1 : 1;
        if (a->localId != b->localId) return a->localId < b->localId ? -1 : 1;
        return 0;
    }
    if (!u1) return -1;
    if (!u2) return 1;
    return std::less<void*>{}(u1, u2) ? -1 : 1;
}

HRESULT WINAPI UsersGetMaxUsers(StubObject*, std::uint32_t* maxUsers)
{
    if (!maxUsers) return E_POINTER;
    *maxUsers = kMaxLocalUsers;
    return S_OK;
}

std::uint64_t WINAPI UsersAddAsync(StubObject*, std::uint32_t options, XAsyncBlockLayout* async)
{
    if (TracingEnabled()) {
        Trace("Users::XUserAddAsync options=0x%X async=%p cb=%p -> allocate next slot",
              options, static_cast<void*>(async),
              async ? reinterpret_cast<void*>(async->callback) : nullptr);
    }
    if (!async) return static_cast<std::uint64_t>(E_INVALIDARG);
    constexpr auto defaults = static_cast<std::uint32_t>(XUserAddOptions::AddDefaultUserSilently) |
                              static_cast<std::uint32_t>(XUserAddOptions::AddDefaultUserAllowingUI);
    constexpr auto allowed = defaults | static_cast<std::uint32_t>(XUserAddOptions::AllowGuests);
    if ((options & ~allowed) || (options & defaults) == defaults)
        return static_cast<std::uint64_t>(E_INVALIDARG);
    const bool useDefault = (options & defaults) != 0;
    return static_cast<std::uint64_t>(StartAddOperation(
        async, kAddUserIdentity, useDefault, useDefault ? DefaultUserXuid() : 0));
}

std::uint64_t WINAPI UsersAddResult(StubObject*, XAsyncBlockLayout* async, void** newUser)
{
    if (!newUser) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *newUser = nullptr;
    const HRESULT hr = GetLocalAsyncResult(async, kAddUserIdentity, sizeof(*newUser), newUser);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    if (TracingEnabled()) {
        Trace("Users::XUserAddResult -> user=%p", *newUser);
    }
    return S_OK;
}

std::uint64_t WINAPI UsersAddByIdWithUiAsync(StubObject*, std::uint64_t id,
                                             XAsyncBlockLayout* async)
{
    if (!async || id == 0) return static_cast<std::uint64_t>(E_INVALIDARG);
    if (TracingEnabled()) {
        Trace("Users::XUserAddByIdWithUiAsync id=0x%llX -> allocate/find slot",
              static_cast<unsigned long long>(id));
    }
    return static_cast<std::uint64_t>(StartAddOperation(async, kAddByIdIdentity, true, id));
}

std::uint64_t WINAPI UsersAddByIdWithUiResult(StubObject*, XAsyncBlockLayout* async,
                                              void** newUser)
{
    if (!newUser) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *newUser = nullptr;
    const HRESULT hr = GetLocalAsyncResult(async, kAddByIdIdentity, sizeof(*newUser), newUser);
    return static_cast<std::uint64_t>(hr);
}

bool WINAPI UsersIsSignOutPresent(StubObject*)
{
    return true;
}

std::uint64_t WINAPI UsersSignOutAsync(StubObject*, void* handle, XAsyncBlockLayout* async)
{
    if (!async) return static_cast<std::uint64_t>(E_INVALIDARG);
    FakeUserObject* user = nullptr;
    {
        std::lock_guard lock(Table().mutex);
        const HRESULT hr = ValidateUserLocked(handle, true, &user);
        if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
        // Hold the slot across native Begin and reentrant change callbacks.
        ++user->refCount;
    }
    auto operation = std::unique_ptr<SignOutOperation>(
        new (std::nothrow) SignOutOperation(user));
    if (!operation) {
        ReleaseUserRef(user);
        return static_cast<std::uint64_t>(E_OUTOFMEMORY);
    }
    if (TracingEnabled()) {
        Trace("Users::XUserSignOutAsync user=%p -> SigningOut/SignedOut", handle);
    }
    return static_cast<std::uint64_t>(StartLocalAsyncOperation(
        async, kSignOutIdentity, kSignOutIdentity, std::move(operation), false));
}

std::uint64_t WINAPI UsersSignOutResult(StubObject*, XAsyncBlockLayout* async)
{
    return static_cast<std::uint64_t>(GetLocalAsyncResult(async, kSignOutIdentity, 0, nullptr));
}

HRESULT WINAPI UsersGetLocalId(StubObject*, XUserHandle handle, XUserLocalId* localId)
{
    if (!localId) return E_POINTER;
    localId->value = 0;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return hr;
    localId->value = user->localId;
    return S_OK;
}

HRESULT WINAPI UsersGetId(StubObject*, XUserHandle handle, std::uint64_t* userId)
{
    if (!userId) return E_POINTER;
    *userId = 0;
    std::uint64_t xuid = 0;
    {
        std::lock_guard lock(Table().mutex);
        FakeUserObject* user = nullptr;
        const HRESULT hr = ValidateUserLocked(handle, false, &user);
        if (FAILED(hr)) return hr;
        xuid = user->xuid;
    }
    *userId = xuid;
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users::XUserGetId -> 0x%llX", static_cast<unsigned long long>(xuid));
        }
    }
    return S_OK;
}

// GDKX Find calls take an ID by value and return an opaque user handle.
// They must never write the numeric ID to the handle output. A successful
// Find transfers a new reference (matching DuplicateHandle ownership); the
// canonical slot pointer is returned. When slot 0 has never been allocated,
// a Find for its identity allocates it signed-in, preserving the historical
// behaviour that the default identity was always findable.
HRESULT FindUser(bool byLocalId, std::uint64_t id, XUserHandle* out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    FakeUserObject* found = nullptr;
    std::uint64_t dispatchLocalId = 0;
    bool created = false;
    {
        std::lock_guard lock(Table().mutex);
        EnsureSlot0IdentityLocked();
        for (FakeUserObject* user : Table().users) {
            if (user->active == 0 || user->refCount == 0) continue;
            const std::uint64_t candidate = byLocalId ? user->localId : user->xuid;
            if (candidate == id) {
                found = user;
                break;
            }
        }
        if (found) {
            ++found->refCount;
        } else if (!Table().defaultAcquired) {
            const std::uint64_t slot0Id = byLocalId ? g_fakeUser.localId : g_fakeUser.xuid;
            if (id == slot0Id) {
                found = &g_fakeUser;
                ReviveLocked(found, &created);
                dispatchLocalId = found->localId;
            }
        }
    }
    if (found && created) {
        DispatchChange(dispatchLocalId,
                       static_cast<std::uint32_t>(XUserChangeEvent::SignedInAgain));
    }
    *out = reinterpret_cast<XUserHandle>(found);
    return found ? S_OK : HrNotFound();
}

HRESULT WINAPI UsersFindById(StubObject*, std::uint64_t id, XUserHandle* out) noexcept
{
    return FindUser(false, id, out);
}

HRESULT WINAPI UsersFindByLocalId(StubObject*, XUserLocalId id, XUserHandle* out) noexcept
{
    return FindUser(true, id.value, out);
}

std::uint64_t WINAPI UsersGetIsGuest(StubObject*, void* handle, bool* isGuest)
{
    if (!isGuest) return static_cast<std::uint64_t>(E_POINTER);
    *isGuest = false;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    *isGuest = user->isGuest != 0;
    return S_OK;
}

std::uint64_t WINAPI UsersGetState(StubObject*, void* handle, std::uint32_t* state)
{
    if (!state) return static_cast<std::uint64_t>(E_POINTER);
    *state = kStateSignedOut;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    *state = user->state;
    return S_OK;
}

std::uint64_t WINAPI UsersGetAgeGroup(StubObject*, void* handle, std::uint32_t* ageGroup)
{
    if (!ageGroup) return static_cast<std::uint64_t>(E_POINTER);
    *ageGroup = 0;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    *ageGroup = 3; // Adult for every virtual profile.
    return S_OK;
}

std::uint64_t WINAPI UsersCheckPrivilege(StubObject*, void* handle, std::uint32_t, std::uint32_t,
                                         bool* hasPrivilege, std::uint32_t* reason)
{
    if (reason) {
        *reason = 0xFFFFFFFFu; // XUserPrivilegeDenyReason::Unknown
    }
    if (!hasPrivilege) return static_cast<std::uint64_t>(E_POINTER);
    *hasPrivilege = false;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = nullptr;
    const HRESULT hr = ValidateUserLocked(handle, false, &user);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    if (user->state != kStateSignedIn) {
        // A signed-out user holds no privileges; this is an explicit denial,
        // not a successful grant.
        return S_OK;
    }
    *hasPrivilege = true;
    if (reason) {
        *reason = 0; // XUserPrivilegeDenyReason::None
    }
    return S_OK;
}

std::uint64_t WINAPI UsersResolvePrivilegeWithUiAsync(StubObject*, void* handle, std::uint32_t,
                                                      std::uint32_t priv, XAsyncBlockLayout* async)
{
    {
        std::lock_guard lock(Table().mutex);
        FakeUserObject* user = nullptr;
        const HRESULT hr = ValidateUserLocked(handle, true, &user);
        if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    }
    if (TracingEnabled()) {
        Trace("Users::XUserResolvePrivilegeWithUiAsync priv=0x%X -> virtual ok", priv);
    }
    return static_cast<std::uint64_t>(StartLocalStatusOperation(async, kResolvePrivilegeIdentity));
}

std::uint64_t WINAPI UsersResolvePrivilegeWithUiResult(StubObject*, XAsyncBlockLayout* async)
{
    return static_cast<std::uint64_t>(GetLocalAsyncResult(async, kResolvePrivilegeIdentity, 0, nullptr));
}

std::uint64_t WINAPI UsersGetTokenAndSignatureAsync(StubObject*, void* handle, std::uint32_t,
                                                    const char* method, const char* url,
                                                    std::size_t, const void*, std::size_t,
                                                    const void*, XAsyncBlockLayout* async)
{
    {
        std::lock_guard lock(Table().mutex);
        FakeUserObject* user = nullptr;
        const HRESULT hr = ValidateUserLocked(handle, true, &user);
        if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    }
    if (TracingEnabled()) {
        Trace("Users::XUserGetTokenAndSignatureAsync method=%s url=%s -> virtual ok",
              method ? method : "(null)", url ? url : "(null)");
    }
    auto op = std::unique_ptr<TokenResultOperation>(new (std::nothrow) TokenResultOperation);
    if (!op) return static_cast<std::uint64_t>(E_OUTOFMEMORY);
    return static_cast<std::uint64_t>(StartLocalAsyncOperation(
        async, kTokenIdentity, kTokenIdentity, std::move(op), false));
}

std::uint64_t WINAPI UsersGetTokenAndSignatureResultSize(StubObject*, XAsyncBlockLayout* async,
                                                         std::size_t* bufferSize)
{
    return static_cast<std::uint64_t>(GetLocalAsyncResultSize(async, kTokenIdentity, bufferSize));
}

std::uint64_t WINAPI UsersGetTokenAndSignatureResult(StubObject*, XAsyncBlockLayout* async,
                                                     std::size_t bufferSize, void* buffer,
                                                     void** ptrToBuffer, std::size_t* bufferUsed)
{
    if (!ptrToBuffer) return static_cast<std::uint64_t>(E_POINTER);
    *ptrToBuffer = nullptr;
    const HRESULT hr = GetLocalAsyncResult(async, kTokenIdentity, bufferSize, buffer, bufferUsed);
    if (SUCCEEDED(hr)) *ptrToBuffer = buffer;
    return static_cast<std::uint64_t>(hr);
}

// ---------------------------------------------------------------------------
// Gamer picture (IUsers 0x80/0x88/0x90).
//
// Supply the signed-in profile's offline artwork through the same typed XAsync
// buffer contract as the Xbox SDK wrapper.
// ---------------------------------------------------------------------------

// A 32x32 RGBA tile encoded as PNG. Supply an encoded image through the
// SDK buffer API so callers can pass it directly to their texture decoder.
constexpr std::array<std::uint8_t, 116> kGamerPicture{
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7a, 0x7a, 0xf4, 0x00, 0x00, 0x00,
    0x3b, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0xed, 0xd7, 0x31, 0x15, 0x00,
    0x20, 0x0c, 0x43, 0xc1, 0x8a, 0x43, 0x1a, 0x0a, 0xd1, 0x11, 0x0f, 0xf0,
    0xaa, 0xa2, 0x0c, 0x37, 0xfc, 0xcc, 0xb7, 0xa6, 0x92, 0xdc, 0xc9, 0xaa,
    0x67, 0xed, 0x33, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x3f, 0x80, 0xc9, 0x7b, 0xfe, 0x00,
    0xd1, 0x62, 0xf4, 0xef, 0x67, 0x94, 0x53, 0x85, 0x00, 0x00, 0x00, 0x00,
    0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};

struct GamerPictureOperation final : LocalAsyncOperation {
    HRESULT Run(std::size_t& resultSize) override {
        resultSize = kGamerPicture.size();
        return S_OK;
    }
    HRESULT GetResult(void* buffer, std::size_t size) override {
        if (!buffer || size < kGamerPicture.size()) return E_INVALIDARG;
        std::memcpy(buffer, kGamerPicture.data(), kGamerPicture.size());
        return S_OK;
    }
};

HRESULT WINAPI UsersGetGamerPictureAsync(StubObject*, XUserHandle handle, XUserGamerPictureSize,
                                         XAsyncBlockLayout* async)
{
    {
        std::lock_guard lock(Table().mutex);
        FakeUserObject* user = nullptr;
        const HRESULT hr = ValidateUserLocked(handle, true, &user);
        if (FAILED(hr)) return hr;
    }
    if (TracingEnabled()) {
        Trace("Users::XUserGetGamerPictureAsync -> %zu-byte PNG", kGamerPicture.size());
    }
    auto op = std::unique_ptr<GamerPictureOperation>(new (std::nothrow) GamerPictureOperation);
    if (!op) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(async, kGamerPictureIdentity, kGamerPictureIdentity,
                                    std::move(op));
}

HRESULT WINAPI UsersGetGamerPictureResultSize(StubObject*, XAsyncBlockLayout* async,
                                              std::size_t* bufferSize) noexcept
{
    return GetLocalAsyncResultSize(async, kGamerPictureIdentity, bufferSize);
}

// The Xbox SDK 261000 wrapper passes the actual byte count and output address.
HRESULT WINAPI UsersGetGamerPictureResult(StubObject*, XAsyncBlockLayout* async, std::size_t size,
                                          void* pixels, std::size_t* used) noexcept
{
    return GetLocalAsyncResult(async, kGamerPictureIdentity, size, pixels, used);
}

HRESULT WINAPI UsersRegisterForChangeEvent(StubObject*, XTaskQueueHandle queue, void* context,
                                           XUserChangeEventCallback* callback,
                                           XTaskQueueRegistrationToken* token)
{
    if (!token) return E_POINTER;
    *token = {};
    if (!callback) return E_INVALIDARG;
    try {
        auto reg = std::make_shared<ChangeRegistration>();
        if (queue) {
            const HRESULT hr = DuplicateTaskQueue(queue, &reg->queue);
            if (FAILED(hr)) return hr;
        }
        reg->callback = callback;
        reg->context = context;
        std::lock_guard lock(Table().mutex);
        reg->token = Table().nextToken++;
        Table().registrations.push_back(reg);
        token->token = reg->token;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

bool WINAPI UsersUnregisterForChangeEvent(StubObject*, XTaskQueueRegistrationToken token, bool wait)
{
    // Release the queue only after dropping the lock. Any in-flight
    // callback may still call a user API or unregister itself recursively.
    std::shared_ptr<ChangeRegistration> reg;
    std::unique_lock lock(Table().mutex);
    auto& registrations = Table().registrations;
    for (auto it = registrations.begin(); it != registrations.end(); ++it) {
        if ((*it)->token != token.token) continue;
        reg = *it;
        registrations.erase(it);
        reg->removed = true;
        for (auto* call = currentChange; call; call = call->parent) {
            if (call->registration == reg.get()) return false;
        }
        if (wait) reg->idle.wait(lock, [&] { return reg->running == 0; });
        return reg->running == 0;
    }
    return false;
}

// Virtual profiles carry one base gamertag and no modern suffix, so Classic,
// Modern and UniqueModern return the base text and ModernSuffix returns the
// empty string. Truncation and the used count (including the terminating
// NUL) preserve the historical behaviour asserted by the smoke test.
std::uint64_t WINAPI UsersGetGamertag(StubObject*, void* handle, std::uint32_t component,
                                      std::size_t bufSize, char* buf, std::size_t* used)
{
    if (used) {
        *used = 0;
    }
    if (!buf || bufSize == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    char tag[128]{};
    {
        std::lock_guard lock(Table().mutex);
        FakeUserObject* user = nullptr;
        const HRESULT hr = ValidateUserLocked(handle, false, &user);
        if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
        CopyTag(tag, user->gamertag);
    }
    const char* text = nullptr;
    switch (component) {
    case 0: // XUserGamertagComponent::Classic
    case 1: // XUserGamertagComponent::Modern
    case 3: // XUserGamertagComponent::UniqueModern (no suffix configured)
        text = tag;
        break;
    case 2: // XUserGamertagComponent::ModernSuffix
        text = "";
        break;
    default:
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const std::size_t fullLen = std::strlen(text) + 1;
    std::size_t copyLen = (bufSize >= fullLen) ? fullLen : bufSize;
    while (copyLen > 1 && (text[copyLen - 1] & 0xc0) == 0x80) --copyLen;
    std::memcpy(buf, text, copyLen);
    buf[copyLen - 1] = '\0';
    if (used) {
        *used = copyLen;
    }
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users2::XUserGetGamertag -> %s", text);
        }
    }
    return S_OK;
}

} // namespace

std::uint64_t DefaultUserXuid() noexcept
{
    std::lock_guard lock(Table().mutex);
    EnsureSlot0IdentityLocked();
    return g_fakeUser.xuid;
}

// Classifies a canonical handle pointer against the process-local table
// without dereferencing an unknown pointer. This mirrors
// ValidateUserLocked(handle, requireSignedIn=true), except that its single
// HrNotFound() outcome is split into SignedOutReferenced (registered, still
// referenced, SigningOut/SignedOut) and Released (registered tombstone after
// the final close), so callers can report the exact state. A never-registered
// pointer is NotRegistered, so forwarding can distinguish external users.
HRESULT LookupRegisteredUserXuid(void* handle, std::uint64_t& xuid,
                                 UserHandleKind& kind) noexcept
{
    xuid = 0;
    kind = UserHandleKind::NotRegistered;
    if (!handle) return E_INVALIDARG;
    std::lock_guard lock(Table().mutex);
    FakeUserObject* user = FindRegisteredLocked(handle);
    if (!user) return E_INVALIDARG;
    if (user->active == 0 || user->refCount == 0) {
        kind = UserHandleKind::Released;
        return HrNotFound();
    }
    if (user->state != kStateSignedIn) {
        kind = UserHandleKind::SignedOutReferenced;
        return HrNotFound();
    }
    kind = UserHandleKind::SignedIn;
    xuid = user->xuid;
    return S_OK;
}

void** UsersVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&UsersDuplicateHandle);
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&UsersCloseHandle);
        slots[0x28 / sizeof(void*)] = reinterpret_cast<void*>(&UsersCompare);
        slots[0x30 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetMaxUsers);
        slots[0x38 / sizeof(void*)] = reinterpret_cast<void*>(&UsersAddAsync);
        slots[0x40 / sizeof(void*)] = reinterpret_cast<void*>(&UsersAddResult);
        // GDKX 261000 xgameruntime.lib XUser wrappers dispatch to these offsets.
        slots[0x48 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetLocalId);
        slots[0x50 / sizeof(void*)] = reinterpret_cast<void*>(&UsersFindByLocalId);
        slots[0x58 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetId);
        slots[0x60 / sizeof(void*)] = reinterpret_cast<void*>(&UsersFindById);
        slots[0x68 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetIsGuest);
        slots[0x70 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetState);
        slots[0x80 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetGamerPictureAsync);
        slots[0x88 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetGamerPictureResultSize);
        slots[0x90 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetGamerPictureResult);
        slots[0x98 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetAgeGroup);
        slots[0xA0 / sizeof(void*)] = reinterpret_cast<void*>(&UsersCheckPrivilege);
        slots[0xA8 / sizeof(void*)] = reinterpret_cast<void*>(&UsersResolvePrivilegeWithUiAsync);
        slots[0xB0 / sizeof(void*)] = reinterpret_cast<void*>(&UsersResolvePrivilegeWithUiResult);
        slots[0xB8 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetTokenAndSignatureAsync);
        slots[0xC0 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetTokenAndSignatureResultSize);
        slots[0xC8 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetTokenAndSignatureResult);
        slots[0x108 / sizeof(void*)] = reinterpret_cast<void*>(&UsersRegisterForChangeEvent);
        slots[0x110 / sizeof(void*)] = reinterpret_cast<void*>(&UsersUnregisterForChangeEvent);
        slots[0x128 / sizeof(void*)] = reinterpret_cast<void*>(&UsersAddByIdWithUiAsync);
        slots[0x130 / sizeof(void*)] = reinterpret_cast<void*>(&UsersAddByIdWithUiResult);
        slots[0x178 / sizeof(void*)] = reinterpret_cast<void*>(&UsersIsSignOutPresent);
        slots[0x180 / sizeof(void*)] = reinterpret_cast<void*>(&UsersSignOutAsync);
        slots[0x188 / sizeof(void*)] = reinterpret_cast<void*>(&UsersSignOutResult);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void** Users2Vtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&UsersGetGamertag);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
