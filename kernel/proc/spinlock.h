#ifndef WUWAOS_SPINLOCK_H
#define WUWAOS_SPINLOCK_H

#include <stdint.h>
#include "arch/riscv/hart.h"

typedef struct {
    _Alignas(64) unsigned locked;
    unsigned owner_slot;
    const char *name;
    uint64_t acquisitions;
    uint64_t contentions;
} SpinLock;

#define SPINLOCK_INIT(label) { .locked = 0, .owner_slot = 0, .name = (label), .acquisitions = 0, .contentions = 0 }

static inline void spinlock_init(SpinLock *lock, const char *name) {
    *lock = (SpinLock){ .name = name };
}

static inline int spinlock_held(const SpinLock *lock) {
#ifdef __riscv
    return __atomic_load_n(&lock->owner_slot, __ATOMIC_RELAXED) == hart_id() + 1U;
#else
    return __atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0;
#endif
}

static inline int spinlock_try_acquire(SpinLock *lock) {
#ifdef __riscv
    const unsigned self = hart_id() + 1U;
    if (__atomic_load_n(&lock->owner_slot, __ATOMIC_RELAXED) == self) {
        hart_spinlock_panic(lock->name, "recursive try_acquire");
    }
#endif
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&lock->locked, &expected, 1U, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return 0;
    }
#ifdef __riscv
    __atomic_store_n(&lock->owner_slot, self, __ATOMIC_RELAXED);
    hart_spinlock_enter();
#endif
    ++lock->acquisitions;
    return 1;
}

static inline void spinlock_acquire(SpinLock *lock) {
#ifdef __riscv
    const unsigned self = hart_id() + 1U;
    if (__atomic_load_n(&lock->owner_slot, __ATOMIC_RELAXED) == self) {
        hart_spinlock_panic(lock->name, "recursive acquire");
    }
#endif
    if (__atomic_exchange_n(&lock->locked, 1U, __ATOMIC_ACQUIRE) != 0) {
        for (;;) {
            while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0) {}
            if (__atomic_exchange_n(&lock->locked, 1U, __ATOMIC_ACQUIRE) == 0) break;
        }
        ++lock->contentions;
    }
#ifdef __riscv
    __atomic_store_n(&lock->owner_slot, self, __ATOMIC_RELAXED);
    hart_spinlock_enter();
#endif
    ++lock->acquisitions;
}

static inline void spinlock_release(SpinLock *lock) {
#ifdef __riscv
    const unsigned self = hart_id() + 1U;
    if (__atomic_load_n(&lock->owner_slot, __ATOMIC_RELAXED) != self) {
        hart_spinlock_panic(lock->name, "release without ownership");
    }
    __atomic_store_n(&lock->owner_slot, 0U, __ATOMIC_RELAXED);
    hart_spinlock_leave();
#endif
    __atomic_store_n(&lock->locked, 0U, __ATOMIC_RELEASE);
}

#endif
