// Dynamic SDK slot calls against the local DLL built by build.ps1.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr GUID kIidUsers{0x01ACD177, 0x91F9, 0x4763,
                         {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
constexpr GUID kIidUsers2{0xCEF4FAC0, 0x7676, 0x4A94,
                          {0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74}};
constexpr GUID kIidAsyncApi{0x073B7DCB, 0x1FCF, 0x4030,
                            {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};

constexpr std::uint64_t kFirstXuid = 0x000901F012345678ULL;
constexpr std::uint64_t kFirstLocalId = 0x0000000100000001ULL;
constexpr std::uint32_t kEventSignedInAgain = 0;
constexpr std::uint32_t kEventSigningOut = 1;
constexpr std::uint32_t kEventSignedOut = 2;

struct XAsyncBlock
{
    void* queue{nullptr};
    void* context{nullptr};
    void(WINAPI* callback)(XAsyncBlock*){nullptr};
    unsigned char internal[32]{};
};

struct LocalIdValue
{
    std::uint64_t value;
};

template <typename Fn>
Fn Slot(void* obj, std::size_t byteOffset)
{
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byteOffset / sizeof(void*)]);
}

void WINAPI SignalEventCb(XAsyncBlock* async)
{
    SetEvent(static_cast<HANDLE>(async->context));
}

bool WaitEvent(HANDLE ev)
{
    const DWORD w = WaitForSingleObject(ev, 5000);
    ResetEvent(ev);
    return w == WAIT_OBJECT_0;
}

struct ChangeLog
{
    std::mutex mutex;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> events;
};

void CALLBACK OnUserChange(void* context, LocalIdValue localId, std::uint32_t event)
{
    auto* log = static_cast<ChangeLog*>(context);
    std::lock_guard lock(log->mutex);
    log->events.emplace_back(localId.value, event);
}

std::size_t EventCount(ChangeLog& log)
{
    std::lock_guard lock(log.mutex);
    return log.events.size();
}

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr);                       \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

} // namespace

