#include "kernel/io/io.h"
#include "kernel/io/console.h"
#include "kernel/io/tty.h"
#include "kernel/fs/fs.h"
#include "kernel/proc/gate.h"
#include "kernel/proc/spinlock.h"
#include "syscall_numbers.h"
#include "kernel/mm/vm.h"
#include <limits.h>

#define OFD_LIMIT 16
#define PIPE_LIMIT 8
#define PIPE_CAPACITY 256
#define IO_PENDING LONG_MIN
#define FD_RESERVED (-98)
#define CONSOLE_IN (-1)
#define CONSOLE_OUT (-2)
#define CONSOLE_ERR (-3)

typedef enum { OFD_RESERVED, OFD_FILE, OFD_DIRECTORY, OFD_DEVICE, OFD_PIPE_READ, OFD_PIPE_WRITE, OFD_TTY } OfdType;
typedef struct {
    int used;
    OfdType type;
    unsigned refs;
    unsigned readable, writable, append;
    uint32_t inode;
    int pipe;
    TtyId tty;
    size_t offset;
} OpenFile;
typedef struct {
    int used;
    uint32_t generation;
    unsigned readers, writers;
    unsigned char bytes[PIPE_CAPACITY];
    size_t read_at, write_at, count;
    KernelEventSource event;
} Pipe;

static SpinLock io_lock = SPINLOCK_INIT("io");
static OpenFile open_files[OFD_LIMIT];
static Pipe pipes[PIPE_LIMIT];
static KernelGate ofd_gates[OFD_LIMIT];
static KernelGate pipe_gates[PIPE_LIMIT];
static OpenFile *get_ofd_locked(int value);
static void ofd_release(int index);

static int fd_value_locked(const Process *process, long fd) {
    if (fd < 0 || fd >= PROCESS_FD_LIMIT) return -99;
    if (process->fd_table[fd] == FD_RESERVED) return -99;
    return process->fd_table[fd];
}

static int fd_value(const Process *process, long fd) {
    spinlock_acquire(&io_lock);
    const int value = fd_value_locked(process, fd);
    spinlock_release(&io_lock);
    return value;
}

static OpenFile *get_ofd_locked(int value) {
    return value >= 0 && value < OFD_LIMIT && open_files[value].used ? &open_files[value] : 0;
}

/* Called with SIE=0 in syscall context; the pin survives close/reuse while an
   operation sleeps, and keeps the exact OFD selected at syscall entry alive. */
static int fd_pin(Process *process, long fd) {
    spinlock_acquire(&io_lock);
    const int value = fd_value_locked(process, fd);
    if (value >= 0) {
        OpenFile *ofd = get_ofd_locked(value);
        if (!ofd || ofd->refs == UINT_MAX) {
            spinlock_release(&io_lock);
            return -99;
        }
        ++ofd->refs;
    }
    spinlock_release(&io_lock);
    return value;
}

static void fd_unpin(int value) { if (value >= 0) ofd_release(value); }

static TtyId fd_tty_id(int value) {
    if (value == CONSOLE_IN || value == CONSOLE_OUT || value == CONSOLE_ERR) return tty_uart_id();
    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(value);
    const TtyId id = ofd && ofd->type == OFD_TTY ? ofd->tty : TTY_ID_INVALID;
    spinlock_release(&io_lock);
    return id;
}

static int fd_tty_readable(int value) {
    if (value == CONSOLE_IN) return 1;
    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(value);
    const int ok = ofd && ofd->type == OFD_TTY && ofd->readable;
    spinlock_release(&io_lock);
    return ok;
}

static int fd_tty_writable(int value) {
    if (value == CONSOLE_OUT || value == CONSOLE_ERR) return 1;
    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(value);
    const int ok = ofd && ofd->type == OFD_TTY && ofd->writable;
    spinlock_release(&io_lock);
    return ok;
}

static int find_free_fd_locked(const Process *process, int minimum) {
    for (int i = minimum; i < PROCESS_FD_LIMIT; ++i) if (process->fd_table[i] == -99) return i;
    return -1;
}

static int allocate_ofd(OfdType type) {
    for (int i = 0; i < OFD_LIMIT; ++i) {
        spinlock_acquire(&io_lock);
        if (open_files[i].used) {
            spinlock_release(&io_lock);
            continue;
        }
        open_files[i] = (OpenFile){ .used = 1, .type = type, .refs = 1, .pipe = -1 };
        spinlock_release(&io_lock);
        if (kernel_gate_init(&ofd_gates[i]) < 0) {
            spinlock_acquire(&io_lock);
            open_files[i] = (OpenFile){0};
            spinlock_release(&io_lock);
            continue;
        }
        return i;
    }
    return -1;
}

