#include "kernel/ipc/sync.h"
#include "sync_ops.h"
#include "syscall_numbers.h"
#include <limits.h>

#define SYNC_LIMIT 8

typedef enum { SYNC_FREE, SYNC_MUTEX, SYNC_SEMAPHORE } SyncKind;
typedef struct {
    SyncKind kind;
    long handle;
    long value;              /* semaphore permits */
    Thread *owner;          /* mutex owner */
    Thread *head, *tail;    /* FIFO wait queue */
    int poisoned;
} SyncObject;

static SyncObject objects[SYNC_LIMIT];
static long next_handle = 1;

static SyncObject *lookup_locked(long handle) {
    for (int i = 0; i < SYNC_LIMIT; ++i)
        if (objects[i].kind != SYNC_FREE && objects[i].handle == handle) return &objects[i];
    return 0;
}

static long create(SyncKind kind, long initial) {
    if (initial < 0) return ERR_INVALID;
    proc_lock_acquire();
    if (next_handle == LONG_MAX) {
        proc_lock_release();
        return ERR_INVALID;
    }
    for (int i = 0; i < SYNC_LIMIT; ++i) {
        if (objects[i].kind == SYNC_FREE) {
            objects[i] = (SyncObject){ .kind = kind, .handle = next_handle++, .value = initial };
            const long handle = objects[i].handle;
            proc_lock_release();
            return handle;
        }
    }
    proc_lock_release();
    return ERR_NO_SLOT;
}

static void enqueue_locked(SyncObject *object, Thread *thread) {
    thread->sync_next = 0;
    thread->sync_wait_handle = object->handle;
    thread->sync_woken = 0;
    if (object->tail) object->tail->sync_next = thread;
    else object->head = thread;
    object->tail = thread;
}

static void remove_waiter_locked(SyncObject *object, Thread *thread) {
    Thread *previous = 0;
    for (Thread *entry = object->head; entry; entry = entry->sync_next) {
        if (entry == thread) {
            if (previous) previous->sync_next = entry->sync_next;
            else object->head = entry->sync_next;
            if (object->tail == entry) object->tail = previous;
            entry->sync_next = 0;
            return;
        }
        previous = entry;
    }
}

static Thread *pop_waiter_locked(SyncObject *object) {
    Thread *next = object->head;
    if (!next) return 0;
    remove_waiter_locked(object, next);
    next->sync_woken = 1;
    return next;
}

static long acquire(long handle, SyncKind expected_kind) {
    Thread *current = thread_current();
    for (;;) {
        proc_lock_acquire();
        SyncObject *object = lookup_locked(handle);
        if (!object || object->kind != expected_kind) {
            current->sync_wait_handle = 0;
            proc_lock_release();
            return ERR_INVALID;
        }
        if (object->poisoned) {
            current->sync_wait_handle = 0;
            proc_lock_release();
            return SYNC_ERR_OWNER_DIED;
        }
        if (object->kind == SYNC_MUTEX) {
            if (object->owner == current) {
                current->sync_wait_handle = 0;
                proc_lock_release();
                return -35;
            }
            if (!object->owner) {
                object->owner = current;
                current->sync_wait_handle = 0;
                proc_lock_release();
                return 0;
            }
        } else if (object->value > 0) {
            --object->value;
            current->sync_wait_handle = 0;
            proc_lock_release();
            return 0;
        }
        enqueue_locked(object, current);
        proc_lock_release();
        const long wait_result = thread_block_sync();
        if (wait_result < 0) {
            proc_lock_acquire();
            SyncObject *still = lookup_locked(handle);
            if (still) remove_waiter_locked(still, current);
            current->sync_wait_handle = 0;
            proc_lock_release();
            return wait_result;
        }
        /* Recheck after wakeup: another runnable thread may acquire first. */
    }
}

long sync_call(long operation, long argument) {
    if (operation == SYNC_MUTEX_CREATE) return create(SYNC_MUTEX, 0);
    if (operation == SYNC_SEM_CREATE) return create(SYNC_SEMAPHORE, argument);
    if (operation == SYNC_MUTEX_LOCK) return acquire(argument, SYNC_MUTEX);
    if (operation == SYNC_SEM_WAIT) return acquire(argument, SYNC_SEMAPHORE);

    Thread *wake = 0;
    long result = ERR_INVALID;
    proc_lock_acquire();
    SyncObject *object = lookup_locked(argument);
    if (!object) {
        proc_lock_release();
        return ERR_INVALID;
    }
    if (operation == SYNC_DESTROY) {
        /* Woken callers have left the queue but still hold a reference. */
        int busy = object->owner != 0 || object->head != 0;
        for (int i = 0; !busy && i < THREAD_LIMIT; ++i) {
            Thread *p = thread_slot(i);
            if (p->state != THREAD_UNUSED && p->state != THREAD_ZOMBIE && p->sync_wait_handle == argument)
                busy = 1;
        }
        if (busy) {
            result = ERR_BUSY;
        } else {
            *object = (SyncObject){0};
            result = 0;
        }
    } else if (operation == SYNC_MUTEX_UNLOCK && object->kind == SYNC_MUTEX) {
        if (object->owner != thread_current()) {
            result = -1;
        } else {
            object->owner = 0;
            wake = pop_waiter_locked(object);
            result = 0;
        }
    } else if (operation == SYNC_SEM_POST && object->kind == SYNC_SEMAPHORE) {
        if (object->value == LONG_MAX) {
            result = -75;
        } else {
            ++object->value;
            wake = pop_waiter_locked(object);
            result = 0;
        }
    }
    proc_lock_release();
    if (wake) thread_wake_sync(wake);
    return result;
}

static Thread *detach_waiter_locked(Thread *thread) {
    Thread *wake = 0;
    SyncObject *waiting = lookup_locked(thread->sync_wait_handle);
    if (waiting) {
        remove_waiter_locked(waiting, thread);
        /* A woken thread can die before consuming the available resource. */
        if (waiting->poisoned || (waiting->kind == SYNC_MUTEX && !waiting->owner) ||
            (waiting->kind == SYNC_SEMAPHORE && waiting->value > 0)) {
            wake = pop_waiter_locked(waiting);
        }
    }
    thread->sync_wait_handle = 0;
    thread->sync_next = 0;
    return wake;
}

void sync_thread_cleanup(Thread *thread) {
    Thread *wakes[THREAD_LIMIT];
    unsigned wake_count = 0;
    proc_lock_acquire();
    Thread *first = detach_waiter_locked(thread);
    if (first && wake_count < THREAD_LIMIT) wakes[wake_count++] = first;
    for (int i = 0; i < SYNC_LIMIT; ++i) {
        SyncObject *object = &objects[i];
        if (object->kind == SYNC_MUTEX && object->owner == thread) {
            object->owner = 0;
            object->poisoned = 1;
            Thread *next;
            while ((next = pop_waiter_locked(object)) != 0) {
                if (wake_count < THREAD_LIMIT) wakes[wake_count++] = next;
            }
        }
    }
    proc_lock_release();
    for (unsigned i = 0; i < wake_count; ++i) thread_wake_sync(wakes[i]);
}

void sync_thread_cancel_wait(Thread *thread) {
    proc_lock_acquire();
    Thread *extra = detach_waiter_locked(thread);
    thread->sync_woken = 1;
    proc_lock_release();
    if (extra) thread_wake_sync(extra);
    thread_wake_sync(thread);
}