int wmain()
{
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_QUIET", L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"1");
    for (const auto* key : {L"PC_COMPAT_XUSER_SLOT0_XUID", L"PC_COMPAT_XUSER_SLOT0_LOCAL_ID",
                            L"PC_COMPAT_XUSER_SLOT0_GAMERTAG", L"PC_COMPAT_XUSER_SLOT1_XUID",
                            L"PC_COMPAT_XUSER_SLOT1_LOCAL_ID", L"PC_COMPAT_XUSER_SLOT1_GAMERTAG",
                            L"PC_COMPAT_XUSER_SLOT2_XUID"}) SetEnvironmentVariableW(key, nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_LOCAL_ID", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_GAMERTAG", nullptr);

    HMODULE mod = LoadLibraryW(L"xgameruntime.dll");
    CHECK(mod != nullptr);
    auto queryApi = reinterpret_cast<HRESULT(WINAPI*)(const GUID&, const GUID&, void**)>(
        GetProcAddress(mod, "QueryApiImpl"));
    CHECK(queryApi != nullptr);
    auto queryIid = [&](const GUID& iid) -> void* {
        void* out = nullptr;
        const HRESULT hr = queryApi(iid, iid, &out);
        return SUCCEEDED(hr) ? out : nullptr;
    };
    void* users = queryIid(kIidUsers);
    void* users2 = queryIid(kIidUsers2);
    void* asyncApi = queryIid(kIidAsyncApi);
    CHECK(users != nullptr && users2 != nullptr && asyncApi != nullptr);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(ev != nullptr);

    using CreateQueueFn = HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, void**);
    using DispatchFn = bool(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t);
    using CloseQueueFn = void(WINAPI*)(void*, void*);
    void* queue = nullptr;
    CHECK(Slot<CreateQueueFn>(asyncApi, 0x60)(asyncApi, 0, 0, &queue) == S_OK && queue);
    auto dispatch = Slot<DispatchFn>(asyncApi, 0x80);
    auto pumpUntil = [&](ChangeLog& log, std::size_t expected) {
        for (int i = 0; i < 500; ++i) {
            dispatch(asyncApi, queue, 1, 0); // Completion
            dispatch(asyncApi, queue, 0, 0); // Work
            if (EventCount(log) >= expected) return true;
            Sleep(10);
        }
        return EventCount(log) >= expected;
    };

    using AddAsyncFn = HRESULT(WINAPI*)(void*, std::uint32_t, XAsyncBlock*);
    using AddResultFn = HRESULT(WINAPI*)(void*, XAsyncBlock*, void**);
    using AddByIdAsyncFn = HRESULT(WINAPI*)(void*, std::uint64_t, XAsyncBlock*);
    using SignOutAsyncFn = HRESULT(WINAPI*)(void*, void*, XAsyncBlock*);
    using SignOutResultFn = HRESULT(WINAPI*)(void*, XAsyncBlock*);
    using RegisterFn = HRESULT(WINAPI*)(void*, void*, void*,
                                        void(CALLBACK*)(void*, LocalIdValue, std::uint32_t),
                                        std::uint64_t*);
    using UnregisterFn = bool(WINAPI*)(void*, std::uint64_t, bool);
    using GetIdFn = HRESULT(WINAPI*)(void*, void*, std::uint64_t*);
    using GetLocalIdFn = HRESULT(WINAPI*)(void*, void*, std::uint64_t*);
    using FindFn = HRESULT(WINAPI*)(void*, std::uint64_t, void**);
    using CloseFn = std::uint64_t(WINAPI*)(void*, void*);
    using DuplicateFn = HRESULT(WINAPI*)(void*, void*, void**);
    using CompareFn = std::int32_t(WINAPI*)(void*, void*, void*);
    using GetMaxUsersFn = HRESULT(WINAPI*)(void*, std::uint32_t*);
    using GamertagFn = HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::size_t, char*,
                                        std::size_t*);

    auto addUser = [&](void** handle) {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        if (Slot<AddAsyncFn>(users, 0x38)(users, 0, &ab) != S_OK) return false;
        if (!WaitEvent(ev)) return false;
        if (Slot<AddResultFn>(users, 0x40)(users, &ab, handle) != S_OK) return false;
        return *handle != nullptr;
    };

    // Change-event registration: invalid arguments fail explicitly.
    ChangeLog log;
    std::uint64_t token = 0;
    CHECK(Slot<RegisterFn>(users, 0x108)(users, queue, &log, nullptr, &token) == E_INVALIDARG);
    CHECK(Slot<RegisterFn>(users, 0x108)(users, queue, &log, &OnUserChange, nullptr) == E_POINTER);
    CHECK(Slot<RegisterFn>(users, 0x108)(users, queue, &log, &OnUserChange, &token) == S_OK);
    CHECK(token != 0);

    // First user keeps the historical slot-0 constants (GameSave namespace).
    void* user1 = nullptr;
    CHECK(addUser(&user1));
    CHECK(pumpUntil(log, 1));
    {
        std::lock_guard lock(log.mutex);
        CHECK(log.events.size() == 1 && log.events[0].first == kFirstLocalId &&
              log.events[0].second == kEventSignedInAgain);
    }
    std::uint64_t xuid1 = 0;
    std::uint64_t local1 = 0;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user1, &xuid1) == S_OK && xuid1 == kFirstXuid);
    CHECK(Slot<GetLocalIdFn>(users, 0x48)(users, user1, &local1) == S_OK &&
          local1 == kFirstLocalId);
    {
        char tag[32]{};
        std::size_t used = 0;
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 0, sizeof(tag), tag, &used) == S_OK);
        CHECK(std::string(tag) == "Player" && used == 7);
        tag[0] = 'x';
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 2, sizeof(tag), tag, &used) == S_OK);
        CHECK(tag[0] == '\0' && used == 1); // ModernSuffix: empty for virtual profiles
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 3, sizeof(tag), tag, &used) == S_OK);
        CHECK(std::string(tag) == "Player" && used == 7); // UniqueModern
        char shortTag[4]{'x', 'x', 'x', 'x'};
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 0, sizeof(shortTag), shortTag, &used) == S_OK);
        CHECK(std::string(shortTag) == "Pla" && used == 4); // historical truncation
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 99, sizeof(tag), tag, &used) ==
              E_INVALIDARG);
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user1, 0, sizeof(tag), nullptr, &used) ==
              E_INVALIDARG);
    }

    // Second user coexists with a distinct handle and derived identity.
    void* user2 = nullptr;
    CHECK(addUser(&user2));
    CHECK(pumpUntil(log, 2));
    CHECK(user2 != user1);
    std::uint64_t xuid2 = 0;
    std::uint64_t local2 = 0;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user2, &xuid2) == S_OK &&
          xuid2 == kFirstXuid + 1);
    CHECK(Slot<GetLocalIdFn>(users, 0x48)(users, user2, &local2) == S_OK &&
          local2 == kFirstLocalId + 1);
    {
        char tag[32]{};
        std::size_t used = 0;
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user2, 0, sizeof(tag), tag, &used) == S_OK);
        CHECK(std::string(tag) == "Player2" && used == 8);
    }
    bool isGuest = true;
    std::uint32_t state = 99;
    std::uint32_t age = 0;
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, bool*)>(users, 0x68)(users, user1, &isGuest) == S_OK &&
          !isGuest);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x70)(users, user2, &state) ==
              S_OK &&
          state == 0);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x98)(users, user2, &age) ==
              S_OK &&
          age == 3);

    // Find returns the canonical handle and transfers a reference each time.
    void* found = nullptr;
    CHECK(Slot<FindFn>(users, 0x60)(users, xuid2, &found) == S_OK && found == user2);
    CHECK(Slot<FindFn>(users, 0x50)(users, local1, &found) == S_OK && found == user1);
    found = user1;
    CHECK(Slot<FindFn>(users, 0x60)(users, 0xDEADBEEFCAFEULL, &found) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          found == nullptr);
    CHECK(Slot<FindFn>(users, 0x50)(users, 0xDEADBEEFCAFEULL, &found) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          found == nullptr);

    // Compare follows the SDK wrapper ABI: int32_t return, identity order.
    CHECK(Slot<CompareFn>(users, 0x28)(users, user1, user1) == 0);
    CHECK(Slot<CompareFn>(users, 0x28)(users, user1, user2) < 0);
    CHECK(Slot<CompareFn>(users, 0x28)(users, user2, user1) > 0);
    CHECK(Slot<CompareFn>(users, 0x28)(users, nullptr, nullptr) == 0);
    CHECK(Slot<CompareFn>(users, 0x28)(users, nullptr, user1) < 0);

    // Duplicate/Close reference counting: user1 refs are Add(1) + Find(1).
    void* dup = nullptr;
    CHECK(Slot<DuplicateFn>(users, 0x18)(users, user1, &dup) == S_OK && dup == user1);
    Slot<CloseFn>(users, 0x20)(users, dup);
    std::uint64_t stillXuid = 0;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user1, &stillXuid) == S_OK && stillXuid == kFirstXuid);

    // Strict query failures: null output, null handle, unknown handle.
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user1, nullptr) == E_POINTER);
    xuid1 = 77;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, nullptr, &xuid1) == E_INVALIDARG && xuid1 == 0);
    xuid1 = 77;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234)),
                                     &xuid1) == E_INVALIDARG &&
          xuid1 == 0);
    state = 99;
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x70)(users, nullptr, &state) ==
              E_INVALIDARG &&
          state == kEventSignedOut);

    // GetMaxUsers (slot 0x30) reports the implemented table capacity.
    std::uint32_t maxUsers = 0;
    CHECK(Slot<GetMaxUsersFn>(users, 0x30)(users, nullptr) == E_POINTER);
    CHECK(Slot<GetMaxUsersFn>(users, 0x30)(users, &maxUsers) == S_OK && maxUsers == 16);

    // Per-slot environment override applies at creation of slot 2 only.
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_XUID", L"0x000901F01234ABCD"));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_LOCAL_ID", L"0x00000001000000F0"));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_GAMERTAG", L"EnvPlayer"));
    void* user3 = nullptr;
    CHECK(addUser(&user3));
    CHECK(pumpUntil(log, 3));
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"1");
    for (const auto* key : {L"PC_COMPAT_XUSER_SLOT0_XUID", L"PC_COMPAT_XUSER_SLOT0_LOCAL_ID",
                            L"PC_COMPAT_XUSER_SLOT0_GAMERTAG", L"PC_COMPAT_XUSER_SLOT1_XUID",
                            L"PC_COMPAT_XUSER_SLOT1_LOCAL_ID", L"PC_COMPAT_XUSER_SLOT1_GAMERTAG",
                            L"PC_COMPAT_XUSER_SLOT2_XUID"}) SetEnvironmentVariableW(key, nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_LOCAL_ID", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_XUSER_SLOT2_GAMERTAG", nullptr);
    std::uint64_t xuid3 = 0;
    std::uint64_t local3 = 0;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user3, &xuid3) == S_OK &&
          xuid3 == 0x000901F01234ABCDULL);
    CHECK(Slot<GetLocalIdFn>(users, 0x48)(users, user3, &local3) == S_OK &&
          local3 == 0x00000001000000F0ULL);
    {
        char tag[32]{};
        std::size_t used = 0;
        CHECK(Slot<GamertagFn>(users2, 0x18)(users2, user3, 0, sizeof(tag), tag, &used) == S_OK);
        CHECK(std::string(tag) == "EnvPlayer" && used == 10);
    }

    // SignOut state machine (slots 0x178/0x180/0x188).
    CHECK(Slot<bool(WINAPI*)(void*)>(users, 0x178)(users));
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<SignOutAsyncFn>(users, 0x180)(users, user2, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<SignOutResultFn>(users, 0x188)(users, &ab) == S_OK);
    }
    CHECK(pumpUntil(log, 5));
    {
        std::lock_guard lock(log.mutex);
        CHECK(log.events.size() >= std::size_t{5});
        CHECK(log.events[log.events.size() - 2].first == local2 &&
              log.events[log.events.size() - 2].second == kEventSigningOut);
        CHECK(log.events[log.events.size() - 1].first == local2 &&
              log.events[log.events.size() - 1].second == kEventSignedOut);
    }
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x70)(users, user2, &state) ==
              S_OK &&
          state == kEventSignedOut);
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user2, &xuid2) == S_OK && xuid2 == kFirstXuid + 1);
    {
        bool hasPriv = true;
        std::uint32_t reason = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t, bool*,
                                   std::uint32_t*)>(users, 0xA0)(users, user2, 0, 254, &hasPriv,
                                                                  &reason) == S_OK);
        CHECK(!hasPriv && reason == 0xFFFFFFFFu); // signed-out denial, not a grant
    }
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<SignOutAsyncFn>(users, 0x180)(users, user2, &ab) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    }

    // Closing both references (Add + Find) releases the slot; queries fail.
    Slot<CloseFn>(users, 0x20)(users, user2);
    Slot<CloseFn>(users, 0x20)(users, user2);
    xuid2 = 55;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user2, &xuid2) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          xuid2 == 0);
    dup = user2;
    CHECK(Slot<DuplicateFn>(users, 0x18)(users, user2, &dup) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          dup == nullptr);
    found = user1;
    CHECK(Slot<FindFn>(users, 0x60)(users, kFirstXuid + 1, &found) ==
              HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          found == nullptr);
    Slot<CloseFn>(users, 0x20)(users, user2); // double close is a void-API no-op

    // AddByIdWithUi revives the released slot with its original identity.
    void* user2Again = nullptr;
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<AddByIdAsyncFn>(users, 0x128)(users, 0, &ab) == E_INVALIDARG);
        CHECK(Slot<AddByIdAsyncFn>(users, 0x128)(users, kFirstXuid + 1, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<AddResultFn>(users, 0x130)(users, &ab, &user2Again) == S_OK);
    }
    CHECK(user2Again == user2);
    CHECK(pumpUntil(log, 6));
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x70)(users, user2, &state) ==
              S_OK &&
          state == 0);
    Slot<CloseFn>(users, 0x20)(users, user2Again);

    // AddByIdWithUi for an already signed-in user returns the same slot.
    void* user1Again = nullptr;
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<AddByIdAsyncFn>(users, 0x128)(users, kFirstXuid, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<AddResultFn>(users, 0x130)(users, &ab, &user1Again) == S_OK);
    }
    CHECK(user1Again == user1);
    Slot<CloseFn>(users, 0x20)(users, user1Again); // user1 refs back to Add + Find

    // Default options must acquire slot zero, even with a released slot.
    for (const auto option : {1u, 4u}) {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        void* result = nullptr;
        CHECK(Slot<AddAsyncFn>(users, 0x38)(users, option, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<AddResultFn>(users, 0x40)(users, &ab, &result) == S_OK && result == user1);
        Slot<CloseFn>(users, 0x20)(users, result);
    }

    // Unregister reports token existence; later sign-ins dispatch nothing.
    CHECK(Slot<UnregisterFn>(users, 0x110)(users, token, true));
    CHECK(!Slot<UnregisterFn>(users, 0x110)(users, token, true));
    CHECK(!Slot<UnregisterFn>(users, 0x110)(users, 999999, true));
    void* user4 = nullptr;
    CHECK(addUser(&user4));
    CHECK(user4 == user2); // lowest released slot is revived by plain Add
    for (int i = 0; i < 20; ++i) {
        dispatch(asyncApi, queue, 1, 0);
        dispatch(asyncApi, queue, 0, 0);
        Sleep(10);
    }
    CHECK(EventCount(log) == 6);
    Slot<CloseFn>(users, 0x20)(users, user4);

    // Final cleanup balances every outstanding reference.
    Slot<CloseFn>(users, 0x20)(users, user1);
    Slot<CloseFn>(users, 0x20)(users, user1);
    Slot<CloseFn>(users, 0x20)(users, user3);
    xuid1 = 9;
    CHECK(Slot<GetIdFn>(users, 0x58)(users, user1, &xuid1) ==
          HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
          xuid1 == 0);

    Slot<CloseQueueFn>(asyncApi, 0x88)(asyncApi, queue);
    CloseHandle(ev);
    std::printf("PASS test_xuser_multiuser\n");
    return 0;
}
