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

typedef enum {
    BKL_PATH_OTHER = 0,
    BKL_PATH_PROC,
    BKL_PATH_IO,
    BKL_PATH_VM,
    BKL_PATH_FS,
    BKL_PATH_FAULT,
    BKL_PATH_TIMER,
    BKL_PATH_IRQ,
    BKL_PATH_COUNT
} BklPathKind;

void hart_start_others(const Fdt *tree);
void kernel_lock_acquire(void);
void kernel_lock_release(void);
int kernel_lock_held(void);
void kernel_lock_set_path(BklPathKind kind);
void kernel_lock_print_stats(void);
void hart_spinlock_enter(void);
void hart_spinlock_leave(void);
unsigned hart_spinlock_depth(void);
_Noreturn void hart_spinlock_panic(const char *lock_name, const char *reason);
unsigned long hart_online_mask(void);
void hart_invalidate_remote_tlbs(void);
#endif
#endif