static int allocate_tty_ofd(TtyId id, int readable, int writable) {
    if (tty_retain(id) < 0) return -1;
    const int index = allocate_ofd(OFD_TTY);
    if (index < 0) { tty_release(id); return -1; }
    spinlock_acquire(&io_lock);
    open_files[index].tty = id;
    open_files[index].readable = readable != 0;
    open_files[index].writable = writable != 0;
    spinlock_release(&io_lock);
    return index;
}

static void ofd_release(int index) {
    OfdType type = OFD_RESERVED;
    int pipe_idx = -1;
    int close_pipe = 0, notify_pipe = 0;
    uint32_t pipe_gen = 0;
    TtyId tty_id = TTY_ID_INVALID;
    uint32_t inode = 0;

    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(index);
    if (!ofd || ofd->refs == 0) {
        spinlock_release(&io_lock);
        return;
    }
    if (--ofd->refs != 0) {
        spinlock_release(&io_lock);
        return;
    }
    type = ofd->type;
    pipe_idx = ofd->pipe;
    tty_id = ofd->tty;
    inode = ofd->inode;
    if ((type == OFD_PIPE_READ || type == OFD_PIPE_WRITE) &&
        pipe_idx >= 0 && pipe_idx < PIPE_LIMIT) {
        Pipe *pipe = &pipes[pipe_idx];
        if (type == OFD_PIPE_READ && pipe->readers) --pipe->readers;
        if (type == OFD_PIPE_WRITE && pipe->writers) --pipe->writers;
        if (pipe->readers == 0 && pipe->writers == 0) {
            /* Keep pipe->used=1 until event_source_close finishes so slot is not reused. */
            pipe_gen = pipe->generation;
            close_pipe = 1;
        } else {
            notify_pipe = 1;
        }
    }
    *ofd = (OpenFile){0};
    spinlock_release(&io_lock);

    if (close_pipe) {
        Pipe *pipe = &pipes[pipe_idx];
        event_source_close(&pipe->event, ERR_BROKEN_PIPE);
        spinlock_acquire(&io_lock);
        const KernelEventSource event = pipe->event;
        *pipe = (Pipe){ .generation = pipe_gen, .event = event };
        spinlock_release(&io_lock);
    } else if (notify_pipe) {
        event_source_notify(&pipes[pipe_idx].event, 0);
    } else if (type == OFD_TTY) {
        tty_release(tty_id);
    } else if (type == OFD_FILE || type == OFD_DEVICE) {
        fs_note_inode_closed(inode);
    }
}

static void close_slot(Process *process, int fd) {
    spinlock_acquire(&io_lock);
    const int value = process->fd_table[fd];
    process->fd_table[fd] = -99;
    spinlock_release(&io_lock);
    if (value >= 0) ofd_release(value);
    if (fd == 0) {
        Thread *thread = thread_current_or_null();
        if (thread && thread->process == process) tty_release_raw_owner(thread->tid);
    }
}

int io_inode_is_open(uint32_t inode) {
    int open = 0;
    spinlock_acquire(&io_lock);
    for (int i = 0; i < OFD_LIMIT; ++i) {
        if (open_files[i].used &&
            (open_files[i].type == OFD_FILE || open_files[i].type == OFD_DIRECTORY ||
             open_files[i].type == OFD_DEVICE) &&
            open_files[i].inode == inode) {
            open = 1;
            break;
        }
    }
    spinlock_release(&io_lock);
    return open;
}

void io_inherit(Process *child, const Process *parent) {
    spinlock_acquire(&io_lock);
    for (int fd = 0; fd < PROCESS_FD_LIMIT; ++fd) {
        const int value = parent->fd_table[fd] == FD_RESERVED ? -99 : parent->fd_table[fd];
        child->fd_table[fd] = value;
        if (value >= 0 && value < OFD_LIMIT && open_files[value].used) ++open_files[value].refs;
    }
    spinlock_release(&io_lock);
}

