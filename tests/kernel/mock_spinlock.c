#include "../../kernel/include/spinlock.h"
#include "../../kernel/include/cpu_local.h"

struct cpu_local g_mock_cpu;
struct cpu_local *mock_cpu_local = &g_mock_cpu;

void spin_lock(spinlock_t *lock) { (void)lock; }
void spin_unlock(spinlock_t *lock) { (void)lock; }
uint64_t spin_lock_irqsave(spinlock_t *lock) { (void)lock; return 0; }
void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags) { (void)lock; (void)flags; }
