#ifndef WUWAOS_HART_H
#define WUWAOS_HART_H

#define HART_LIMIT 8
#define HART_BOOT_STACK 16384
#ifndef __ASSEMBLER__
#include "arch/riscv/fdt.h"

static inline unsigned hart_id(void) {
#ifdef __riscv
    unsigned long id;
    __asm__ volatile("mv %0, tp" : "=r"(id));
    return (unsigned)id;
#else
    return 0;
#endif
}

void hart_start_others(const Fdt *tree);
void kernel_lock_print_stats(void);
void hart_spinlock_enter(void);
void hart_spinlock_leave(void);
unsigned hart_spinlock_depth(void);
_Noreturn void hart_spinlock_panic(const char *lock_name, const char *reason);
unsigned long hart_online_mask(void);
void hart_invalidate_remote_tlbs(void);
void hart_invalidate_remote_tlbs_mask(unsigned long remote_mask);
#endif
#endif
