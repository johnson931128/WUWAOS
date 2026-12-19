#include "arch/riscv/trap.h"
#include "arch/riscv/hart.h"
#include "syscall_numbers.h"
#include "kernel/io/console.h"
#include "kernel/proc/process.h"
#include "kernel/syscall/syscall.h"
#include "kernel/mm/vm.h"
#include "arch/riscv/timer.h"
#include "arch/riscv/irq.h"

#define SSTATUS_SPP (1UL << 8)
#define USER_ECALL 8
#define SUPERVISOR_EXTERNAL ((1UL << 63) | 9UL)
#define SUPERVISOR_TIMER ((1UL << 63) | 5UL)

extern void trap_entry(void);
static uint64_t kernel_preemptions;

uint64_t trap_kernel_preemptions(void) { return kernel_preemptions; }

void trap_preemption_point(void) {
    Thread *thread = thread_current();
    if (hart_spinlock_depth() || thread->internal_gate_depth ||
        thread->cancel_defer_depth || thread->kill_pending) return;
    /* Only this instruction window accepts an S-mode interrupt. */
    __asm__ volatile("csrsi sstatus, 2\nnop\ncsrci sstatus, 2" : : : "memory");
}

static BklPathKind classify_syscall(uint64_t nr) {
    switch (nr) {
    case SYS_READ:
    case SYS_WRITE:
    case SYS_OPEN:
    case SYS_CLOSE:
    case SYS_DUP:
    case SYS_DUP2:
    case SYS_PIPE:
    case SYS_FSTAT:
    case SYS_IS_CONSOLE:
    case SYS_CONSOLE_MODE:
    case SYS_CONSOLE_POLL:
        return BKL_PATH_IO;
    case SYS_SBRK:
    case SYS_VMSTAT:
        return BKL_PATH_VM;
    case SYS_FS_LIST:
    case SYS_FS_MKDIR:
    case SYS_FS_TOUCH:
    case SYS_FS_READ:
    case SYS_FS_WRITE:
    case SYS_FS_REMOVE:
    case SYS_FS_COPY:
    case SYS_CHDIR:
    case SYS_GETCWD:
    case SYS_FS_REMOVE_TREE:
    case SYS_SYNC:
    case SYS_FS_REPLACE:
    case SYS_FS_LINK:
    case SYS_MKNOD:
        return BKL_PATH_FS;
    default:
        return BKL_PATH_PROC;
    }
}

void trap_init(void) {
    __asm__ volatile("csrw stvec, %0\ncsrw sscratch, zero"
                     : : "r"((uintptr_t)trap_entry) : "memory");
}

/* U-mode trap only, SIE clear. This hart owns current until a switch.
 * A running thread pins its PCB and both IDs until it acknowledges exit.
 * Remote cancellation publishes kill_pending atomically. Pending interrupts
 * and cancellation must pass through the regular locked trap boundary. */
int trap_try_identity(TrapFrame *frame) {
    if (frame->scause != USER_ECALL) return 0;
    uint64_t nr = frame->registers[17];
    if (nr != SYS_GETPID && nr != SYS_GETTID) return 0;
    uintptr_t pending, enabled;
    __asm__ volatile("csrr %0, sip" : "=r"(pending));
    __asm__ volatile("csrr %0, sie" : "=r"(enabled));
    Thread *t = thread_current();
    if ((pending & enabled) || t->kill_pending) return 0;
    frame->registers[10] = nr == SYS_GETPID ? t->process->pid : t->tid;
    frame->sepc += 4;
    return 1;
}

TrapFrame *trap_handler(TrapFrame *frame) {
    const int from_user = (frame->sstatus & SSTATUS_SPP) == 0;
    if (from_user) {
        thread_current()->frame = frame;
    }
    if (!from_user && (frame->scause == 12 || frame->scause == 13 || frame->scause == 15) &&
        vm_is_kernel_guard(frame->stval)) {
        uintptr_t bottom = 0, top = 0;
        int scheduler_stack = 0;
        const Process *process = process_current_or_null();
        (void)thread_kernel_stack_bounds(frame->stval, &bottom, &top, &scheduler_stack);
        console_puts("[guard] Kernel stack fault PID=");
        console_number(process ? process->pid : 0);
        console_puts(scheduler_stack ? " scheduler stack=[" : " process stack=[");
        console_hex(bottom);
        console_puts(", ");
        console_hex(top);
        console_puts("] address=");
        console_hex(frame->stval);
        console_putc('\n');
        kernel_idle();
    }
    if (frame->scause == SUPERVISOR_EXTERNAL) {
        if (from_user) {
            kernel_lock_set_path(BKL_PATH_IRQ);
            thread_kernel_call_enter();
        }
        irq_dispatch();
        if (!from_user) return frame;
        TrapFrame *resume = thread_resume();
        thread_kernel_call_return();
        return resume; /* External IRQs preserve sepc. */
    }
    if (!from_user && frame->scause == SUPERVISOR_TIMER) {
        timer_interrupt();
        ++kernel_preemptions;
        thread_preempt();
        return frame;
    }
    if (from_user && frame->scause == SUPERVISOR_TIMER) {
        kernel_lock_set_path(BKL_PATH_TIMER);
        thread_kernel_call_enter();
        timer_interrupt();
        thread_preempt();
        TrapFrame *resume = thread_resume(); /* Interrupt sepc is already the resume address. */
        thread_kernel_call_return();
        return resume;
    }
    if (from_user && frame->scause == USER_ECALL) {
        kernel_lock_set_path(classify_syscall(frame->registers[17]));
        /* A remote hart can request exit before this hart acquires the kernel
         * lock. Do not let the cancelled thread start a new blocking syscall. */
        if (thread_current()->kill_pending) process_exit(-9);
        thread_kernel_call_enter();
        frame->sepc += 4; /* ECALL is a 32-bit instruction. */
        syscall_dispatch(frame);
        trap_preemption_point();
        TrapFrame *resume = thread_resume();
        thread_kernel_call_return();
        return resume;
    }
    if (from_user && (frame->scause == 12 || frame->scause == 13 || frame->scause == 15)) {
        kernel_lock_set_path(BKL_PATH_FAULT);
        thread_kernel_call_enter();
        const int error = vm_handle_fault(process_current()->page_table, frame->stval, frame->scause, frame->sepc);
        if (error == 0) {
            TrapFrame *resume = thread_resume(); /* Retry the same instruction, not sepc + 4. */
            thread_kernel_call_return();
            return resume;
        }
        /* A cancelled Gate wait must unwind to the normal kill boundary first. */
        thread_kernel_call_return();
        console_puts("[fault] PID="); console_number(process_current()->pid);
        console_puts(" cause="); console_number((long)frame->scause);
        console_puts(" address="); console_hex(frame->stval);
        console_puts(" error="); console_number(error); console_putc('\n');
        process_exit(error);
        return thread_resume();
    }

    console_puts(from_user ? "[trap] User trap" : "[trap] Kernel trap");
    console_puts(" scause=");
    console_hex(frame->scause);
    console_puts(" sepc=");
    console_hex(frame->sepc);
    console_puts(" stval=");
    console_hex(frame->stval);
    console_putc('\n');
    if (from_user) {
        process_exit(-1);
        return thread_resume();
    }
    kernel_idle();
}
