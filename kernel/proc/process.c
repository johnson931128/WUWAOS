#include "kernel/proc/process.h"
#include "kernel/proc/terminal_service.h"
#include "kernel/proc/event_hooks.h"
#include "kernel/io/console.h"
#include "kernel/io/tty.h"
#include "syscall_numbers.h"
#include "kernel/mm/vm.h"
#include "kernel/io/io.h"
#include "kernel/proc/scheduler.h"
#include "arch/riscv/timer.h"
#include "arch/riscv/clock.h"
#include "kernel/proc/workstate.h"
#include "kernel/fs/fs.h"
#include "kernel/fs/path.h"
#include "kernel/ipc/sync.h"
#include "kernel/exec/elf.h"
#include "drivers/virtio/block.h"
#include "arch/riscv/irq.h"
#include "arch/riscv/hart.h"
#include <limits.h>

static Process processes[PROCESS_LIMIT];
#define PROCESS_KERNEL_STACK_SIZE (16UL * 1024UL)
#define KERNEL_STACK_REGION_SIZE (PAGE_SIZE + PROCESS_KERNEL_STACK_SIZE)
static ProcessPollCallback ui_poll_callback;
static ProcessEventActiveCallback ui_active_callback;
static unsigned poll_context_depth[HART_LIMIT];
static int runtime_started;

void process_register_ui_events(ProcessPollCallback poll, ProcessEventActiveCallback active) {
    ui_poll_callback = poll;
    ui_active_callback = active;
}

static void process_poll_ui(void) {
    if (ui_poll_callback) ui_poll_callback();
}

static int process_ui_event_active(void) {
    return ui_active_callback && ui_active_callback();
}

static void process_poll_sources(void) {
    const unsigned id = hart_id();
    if (id < HART_LIMIT) ++poll_context_depth[id];
    io_poll();
    block_poll();
    process_poll_ui();
    if (id < HART_LIMIT) --poll_context_depth[id];
}

int process_runtime_started(void) { return __atomic_load_n(&runtime_started, __ATOMIC_ACQUIRE); }

int thread_wait_allowed(void) {
    const unsigned id = hart_id();
    Thread *thread = thread_current_or_null();
    return thread && thread->state == THREAD_RUNNING &&
           (id >= HART_LIMIT || !poll_context_depth[id]) && !irq_in_handler();
}

int thread_runtime_nonblocking(void) {
    const unsigned id = hart_id();
    return irq_in_handler() || (id < HART_LIMIT && poll_context_depth[id] != 0) ||
           (process_runtime_started() && process_current_or_null() == 0);
}

static int thread_event_waiting_locked(void) {
    for (int i = 0; i < THREAD_LIMIT; ++i)
        if (thread_slot(i)->event_wait.active && !thread_slot(i)->event_wait.completed) return 1;
    return 0;
}

static int thread_event_waiting(void) {
    proc_lock_acquire();
    const int waiting = thread_event_waiting_locked();
    proc_lock_release();
    return waiting;
}

static uint64_t thread_event_deadline_locked(uint64_t fallback) {
    uint64_t deadline = fallback;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        const KernelEventWait *wait = &thread_slot(i)->event_wait;
        if (!wait->active || wait->completed || !wait->deadline) continue;
        if ((int64_t)(wait->deadline - deadline) < 0) deadline = wait->deadline;
    }
    return deadline;
}

static uint64_t thread_event_deadline(uint64_t fallback) {
    proc_lock_acquire();
    const uint64_t deadline = thread_event_deadline_locked(fallback);
    proc_lock_release();
    return deadline;
}
static long next_pid = 1;
static int trace_enabled = 1;
static unsigned char scheduler_stacks[HART_LIMIT][KERNEL_STACK_REGION_SIZE] __attribute__((aligned(PAGE_SIZE)));
static KernelContext scheduler_contexts[HART_LIMIT], boot_contexts[HART_LIMIT];
static void thread_cancel_wait_locked(Thread *thread, Thread **sync_cancel, unsigned *sync_count);
static void request_group_exit(Process *process, long status, Thread *exiting);

static _Noreturn void first_run(void) {
    Thread *thread = thread_current();
    const int dying = thread->kill_pending || thread->process->state != PROCESS_LIVE;
    TrapFrame *frame = thread->frame;
    proc_lock_release();
    if (dying) thread_exit(-9);
    user_enter(frame);
}

static void prepare_first_run(Thread *thread, uintptr_t stack_top, uintptr_t pc) {
    thread->user_stack_top = stack_top;
    thread->frame = (TrapFrame *)(thread->kernel_stack_top - TF_SIZE);
    thread->context.ra = (uintptr_t)first_run;
    thread->context.sp = (uintptr_t)thread->frame;
    thread->frame->registers[2] = stack_top;
    thread->frame->sepc = pc;
    uintptr_t status;
    __asm__ volatile("csrr %0, sstatus" : "=r"(status));
    /* Return to U-mode with SPIE set, SUM/MXR clear and FP/vector state off. */
    thread->frame->sstatus = (status &
        ~((1UL << 8) | (1UL << 5) | (1UL << 1) | (1UL << 18) | (1UL << 19) |
          (3UL << 13) | (3UL << 9))) | (1UL << 5);
}

/* Caller must hold proc_lock exclusively (hart_spinlock_depth() == 1).
 * Returns on the resuming hart with proc_lock still held. */
static void suspend_locked(void) {
    Thread *thread = thread_current();
    uintptr_t status;
    __asm__ volatile("csrr %0, sstatus" : "=r"(status));
    if ((status & (1UL << 1)) || thread->state == THREAD_RUNNING ||
        !proc_lock_held() || hart_spinlock_depth() != 1) {
        console_puts("[context] Switch requires SIE=0, proc_lock only, and non-Running thread\n");
        kernel_idle();
    }
    timer_stop();
    workstate_pause(thread);
    context_switch(&thread->context, &scheduler_contexts[hart_id()]);
    /* A later dispatch restores this very C call stack and its local variables. */
}

const char *process_state_name(ProcessState state) {
    static const char *names[] = { "Unused", "New", "Live", "Dying", "Zombie" };
    return names[state];
}

static void thread_transition_locked(Thread *thread, ThreadState next, const char *reason) {
    const ThreadState previous = thread->state;
    if (previous == THREAD_READY && next != THREAD_READY) {
        scheduler_remove(thread);
    }
    thread->state = next;
    if (next == THREAD_READY) {
        scheduler_enqueue(thread);
    }
    /* Keep the interactive prompt readable; inspect the shell through pcb. */
    if (!trace_enabled || thread->process->pid == 1 || thread->process->program == PROGRAM_FAN ||
        thread->process->program == PROGRAM_WORKSTATE) {
        return;
    }
    console_puts("[thread] PID=");
    console_number(thread->process->pid);
    console_puts(" TID=");
    console_number(thread->tid);
    console_putc(' ');
    console_puts(thread_state_name(previous));
    console_puts(" -> ");
    console_puts(thread_state_name(next));
    console_puts(" (");
    console_puts(reason);
    console_puts(")\n");
}

static Thread *find_tid_locked(long tid) {
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        if (thread->state != THREAD_UNUSED && thread->tid == tid) return thread;
    }
    return 0;
}

static void wake_joiner_locked(Thread *target) {
    Thread *joiner = find_tid_locked(target->joiner_tid);
    if (joiner && joiner->state == THREAD_WAITING && joiner->wait_reason == WAIT_JOIN &&
        joiner->joining_tid == target->tid) {
        joiner->wait_reason = WAIT_NONE;
        thread_transition_locked(joiner, THREAD_READY, "joined thread exited");
    }
}

