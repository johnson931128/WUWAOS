#include "arch/riscv/hart.h"
#include "arch/riscv/clock.h"
#include "arch/riscv/sbi.h"
#include "arch/riscv/timer.h"
#include "arch/riscv/trap.h"
#include "kernel/io/console.h"
#include "kernel/mm/vm.h"
#include "kernel/proc/process.h"

unsigned char hart_boot_stacks[HART_LIMIT][HART_BOOT_STACK] __attribute__((aligned(16)));
static unsigned long online_mask;
static unsigned kernel_lock;
static unsigned kernel_lock_owner_slot;
static uint64_t kernel_lock_acquisitions;
static uint64_t kernel_lock_contentions;
static uint64_t kernel_lock_wait_ticks;
static uint64_t kernel_lock_acquired_at;
static BklPathKind kernel_lock_path;
static uint64_t kernel_lock_path_counts[BKL_PATH_COUNT];
static uint64_t kernel_lock_path_ticks[BKL_PATH_COUNT];
static unsigned hart_spinlock_depths[HART_LIMIT];

extern void hart_secondary_entry(void);

void hart_spinlock_enter(void) {
    const unsigned id = hart_id();
    if (id < HART_LIMIT) ++hart_spinlock_depths[id];
}

void hart_spinlock_leave(void) {
    const unsigned id = hart_id();
    if (id >= HART_LIMIT || hart_spinlock_depths[id] == 0) {
        hart_spinlock_panic("depth", "underflow");
    }
    --hart_spinlock_depths[id];
}

unsigned hart_spinlock_depth(void) {
    const unsigned id = hart_id();
    return id < HART_LIMIT ? hart_spinlock_depths[id] : 0;
}

_Noreturn void hart_spinlock_panic(const char *lock_name, const char *reason) {
    console_puts("[spinlock] ");
    console_puts(lock_name ? lock_name : "unnamed");
    console_puts(": ");
    console_puts(reason ? reason : "error");
    console_puts(" on hart=");
    console_number(hart_id());
    console_putc('\n');
    kernel_idle();
}

int kernel_lock_held(void) {
    return __atomic_load_n(&kernel_lock_owner_slot, __ATOMIC_RELAXED) == hart_id() + 1U;
}

void kernel_lock_set_path(BklPathKind kind) {
    if ((unsigned)kind < BKL_PATH_COUNT) {
        kernel_lock_path = kind;
    }
}

void kernel_lock_acquire(void) {
    const unsigned self = hart_id() + 1U;
    if (__atomic_load_n(&kernel_lock_owner_slot, __ATOMIC_RELAXED) == self) {
        console_puts("[smp] Recursive kernel_lock acquire on hart=");
        console_number(hart_id());
        console_putc('\n');
        kernel_idle();
    }
    if (__atomic_exchange_n(&kernel_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        const uint64_t wait_start = clock_ticks();
        for (;;) {
            while (__atomic_load_n(&kernel_lock, __ATOMIC_RELAXED) != 0) {}
            if (__atomic_exchange_n(&kernel_lock, 1, __ATOMIC_ACQUIRE) == 0) break;
        }
        kernel_lock_wait_ticks += clock_ticks() - wait_start;
        ++kernel_lock_contentions;
    }
    __atomic_store_n(&kernel_lock_owner_slot, self, __ATOMIC_RELAXED);
    kernel_lock_acquired_at = clock_ticks();
    kernel_lock_path = BKL_PATH_OTHER;
    ++kernel_lock_acquisitions;
}

void kernel_lock_release(void) {
    const unsigned self = hart_id() + 1U;
    if (__atomic_load_n(&kernel_lock_owner_slot, __ATOMIC_RELAXED) != self) {
        console_puts("[smp] kernel_lock release without ownership on hart=");
        console_number(hart_id());
        console_putc('\n');
        kernel_idle();
    }
    const BklPathKind path = (unsigned)kernel_lock_path < BKL_PATH_COUNT ? kernel_lock_path : BKL_PATH_OTHER;
    ++kernel_lock_path_counts[path];
    kernel_lock_path_ticks[path] += clock_ticks() - kernel_lock_acquired_at;
    __atomic_store_n(&kernel_lock_owner_slot, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_lock, 0, __ATOMIC_RELEASE);
}

void kernel_lock_print_stats(void) {
    static const char *const names[BKL_PATH_COUNT] = {
        "other", "proc", "io", "vm", "fs", "fault", "timer", "irq"
    };
    const uint64_t ticks_per_us = CLOCK_TIMEBASE_HZ / 1000000UL;
    console_puts("Kernel lock: acquires=");
    console_number((long)kernel_lock_acquisitions);
    console_puts(" contentions=");
    console_number((long)kernel_lock_contentions);
    console_puts(" wait_us=");
    console_number((long)(kernel_lock_wait_ticks / ticks_per_us));
    console_putc('\n');
    console_puts("Kernel lock paths (count/hold_us):");
    for (unsigned i = 0; i < BKL_PATH_COUNT; ++i) {
        console_putc(' ');
        console_puts(names[i]);
        console_putc('=');
        console_number((long)kernel_lock_path_counts[i]);
        console_putc('/');
        console_number((long)(kernel_lock_path_ticks[i] / ticks_per_us));
    }
    console_putc('\n');
}

unsigned long hart_online_mask(void) {
    return __atomic_load_n(&online_mask, __ATOMIC_ACQUIRE);
}

void hart_invalidate_remote_tlbs(void) {
    unsigned long remote = hart_online_mask() & ~(1UL << hart_id());
    if (remote && sbi_remote_sfence(remote) != 0) {
        console_puts("[smp] SBI remote SFENCE failed\n");
        kernel_idle();
    }
}

void hart_start_others(const Fdt *tree) {
    __atomic_store_n(&online_mask, 1UL << hart_id(), __ATOMIC_RELEASE);
    if (!sbi_smp_available()) return;
    if (!tree) return;
    for (unsigned i = 0; i < tree->count; ++i) {
        uint32_t length;
        const uint8_t *type = fdt_property(tree, i, "device_type", &length);
        if (!type || length != 4 || type[0] != 'c' || type[1] != 'p' || type[2] != 'u' || type[3]) continue;
        uint64_t id, size;
        if (fdt_reg(tree, i, &id, &size) < 0 || id >= HART_LIMIT || id == hart_id()) continue;
        if (sbi_hart_start(id, (uintptr_t)hart_secondary_entry) != 0) continue;
        const uint64_t deadline = clock_ticks() + clock_ms_ticks(1000);
        while (!(hart_online_mask() & (1UL << id)) && (int64_t)(clock_ticks() - deadline) < 0) {}
    }
    console_puts("[smp] Online hart mask="); console_hex(hart_online_mask()); console_putc('\n');
}

_Noreturn void hart_secondary_main(void) {
    trap_init();
    timer_init();
    __atomic_fetch_or(&online_mask, 1UL << hart_id(), __ATOMIC_RELEASE);
    kernel_lock_acquire();
    vm_use_kernel();
    process_start();
}
