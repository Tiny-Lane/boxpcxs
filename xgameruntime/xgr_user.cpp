#include "xgr_internal.h"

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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("Users::XUserAddAsync options=0x%X async=%p cb=%p -> virtual SignedIn",
              options, static_cast<void*>(async),
              async ? reinterpret_cast<void*>(async->callback) : nullptr);
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI UsersAddResult(StubObject*, XAsyncBlockLayout*, void** newUser)
{
    if (!newUser) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *newUser = &g_fakeUser;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("Users::XUserResolvePrivilegeWithUiAsync priv=0x%X -> virtual ok", priv);
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI UsersResolvePrivilegeWithUiResult(StubObject*, XAsyncBlockLayout*)
{
    return S_OK;
}

std::uint64_t WINAPI UsersGetTokenAndSignatureAsync(StubObject*, void*, std::uint32_t,
                                                    const char* method, const char* url,
                                                    std::size_t, const void*, std::size_t,
                                                    const void*, XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("Users::XUserGetTokenAndSignatureAsync method=%s url=%s -> virtual ok",
              method ? method : "(null)", url ? url : "(null)");
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI UsersGetTokenAndSignatureResultSize(StubObject*, XAsyncBlockLayout*,
                                                         std::size_t* bufferSize)
{
    if (!bufferSize) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *bufferSize = kTokSigBufBytes;
    return S_OK;
}

std::uint64_t WINAPI UsersGetTokenAndSignatureResult(StubObject*, XAsyncBlockLayout*,
                                                     std::size_t bufferSize, void* buffer,
                                                     void** ptrToBuffer, std::size_t* bufferUsed)
{
    if (!buffer || !ptrToBuffer || bufferSize < kTokSigBufBytes) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto* hdr = static_cast<FakeTokenAndSignatureData*>(buffer);
    char* tokDst = reinterpret_cast<char*>(hdr + 1);
    char* sigDst = tokDst + sizeof(kFakeTokenStr);
    std::memcpy(tokDst, kFakeTokenStr, sizeof(kFakeTokenStr));
    std::memcpy(sigDst, kFakeSigStr, sizeof(kFakeSigStr));
    hdr->tokenSize = sizeof(kFakeTokenStr);
    hdr->signatureSize = sizeof(kFakeSigStr);
    hdr->token = tokDst;
    hdr->signature = sigDst;
    *ptrToBuffer = hdr;
    if (bufferUsed) {
        *bufferUsed = kTokSigBufBytes;
    }
    return S_OK;
}

std::uint64_t WINAPI UsersBoolSlot110(StubObject*, void*, std::uint8_t)
{
    return 0;
}

// ---------------------------------------------------------------------------
// Gamer picture (IUsers 0x80/0x88/0x90).
//
// The account picker asks the title to fetch the profile image. Without it the
// row has no artwork and the composited layer stays empty, which is exactly the
// flat background seen in the capture. Hand out a tiny opaque RGBA image so the
// caller gets a legal size and buffer instead of a failed await.
// ---------------------------------------------------------------------------

constexpr std::uint32_t kGamerPictureEdge = 32;
constexpr std::size_t kGamerPictureBytes =
    static_cast<std::size_t>(kGamerPictureEdge) * kGamerPictureEdge * 4u;

const std::uint8_t* GamerPicturePixels() noexcept
{
    static std::uint8_t* s_pixels = []() noexcept -> std::uint8_t* {
        auto* buffer = static_cast<std::uint8_t*>(VirtualAlloc(
            nullptr, kGamerPictureBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!buffer) {
            return nullptr;
        }
        // Flat neutral accent with a light border so the tile is visible even
        // against the menu background.
        for (std::uint32_t y = 0; y < kGamerPictureEdge; ++y) {
            for (std::uint32_t x = 0; x < kGamerPictureEdge; ++x) {
                const bool border = x == 0 || y == 0 || x + 1 == kGamerPictureEdge ||
                                    y + 1 == kGamerPictureEdge;
                std::uint8_t* pixel =
                    buffer + (static_cast<std::size_t>(y) * kGamerPictureEdge + x) * 4u;
                pixel[0] = border ? 236 : 68;
                pixel[1] = border ? 236 : 132;
                pixel[2] = border ? 236 : 210;
                pixel[3] = 255;
            }
        }
        return buffer;
    }();
    return s_pixels;
}

std::uint64_t WINAPI UsersGetGamerPictureAsync(StubObject*, void*, std::uint32_t,
                                               std::uint32_t, XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("Users::XUserGetGamerPictureAsync -> virtual %ux%u", kGamerPictureEdge,
              kGamerPictureEdge);
    }
    if (!async) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI UsersGetGamerPictureResultSize(StubObject*, XAsyncBlockLayout*,
                                                    std::size_t* bufferSize)
{
    if (!bufferSize) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *bufferSize = kGamerPictureBytes;
    return S_OK;
}

// Result layout: (async, format-out, width-out, height-out, pixels).
std::uint64_t WINAPI UsersGetGamerPictureResult(StubObject*, XAsyncBlockLayout*, void* format,
                                                std::uint32_t* width, std::uint32_t* height,
                                                void* pixels)
{
    if (!format || !width || !height || !pixels) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    *static_cast<std::uint32_t*>(format) = 0; // XUserGamerPictureFormat::Rgba
    *width = kGamerPictureEdge;
    *height = kGamerPictureEdge;
    std::memcpy(pixels, GamerPicturePixels(), kGamerPictureBytes);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("Users::XUserGetGamerPictureResult -> %ux%u rgba", kGamerPictureEdge,
              kGamerPictureEdge);
    }
    return S_OK;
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