static void mark_thread_zombie_locked(Thread *thread, long status) {
    thread->exit_status = status;
    thread->event_wait = (KernelEventWait){0};
    thread->wait_reason = WAIT_NONE;
    thread->channel = thread->wait_pid = 0;
    thread->wait_status = 0;
    thread->kernel_call_active = 0;
    thread_transition_locked(thread, THREAD_ZOMBIE, "thread exit");
    if (thread->process->thread == thread) {
        Process *process = thread->process;
        process->thread = 0;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *candidate = thread_slot(i);
            if (candidate != thread && candidate->state != THREAD_UNUSED && candidate->state != THREAD_ZOMBIE &&
                candidate->process == process) { process->thread = candidate; break; }
        }
        if (!process->thread) process->thread = thread;
    }
    wake_joiner_locked(thread);
}

static int release_thread_stack(Process *process, int slot) {
    int error = thread_cancel_defer_enter();
    if (error < 0) return error;
    error = vm_thread_stack_release(process->page_table, slot);
    const int leave = thread_cancel_defer_leave();
    return error < 0 ? error : leave;
}

long thread_create(uintptr_t entry, uintptr_t argument, uintptr_t trampoline) {
    Process *process = process_current();
    Thread *caller = thread_current();
    proc_lock_acquire();
    if (process->state != PROCESS_LIVE || process->image_changing) {
        proc_lock_release();
        return ERR_BUSY;
    }
    Thread *thread = thread_allocate_extra(process);
    const uintptr_t page_table = process->page_table;
    proc_lock_release();
    if (!thread) return ERR_NO_SLOT;
    const int slot = thread->user_stack_slot;
    int executable = vm_user_executable(page_table, entry, 2);
    if (executable > 0) executable = vm_user_executable(page_table, trampoline, 2);
    if (executable <= 0) {
        proc_lock_acquire();
        thread_release(thread);
        proc_lock_release();
        return executable < 0 ? executable : ERR_ADDRESS;
    }
    proc_lock_acquire();
    int abort_create = caller->kill_pending || process->state != PROCESS_LIVE || process->image_changing;
    if (abort_create) {
        thread_release(thread);
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    proc_lock_release();
    int error = vm_thread_stack_reserve(page_table, slot);
    if (error < 0) {
        proc_lock_acquire();
        thread_release(thread);
        proc_lock_release();
        return error;
    }
    proc_lock_acquire();
    abort_create = caller->kill_pending || process->state != PROCESS_LIVE || process->image_changing;
    proc_lock_release();
    if (abort_create) {
        error = release_thread_stack(process, slot);
        if (error < 0) {
            proc_lock_acquire();
            thread->state = THREAD_ZOMBIE;
            thread->exit_status = error;
            proc_lock_release();
            request_group_exit(process, error, caller);
            caller->kill_pending = 1;
            return error;
        }
        proc_lock_acquire();
        thread_release(thread);
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    error = vm_thread_stack_prepare(page_table, slot);
    proc_lock_acquire();
    abort_create = error < 0 || caller->kill_pending || process->state != PROCESS_LIVE;
    proc_lock_release();
    if (abort_create) {
        const int cleanup_error = release_thread_stack(process, slot);
        if (cleanup_error < 0) {
            /* Keep the reserved NEW TCB alive so Process teardown owns the root. */
            proc_lock_acquire();
            thread->kill_pending = 1;
            thread->state = THREAD_ZOMBIE;
            thread->exit_status = error < 0 ? error : ERR_INTERRUPTED;
            wake_joiner_locked(thread);
            proc_lock_release();
            request_group_exit(process, cleanup_error, caller);
            caller->kill_pending = 1;
            return cleanup_error;
        }
        proc_lock_acquire();
        thread_release(thread);
        proc_lock_release();
        return error < 0 ? error : ERR_INTERRUPTED;
    }
    const uintptr_t top = USER_THREAD_STACK_BASE + (uintptr_t)(slot + 1) * USER_THREAD_STACK_STRIDE;
    prepare_first_run(thread, top, trampoline);
    thread->frame->registers[3] = caller->frame->registers[3];
    thread->frame->registers[10] = entry;
    thread->frame->registers[11] = argument;
    __asm__ volatile("fence rw, rw" : : : "memory");
    proc_lock_acquire();
    const long tid = thread->tid;
    thread_transition_locked(thread, THREAD_READY, "created");
    proc_lock_release();
    return tid;
}

long thread_gettid(void) { return thread_current()->tid; }

static int join_status_hits_stack(Thread *target, uintptr_t address) {
    if (target->user_stack_slot < 0 || address > UINTPTR_MAX - sizeof(long)) return 0;
    const uintptr_t low = USER_THREAD_STACK_BASE + (uintptr_t)target->user_stack_slot * USER_THREAD_STACK_STRIDE + PAGE_SIZE;
    const uintptr_t high = low + USER_THREAD_STACK_BYTES;
    return address < high && address + sizeof(long) > low;
}

long thread_join(long tid, uintptr_t status_address) {
    Thread *caller = thread_current();
    Process *process = caller->process;
    proc_lock_acquire();
    if (process->state != PROCESS_LIVE) { proc_lock_release(); return ERR_BUSY; }
    if (caller->kill_pending) { proc_lock_release(); return ERR_INTERRUPTED; }
    if (tid == caller->tid) { proc_lock_release(); return ERR_INVALID; }
    Thread *target = find_tid_locked(tid);
    if (!target || target->process != process) { proc_lock_release(); return ERR_INVALID; }
    if (target->state == THREAD_NEW) { proc_lock_release(); return ERR_BUSY; }
    if (target->join_claimed) { proc_lock_release(); return ERR_BUSY; }
    long chain = tid;
    for (int depth = 0; depth < THREAD_LIMIT; ++depth) {
        if (chain == caller->tid) { proc_lock_release(); return ERR_BUSY; }
        Thread *node = find_tid_locked(chain);
        if (!node || !node->joining_tid) break;
        chain = node->joining_tid;
        if (depth == THREAD_LIMIT - 1) { proc_lock_release(); return ERR_BUSY; }
    }
    target->join_claimed = 1; target->joiner_tid = caller->tid; caller->joining_tid = tid;
    while (target->state != THREAD_ZOMBIE && process->state == PROCESS_LIVE) {
        caller->wait_reason = WAIT_JOIN;
        thread_transition_locked(caller, THREAD_WAITING, "join thread");
        suspend_locked();
        if (caller->kill_pending || process->state != PROCESS_LIVE) {
            if (target->joiner_tid == caller->tid) { target->join_claimed = 0; target->joiner_tid = 0; }
            caller->joining_tid = 0;
            caller->wait_reason = WAIT_NONE;
            proc_lock_release();
            return ERR_INTERRUPTED;
        }
    }
    if (target->state != THREAD_ZOMBIE) {
        if (target->joiner_tid == caller->tid) { target->join_claimed = 0; target->joiner_tid = 0; }
        caller->joining_tid = 0;
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    const long exit_status = target->exit_status;
    const int stack_slot = target->user_stack_slot;
    const uintptr_t page_table = process->page_table;
    proc_lock_release();

    if (status_address) {
        if (join_status_hits_stack(target, status_address) || !user_writable(page_table, status_address, sizeof(long))) {
            proc_lock_acquire();
            if (target->joiner_tid == caller->tid) { target->join_claimed = 0; target->joiner_tid = 0; }
            caller->joining_tid = 0;
            proc_lock_release();
            return ERR_ADDRESS;
        }
        int error = user_write_long(page_table, status_address, exit_status);
        if (error < 0) {
            proc_lock_acquire();
            if (target->joiner_tid == caller->tid) { target->join_claimed = 0; target->joiner_tid = 0; }
            caller->joining_tid = 0;
            proc_lock_release();
            return error;
        }
    }
    if (stack_slot >= 0) {
        int error = release_thread_stack(process, stack_slot);
        if (error < 0) {
            proc_lock_acquire();
            if (target->joiner_tid == caller->tid) { target->join_claimed = 0; target->joiner_tid = 0; }
            caller->joining_tid = 0;
            proc_lock_release();
            return error;
        }
    }
    proc_lock_acquire();
    caller->joining_tid = 0; target->join_claimed = 0; target->joiner_tid = 0;
    thread_release(target);
    proc_lock_release();
    __asm__ volatile("fence rw, rw" : : : "memory");
    return tid;
}

_Noreturn void thread_exit(long status) {
    Thread *thread = thread_current();
    Process *process = thread->process;
    /* A Zombie may be joined or group-reaped once this stack switches away.
       Never publish it while an internal scope still owns resources. */
    if (thread->internal_gate_depth || thread->cancel_defer_depth) {
        console_puts("[thread] Internal scope leaked across thread exit\n");
        kernel_idle();
    }
    sync_thread_cleanup(thread);
    tty_release_raw_owner(thread->tid);
    proc_lock_acquire();
    mark_thread_zombie_locked(thread, status);
    if (process->state == PROCESS_LIVE) {
        int others = 0;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *candidate = thread_slot(i);
            if (candidate != thread && candidate->state != THREAD_UNUSED && candidate->process == process &&
                candidate->state != THREAD_ZOMBIE) { others = 1; break; }
        }
        if (!others) { process->state = PROCESS_DYING; process->exit_status = status; }
    }
    suspend_locked();
    kernel_idle();
}

Process *process_current(void) {
    return thread_current()->process;
}

Process *process_current_or_null(void) {
    Thread *thread = thread_current_or_null();
    return thread ? thread->process : 0;
}

int thread_kernel_stack_bounds(uintptr_t address, uintptr_t *bottom, uintptr_t *top,
                               int *scheduler) {
    if (!bottom || !top || !scheduler) return 0;
    if (thread_stack_guard_bounds(address, bottom, top)) {
        *scheduler = 0;
        return 1;
    }
    for (unsigned i = 0; i < HART_LIMIT; ++i) {
        const uintptr_t guard = (uintptr_t)scheduler_stacks[i];
        if ((address & ~(PAGE_SIZE - 1)) != guard) continue;
        *bottom = guard + PAGE_SIZE;
        *top = *bottom + PROCESS_KERNEL_STACK_SIZE;
        *scheduler = 1;
        return 1;
    }
    return 0;
}

Process *process_slot(int slot) {
    return &processes[slot];
}

static Process *find_pid_locked(long pid) {
    for (int i = 0; i < PROCESS_LIMIT; ++i) {
        if (processes[i].state != PROCESS_UNUSED && processes[i].pid == pid) {
            return &processes[i];
        }
    }
    return 0;
}

long process_chdir(const char *path) {
    Process *process = process_current();
    char snapshot[WUWA_PATH_MAX];
    char previous[WUWA_PATH_MAX];
    proc_lock_acquire();
    for (size_t i = 0; i < sizeof(snapshot); ++i) snapshot[i] = process->cwd[i];
    for (size_t i = 0; i < sizeof(previous); ++i) previous[i] = process->previous_cwd[i];
    proc_lock_release();
    if (path[0] == '-' && path[1] == 0) {
        if (!previous[0]) return -2;
        path = previous;
    }
    return process_chdir_from(path, snapshot);
}

long process_chdir_from(const char *path, const char *cwd_snapshot) {
    Process *process = process_current();
    proc_lock_acquire();
    if (process->cwd_changing) { proc_lock_release(); return ERR_BUSY; }
    process->cwd_changing = 1;
    proc_lock_release();
    char absolute[WUWA_PATH_MAX], canonical[WUWA_PATH_MAX];
    int result = path_absolute(cwd_snapshot, path, absolute);
    if (result < 0) {
        proc_lock_acquire();
        process->cwd_changing = 0;
        proc_lock_release();
        return result;
    }
    result = (int)fs_is_directory(absolute);
    if (result < 0) {
        proc_lock_acquire();
        process->cwd_changing = 0;
        proc_lock_release();
        return result;
    }
    path_canonical(absolute, canonical);
    proc_lock_acquire();
    size_t i = 0;
    do { process->previous_cwd[i] = process->cwd[i]; } while (process->cwd[i++]);
    i = 0;
    do { process->cwd[i] = canonical[i]; } while (canonical[i++]);
    process->cwd_changing = 0;
    proc_lock_release();
    return 0;
}

static void discard_initial_thread_locked(Process *process) {
    thread_release(process->thread);
    process->thread = 0;
    process->state = PROCESS_UNUSED;
}

static void publish_process_locked(Process *process, const char *reason) {
    process->state = PROCESS_LIVE;
    thread_transition_locked(process->thread, THREAD_READY, reason);
}

static void mark_zombie_locked(Process *process, const char *reason) {
    thread_transition_locked(process->thread, THREAD_ZOMBIE, reason);
    process->state = PROCESS_ZOMBIE;
}

static long create_process(long program, long parent_pid, uintptr_t fork_source, int publish,
                           Process **created_out) {
    proc_lock_acquire();
    int slot = -1;
    for (int i = 0; i < PROCESS_LIMIT; ++i) {
        if (processes[i].state == PROCESS_UNUSED) {
            slot = i;
            break;
        }
    }
    if (slot == -1 || next_pid == LONG_MAX) {
        proc_lock_release();
        return ERR_NO_SLOT;
    }

    Process *process = &processes[slot];
    volatile unsigned char *bytes = (volatile unsigned char *)process;
    for (size_t i = 0; i < sizeof(*process); ++i) {
        bytes[i] = 0;
    }
    process->pid = next_pid++;
    process->parent_pid = parent_pid;
    Process *parent = find_pid_locked(parent_pid);
    if (parent) {
        for (size_t i = 0; i < WUWA_PATH_MAX; ++i) {
            process->cwd[i] = parent->cwd[i];
            process->previous_cwd[i] = parent->previous_cwd[i];
        }
    } else { process->cwd[0] = '/'; process->cwd[1] = 0; }
    process->program = program;
    for (int fd = 0; fd < PROCESS_FD_LIMIT; ++fd) process->fd_table[fd] = -99;
    process->fd_table[0] = -1;
    process->fd_table[1] = -2;
    process->fd_table[2] = -3;
    process->state = PROCESS_NEW;
    process->thread = thread_allocate(process);
    if (!process->thread) {
        process->state = PROCESS_UNUSED;
        proc_lock_release();
        return ERR_NO_SLOT;
    }
    const long pid = process->pid;
    proc_lock_release();

    int error = 0;
    uintptr_t page_table = 0;
    if (fork_source) error = vm_fork(fork_source, &page_table);
    else page_table = vm_create(program);
    if (!page_table) {
        proc_lock_acquire();
        discard_initial_thread_locked(process);
        proc_lock_release();
        return error < 0 ? error : ERR_NO_MEMORY;
    }
    process->page_table = page_table;
    prepare_first_run(process->thread, USER_STACK_TOP, USER_ENTRY);
    process->thread->frame->registers[10] = (uint64_t)program;
    if (created_out) *created_out = process;
    if (publish) {
        proc_lock_acquire();
        publish_process_locked(process, "initialized");
        proc_lock_release();
    }
    return pid;
}

void process_init(void) {
    for (unsigned i = 0; i < HART_LIMIT; ++i) {
        if (vm_unmap_kernel_guard((uintptr_t)scheduler_stacks[i]) < 0) {
            console_puts("[process] Cannot install scheduler stack guard\n");
            kernel_idle();
        }
    }
    thread_init();
    scheduler_init();
    workstate_init();
    if (create_process(0, 0, 0, 1, 0) != 1) {
        console_puts("[process] Cannot create init\n");
        kernel_idle();
    }
}

long process_start_gui_terminal(TtyOutputConsumer consumer, void *context, TtyId *id_out) {
    if (!consumer || !id_out) return ERR_INVALID;
    const TtyId id = tty_session_create(consumer, context);
    if (!id) return ERR_NO_SLOT;
    Process *process = 0;
    const long pid = create_process(0, 0, 0, 0, &process);
    if (pid < 0) {
        (void)tty_session_close(id);
        tty_release(id);
        return pid;
    }
    if (!process || io_attach_tty(process, id) < 0) {
        if (process) {
            io_close_process(process);
            const uintptr_t root = process->page_table;
            if (vm_destroy(root) == 0) {
                proc_lock_acquire();
                process->page_table = 0;
                discard_initial_thread_locked(process);
                proc_lock_release();
            } else {
                proc_lock_acquire();
                process->parent_pid = 0;
                mark_zombie_locked(process, "terminal cleanup deferred");
                proc_lock_release();
            }
        }
        (void)tty_session_close(id);
        tty_release(id);
        return ERR_NO_SLOT;
    }
    process->terminal_session = id;
    proc_lock_acquire();
    publish_process_locked(process, "graphical terminal ready");
    proc_lock_release();
    *id_out = id;
    return pid;
}

long process_spawn(long program) {
    if (program != PROGRAM_WORKER && program != PROGRAM_QUICK) {
        return ERR_INVALID;
    }
    Process *parent = process_current();
    Process *child = 0;
    const long pid = create_process(program, parent->pid, 0, 0, &child);
    if (pid < 0) return pid;
    io_inherit(child, parent);
    proc_lock_acquire();
    publish_process_locked(child, "initialized with inherited descriptors");
    proc_lock_release();
    return pid;
}

long process_fork(void) {
    Process *parent = process_current();
    Thread *caller = thread_current();
    proc_lock_acquire();
    if (parent->state != PROCESS_LIVE || parent->image_changing || thread_process_slot_count(parent) != 1) {
        proc_lock_release();
        return ERR_BUSY;
    }
    parent->image_changing = 1;
    const uintptr_t parent_root = parent->page_table;
    proc_lock_release();

    Process *child = 0;
    const long pid = create_process(parent->program, parent->pid, parent_root, 0, &child);
    if (pid < 0) {
        proc_lock_acquire();
        parent->image_changing = 0;
        proc_lock_release();
        return pid;
    }
    /* VM checked cancellation before committing. No operation below waits. */
    volatile unsigned char *to = (volatile unsigned char *)child->thread->frame;
    const unsigned char *from = (const unsigned char *)caller->frame;
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) {
        to[i] = from[i];
    }
    child->thread->frame->registers[10] = 0;
    child->thread->user_stack_slot = caller->user_stack_slot;
    child->thread->user_stack_top = caller->user_stack_top;
    io_inherit(child, parent);
    proc_lock_acquire();
    publish_process_locked(child, "fork copied user state");
    parent->image_changing = 0;
    proc_lock_release();
    return pid;
}

static long process_install_image(Process *process, uintptr_t root, long program, uintptr_t entry, uintptr_t stack);

long process_exec(long program, const char *argument) {
    if (program < PROGRAM_WORKER || (program > PROGRAM_FAN && program != PROGRAM_WORKSTATE) ||
        (program == PROGRAM_FAN && (argument == 0 || argument[0] != '/'))) {
        return ERR_INVALID; /* Preserve the current image on failure. */
    }
    Process *process = process_current();
    proc_lock_acquire();
    if (process->state != PROCESS_LIVE || process->image_changing || thread_process_slot_count(process) != 1) {
        proc_lock_release();
        return ERR_BUSY;
    }
    process->image_changing = 1;
    proc_lock_release();

    const uintptr_t root = vm_create(program);
    if (root == 0) {
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return ERR_NO_MEMORY;
    }
    uintptr_t stack = USER_STACK_TOP;
    if (program == PROGRAM_FAN) {
        stack -= 128; /* Keep the path above the downward-growing call stack. */
        size_t length = 0;
        while (argument[length]) ++length;
        const int error = user_copy_to(root, stack, argument, length + 1);
        if (error < 0) {
            (void)vm_destroy(root);
            proc_lock_acquire();
            process->image_changing = 0;
            proc_lock_release();
            return error;
        }
    }
    if (process->state != PROCESS_LIVE || thread_current()->kill_pending) {
        (void)vm_destroy(root);
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    return process_install_image(process, root, program, USER_ENTRY, stack);
}

static long exec_stack(uintptr_t old_root, uintptr_t root, size_t argc, uintptr_t user_argv,
                       uintptr_t *stack) {
    if (!argc && !user_argv) return 0; /* Preserve the legacy entry ABI. */
    uintptr_t source[EXEC_MAX_ARGS];
    uintptr_t target[EXEC_MAX_ARGS + 1] = {0};
    char strings[EXEC_ARG_BYTES];
    if (argc) {
        int error = user_copy_from(old_root, source, user_argv, argc * sizeof(source[0]));
        if (error < 0) return error;
    }
    size_t used = 0;
    for (size_t i = 0; i < argc; ++i) {
        target[i] = used;
        unsigned char byte;
        do {
            if (used == sizeof(strings)) return ERR_INVALID;
            size_t offset = used - target[i];
            if (source[i] > UINTPTR_MAX - offset) return ERR_ADDRESS;
            int error = user_read_byte(old_root, source[i] + offset, &byte);
            if (error < 0) return error;
            strings[used++] = (char)byte;
        } while (byte);
        trap_preemption_point();
    }
    const uintptr_t base = USER_STACK_TOP - used;
    for (size_t i = 0; i < argc; ++i) target[i] += base;
    const size_t vector_size = (argc + 1) * sizeof(target[0]);
    *stack = (base - vector_size) & ~(uintptr_t)15;
    int error = user_copy_to(root, base, strings, used);
    return error < 0 ? error : user_copy_to(root, *stack, target, vector_size);
}

long process_exec_path(const char *path, size_t argc, uintptr_t user_argv) {
    if (argc > EXEC_MAX_ARGS) return ERR_INVALID;
    Process *process = process_current();
    proc_lock_acquire();
    if (process->state != PROCESS_LIVE || process->image_changing || thread_process_slot_count(process) != 1) {
        proc_lock_release();
        return ERR_BUSY;
    }
    process->image_changing = 1;
    proc_lock_release();

    uintptr_t root, entry;
    long result = elf_load(path, &root, &entry);
    if (result < 0) {
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return result;
    }
    if (process->state != PROCESS_LIVE || thread_current()->kill_pending) {
        (void)vm_destroy(root);
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    uintptr_t stack = USER_STACK_TOP;
    result = exec_stack(process->page_table, root, argc, user_argv, &stack);
    if (result < 0) {
        (void)vm_destroy(root);
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return result;
    }
    result = process_install_image(process, root, PROGRAM_ELF, entry, stack);
    if (result == 0 && stack != USER_STACK_TOP) {
        thread_current()->frame->registers[10] = argc;
        thread_current()->frame->registers[11] = stack;
    }
    return result;
}

static long process_install_image(Process *process, uintptr_t root, long program, uintptr_t entry, uintptr_t stack) {
    int error = thread_cancel_defer_enter();
    if (error < 0) {
        (void)vm_destroy(root);
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return error;
    }
    error = vm_scope_enter();
    if (error < 0) {
        (void)vm_destroy(root);
        (void)thread_cancel_defer_leave();
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return error;
    }
    if (process->state != PROCESS_LIVE || thread_current()->kill_pending) {
        (void)vm_scope_leave();
        (void)vm_destroy(root);
        (void)thread_cancel_defer_leave();
        proc_lock_acquire();
        process->image_changing = 0;
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    sync_thread_cleanup(thread_current()); /* New image must not inherit held mutexes. */
    (void)io_console_mode(0); /* Successful exec resets raw input ownership. */
    const uintptr_t old_root = process->page_table;
    Thread *caller = thread_current();
    const uint64_t status = caller->frame->sstatus;
    volatile unsigned char *bytes = (volatile unsigned char *)caller->frame;
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) {
        bytes[i] = 0;
    }
    caller->frame->registers[2] = stack;
    caller->frame->registers[10] = program == PROGRAM_ELF ? 0 : (uint64_t)program;
    caller->frame->registers[11] = program == PROGRAM_FAN ? stack : 0;
    caller->frame->sepc = entry;
    caller->frame->sstatus = status;
    proc_lock_acquire();
    caller->user_stack_slot = -1;
    caller->user_stack_top = USER_STACK_TOP;
    process->program = program;
    process->page_table = root;
    caller->wait_reason = WAIT_NONE;
    caller->channel = caller->wait_pid = 0;
    caller->wait_status = 0;
    proc_lock_release();
    vm_enable(root);
    (void)vm_destroy(old_root);
    if (trace_enabled) {
        console_puts("[exec] PID=");
        console_number(process->pid);
        console_puts(program == PROGRAM_ELF ? " retained; loaded WUFS ELF, program=" :
                     " retained; loaded app image, program=");
        console_number(program);
        console_putc('\n');
    }
    error = vm_scope_leave();
    const int defer_error = thread_cancel_defer_leave();
    proc_lock_acquire();
    process->image_changing = 0;
    proc_lock_release();
    return error < 0 ? error : defer_error;
}

long thread_yield(void) {
    proc_lock_acquire();
    thread_transition_locked(thread_current(), THREAD_READY, "yield");
    suspend_locked();
    proc_lock_release();
    return 0;
}

void thread_preempt(void) {
    Thread *thread = thread_current();
    proc_lock_acquire();
    ++thread->preemptions;
    thread_transition_locked(thread, THREAD_READY, "time slice expired");
    suspend_locked();
    proc_lock_release();
}

long thread_sleep(long channel) {
    if (channel <= 0) {
        return ERR_INVALID;
    }
    Thread *thread = thread_current();
    proc_lock_acquire();
    thread->wait_reason = WAIT_CHANNEL;
    thread->channel = channel;
    thread_transition_locked(thread, THREAD_WAITING, "sleep channel");
    suspend_locked();
    const int killed = thread->kill_pending != 0;
    proc_lock_release();
    return killed ? ERR_INTERRUPTED : 0;
}

long thread_sleep_ms(long milliseconds) {
    if (milliseconds < 1 || milliseconds > 60000) return ERR_INVALID;
    const uint64_t deadline = clock_ticks() + clock_ms_ticks((unsigned long)milliseconds);
    return thread_wait_event(0, 0, 0, deadline, 0);
}

long thread_wakeup(long channel) {
    if (channel <= 0) {
        return ERR_INVALID;
    }
    long count = 0;
    proc_lock_acquire();
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        if (thread->state == THREAD_WAITING &&
            thread->wait_reason == WAIT_CHANNEL && thread->channel == channel) {
            thread->wait_reason = WAIT_NONE;
            thread->channel = 0;
            thread_transition_locked(thread, THREAD_READY, "wakeup channel");
            ++count;
        }
    }
    proc_lock_release();
    return count;
}

static int reap(Process *process, int may_wait) {
    /* Caller owns process via wait_claimed. Destroy VM outside proc_lock. */
    proc_lock_acquire();
    const uintptr_t page_table = process->page_table;
    proc_lock_release();
    if (page_table) {
        const int error = may_wait ? vm_destroy(page_table) : vm_try_destroy(page_table);
        if (error < 0) return error;
    }
    proc_lock_acquire();
    process->page_table = 0;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        if (thread->state == THREAD_ZOMBIE && thread->process == process) thread_release(thread);
    }
    volatile unsigned char *bytes = (volatile unsigned char *)process;
    for (size_t i = 0; i < sizeof(*process); ++i) bytes[i] = 0;
    proc_lock_release();
    return 0;
}

static long collect_child(Process *parent, Process *child, uintptr_t status) {
    const long pid = child->pid;
    const long exit_status = child->exit_status;
    if (status != 0) {
        if (!user_writable(parent->page_table, status, sizeof(long))) {
            return ERR_ADDRESS;
        }
        const int error = user_write_long(parent->page_table, status, exit_status);
        if (error < 0) return error;
    }
    const int reap_error = reap(child, 1);
    if (reap_error < 0) return reap_error;
    if (trace_enabled) {
        console_puts("[wait] collected PID=");
        console_number(pid);
        console_puts(" status=");
        console_number(exit_status);
        console_putc('\n');
    }
    return pid;
}

static void wake_child_waiters_locked(Process *parent, long child_pid) {
    if (!parent || parent->state != PROCESS_LIVE) return;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *waiter = thread_slot(i);
        if (waiter->state == THREAD_WAITING && waiter->process == parent &&
            waiter->wait_reason == WAIT_CHILD &&
            (waiter->wait_pid == WAIT_ANY_CHILD || waiter->wait_pid == child_pid)) {
            thread_transition_locked(waiter, THREAD_READY, "child wait changed");
        }
    }
}