void io_close_process(Process *process) {
    long tids[THREAD_LIMIT];
    unsigned tid_count = 0;
    proc_lock_acquire();
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        Thread *thread = thread_slot(i);
        if (thread->state != THREAD_UNUSED && thread->process == process) {
            tids[tid_count++] = thread->tid;
        }
    }
    proc_lock_release();
    for (unsigned i = 0; i < tid_count; ++i) tty_release_raw_owner(tids[i]);
    for (int fd = 0; fd < PROCESS_FD_LIMIT; ++fd) close_slot(process, fd);
}

long io_attach_tty(Process *process, TtyId id) {
    const int input = allocate_tty_ofd(id, 1, 0);
    if (input < 0) return ERR_NO_SLOT;
    const int output = allocate_tty_ofd(id, 0, 1);
    if (output < 0) { ofd_release(input); return ERR_NO_SLOT; }
    for (int fd = 0; fd < 3; ++fd) close_slot(process, fd);
    spinlock_acquire(&io_lock);
    process->fd_table[0] = input;
    process->fd_table[1] = output;
    process->fd_table[2] = output;
    ++open_files[output].refs;
    spinlock_release(&io_lock);
    return 0;
}

void io_cleanup_process_terminal(Process *process, int restore_ansi, TtyId end_session) {
    const TtyId terminal = fd_tty_id(fd_value(process, 1));
    if (restore_ansi) {
        static const unsigned char restore[] = "\033[0m\033[?25h\033[?1049l";
        if (terminal) (void)tty_output_write(terminal, restore, sizeof(restore) - 1U);
        else console_puts((const char *)restore);
    }
    if (end_session) (void)tty_session_close(end_session);
    io_close_process(process);
}

static int reserve_pipe(int *read_ofd, int *write_ofd) {
    int pipe_number = -1;
    uint32_t generation = 0;
    spinlock_acquire(&io_lock);
    for (int i = 0; i < PIPE_LIMIT; ++i) {
        if (!pipes[i].used && !pipes[i].event.retired && pipes[i].generation != UINT32_MAX) {
            pipe_number = i;
            generation = pipes[i].generation + 1U;
            const KernelEventSource previous_event = pipes[i].event;
            pipes[i] = (Pipe){
                .used = 1, .generation = generation, .readers = 1, .writers = 1,
                .event = previous_event
            };
            break;
        }
    }
    spinlock_release(&io_lock);
    if (pipe_number < 0) return -1;

    if (kernel_gate_init(&pipe_gates[pipe_number]) < 0 ||
        event_source_init(&pipes[pipe_number].event, generation) < 0) {
        spinlock_acquire(&io_lock);
        const KernelEventSource ev = pipes[pipe_number].event;
        pipes[pipe_number] = (Pipe){ .generation = generation, .event = ev };
        spinlock_release(&io_lock);
        return -1;
    }
    const int r = allocate_ofd(OFD_PIPE_READ);
    if (r < 0) {
        event_source_close(&pipes[pipe_number].event, ERR_BROKEN_PIPE);
        spinlock_acquire(&io_lock);
        const KernelEventSource ev = pipes[pipe_number].event;
        pipes[pipe_number] = (Pipe){ .generation = generation, .event = ev };
        spinlock_release(&io_lock);
        return -1;
    }
    const int w = allocate_ofd(OFD_PIPE_WRITE);
    if (w < 0) {
        spinlock_acquire(&io_lock);
        open_files[r] = (OpenFile){0};
        spinlock_release(&io_lock);
        event_source_close(&pipes[pipe_number].event, ERR_BROKEN_PIPE);
        spinlock_acquire(&io_lock);
        const KernelEventSource ev = pipes[pipe_number].event;
        pipes[pipe_number] = (Pipe){ .generation = generation, .event = ev };
        spinlock_release(&io_lock);
        return -1;
    }
    spinlock_acquire(&io_lock);
    open_files[r].pipe = pipe_number;
    open_files[r].readable = 1;
    open_files[w].pipe = pipe_number;
    open_files[w].writable = 1;
    spinlock_release(&io_lock);
    *read_ofd = r; *write_ofd = w;
    return 0;
}

