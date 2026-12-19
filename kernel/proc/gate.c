#include "kernel/proc/gate.h"
#include "kernel/proc/thread.h"
#include "syscall_numbers.h"
#include "kernel/io/console.h"
#include <limits.h>

static void thread_gate_acquired(Thread *thread) {
    if (!thread) return;
    if (thread->internal_gate_depth == UINT_MAX) {
        console_puts("[gate] Thread gate depth overflow\n");
        kernel_idle();
    }
    ++thread->internal_gate_depth;
}

static void thread_gate_released(Thread *thread) {
    if (!thread) return;
    if (!thread->internal_gate_depth) {
        console_puts("[gate] Thread gate depth underflow\n");
        kernel_idle();
    }
    --thread->internal_gate_depth;
}

static int kernel_gate_init_locked(KernelGate *gate) {
    if (!gate) return ERR_INVALID;
    if (gate->initialized) return 0;
    if (gate->owner || gate->depth) return ERR_INVALID;
    if (event_source_init_locked(&gate->event, 1) < 0) return ERR_INVALID;
    gate->initialized = 1;
    return 0;
}

int kernel_gate_init(KernelGate *gate) {
    proc_lock_acquire();
    const int result = kernel_gate_init_locked(gate);
    proc_lock_release();
    return result;
}

static int owner_matches(const KernelGate *gate, const Thread *thread) {
    return gate->owner == thread && gate->owner_tid == (thread ? thread->tid : 0);
}

static int kernel_gate_try_enter_locked(KernelGate *gate) {
    if (kernel_gate_init_locked(gate) < 0) return ERR_INVALID;
    Thread *thread = thread_current_or_null();
    if (thread && thread->kill_pending && !thread->cancel_defer_depth) return ERR_INTERRUPTED;
    if (gate->depth) {
        if (!owner_matches(gate, thread)) return ERR_BUSY;
        if (gate->depth == UINT_MAX) return ERR_INVALID;
    } else {
        gate->owner = thread;
        gate->owner_tid = thread ? thread->tid : 0;
    }
    ++gate->depth;
    thread_gate_acquired(thread);
    return 0;
}

int kernel_gate_try_enter(KernelGate *gate) {
    proc_lock_acquire();
    const int result = kernel_gate_try_enter_locked(gate);
    proc_lock_release();
    return result;
}

int kernel_gate_enter(KernelGate *gate) {
    for (;;) {
        uint32_t generation = 0;
        uint64_t sequence = 0;
        proc_lock_acquire();
        const int result = kernel_gate_try_enter_locked(gate);
        if (result != ERR_BUSY) {
            proc_lock_release();
            return result;
        }
        const int snap_error = event_source_snapshot_locked(&gate->event, &generation, &sequence);
        proc_lock_release();
        if (!thread_wait_allowed()) return ERR_BUSY;
        if (snap_error < 0) return ERR_IO;
        const long wait = thread_wait_event(&gate->event, generation, sequence, 0, ERR_TIMED_OUT);
        if (wait < 0) return wait;
    }
}

int kernel_gate_leave(KernelGate *gate) {
    proc_lock_acquire();
    if (!gate || !gate->initialized) {
        proc_lock_release();
        return ERR_INVALID;
    }
    Thread *thread = thread_current_or_null();
    if (!gate->depth || !owner_matches(gate, thread)) {
        proc_lock_release();
        return ERR_INVALID;
    }
    --gate->depth;
    thread_gate_released(thread);
    if (gate->depth == 0) {
        gate->owner = 0;
        gate->owner_tid = 0;
        event_source_notify_locked(&gate->event, 0);
    }
    proc_lock_release();
    return 0;
}