static void release_wait_claim_locked(Process *child, Thread *caller) {
    if (!child || child->wait_claim_tid != caller->tid) return;
    child->wait_claimed = 0;
    child->wait_claim_tid = 0;
    wake_child_waiters_locked(caller->process, child->pid);
}

static long wait_any_child(Process *parent, Thread *caller, uintptr_t status_address) {
    for (;;) {
        proc_lock_acquire();
        if (caller->kill_pending || parent->state != PROCESS_LIVE) {
            proc_lock_release();
            return ERR_INTERRUPTED;
        }
        int have_child = 0;
        Process *claimed = 0;
        long claimed_pid = 0;
        for (int i = 0; i < PROCESS_LIMIT; ++i) {
            Process *child = &processes[i];
            if (child->state == PROCESS_UNUSED || child->parent_pid != parent->pid) continue;
            have_child = 1;
            if (child->state != PROCESS_ZOMBIE || child->wait_claimed) continue;
            claimed = child;
            claimed_pid = child->pid;
            child->wait_claimed = 1;
            child->wait_claim_tid = caller->tid;
            break;
        }
        if (claimed) {
            proc_lock_release();
            const long result = collect_child(parent, claimed, status_address);
            proc_lock_acquire();
            if (result < 0) release_wait_claim_locked(claimed, caller);
            else wake_child_waiters_locked(parent, claimed_pid);
            proc_lock_release();
            return result;
        }
        if (!have_child) {
            proc_lock_release();
            return ERR_NO_CHILD;
        }
        caller->wait_reason = WAIT_CHILD;
        caller->wait_pid = WAIT_ANY_CHILD;
        thread_transition_locked(caller, THREAD_WAITING, "wait any child");
        suspend_locked();
        caller->wait_reason = WAIT_NONE;
        caller->wait_pid = 0;
        proc_lock_release();
    }
}