long io_pipe(uintptr_t descriptors) {
    Process *process = process_current();
    if (!user_writable(process->page_table, descriptors, 2 * sizeof(long))) return ERR_ADDRESS;
    spinlock_acquire(&io_lock);
    const int read_fd = find_free_fd_locked(process, 0);
    const int write_fd = read_fd >= 0 ? find_free_fd_locked(process, read_fd + 1) : -1;
    if (read_fd < 0 || write_fd < 0) {
        spinlock_release(&io_lock);
        return ERR_NO_SLOT;
    }
    process->fd_table[read_fd] = FD_RESERVED;
    process->fd_table[write_fd] = FD_RESERVED;
    spinlock_release(&io_lock);

    int read_ofd, write_ofd;
    if (reserve_pipe(&read_ofd, &write_ofd) < 0) {
        spinlock_acquire(&io_lock);
        process->fd_table[read_fd] = -99;
        process->fd_table[write_fd] = -99;
        spinlock_release(&io_lock);
        return ERR_NO_SLOT;
    }
    const long result[2] = { read_fd, write_fd };
    const int error = user_copy_to(process->page_table, descriptors, result, sizeof(result));
    if (error < 0) {
        spinlock_acquire(&io_lock);
        process->fd_table[read_fd] = read_ofd;
        process->fd_table[write_fd] = write_ofd;
        spinlock_release(&io_lock);
        close_slot(process, read_fd); close_slot(process, write_fd); return error;
    }
    spinlock_acquire(&io_lock);
    process->fd_table[read_fd] = read_ofd;
    process->fd_table[write_fd] = write_ofd;
    spinlock_release(&io_lock);
    return 0;
}

long io_open(const char *path, long flags) {
    Process *process = process_current();
    const int access = (int)(flags & 3);
    const long allowed = 3 | FD_O_CREAT | FD_O_TRUNC | FD_O_APPEND;
    if ((flags & ~allowed) != 0 || access < FD_O_RDONLY || access > FD_O_RDWR ||
        ((flags & FD_O_TRUNC) && access == FD_O_RDONLY) ||
        ((flags & FD_O_APPEND) && access == FD_O_RDONLY)) return ERR_INVALID;

    spinlock_acquire(&io_lock);
    const int fd = find_free_fd_locked(process, 0);
    if (fd < 0) {
        spinlock_release(&io_lock);
        return ERR_NO_SLOT;
    }
    process->fd_table[fd] = FD_RESERVED;
    spinlock_release(&io_lock);

    const int index = allocate_ofd(OFD_RESERVED);
    if (index < 0) {
        spinlock_acquire(&io_lock);
        process->fd_table[fd] = -99;
        spinlock_release(&io_lock);
        return ERR_NO_SLOT;
    }
    int scope_error = fs_scope_enter();
    if (scope_error < 0) {
        spinlock_acquire(&io_lock);
        process->fd_table[fd] = -99;
        spinlock_release(&io_lock);
        ofd_release(index);
        return scope_error;
    }
    uint32_t inode, type;
    long result = fs_open_inode(path, !!(flags & FD_O_CREAT), &inode, &type);
    if (result < 0) goto open_failed;
    if (type == WUWA_FILE_DEVICE) flags &= 3; /* Creation/truncate/append do not affect a device. */
    if (type == WUWA_FILE_DIRECTORY && flags != FD_O_RDONLY) { result = ERR_INVALID; goto open_failed; }
    if ((flags & FD_O_TRUNC) && io_inode_is_open(inode)) { result = ERR_BUSY; goto open_failed; }
    size_t init_offset = 0;
    if (flags & FD_O_TRUNC) {
        result = fs_truncate_inode(inode);
        if (result < 0) goto open_failed;
    }
    if (flags & FD_O_APPEND) {
        result = fs_inode_size(inode);
        if (result < 0) goto open_failed;
        init_offset = (size_t)result;
    }
    spinlock_acquire(&io_lock);
    OpenFile *ofd = &open_files[index];
    ofd->inode = inode;
    ofd->readable = access != FD_O_WRONLY;
    ofd->writable = access != FD_O_RDONLY;
    ofd->append = !!(flags & FD_O_APPEND);
    ofd->offset = init_offset;
    ofd->type = type == WUWA_FILE_DIRECTORY ? OFD_DIRECTORY :
                type == WUWA_FILE_DEVICE ? OFD_DEVICE : OFD_FILE;
    process->fd_table[fd] = index;
    spinlock_release(&io_lock);
    scope_error = fs_scope_leave();
    if (scope_error < 0) return scope_error;
    return fd;

open_failed:
    (void)fs_scope_leave();
    spinlock_acquire(&io_lock);
    process->fd_table[fd] = -99;
    spinlock_release(&io_lock);
    ofd_release(index);
    return result;
}

