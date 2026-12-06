// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef __SYNCHRO_H
#define __SYNCHRO_H
#include <cpu.h>
#include <stdatomic.h>

typedef struct {
    volatile atomic_int locked;
} spinlock_t;

static inline void spin_lock(spinlock_t *lock) {
    while (atomic_exchange_explicit(&lock->locked, 1, memory_order_acquire)) {
        while (lock->locked) {
            cpu_relax();
        }
    }
}

static inline int spin_trylock(spinlock_t *lock) {
    return !atomic_exchange_explicit(&lock->locked, 1, memory_order_acquire);
}

static inline void spin_unlock(spinlock_t *lock) {
    atomic_store_explicit(&lock->locked, 0, memory_order_release);
}

#endif