long process_wait(long pid, uintptr_t status_address) {
    Process *parent = process_current();
    Thread *caller = thread_current();
    if (pid == WAIT_ANY_CHILD) {
        proc_lock_acquire();
        if (parent->state != PROCESS_LIVE) { proc_lock_release(); return ERR_BUSY; }
        if (caller->kill_pending) { proc_lock_release(); return ERR_INTERRUPTED; }
        proc_lock_release();
        return wait_any_child(parent, caller, status_address);
    }

    proc_lock_acquire();
    if (parent->state != PROCESS_LIVE) { proc_lock_release(); return ERR_BUSY; }
    if (caller->kill_pending) { proc_lock_release(); return ERR_INTERRUPTED; }
    Process *child = find_pid_locked(pid);
    if (child == 0 || child->parent_pid != parent->pid) {
        proc_lock_release();
        return ERR_NO_CHILD;
    }
    if (child->wait_claimed) { proc_lock_release(); return ERR_BUSY; }
    child->wait_claimed = 1; child->wait_claim_tid = caller->tid;
    const uintptr_t parent_root = parent->page_table;
    proc_lock_release();

    if (status_address != 0 &&
        !user_writable(parent_root, status_address, sizeof(long))) {
        proc_lock_acquire();
        if (child->pid == pid) release_wait_claim_locked(child, caller);
        proc_lock_release();
        return ERR_ADDRESS;
    }

    proc_lock_acquire();
    if (caller->kill_pending || parent->state != PROCESS_LIVE || find_pid_locked(pid) != child ||
        child->parent_pid != parent->pid) {
        const int interrupted = caller->kill_pending || parent->state != PROCESS_LIVE;
        if (child->pid == pid) release_wait_claim_locked(child, caller);
        proc_lock_release();
        return interrupted ? ERR_INTERRUPTED : ERR_NO_CHILD;
    }
    while (child->state != PROCESS_ZOMBIE) {
        caller->wait_reason = WAIT_CHILD;
        caller->wait_pid = pid;
        caller->wait_status = status_address;
        thread_transition_locked(caller, THREAD_WAITING, "wait child");
        suspend_locked();
        if (caller->kill_pending || parent->state != PROCESS_LIVE) {
            release_wait_claim_locked(find_pid_locked(pid), caller);
            caller->wait_reason = WAIT_NONE; caller->wait_pid = 0; caller->wait_status = 0;
            proc_lock_release();
            return ERR_INTERRUPTED;
        }
        child = find_pid_locked(pid);
        if (child == 0 || child->parent_pid != parent->pid) break;
    }
    caller->wait_reason = WAIT_NONE;
    caller->wait_pid = 0;
    caller->wait_status = 0;
    child = find_pid_locked(pid);
    if (child == 0 || child->parent_pid != parent->pid || child->state != PROCESS_ZOMBIE) {
        release_wait_claim_locked(child, caller);
        proc_lock_release();
        return ERR_NO_CHILD;
    }
    proc_lock_release();

    const long result = collect_child(parent, child, status_address);
    /* A successful reap zeroes the child slot. Otherwise the result remains retryable. */
    proc_lock_acquire();
    if (result < 0) release_wait_claim_locked(child, caller);
    else wake_child_waiters_locked(parent, pid);
    proc_lock_release();
    return result;
}