long io_fstat(long fd, uintptr_t output) {
    Process *process = process_current();
    const int value = fd_pin(process, fd);
    OfdType type = OFD_RESERVED;
    uint32_t inode = 0;
    spinlock_acquire(&io_lock);
    const OpenFile *file = get_ofd_locked(value);
    if (file) { type = file->type; inode = file->inode; }
    spinlock_release(&io_lock);

    long result = ERR_BAD_FD;
    if (type == OFD_FILE || type == OFD_DIRECTORY || type == OFD_DEVICE) {
        WuwaFileInfo info;
        result = fs_inode_info(inode, &info);
        if (result == 0) result = user_copy_to(process->page_table, output, &info, sizeof(info));
    }
    fd_unpin(value);
    return result;
}

long io_close(long fd) {
    Process *process = process_current();
    if (fd_value(process, fd) == -99) return ERR_BAD_FD;
    close_slot(process, (int)fd);
    return 0;
}

long io_dup2(long oldfd, long newfd) {
    Process *process = process_current();
    if (newfd < 0 || newfd >= PROCESS_FD_LIMIT) return ERR_BAD_FD;
    spinlock_acquire(&io_lock);
    const int value = fd_value_locked(process, oldfd);
    if (value == -99) {
        spinlock_release(&io_lock);
        return ERR_BAD_FD;
    }
    if (process->fd_table[newfd] == FD_RESERVED) {
        spinlock_release(&io_lock);
        return ERR_BUSY;
    }
    if (oldfd == newfd) {
        spinlock_release(&io_lock);
        return newfd;
    }
    if (value >= 0) {
        if (!get_ofd_locked(value)) {
            spinlock_release(&io_lock);
            return ERR_BAD_FD;
        }
        ++open_files[value].refs;
    }
    const int displaced = process->fd_table[newfd];
    process->fd_table[newfd] = value;
    spinlock_release(&io_lock);

    if (displaced >= 0) ofd_release(displaced);
    if (newfd == 0) {
        Thread *thread = thread_current_or_null();
        if (thread && thread->process == process) tty_release_raw_owner(thread->tid);
    }
    return newfd;
}

long io_dup(long oldfd) {
    Process *process = process_current();
    spinlock_acquire(&io_lock);
    const int value = fd_value_locked(process, oldfd);
    if (value == -99) {
        spinlock_release(&io_lock);
        return ERR_BAD_FD;
    }
    const int fd = find_free_fd_locked(process, 0);
    if (fd < 0) {
        spinlock_release(&io_lock);
        return ERR_NO_SLOT;
    }
    if (value >= 0) {
        if (!get_ofd_locked(value)) {
            spinlock_release(&io_lock);
            return ERR_BAD_FD;
        }
        ++open_files[value].refs;
    }
    process->fd_table[fd] = value;
    spinlock_release(&io_lock);
    return fd;
}

long io_is_console(long fd) {
    const int value = fd_value(process_current(), fd);
    if (value == -99) return ERR_BAD_FD;
    return fd_tty_writable(value);
}

long io_console_poll(void) {
    Process *process = process_current();
    const int input = fd_value(process, 0);
    const TtyId id = fd_tty_id(input);
    if (!fd_tty_readable(input) || !tty_session_active(id)) return ERR_BAD_FD;
    if (tty_raw_owner(id) != thread_current()->tid) return ERR_BUSY;
    int character;
    while ((character = tty_input_read_byte(id)) >= 0) {
        if (tty_filter_crlf(id, character, 1)) continue;
        return character + 1;
    }
    return 0;
}

long io_console_mode(long raw) {
    Process *process = process_current();
    if (raw != 0 && raw != 1) return ERR_INVALID;
    const int input = fd_value(process, 0);
    if (!fd_tty_readable(input)) return raw ? ERR_INVALID : 0;
    return tty_set_raw_owner(fd_tty_id(input), thread_current()->tid, (int)raw);
}

TtyId io_console_route_tty(void) {
    Process *process = process_current();
    const int output = fd_value(process, 1);
    return fd_tty_writable(output) ? fd_tty_id(output) : TTY_ID_INVALID;
}

