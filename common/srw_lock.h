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

    void lock() const noexcept { AcquireSRWLockExclusive(&lock_); }
    bool try_lock() const noexcept { return TryAcquireSRWLockExclusive(&lock_) != 0; }
    void unlock() const noexcept { ReleaseSRWLockExclusive(&lock_); }
    void lock_shared() const noexcept { AcquireSRWLockShared(&lock_); }
    bool try_lock_shared() const noexcept { return TryAcquireSRWLockShared(&lock_) != 0; }
    void unlock_shared() const noexcept { ReleaseSRWLockShared(&lock_); }
    SRWLOCK* NativeHandle() const noexcept { return &lock_; }

private:
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
};
static_assert(sizeof(SrwLock) == sizeof(SRWLOCK));

struct SrwExclusiveGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(&l) { AcquireSRWLockExclusive(lock); }
    explicit SrwExclusiveGuard(const SrwLock& l) noexcept : lock(l.NativeHandle()) { AcquireSRWLockExclusive(lock); }
    ~SrwExclusiveGuard() noexcept { if (lock) { ReleaseSRWLockExclusive(lock); } }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

struct SrwSharedGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(&l) { AcquireSRWLockShared(lock); }
    explicit SrwSharedGuard(const SrwLock& l) noexcept : lock(l.NativeHandle()) { AcquireSRWLockShared(lock); }
    ~SrwSharedGuard() noexcept { if (lock) { ReleaseSRWLockShared(lock); } }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
};

} // namespace pc_compat
