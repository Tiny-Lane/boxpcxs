#pragma once

#include <windows.h>

namespace pc_compat {

// Thin native SRWLOCK wrapper satisfying SharedMutex without MSVC STL
// _Smtx_* CRT wrapper indirection.
class SrwLock {
public:
    SrwLock() noexcept = default;
    SrwLock(const SrwLock&) = delete;
    SrwLock& operator=(const SrwLock&) = delete;

    void lock() noexcept { AcquireSRWLockExclusive(&lock_); }
    bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&lock_) != 0; }
    void unlock() noexcept { ReleaseSRWLockExclusive(&lock_); }
    void lock_shared() noexcept { AcquireSRWLockShared(&lock_); }
    bool try_lock_shared() noexcept { return TryAcquireSRWLockShared(&lock_) != 0; }
    void unlock_shared() noexcept { ReleaseSRWLockShared(&lock_); }

private:
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
};
static_assert(sizeof(SrwLock) == sizeof(SRWLOCK));

} // namespace pc_compat