static long pipe_read(Process *process, Pipe *pipe, uintptr_t buffer, size_t length) {
    unsigned char staging[PIPE_CAPACITY];
    spinlock_acquire(&io_lock);
    if (pipe->count == 0) {
        const long res = pipe->writers == 0 ? 0 : IO_PENDING;
        spinlock_release(&io_lock);
        return res;
    }
    size_t amount = length < pipe->count ? length : pipe->count;
    if (amount > sizeof(staging)) amount = sizeof(staging);
    for (size_t i = 0; i < amount; ++i)
        staging[i] = pipe->bytes[(pipe->read_at + i) % PIPE_CAPACITY];
    spinlock_release(&io_lock);

    const int error = user_copy_to(process->page_table, buffer, staging, amount);
    if (error < 0) return error;

    spinlock_acquire(&io_lock);
    pipe->read_at = (pipe->read_at + amount) % PIPE_CAPACITY;
    pipe->count -= amount;
    spinlock_release(&io_lock);
    event_source_notify(&pipe->event, 0);
    return (long)amount;
}

static long pipe_write(Process *process, Pipe *pipe, uintptr_t buffer, size_t length) {
    unsigned char staging[PIPE_CAPACITY];
    spinlock_acquire(&io_lock);
    if (pipe->readers == 0) {
        spinlock_release(&io_lock);
        return ERR_BROKEN_PIPE;
    }
    if (pipe->count == PIPE_CAPACITY) {
        spinlock_release(&io_lock);
        return IO_PENDING;
    }
    size_t amount = PIPE_CAPACITY - pipe->count;
    if (amount > length) amount = length;
    spinlock_release(&io_lock);

    const int error = user_copy_from(process->page_table, staging, buffer, amount);
    if (error < 0) return error;

    spinlock_acquire(&io_lock);
    if (pipe->readers == 0) {
        spinlock_release(&io_lock);
        return ERR_BROKEN_PIPE;
    }
    for (size_t i = 0; i < amount; ++i)
        pipe->bytes[(pipe->write_at + i) % PIPE_CAPACITY] = staging[i];
    pipe->write_at = (pipe->write_at + amount) % PIPE_CAPACITY;
    pipe->count += amount;
    spinlock_release(&io_lock);
    event_source_notify(&pipe->event, 0);
    return (long)amount;
}

static long pipe_wait(Process *process, int value, uintptr_t buffer, size_t length, OfdType end) {
    const long closed = end == OFD_PIPE_READ ? ERR_IO : ERR_BROKEN_PIPE;
    for (;;) {
        spinlock_acquire(&io_lock);
        OpenFile *ofd = get_ofd_locked(value);
        const int pipe_idx = (ofd && ofd->type == end) ? ofd->pipe : -1;
        const int pipe_used = (pipe_idx >= 0 && pipe_idx < PIPE_LIMIT) ? pipes[pipe_idx].used : 0;
        spinlock_release(&io_lock);
        if (pipe_idx < 0 || pipe_idx >= PIPE_LIMIT) return ERR_BAD_FD;
        Pipe *pipe = &pipes[pipe_idx];
        uint32_t generation;
        uint64_t sequence;
        if (!pipe_used || event_source_snapshot(&pipe->event, &generation, &sequence) < 0)
            return closed;
        const int gate_error = kernel_gate_enter(&pipe_gates[pipe_idx]);
        if (gate_error < 0) return gate_error;
        spinlock_acquire(&io_lock);
        const int still_valid = pipe->used && pipe->generation == generation;
        spinlock_release(&io_lock);
        if (!still_valid) {
            (void)kernel_gate_leave(&pipe_gates[pipe_idx]);
            return closed;
        }
        const long result = end == OFD_PIPE_READ ? pipe_read(process, pipe, buffer, length)
                                                 : pipe_write(process, pipe, buffer, length);
        const int leave_error = kernel_gate_leave(&pipe_gates[pipe_idx]);
        if (leave_error < 0) return leave_error;
        if (result != IO_PENDING) return result;
        const long wait = thread_wait_event(&pipe->event, generation, sequence, 0, ERR_TIMED_OUT);
        if (wait < 0) return wait;
    }
}

static long tty_wait_byte(TtyId id, int raw, int *character) {
    for (;;) {
        if (!tty_session_active(id)) return ERR_IO;
        const long owner = tty_raw_owner(id);
        if (owner < 0) return owner;
        if ((raw && owner != thread_current()->tid) || (!raw && owner != 0)) return ERR_BUSY;
        uint32_t generation;
        uint64_t sequence;
        KernelEventSource *source = tty_input_event(id, &generation);
        if (!source || event_source_snapshot(source, &generation, &sequence) < 0) return ERR_IO;
        const int byte = tty_input_read_byte(id);
        if (byte >= 0) { *character = byte; return 0; }
        const long wait = thread_wait_event(source, generation, sequence, 0, ERR_TIMED_OUT);
        if (wait < 0) return wait;
    }
}