static void request_group_exit(Process *process, long status, Thread *exiting) {
    Thread *sync_cancel[THREAD_LIMIT];
    unsigned sync_count = 0;
    proc_lock_acquire();
    if (process->state == PROCESS_LIVE) {
        process->state = PROCESS_DYING;
        process->exit_status = status;
    }
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        if (thread->state == THREAD_UNUSED || thread->process != process || thread == exiting ||
            thread->state == THREAD_ZOMBIE) continue;
        thread->kill_pending = 1;
        if (!thread->cancel_defer_depth) thread_cancel_wait_locked(thread, sync_cancel, &sync_count);
    }
    proc_lock_release();
    for (unsigned i = 0; i < sync_count; ++i) sync_thread_cancel_wait(sync_cancel[i]);
}

static void notify_process_exit_locked(Process *process) {
    for (int i = 0; i < PROCESS_LIMIT; ++i) {
        Process *child = &processes[i];
        if (child->state != PROCESS_UNUSED && child->parent_pid == process->pid) {
            child->parent_pid = 0; /* The scheduler owns orphan reclamation. */
        }
    }
    wake_child_waiters_locked(find_pid_locked(process->parent_pid), process->pid);
}

_Noreturn void process_exit(long status) {
    Thread *thread = thread_current();
    Process *process = thread->process;
    request_group_exit(process, status, thread);
    thread_exit(status);
}

