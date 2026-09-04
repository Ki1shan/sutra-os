#include "spinlock.h"

static inline void cpu_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

void spin_lock(spinlock_t *lock) {
    while (__atomic_test_and_set(&lock->lock, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&lock->lock, __ATOMIC_RELAXED)) {
            cpu_pause();
        }
    }
}

void spin_unlock(spinlock_t *lock) {
    __atomic_clear(&lock->lock, __ATOMIC_RELEASE);
}

uint64_t spin_lock_irqsave(spinlock_t *lock) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=rm" (flags) : : "memory");
    spin_lock(lock);
    return flags;
}

void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags) {
    spin_unlock(lock);
    __asm__ volatile("push %0; popfq" : : "rm" (flags) : "memory", "cc");
}
