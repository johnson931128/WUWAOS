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

void kernel_lock_print_stats(void) {
    console_puts("Kernel lock: acquires=0 contentions=0 wait_us=0 (removed)\n");
}

unsigned long hart_online_mask(void) {
    return __atomic_load_n(&online_mask, __ATOMIC_ACQUIRE);
}

void hart_invalidate_remote_tlbs_mask(unsigned long remote_mask) {
    unsigned long remote = remote_mask & hart_online_mask() & ~(1UL << hart_id());
    if (remote && sbi_remote_sfence(remote) != 0) {
        console_puts("[smp] SBI remote SFENCE failed\n");
        kernel_idle();
    }
}

void hart_invalidate_remote_tlbs(void) {
    hart_invalidate_remote_tlbs_mask(hart_online_mask());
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
    vm_use_kernel();
    process_start();
}