long process_kill(long pid) {
    Process *caller = process_current();
    proc_lock_acquire();
    Process *target = find_pid_locked(pid);
    if (target == 0 || target == caller || target->pid == 1 ||
        target->parent_pid != caller->pid || target->state == PROCESS_NEW ||
        target->state == PROCESS_ZOMBIE) {
        proc_lock_release();
        return ERR_INVALID;
    }
    proc_lock_release();
    request_group_exit(target, -9, 0);
    return 0;
}

static void thread_event_cancel_locked(Thread *thread, long result);

static void thread_cancel_wait_locked(Thread *thread, Thread **sync_cancel, unsigned *sync_count) {
    if (thread->event_wait.active) {
        thread_event_cancel_locked(thread, ERR_INTERRUPTED);
        return;
    }
    switch (thread->wait_reason) {
    case WAIT_CHANNEL:
        thread->channel = 0;
        thread->wait_reason = WAIT_NONE;
        if (thread->state == THREAD_WAITING) thread_transition_locked(thread, THREAD_READY, "wait cancelled");
        break;
    case WAIT_CHILD:
        if (thread->wait_pid > 0) release_wait_claim_locked(find_pid_locked(thread->wait_pid), thread);
        thread->wait_pid = 0;
        thread->wait_status = 0;
        thread->wait_reason = WAIT_NONE;
        if (thread->state == THREAD_WAITING) thread_transition_locked(thread, THREAD_READY, "wait cancelled");
        break;
    case WAIT_JOIN: {
        thread->wait_reason = WAIT_NONE; /* Join retains its TID claim until its stack unwinds. */
        if (thread->state == THREAD_WAITING) thread_transition_locked(thread, THREAD_READY, "join cancelled");
        break;
    }
    case WAIT_SYNC:
        if (*sync_count < THREAD_LIMIT) sync_cancel[(*sync_count)++] = thread;
        break;
    default:
        break;
    }
}

static void finalize_dying_processes(void) {
    for (int p = 0; p < PROCESS_LIMIT; ++p) {
        Process *process = &processes[p];
        proc_lock_acquire();
        if (process->state != PROCESS_DYING || process->finalizing) {
            proc_lock_release();
            continue;
        }
        int ready = 1;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *thread = thread_slot(i);
            if (thread->state != THREAD_UNUSED && thread->process == process && thread->state != THREAD_ZOMBIE) {
                ready = 0; break;
            }
        }
        if (!ready) {
            proc_lock_release();
            continue;
        }
        process->finalizing = 1;
        const uintptr_t page_table = process->page_table;
        const TtyId session = process->terminal_session;
        const int restore_term = process->program == PROGRAM_FAN || process->program == PROGRAM_WORKSTATE;
        const long pid = process->pid;
        const long exit_status = process->exit_status;
        Thread *zombies[THREAD_LIMIT];
        unsigned zombie_count = 0;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *thread = thread_slot(i);
            if (thread->state == THREAD_ZOMBIE && thread->process == process) {
                zombies[zombie_count++] = thread;
            }
        }
        proc_lock_release();

        if (page_table) {
            if (vm_try_destroy(page_table) < 0) {
                proc_lock_acquire();
                process->finalizing = 0;
                proc_lock_release();
                continue;
            }
        }
        for (unsigned i = 0; i < zombie_count; ++i) {
            sync_thread_cleanup(zombies[i]);
            tty_release_raw_owner(zombies[i]->tid);
        }
        io_cleanup_process_terminal(process, restore_term, session);

        proc_lock_acquire();
        process->page_table = 0;
        process->terminal_session = TTY_ID_INVALID;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *thread = thread_slot(i);
            if (thread->state == THREAD_ZOMBIE && thread->process == process) thread_release(thread);
        }
        process->state = PROCESS_ZOMBIE;
        process->finalizing = 0;
        notify_process_exit_locked(process);
        proc_lock_release();

        if (trace_enabled) {
            console_puts("[exit] PID="); console_number(pid);
            console_puts(" status="); console_number(exit_status); console_putc('\n');
        }
    }
}

long thread_block_sync(void) {
    Thread *thread = thread_current();
    proc_lock_acquire();
    if (!thread->sync_woken && !thread->kill_pending) {
        thread->wait_reason = WAIT_SYNC;
        thread_transition_locked(thread, THREAD_WAITING, "sync wait");
        suspend_locked();
    }
    thread->sync_woken = 0;
    if (thread->wait_reason == WAIT_SYNC) thread->wait_reason = WAIT_NONE;
    const int killed = thread->kill_pending != 0;
    proc_lock_release();
    return killed ? ERR_INTERRUPTED : 0;
}

void thread_wake_sync(Thread *thread) {
    proc_lock_acquire();
    thread->sync_woken = 1;
    if (thread->state == THREAD_WAITING && thread->wait_reason == WAIT_SYNC) {
        thread->wait_reason = WAIT_NONE;
        thread_transition_locked(thread, THREAD_READY, "sync wakeup");
    }
    proc_lock_release();
}

void thread_kernel_call_enter(void) {
    Thread *thread = thread_current_or_null();
    if (thread) thread->kernel_call_active = 1;
}

