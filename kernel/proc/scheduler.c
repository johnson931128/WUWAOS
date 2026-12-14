#include "kernel/proc/scheduler.h"
#include "kernel/io/console.h"
#include "arch/riscv/hart.h"
#include "arch/riscv/timer.h"

typedef struct {
    _Alignas(64) unsigned locked;
    Thread *head, *tail;
    size_t count;
    unsigned long steals;
} ReadyQueue;

static ReadyQueue queues[HART_LIMIT];
static unsigned placement;

static int try_lock(ReadyQueue *q) {
    unsigned expected = 0;
    return __atomic_compare_exchange_n(&q->locked, &expected, 1U, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void lock(ReadyQueue *q) {
    while (__atomic_exchange_n(&q->locked, 1U, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&q->locked, __ATOMIC_RELAXED)) {}
}

static void unlock(ReadyQueue *q) {
    __atomic_store_n(&q->locked, 0U, __ATOMIC_RELEASE);
}

/* Cold paths need a consistent snapshot even during out-of-BKL migration. */
static void lock_all(void) {
    for (unsigned i = 0; i < HART_LIMIT; ++i) lock(&queues[i]);
}

static void unlock_all(void) {
    for (unsigned i = HART_LIMIT; i; --i) unlock(&queues[i-1]);
}

void scheduler_init(void) {
    for (unsigned i = 0; i < HART_LIMIT; ++i) queues[i] = (ReadyQueue){0};
    placement = hart_id();
}

/* Only queue links move outside the BKL. Membership and lifetime stay under it. */
static void append(ReadyQueue *q, Thread *t) {
    t->ready_next = 0;
    if (q->tail) q->tail->ready_next = t;
    else q->head = t;
    q->tail = t;
    ++q->count;
}

static void unlink_ready(ReadyQueue *q, Thread *previous, Thread *t) {
    if (previous) previous->ready_next = t->ready_next;
    else q->head = t->ready_next;
    if (q->tail == t) q->tail = previous;
    t->ready_next = 0;
    --q->count;
}

static unsigned target_hart(const Thread *t) {
    unsigned long online = hart_online_mask();
    if (!online) return hart_id(); /* Boot threads precede hart_start_others. */
    if (t->dispatches && (online & (1UL << t->last_hart))) return t->last_hart;
    do {
        placement = (placement + 1) % HART_LIMIT;
    } while (!(online & (1UL << placement)));
    return placement;
}

void scheduler_enqueue(Thread *thread) {
    if (!thread || thread->state != THREAD_READY) {
        console_puts("[scheduler] Only Ready threads may be queued\n");
        kernel_idle();
    }
    if (thread->ready_queued) return;
    ReadyQueue *q = &queues[target_hart(thread)];
    lock(q);
    thread->ready_queued = 1;
    append(q, thread);
    unlock(q);
}

/* Idle harts may redistribute backlog before reacquiring the BKL. Never
 * dispatch here: the previous owner may still be saving the kernel stack.
 * Lock in increasing hart order, even for opposite-direction steals. */
void scheduler_balance_idle(unsigned self) {
    unsigned long online = hart_online_mask();
    for (unsigned n = 1; n < HART_LIMIT; ++n) {
        unsigned src = (self + n) % HART_LIMIT;
        if (!(online & (1UL << src))) continue;
        ReadyQueue *local = &queues[self], *remote = &queues[src];
        ReadyQueue *first = self < src ? local : remote;
        ReadyQueue *second = self < src ? remote : local;
        /* Balancing is optional. Do not spin behind a busy peer while
         * holding a queue needed by dispatch or a global snapshot. */
        if (!try_lock(first)) continue;
        if (!try_lock(second)) {
            unlock(first);
            continue;
        }
        if (!local->head && remote->count > 1) {
            Thread *t = remote->head;
            unlink_ready(remote, 0, t);
            append(local, t);
            ++local->steals;
        }
        int ready = local->head != 0;
        unlock(second);
        unlock(first);
        if (ready) break;
    }
}

Thread *scheduler_next(unsigned self) {
    unsigned long online = hart_online_mask() | (1UL << self);
    /* Include singleton queues so a busy peer cannot strand a runnable task. */
    for (unsigned n = 0; n < HART_LIMIT; ++n) {
        unsigned id = (self + n) % HART_LIMIT;
        if (!(online & (1UL << id))) continue;
        ReadyQueue *q = &queues[id];
        lock(q);
        Thread *t = q->head;
        if (t) {
            unlink_ready(q, 0, t);
            t->ready_queued = 0;
        }
        unlock(q);
        if (t) {
            if (id != self) {
                lock(&queues[self]);
                ++queues[self].steals;
                unlock(&queues[self]);
            }
            return t;
        }
    }
    return 0;
}

size_t scheduler_ready_count(void) {
    size_t count = 0;
    lock_all();
    for (unsigned i = 0; i < HART_LIMIT; ++i) count += queues[i].count;
    unlock_all();
    return count;
}

void scheduler_remove(Thread *thread) {
    if (!thread->ready_queued) return;
    lock_all();
    for (unsigned i = 0; i < HART_LIMIT; ++i) {
        ReadyQueue *q = &queues[i];
        Thread *prev = 0;
        for (Thread *t = q->head; t; prev = t, t = t->ready_next) {
            if (t != thread) continue;
            unlink_ready(q, prev, t);
            t->ready_queued = 0;
            unlock_all();
            return;
        }
    }
    unlock_all();
    console_puts("[scheduler] Inconsistent ready queue\n");
    kernel_idle();
}

void scheduler_print_ready(void) {
    long tids[THREAD_LIMIT];
    size_t ends[HART_LIMIT], count = 0;
    unsigned long steals[HART_LIMIT];
    lock_all();
    for (unsigned i = 0; i < HART_LIMIT; ++i) {
        for (Thread *t = queues[i].head; t; t = t->ready_next) tids[count++] = t->tid;
        ends[i] = count;
        steals[i] = queues[i].steals;
    }
    unlock_all();
    console_puts("Scheduler: RR, quantum_ms=");
    console_number(SCHEDULER_QUANTUM_MS);
    console_puts(" timer_interrupts=");
    console_number((long)timer_interrupt_count());
    console_puts("\nReady TID queue (RR), count=");
    console_number((long)count);
    console_putc('\n');
    size_t pos = 0;
    for (unsigned i = 0; i < HART_LIMIT; ++i) {
        if (!(hart_online_mask() & (1UL << i))) continue;
        console_puts("  hart="); console_number(i);
        console_puts(" steals="); console_number((long)steals[i]);
        console_puts(": ");
        if (pos == ends[i]) console_puts("(empty)");
        while (pos < ends[i]) {
            console_number(tids[pos++]);
            if (pos < ends[i]) console_puts(" -> ");
        }
        console_putc('\n');
    }
}
