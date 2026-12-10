#include "xgr_internal.h"

#include <array>
#include <cstring>
#include <XUser.h>

namespace xgr {

FakeUserObject g_fakeUser{0x55534552u, 0x000901F012345678ULL, 0x0000000100000001ULL};

namespace {

// ---------------------------------------------------------------------------
// Virtual Xbox User (IUsers: 01ACD177 / IUsers2: CEF4FAC0) implementation.
// Prevents System32 xgameruntime from invoking GamingServices / Xal sign-in
// UI by presenting an already signed-in adult Xbox Live profile.
// ---------------------------------------------------------------------------

struct FakeTokenAndSignatureData
{
    std::size_t tokenSize;
    std::size_t signatureSize;
    const char* token;
    const char* signature;
};

constexpr char kFakeTokenStr[] = "XBL3.0 x=1234567890;offline_pc_compat_token";
constexpr char kFakeSigStr[] = "offline_pc_compat_signature";
constexpr char kFakeGamertag[] = "Player";
constexpr std::size_t kTokSigBufBytes =
    sizeof(FakeTokenAndSignatureData) + sizeof(kFakeTokenStr) + sizeof(kFakeSigStr);
constexpr char kAddUserIdentity[] = "XUserAdd";
constexpr char kResolvePrivilegeIdentity[] = "XUserResolvePrivilegeWithUi";
constexpr char kTokenIdentity[] = "XUserGetTokenAndSignature";
constexpr char kGamerPictureIdentity[] = "XUserGetGamerPicture";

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

std::uint64_t WINAPI UsersDuplicateHandle(StubObject*, void*, void** outUser)
{
    if (!outUser) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outUser = &g_fakeUser;
    return S_OK;
}

std::uint64_t WINAPI UsersCloseHandle(StubObject*, void*)
{
    return S_OK;
}

std::uint64_t WINAPI UsersCompare(StubObject*, void* u1, void* u2, std::int32_t* cmp)
{
    if (cmp) {
        *cmp = (u1 == u2) ? 0 : 1;
    }
    return S_OK;
}

std::uint64_t WINAPI UsersAddAsync(StubObject*, std::uint32_t options, XAsyncBlockLayout* async)
{
    if (TracingEnabled()) {
        Trace("Users::XUserAddAsync options=0x%X async=%p cb=%p -> virtual SignedIn",
              options, static_cast<void*>(async),
              async ? reinterpret_cast<void*>(async->callback) : nullptr);
    }
    return static_cast<std::uint64_t>(StartLocalValueResult(async, kAddUserIdentity, &g_fakeUser));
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
        Trace("Users::XUserAddResult -> FakeUser=%p", *newUser);
    }
    return S_OK;
}

HRESULT WINAPI UsersGetLocalId(StubObject*, XUserHandle, XUserLocalId* localId) noexcept
{
    if (!localId) return E_POINTER;
    localId->value = g_fakeUser.localId;
    return S_OK;
}

HRESULT WINAPI UsersGetId(StubObject*, XUserHandle, std::uint64_t* userId) noexcept
{
    if (!userId) return E_POINTER;
    *userId = g_fakeUser.xuid;
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users::XUserGetId -> 0x%llX", static_cast<unsigned long long>(g_fakeUser.xuid));
        }
    }
    return S_OK;
}

// GDKX Find calls take an ID by value and return an opaque user handle.
// They must never write the numeric ID to the handle output.
HRESULT WINAPI UsersFindById(StubObject*, std::uint64_t id, XUserHandle* out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != g_fakeUser.xuid) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    *out = reinterpret_cast<XUserHandle>(&g_fakeUser);
    return S_OK;
}

HRESULT WINAPI UsersFindByLocalId(StubObject*, XUserLocalId id, XUserHandle* out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id.value != g_fakeUser.localId) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    *out = reinterpret_cast<XUserHandle>(&g_fakeUser);
    return S_OK;
}

std::uint64_t WINAPI UsersGetIsGuest(StubObject*, void*, bool* isGuest)
{
    if (isGuest) {
        *isGuest = false;
    }
    return S_OK;
}

std::uint64_t WINAPI UsersGetState(StubObject*, void*, std::uint32_t* state)
{
    if (state) {
        *state = 0;
    }
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users::XUserGetState -> SignedIn(0)");
        }
    }
    return S_OK;
}

std::uint64_t WINAPI UsersGetAgeGroup(StubObject*, void*, std::uint32_t* ageGroup)
{
    if (ageGroup) {
        *ageGroup = 3;
    }
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users::XUserGetAgeGroup -> Adult(3)");
        }
    }
    return S_OK;
}

std::uint64_t WINAPI UsersCheckPrivilege(StubObject*, void*, std::uint32_t, std::uint32_t,
                                         bool* hasPrivilege, std::uint32_t* reason)
{
    if (hasPrivilege) {
        *hasPrivilege = true;
    }
    if (reason) {
        *reason = 0;
    }
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users::XUserCheckPrivilege -> granted");
        }
    }
    return S_OK;
}

std::uint64_t WINAPI UsersResolvePrivilegeWithUiAsync(StubObject*, void*, std::uint32_t,
                                                      std::uint32_t priv, XAsyncBlockLayout* async)
{
    if (TracingEnabled()) {
        Trace("Users::XUserResolvePrivilegeWithUiAsync priv=0x%X -> virtual ok", priv);
    }
    return static_cast<std::uint64_t>(StartLocalStatusOperation(async, kResolvePrivilegeIdentity));
}

std::uint64_t WINAPI UsersResolvePrivilegeWithUiResult(StubObject*, XAsyncBlockLayout* async)
{
    return static_cast<std::uint64_t>(GetLocalAsyncResult(async, kResolvePrivilegeIdentity, 0, nullptr));
}

std::uint64_t WINAPI UsersGetTokenAndSignatureAsync(StubObject*, void*, std::uint32_t,
                                                    const char* method, const char* url,
                                                    std::size_t, const void*, std::size_t,
                                                    const void*, XAsyncBlockLayout* async)
{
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

std::uint64_t WINAPI UsersBoolSlot110(StubObject*, void*, std::uint8_t)
{
    return 0;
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

HRESULT WINAPI UsersGetGamerPictureAsync(StubObject*, XUserHandle, XUserGamerPictureSize,
                                        XAsyncBlockLayout* async) noexcept
{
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

std::uint64_t WINAPI UsersRegisterForChangeEvent(StubObject*, void*, void*, void*,
                                                 std::uint64_t* token)
{
    static volatile LONG64 s_nextToken = 1;
    if (token) {
        *token = static_cast<std::uint64_t>(InterlockedIncrement64(&s_nextToken));
    }
    return S_OK;
}

std::uint64_t WINAPI UsersGetGamertag(StubObject*, void*, std::uint32_t, std::size_t bufSize,
                                      char* buf, std::size_t* used)
{
    if (!buf || bufSize == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const std::size_t fullLen = sizeof(kFakeGamertag);
    const std::size_t copyLen = (bufSize >= fullLen) ? fullLen : bufSize;
    std::memcpy(buf, kFakeGamertag, copyLen);
    buf[copyLen - 1] = '\0';
    if (used) {
        *used = copyLen;
    }
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Users2::XUserGetGamertag -> %s", kFakeGamertag);
        }
    }
    return S_OK;
}

} // namespace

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
        slots[0x110 / sizeof(void*)] = reinterpret_cast<void*>(&UsersBoolSlot110);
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