void thread_kernel_call_return(void) {
    Thread *thread = thread_current_or_null();
    if (!thread) return;
    if (thread->cancel_defer_depth || thread->internal_gate_depth) {
        console_puts("[gate] Internal scope leaked across trap return\n");
        kernel_idle();
    }
    thread->kernel_call_active = 0;
    if (thread->kill_pending) {
        thread->kill_pending = 0;
        process_exit(-9);
    }
}

static void complete_event_wait_locked(Thread *thread, long result) {
    KernelEventWait *wait = &thread->event_wait;
    if (!wait->active || wait->completed) return;
    wait->result = result;
    wait->completed = 1;
    if (thread->state == THREAD_WAITING && thread->wait_reason == WAIT_EVENT)
        thread_transition_locked(thread, THREAD_READY, "event completed");
}

long thread_wait_event(KernelEventSource *source, uint32_t generation, uint64_t sequence,
                        uint64_t deadline, long timeout_result) {
    if (!thread_wait_allowed()) return ERR_BUSY;
    uintptr_t status;
    __asm__ volatile("csrr %0, sstatus" : "=r"(status));
    if (status & (1UL << 1)) return ERR_BUSY;

    proc_lock_acquire();
    Thread *thread = thread_current_or_null();
    if (!thread || thread->state != THREAD_RUNNING || thread->event_wait.active) {
        proc_lock_release();
        return ERR_BUSY;
    }
    if (thread->kill_pending && !thread->cancel_defer_depth) {
        proc_lock_release();
        return ERR_INTERRUPTED;
    }
    if (source) {
        if (!source->active || source->generation != generation) {
            proc_lock_release();
            return ERR_IO;
        }
        if (source->sequence != sequence) {
            proc_lock_release();
            return 0;
        }
    } else if (!deadline) {
        proc_lock_release();
        return ERR_INVALID;
    }
    if (deadline && (int64_t)(clock_ticks() - deadline) >= 0) {
        proc_lock_release();
        return timeout_result;
    }

    thread->event_wait = (KernelEventWait){
        .source = source,
        .generation = generation,
        .sequence = sequence,
        .deadline = deadline,
        .timeout_result = timeout_result,
        .active = 1
    };
    thread->wait_reason = WAIT_EVENT;
    thread_transition_locked(thread, THREAD_WAITING, deadline ? "event/deadline wait" : "event wait");
    suspend_locked();

    /* The result lives in the TCB; source may already name a reused slot. */
    const long result = thread->event_wait.result;
    thread->event_wait = (KernelEventWait){0};
    if (thread->wait_reason == WAIT_EVENT) thread->wait_reason = WAIT_NONE;
    proc_lock_release();
    return result;
}

/* Called exclusively from event.c while holding proc_lock. */
void thread_event_notify(KernelEventSource *source, uint32_t generation, long result) {
    if (!source) return;
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        KernelEventWait *wait = &thread->event_wait;
        if (thread->state == THREAD_UNUSED || !wait->active || wait->completed ||
            wait->source != source || wait->generation != generation) continue;
        complete_event_wait_locked(thread, result);
    }
}

void thread_event_poll_timeouts(void) {
    const uint64_t now = clock_ticks();
    proc_lock_acquire();
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        KernelEventWait *wait = &thread->event_wait;
        if (!wait->active || wait->completed || !wait->deadline) continue;
        if ((int64_t)(now - wait->deadline) >= 0) complete_event_wait_locked(thread, wait->timeout_result);
    }
    proc_lock_release();
}

static void thread_event_cancel_locked(Thread *thread, long result) {
    if (!thread || !thread->event_wait.active || thread->cancel_defer_depth) return;
    /* Cancellation wins until the saved caller resumes and unwinds. */
    thread->event_wait.result = result;
    thread->event_wait.completed = 1;
    if (thread->state == THREAD_WAITING && thread->wait_reason == WAIT_EVENT)
        thread_transition_locked(thread, THREAD_READY, "event cancelled");
}

void thread_event_cancel(Thread *thread, long result) {
    proc_lock_acquire();
    thread_event_cancel_locked(thread, result);
    proc_lock_release();
}

static const char *program_name(long program) {
    static const char *names[] = { "shell", "worker", "quick", "writer", "reader", "counter", "fan", "elf", "workstate" };
    return names[program];
}

const char *process_name(const Process *process) { return program_name(process->program); }

static const char *waiting_for(const Thread *thread) {
    if (thread->state != THREAD_WAITING) {
        return "-";
    }
    if (thread->wait_reason == WAIT_CHILD) {
        return "child";
    }
    if (thread->wait_reason == WAIT_CHANNEL) {
        return "channel";
    }
    if (thread->wait_reason == WAIT_SYNC) return "sync";
    if (thread->wait_reason == WAIT_EVENT)
        return thread->event_wait.source ? "event" : "timer";
    return "-";
}

long process_list(void) {
    struct {
        long pid, parent_pid, program, tid;
        const char *state;
        const char *wait;
    } rows[PROCESS_LIMIT];
    long count = 0;
    unsigned free_threads = 0;

    proc_lock_acquire();
    for (int i = 0; i < PROCESS_LIMIT; ++i) {
        const Process *process = &processes[i];
        if (process->state == PROCESS_UNUSED) continue;
        rows[count].pid = process->pid;
        rows[count].parent_pid = process->parent_pid;
        rows[count].program = process->program;
        rows[count].state = process->thread ? thread_state_name(process->thread->state) : process_state_name(process->state);
        rows[count].wait = process->thread ? waiting_for(process->thread) : "-";
        rows[count].tid = process->thread ? process->thread->tid : 0;
        ++count;
    }
    for (int i = 0; i < THREAD_LIMIT; ++i)
        if (thread_slot(i)->state == THREAD_UNUSED) ++free_threads;
    proc_lock_release();

    console_puts("PID PPID NAME STATE WAIT TID\n");
    for (long i = 0; i < count; ++i) {
        console_number(rows[i].pid);
        console_putc(' ');
        console_number(rows[i].parent_pid);
        console_putc(' ');
        console_puts(program_name(rows[i].program));
        console_putc(' ');
        console_puts(rows[i].state);
        console_putc(' ');
        console_puts(rows[i].wait);
        console_putc(' ');
        console_number(rows[i].tid);
        console_putc('\n');
    }
    console_puts("Free PCB slots: ");
    console_number(PROCESS_LIMIT - count);
    console_putc('\n');
    console_puts("Free TCB slots: "); console_number(free_threads); console_putc('\n');
    scheduler_print_ready();
    irq_print_stats();
    fs_print_cache_stats();
    console_puts("Online hart mask="); console_hex(hart_online_mask());
    console_puts(" kernel_preemptions="); console_number(trap_kernel_preemptions()); console_putc('\n');
    kernel_lock_print_stats();
    block_print_stats();
    page_print_stats();
    return count;
}