static long console_read_line(Process *process, TtyId id, uintptr_t buffer, size_t length);
static long console_read_raw(Process *process, TtyId id, uintptr_t buffer);

static long io_read_pinned(Process *process, int value, uintptr_t buffer, size_t length) {
    OfdType type = OFD_RESERVED;
    unsigned readable = 0;
    uint32_t inode = 0;
    int has_ofd = 0;
    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(value);
    if (ofd) {
        has_ofd = 1;
        type = ofd->type;
        readable = ofd->readable;
        inode = ofd->inode;
    }
    spinlock_release(&io_lock);

    if (value == -99 || fd_tty_writable(value) || (has_ofd && !readable) ||
        length > LONG_MAX) return ERR_BAD_FD;
    if (!user_writable(process->page_table, buffer, length)) return ERR_ADDRESS;
    if (length == 0) return 0;
    if (fd_tty_readable(value) || (has_ofd && type == OFD_DEVICE)) {
        const TtyId id = (has_ofd && type == OFD_DEVICE) ? tty_uart_id() : fd_tty_id(value);
        if (!tty_session_active(id)) return ERR_IO;
        const long owner = tty_raw_owner(id);
        if (owner < 0) return owner;
        if (owner != 0) {
            if (owner != thread_current()->tid) return ERR_BUSY;
            if (length > 128) return ERR_INVALID;
            return console_read_raw(process, id, buffer);
        }
        if (length < 2 || length > 128) return ERR_INVALID;
        return console_read_line(process, id, buffer, length);
    }
    if (has_ofd && type == OFD_PIPE_READ) {
        return pipe_wait(process, value, buffer, length, OFD_PIPE_READ);
    }
    if (has_ofd && type == OFD_DIRECTORY) {
        if (length < sizeof(WuwaDirEntry)) return ERR_INVALID;
        const int error = kernel_gate_enter(&ofd_gates[value]);
        if (error < 0) return error;
        size_t offset = open_files[value].offset;
        WuwaDirEntry entry;
        long result = fs_read_directory(inode, &offset, &entry);
        if (result > 0) {
            const int copy_error = user_copy_to(process->page_table, buffer, &entry, sizeof(entry));
            if (copy_error < 0) result = copy_error;
            else open_files[value].offset = offset;
        }
        const int leave_error = kernel_gate_leave(&ofd_gates[value]);
        return leave_error < 0 ? leave_error : result;
    }
    if (has_ofd && type == OFD_FILE) {
        const int gate_error = kernel_gate_enter(&ofd_gates[value]);
        if (gate_error < 0) return gate_error;
        unsigned char staging[512];
        if (length > sizeof(staging)) length = sizeof(staging);
        const long amount = fs_read_inode(inode, open_files[value].offset, staging, length);
        long result = amount;
        if (amount >= 0) {
            const int error = user_copy_to(process->page_table, buffer, staging, (size_t)amount);
            if (error < 0) result = error;
            else open_files[value].offset += (size_t)amount;
        }
        const int leave_error = kernel_gate_leave(&ofd_gates[value]);
        return leave_error < 0 ? leave_error : result;
    }
    return ERR_INVALID;
}

long io_read(long fd, uintptr_t buffer, size_t length) {
    Process *process = process_current();
    const int value = fd_pin(process, fd);
    if (value == -99) return ERR_BAD_FD;
    const long result = io_read_pinned(process, value, buffer, length);
    fd_unpin(value);
    return result;
}

