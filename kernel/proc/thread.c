#include "kernel/proc/thread.h"
#include "arch/riscv/hart.h"
#include "kernel/proc/process.h"
#include "kernel/proc/spinlock.h"
#include "kernel/mm/vm.h"
#include "kernel/io/console.h"
#include "syscall_numbers.h"
#include <limits.h>

#define THREAD_KERNEL_STACK_SIZE (16UL * 1024UL)
#define THREAD_STACK_REGION_SIZE (2 * PAGE_SIZE + THREAD_KERNEL_STACK_SIZE)

static Thread threads[THREAD_LIMIT];
static unsigned char kernel_stacks[THREAD_LIMIT][THREAD_STACK_REGION_SIZE]
    __attribute__((aligned(PAGE_SIZE)));
static Thread *current[HART_LIMIT];
static long next_tid = 1;
static SpinLock proc_lock = SPINLOCK_INIT("proc");

void proc_lock_acquire(void) { spinlock_acquire(&proc_lock); }
void proc_lock_release(void) { spinlock_release(&proc_lock); }
int proc_lock_held(void) { return spinlock_held(&proc_lock); }

static _Noreturn void thread_panic(const char *message) {
    console_puts("[thread] "); console_puts(message); console_putc('\n');
    kernel_idle();
}

const char *thread_state_name(ThreadState state) {
    static const char *names[] = { "Unused", "New", "Ready", "Running", "Waiting", "Zombie" };
    return names[state];
}

int thread_cancel_defer_enter(void) {
    Thread *thread = thread_current_or_null();
    if (!thread) return 0;
    proc_lock_acquire();
    if (thread->cancel_defer_depth == UINT_MAX) {
        proc_lock_release();
        return ERR_INVALID;
    }
    ++thread->cancel_defer_depth;
    proc_lock_release();
    return 0;
}

int thread_cancel_defer_leave(void) {
    Thread *thread = thread_current_or_null();
    if (!thread) return 0;
    proc_lock_acquire();
    if (!thread->cancel_defer_depth) {
        proc_lock_release();
        return ERR_INVALID;
    }
    --thread->cancel_defer_depth;
    proc_lock_release();
    return 0;
}

void thread_init(void) {
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        if (vm_unmap_kernel_guard((uintptr_t)kernel_stacks[i]) < 0)
            thread_panic("Cannot install kernel stack guard");
    }
}

int thread_process_slot_count(Process *process) {
    int count = 0;
    for (int i = 0; i < THREAD_LIMIT; ++i)
        if (threads[i].state != THREAD_UNUSED && threads[i].process == process) ++count;
    return count;
}

static Thread *allocate_thread(Process *process, int stack_slot) {
    if (next_tid == LONG_MAX) return 0;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = &threads[i];
        if (thread->state != THREAD_UNUSED) continue;
        *thread = (Thread){ .tid = next_tid++, .process = process, .state = THREAD_NEW,
                            .user_stack_slot = stack_slot };
        unsigned char *stack = kernel_stacks[i] + PAGE_SIZE;
        for (size_t j = 0; j < THREAD_KERNEL_STACK_SIZE; ++j) stack[j] = 0;
        thread->kernel_stack_top = (uintptr_t)(stack + THREAD_KERNEL_STACK_SIZE);
        if (!process->thread) process->thread = thread;
        return thread;
    }
    return 0;
}

Thread *thread_allocate(Process *process) {
    if (!process || thread_process_slot_count(process) != 0) return 0;
    return allocate_thread(process, -1);
}

Thread *thread_allocate_extra(Process *process) {
    if (!process) return 0;
    /* NEW and unjoined ZOMBIE threads still own their stack slots. */
    unsigned char used[THREAD_EXTRA_STACK_SLOTS] = {0};
    int count = 0;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        const Thread *thread = &threads[i];
        if (thread->state == THREAD_UNUSED || thread->process != process) continue;
        if (++count >= PROCESS_THREAD_LIMIT) return 0;
        if ((unsigned)thread->user_stack_slot < THREAD_EXTRA_STACK_SLOTS)
            used[thread->user_stack_slot] = 1;
    }
    for (unsigned slot = 0; slot < THREAD_EXTRA_STACK_SLOTS; ++slot)
        if (!used[slot]) return allocate_thread(process, (int)slot);
    return 0;
}

void thread_release(Thread *thread) {
    if (!thread || thread == current[hart_id()] || thread->ready_queued ||
        (thread->state != THREAD_NEW && thread->state != THREAD_ZOMBIE) ||
        thread->internal_gate_depth || thread->cancel_defer_depth ||
        thread->sync_wait_handle || thread->kernel_locks || thread->kernel_waiting ||
        thread->event_wait.active || thread->join_claimed || thread->joiner_tid ||
        thread->joining_tid)
        thread_panic("Unsafe TCB release");
    Process *process = thread->process;
    if (process) process->retired_cpu_ticks += thread->cpu_ticks;
    if (process && process->thread == thread) {
        process->thread = 0;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *candidate = &threads[i];
            if (candidate == thread || candidate->state == THREAD_UNUSED || candidate->process != process)
                continue;
            if (!process->thread) process->thread = candidate;
            if (candidate->state != THREAD_ZOMBIE) {
                process->thread = candidate;
                break;
            }
        }
    }
    *thread = (Thread){0};
}

Thread *thread_slot(int slot) {
    return slot >= 0 && slot < THREAD_LIMIT ? &threads[slot] : 0;
}
Thread *thread_current_or_null(void) { return current[hart_id()]; }
Thread *thread_current(void) {
    if (!current[hart_id()]) thread_panic("No running thread");
    return current[hart_id()];
}
void thread_set_current(Thread *thread) { current[hart_id()] = thread; }

int thread_stack_guard_bounds(uintptr_t address, uintptr_t *bottom, uintptr_t *top) {
    if (!bottom || !top) return 0;
    const uintptr_t page = address & ~(uintptr_t)(PAGE_SIZE - 1U);
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        const uintptr_t guard = (uintptr_t)kernel_stacks[i];
        if (page != guard) continue;
        *bottom = guard + PAGE_SIZE;
        *top = *bottom + THREAD_KERNEL_STACK_SIZE;
        return 1;
    }
    return 0;
}