long process_inspect(long pid) {
    const int scope_error = vm_scope_enter();
    if (scope_error < 0) return scope_error;
    Process proc_snap;
    Thread thread_snap;
    int has_thread = 0;
    uintptr_t frame_sepc = 0, frame_sp = 0;
    int has_frame = 0;

    proc_lock_acquire();
    const Process *process = find_pid_locked(pid);
    if (process == 0) {
        proc_lock_release();
        (void)vm_scope_leave();
        return ERR_INVALID;
    }
    proc_snap = *process;
    if (process->thread) {
        has_thread = 1;
        thread_snap = *process->thread;
        if (thread_snap.frame) {
            has_frame = 1;
            frame_sepc = thread_snap.frame->sepc;
            frame_sp = thread_snap.frame->registers[2];
        }
    }
    proc_lock_release();

    console_puts("PCB PID=");
    console_number(pid);
    console_puts(" PPID=");
    console_number(proc_snap.parent_pid);
    console_puts(" name=");
    console_puts(program_name(proc_snap.program));
    if (!has_thread) {
        console_puts(" state=Zombie process_state=");
        console_puts(process_state_name(proc_snap.state));
        console_puts("\n(no occupied Thread slots)\nexit_status=");
        console_number(proc_snap.exit_status); console_putc('\n');
        vm_print_space(proc_snap.page_table);
        const int leave_error = vm_scope_leave();
        return leave_error < 0 ? leave_error : 0;
    }
    console_puts(" state=");
    console_puts(thread_state_name(thread_snap.state));
    console_puts(" process_state=");
    console_puts(process_state_name(proc_snap.state));
    console_puts(" TID=");
    console_number(thread_snap.tid);
    console_puts(" ready_queued=");
    console_number(thread_snap.ready_queued);
    console_puts("\ncwd=");
    console_puts(proc_snap.cwd);
    console_puts("\ndispatches=");
    console_number((long)thread_snap.dispatches);
    console_puts(" hart="); console_number(thread_snap.last_hart);
    console_puts(" preemptions=");
    console_number((long)thread_snap.preemptions);
    console_puts("\npage_table=");
    console_hex(proc_snap.page_table);
    console_puts(" kernel_stack_top=");
    console_hex(thread_snap.kernel_stack_top);
    console_puts("\nkernel_context_sp=");
    console_hex(thread_snap.context.sp);
    console_puts(" kernel_context_ra=");
    console_hex(thread_snap.context.ra);
    console_puts(" (saved at last switch; stale while Running)");
    console_puts(" user_stack_top=");
    console_hex(thread_snap.user_stack_top);
    if (has_frame) {
        console_puts("\nframe=ready sepc=");
        console_hex(frame_sepc);
        console_puts(" saved_sp=");
        console_hex(frame_sp);
    } else {
        console_puts("\nframe=initializing sepc=(unavailable) saved_sp=(unavailable)");
    }
    console_puts("\nwait=");
    console_puts(waiting_for(&thread_snap));
    console_puts(" channel=");
    console_number(thread_snap.channel);
    console_puts(" child=");
    console_number(thread_snap.wait_pid);
    console_puts(" exit_status=");
    console_number(proc_snap.exit_status);
    console_puts("\nFDs=");
    for (int fd = 0; fd < PROCESS_FD_LIMIT; ++fd) {
        console_number(proc_snap.fd_table[fd]);
        console_putc(fd + 1 == PROCESS_FD_LIMIT ? '\n' : ' ');
    }
    console_puts("\nwait_source=");
    console_hex((uintptr_t)thread_snap.event_wait.source);
    console_puts(" generation=");
    console_number(thread_snap.event_wait.generation);
    console_puts(" sequence=");
    console_number((long)thread_snap.event_wait.sequence);
    console_puts(" deadline=");
    console_number((long)thread_snap.event_wait.deadline);
    console_puts(" completed=");
    console_number(thread_snap.event_wait.completed);
    console_puts(" result=");
    console_number(thread_snap.event_wait.result);
    console_puts(" kernel_call_active=");
    console_number(thread_snap.kernel_call_active);
    console_puts(" kill_pending=");
    console_number(thread_snap.kill_pending);
    console_putc('\n');
    vm_print_space(proc_snap.page_table);
    const int leave_error = vm_scope_leave();
    if (leave_error < 0) return leave_error;
    return 0;
}

long process_trace(long enabled) {
    if (enabled != 0 && enabled != 1) {
        return ERR_INVALID;
    }
    trace_enabled = (int)enabled;
    return 0;
}

long process_pipeline(uintptr_t result_address) {
    (void)result_address;
    return ERR_NO_SYSCALL; /* Retained number; general pipes use SYS_PIPE. */
}

TrapFrame *thread_resume(void) {
    if (!irq_enabled() || process_ui_event_active() || block_poll_pending()) {
        process_poll_sources();
    }
    Thread *thread = thread_current();
    if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) != THREAD_RUNNING) {
        vm_use_kernel();
        proc_lock_acquire();
        if (thread->state != THREAD_RUNNING) suspend_locked();
        const uintptr_t root = thread->process->page_table;
        TrapFrame *frame = thread->frame;
        proc_lock_release();
        vm_enable(root);
        return frame;
    }
    return thread->frame;
}

static void reap_orphan_zombies(void) {
    for (int i = 0; i < PROCESS_LIMIT; ++i) {
        proc_lock_acquire();
        Process *process = &processes[i];
        if (process->state != PROCESS_ZOMBIE || process->parent_pid != 0 || process->wait_claimed) {
            proc_lock_release();
            continue;
        }
        process->wait_claimed = 1;
        proc_lock_release();
        if (reap(process, 0) < 0) {
            proc_lock_acquire();
            process->wait_claimed = 0;
            proc_lock_release();
        }
    }
}

static _Noreturn void scheduler_loop(void) {
    for (;;) {
        vm_use_kernel();
        thread_set_current(0); /* Scheduler must not impersonate the last TCB. */
        finalize_dying_processes();
        fs_commit_queued_writes();
        fs_reap_orphans();
        thread_event_poll_timeouts();
        process_poll_sources();
        thread_event_poll_timeouts();
        reap_orphan_zombies();

        proc_lock_acquire();
        Thread *next = scheduler_next(hart_id());
        if (next) {
            thread_set_current(next);
            thread_transition_locked(next, THREAD_RUNNING, "schedule");
            ++next->dispatches;
            next->last_hart = hart_id();
            *(uintptr_t *)next->kernel_stack_top = hart_id();
            vm_enable(next->process->page_table);
            timer_start_slice(SCHEDULER_QUANTUM_MS);
            workstate_dispatch(next);
            context_switch(&scheduler_contexts[hart_id()], &next->context);
            /* Returned from outgoing thread's suspend_locked() while holding proc_lock. */
            vm_use_kernel();
            thread_set_current(0);
            proc_lock_release();
            continue;
        }
        const uint64_t smp_deadline = thread_event_deadline_locked(clock_ticks() + clock_ms_ticks(2));
        proc_lock_release();

        if (hart_online_mask() & (hart_online_mask() - 1)) {
            timer_start_deadline(smp_deadline);
            __asm__ volatile("wfi" : : : "memory");
            scheduler_balance_idle(hart_id());
            timer_stop();
            continue;
        }
        if (thread_event_waiting() || process_ui_event_active() || block_poll_pending()) {
            const uint64_t poll_deadline = clock_ticks() + clock_ms_ticks(10);
            const uint64_t wake_deadline = thread_event_deadline(poll_deadline);
            while ((int64_t)(clock_ticks() - wake_deadline) < 0 &&
                   scheduler_ready_count() == 0 &&
                   (thread_event_waiting() || process_ui_event_active() || block_poll_pending())) {
                timer_start_deadline(wake_deadline);
                __asm__ volatile("wfi" : : : "memory");
                timer_stop();
                process_poll_sources();
                thread_event_poll_timeouts();
            }
            continue;
        }
        int waiting = 0;
        for (int i = 0; i < THREAD_LIMIT; ++i) {
            Thread *thread = thread_slot(i);
            if (thread->state != THREAD_WAITING) continue;
            ++waiting;
            console_puts("[scheduler] Waiting TID="); console_number(thread->tid);
            console_puts(" PID="); console_number(thread->process->pid);
            console_puts(" for "); console_puts(waiting_for(thread)); console_putc('\n');
        }
        console_puts(waiting ? "[scheduler] No Ready thread; blocked without an event source\n"
                            : "[scheduler] All processes reaped; idle\n");
        kernel_idle();
    }
}

_Noreturn void process_start(void) {
    __atomic_store_n(&runtime_started, 1, __ATOMIC_RELEASE);
    KernelContext *context = &scheduler_contexts[hart_id()];
    context->ra = (uintptr_t)scheduler_loop;
    context->sp = (uintptr_t)(scheduler_stacks[hart_id()] + KERNEL_STACK_REGION_SIZE);
    console_puts("[context] scheduler hart="); console_number(hart_id()); console_putc('\n');
    context_switch(&boot_contexts[hart_id()], &scheduler_contexts[hart_id()]);
    kernel_idle();
}