static long io_write_pinned(Process *process, int value, uintptr_t buffer, size_t length) {
    OfdType type = OFD_RESERVED;
    unsigned writable = 0, append = 0;
    uint32_t inode = 0;
    int has_ofd = 0;
    spinlock_acquire(&io_lock);
    OpenFile *ofd = get_ofd_locked(value);
    if (ofd) {
        has_ofd = 1;
        type = ofd->type;
        writable = ofd->writable;
        append = ofd->append;
        inode = ofd->inode;
    }
    spinlock_release(&io_lock);

    if (value == -99 || fd_tty_readable(value) ||
        (has_ofd && !writable) || length > LONG_MAX) return ERR_BAD_FD;
    if (!user_readable(process->page_table, buffer, length)) return ERR_ADDRESS;
    if (length == 0) return 0;
    if (fd_tty_writable(value) || (has_ofd && type == OFD_DEVICE)) {
        unsigned char staging[256];
        if (length > sizeof(staging)) length = sizeof(staging);
        const int error = user_copy_from(process->page_table, staging, buffer, length);
        if (error < 0) return error;
        const TtyId id = (has_ofd && type == OFD_DEVICE) ? tty_uart_id() : fd_tty_id(value);
        return tty_output_write(id, staging, length);
    }
    if (has_ofd && type == OFD_PIPE_WRITE) {
        return pipe_wait(process, value, buffer, length, OFD_PIPE_WRITE);
    }
    if (has_ofd && type == OFD_FILE) {
        unsigned char staging[512];
        if (length > sizeof(staging)) length = sizeof(staging);
        const int error = user_copy_from(process->page_table, staging, buffer, length);
        if (error < 0) return error;
        const int gate_error = kernel_gate_enter(&ofd_gates[value]);
        if (gate_error < 0) return gate_error;
        long result;
        if (append) {
            const int scope_error = fs_scope_enter();
            if (scope_error < 0) {
                (void)kernel_gate_leave(&ofd_gates[value]);
                return scope_error;
            }
            size_t append_next_offset = 0;
            const long end = fs_inode_size(inode);
            if (end < 0) result = end;
            else {
                const size_t append_offset = (size_t)end;
                result = append_offset > SIZE_MAX - length ? ERR_INVALID :
                         fs_write_inode(inode, append_offset, staging, length);
                if (result > 0) append_next_offset = append_offset + (size_t)result;
            }
            const int scope_leave = fs_scope_leave();
            if (result >= 0 && scope_leave < 0) result = scope_leave;
            if (result > 0) open_files[value].offset = append_next_offset;
        } else if (open_files[value].offset > SIZE_MAX - length) {
            result = ERR_INVALID;
        } else {
            result = fs_queue_inode_write(inode, open_files[value].offset, staging, length);
            if (result > 0) open_files[value].offset += (size_t)result;
        }
        const int leave_error = kernel_gate_leave(&ofd_gates[value]);
        return leave_error < 0 ? leave_error : result;
    }
    return ERR_INVALID;
}

long io_write(long fd, uintptr_t buffer, size_t length) {
    Process *process = process_current();
    const int value = fd_pin(process, fd);
    if (value == -99) return ERR_BAD_FD;
    const long result = io_write_pinned(process, value, buffer, length);
    fd_unpin(value);
    return result;
}

static void console_echo(TtyId id, unsigned char byte) {
    (void)tty_output_write(id, &byte, 1);
}

static long console_read_line(Process *process, TtyId id, uintptr_t buffer, size_t length) {
    unsigned char line[128];
    size_t count = 0;
    int overflow = 0;
    for (;;) {
        int character;
        const long input = tty_wait_byte(id, 0, &character);
        if (input < 0) return input;
        if (tty_filter_crlf(id, character, 0)) continue;
        if (character == 4) {
            if (overflow) return ERR_INVALID;
            if (count == 0) return 0;
            const int error = user_copy_to(process->page_table, buffer, line, count);
            return error < 0 ? error : (long)count;
        }
        if (character == '\r' || character == '\n') {
            console_echo(id, '\n');
            if (overflow) return ERR_INVALID;
            if (count >= length) return ERR_INVALID;
            line[count++] = '\n';
            const int error = user_copy_to(process->page_table, buffer, line, count);
            return error < 0 ? error : (long)count;
        }
        if (character == 8 || character == 127) {
            if (count > 0) {
                --count;
                console_echo(id, '\b'); console_echo(id, ' '); console_echo(id, '\b');
            }
        } else if (character == '\t' || (character >= 32 && character <= 126)) {
            if (count < length - 1 && !overflow) {
                line[count++] = (unsigned char)character;
                console_echo(id, (unsigned char)character);
            } else overflow = 1;
        }
    }
}

static long console_read_raw(Process *process, TtyId id, uintptr_t buffer) {
    for (;;) {
        int character;
        const long input = tty_wait_byte(id, 1, &character);
        if (input < 0) return input;
        if (tty_filter_crlf(id, character, 1)) continue;
        const int error = user_write_byte(process->page_table, buffer, (unsigned char)character);
        return error < 0 ? error : 1;
    }
}

void io_poll(void) {
    /* Scheduler context is current_index == -1: only harvest UART bytes here. */
    tty_poll();
}
