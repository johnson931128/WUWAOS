#include "kernel/syscall/syscall.h"
#include "kernel/io/console.h"
#include "kernel/proc/process.h"
#include "syscall_numbers.h"
#include "kernel/mm/vm.h"
#include "kernel/io/io.h"
#include "kernel/fs/fs.h"
#include "kernel/proc/workstate.h"
#include "kernel/fs/path.h"
#include "kernel/ipc/sync.h"

#define FS_PATH_MAX WUWA_PATH_MAX
#define FS_IO_CHUNK 512
#define FS_OUTPUT_MAX 512
#define FS_FILE_MAX ((8U + 8U * 128U) * 512U)

static unsigned char fs_staging[FS_FILE_MAX];

static int copy_path(uintptr_t root, uintptr_t address, char path[FS_PATH_MAX]) {
    if (address > UINTPTR_MAX - FS_PATH_MAX) return ERR_ADDRESS;
    for (size_t i = 0; i < FS_PATH_MAX; ++i) {
        const int error = user_read_byte(root, address + i, (unsigned char *)&path[i]);
        if (error < 0) return error;
        if (path[i] == 0) return i > 0 ? 0 : ERR_ADDRESS;
    }
    return ERR_ADDRESS;
}

static int copy_fs_path_from(uintptr_t root, uintptr_t address, const char cwd[FS_PATH_MAX],
                             char output[FS_PATH_MAX]) {
    char input[FS_PATH_MAX];
    int result = copy_path(root, address, input);
    return result < 0 ? result : path_absolute(cwd, input, output);
}

static void snapshot_process_cwd(Process *process, char cwd[FS_PATH_MAX], char previous[FS_PATH_MAX]) {
    proc_lock_acquire();
    if (cwd) {
        for (size_t i = 0; i < FS_PATH_MAX; ++i) cwd[i] = process->cwd[i];
    }
    if (previous) {
        for (size_t i = 0; i < FS_PATH_MAX; ++i) previous[i] = process->previous_cwd[i];
    }
    proc_lock_release();
}

static int copy_fs_path(uintptr_t root, uintptr_t address, char output[FS_PATH_MAX]) {
    char cwd[FS_PATH_MAX];
    snapshot_process_cwd(process_current(), cwd, 0);
    return copy_fs_path_from(root, address, cwd, output);
}

void syscall_dispatch(TrapFrame *frame) {
    const uint64_t number = frame->registers[17];
    long result;
    switch (number) {
    case SYS_WRITE:
        result = io_write((long)frame->registers[10], frame->registers[11],
                           frame->registers[12]);
        break;
    case SYS_SYNC:
        result = sync_call((long)frame->registers[10], (long)frame->registers[11]);
        break;
    case SYS_GETPID:
        result = process_current()->pid;
        break;
    case SYS_GETTID:
        result = thread_gettid();
        break;
    case SYS_THREAD_CREATE:
        result = thread_create(frame->registers[10], frame->registers[11], frame->registers[12]);
        break;
    case SYS_THREAD_JOIN:
        result = thread_join((long)frame->registers[10], frame->registers[11]);
        break;
    case SYS_THREAD_EXIT:
        thread_exit((long)frame->registers[10]);
        return;
    case SYS_EXIT:
        process_exit((long)frame->registers[10]);
        return;
    case SYS_SPAWN:
        result = process_spawn((long)frame->registers[10]);
        break;
    case SYS_YIELD:
        result = thread_yield();
        break;
    case SYS_SLEEP:
        result = thread_sleep((long)frame->registers[10]);
        break;
    case SYS_WAKEUP:
        result = thread_wakeup((long)frame->registers[10]);
        break;
    case SYS_WAIT:
        result = process_wait((long)frame->registers[10], frame->registers[11]);
        break;
    case SYS_READ:
        result = io_read((long)frame->registers[10], frame->registers[11], frame->registers[12]);
        break;
    case SYS_PS:
        console_set_route_tty(io_console_route_tty(), process_current()->pid);
        result = process_list();
        console_set_route_tty(TTY_ID_INVALID, 0);
        break;
    case SYS_PCB:
        console_set_route_tty(io_console_route_tty(), process_current()->pid);
        result = process_inspect((long)frame->registers[10]);
        console_set_route_tty(TTY_ID_INVALID, 0);
        break;
    case SYS_KILL:
        result = process_kill((long)frame->registers[10]);
        break;
    case SYS_PIPELINE:
        result = process_pipeline(frame->registers[10]);
        break;
    case SYS_TRACE:
        result = process_trace((long)frame->registers[10]);
        break;
    case SYS_FORK:
        result = process_fork();
        break;
    case SYS_EXEC_PATH:
    case SYS_EXEC_ARGV: {
        char path[FS_PATH_MAX];
        result = copy_fs_path(process_current()->page_table, frame->registers[10], path);
        if (result < 0) break;
        result = process_exec_path(path, number == SYS_EXEC_ARGV ? frame->registers[11] : 0,
                                   number == SYS_EXEC_ARGV ? frame->registers[12] : 0);
        if (result == 0) return;
        break;
    }
    case SYS_OPEN: {
        char path[FS_PATH_MAX];
        result = copy_fs_path(process_current()->page_table, frame->registers[10], path);
        if (result == 0) result = io_open(path, (long)frame->registers[11]);
        break;
    }
    case SYS_FSTAT:
        result = io_fstat((long)frame->registers[10], frame->registers[11]);
        break;
    case SYS_CLOSE:
        result = io_close((long)frame->registers[10]);
        break;
    case SYS_DUP2:
        result = io_dup2((long)frame->registers[10], (long)frame->registers[11]);
        break;
    case SYS_DUP:
        result = io_dup((long)frame->registers[10]);
        break;
    case SYS_IS_CONSOLE:
        result = io_is_console((long)frame->registers[10]);
        break;
    case SYS_PIPE:
        result = io_pipe(frame->registers[10]);
        break;
    case SYS_EXEC: {
        char argument[FS_PATH_MAX];
        const long program = (long)frame->registers[10];
        if (program == PROGRAM_FAN) {
            result = copy_fs_path(process_current()->page_table, frame->registers[11], argument);
            if (result < 0) break;
        }
        result = process_exec(program, program == PROGRAM_FAN ? argument : 0);
        if (result == 0) {
            return; /* Preserve the new image's initial a0 and entry point. */
        }
        break;
    }
    case SYS_CONSOLE_MODE:
        result = io_console_mode((long)frame->registers[10]);
        break;
    case SYS_SBRK:
        result = vm_sbrk(process_current()->page_table, (long)frame->registers[10]);
        break;
    case SYS_VMSTAT:
        console_set_route_tty(io_console_route_tty(), process_current()->pid);
        result = vm_control((long)frame->registers[10]);
        console_set_route_tty(TTY_ID_INVALID, 0);
        break;
    case SYS_WORKSTATE:
        result = workstate_snapshot(frame->registers[10], frame->registers[11]);
        break;
    case SYS_SLEEP_MS:
        result = thread_sleep_ms((long)frame->registers[10]);
        break;
    case SYS_CONSOLE_POLL:
        result = io_console_poll();
        break;
    case SYS_CHDIR: {
        char path[FS_PATH_MAX];
        char cwd[FS_PATH_MAX];
        char previous[FS_PATH_MAX];
        Process *process = process_current();
        snapshot_process_cwd(process, cwd, previous);
        result = copy_path(process->page_table, frame->registers[10], path);
        if (result == 0) {
            if (path[0] == '-' && path[1] == 0) {
                if (!previous[0]) result = -2;
                else result = process_chdir_from(previous, cwd);
            } else result = process_chdir_from(path, cwd);
        }
        break;
    }
    case SYS_GETCWD: {
        Process *process = process_current();
        char cwd[FS_PATH_MAX];
        snapshot_process_cwd(process, cwd, 0);
        size_t length = 0;
        while (cwd[length]) ++length;
        ++length;
        if (frame->registers[11] < length) result = -34;
        else result = user_copy_to(process->page_table, frame->registers[10], cwd, length);
        break;
    }
    case SYS_FS_LIST: {
        Process *process = process_current();
        char path[FS_PATH_MAX];
        char output[FS_OUTPUT_MAX];
        const uintptr_t user_buffer = frame->registers[11];
        const size_t capacity = (size_t)frame->registers[12];
        const int path_error = copy_fs_path(process->page_table, frame->registers[10], path);
        if (path_error < 0) {
            result = path_error;
        } else if (capacity > sizeof(output) || !user_writable(process->page_table, user_buffer, capacity)) {
            result = ERR_ADDRESS;
        } else {
            result = fs_list(path, output, capacity);
            if (result >= 0) {
                const int error = user_copy_to(process->page_table, user_buffer, output, (size_t)result);
                if (error < 0) result = error;
            }
        }
        break;
    }
    case SYS_FS_MKDIR:
    case SYS_FS_TOUCH:
    case SYS_FS_REMOVE:
    case SYS_FS_REMOVE_TREE: {
        char path[FS_PATH_MAX];
        result = copy_fs_path(process_current()->page_table, frame->registers[10], path);
        if (result == 0) {
            if ((number == SYS_FS_REMOVE || number == SYS_FS_REMOVE_TREE) && fs_is_directory(path) == 0) {
                size_t length = 0;
                while (path[length]) ++length;
                while (length > 1 && path[length - 1] == '/') path[--length] = 0;
            }
            if (number == SYS_FS_MKDIR) result = fs_mkdir(path);
            else if (number == SYS_FS_TOUCH) result = fs_touch(path);
            else if (number == SYS_FS_REMOVE) result = fs_remove(path);
            else result = fs_remove_tree(path);
        }
        break;
    }
    case SYS_MKNOD: {
        char path[FS_PATH_MAX];
        result = copy_fs_path(process_current()->page_table, frame->registers[10], path);
        if (result == 0) result = frame->registers[11] == WUWA_DEVICE_CONSOLE ?
                                 fs_mknod(path, WUWA_DEVICE_CONSOLE) : ERR_INVALID;
        break;
    }
    case SYS_FS_LINK:
    case SYS_FS_COPY: {
        char source[FS_PATH_MAX], destination[FS_PATH_MAX];
        char cwd[FS_PATH_MAX];
        Process *process = process_current();
        snapshot_process_cwd(process, cwd, 0);
        result = copy_fs_path_from(process->page_table, frame->registers[10], cwd, source);
        if (result == 0) result = copy_fs_path_from(process->page_table, frame->registers[11], cwd, destination);
        if (result == 0) result = number == SYS_FS_LINK ? fs_link(source, destination) : fs_copy(source, destination);
        break;
    }
    case SYS_FS_READ: {
        Process *process = process_current();
        char path[FS_PATH_MAX];
        uintptr_t user_buffer = frame->registers[11];
        size_t length = (size_t)frame->registers[12];
        const int path_error = copy_fs_path(process->page_table, frame->registers[10], path);
        if (path_error < 0 || !user_writable(process->page_table, user_buffer, length)) {
            result = path_error < 0 ? path_error : ERR_ADDRESS;
            break;
        }
        const int scope_error = fs_scope_enter();
        if (scope_error < 0) { result = scope_error; break; }
        size_t total = 0;
        while (total < length) {
            size_t chunk = length - total;
            if (chunk > FS_IO_CHUNK) chunk = FS_IO_CHUNK;
            const long read_count = fs_read(path, total, fs_staging, chunk);
            if (read_count < 0) { total = (size_t)-1; result = read_count; break; }
            const int error = user_copy_to(process->page_table, user_buffer + total, fs_staging, (size_t)read_count);
            if (error < 0) { total = (size_t)-1; result = error; break; }
            total += (size_t)read_count;
            if ((size_t)read_count < chunk) break;
        }
        if (total != (size_t)-1) result = (long)total;
        const int release_error = fs_scope_leave();
        if (result >= 0 && release_error < 0) result = release_error;
        break;
    }
    case SYS_FS_WRITE: {
        Process *process = process_current();
        char path[FS_PATH_MAX];
        uintptr_t user_buffer = frame->registers[11];
        size_t length = (size_t)frame->registers[12];
        const int path_error = copy_fs_path(process->page_table, frame->registers[10], path);
        if (path_error < 0 ||
            length > sizeof(fs_staging) || !user_readable(process->page_table, user_buffer, length)) {
            result = path_error < 0 ? path_error : ERR_ADDRESS;
            break;
        }
        const int scope_error = fs_scope_enter();
        if (scope_error < 0) { result = scope_error; break; }
        result = user_copy_from(process->page_table, fs_staging, user_buffer, length);
        if (result == 0) result = fs_write(path, fs_staging, length);
        const int release_error = fs_scope_leave();
        if (result >= 0 && release_error < 0) result = release_error;
        break;
    }
    case SYS_FS_REPLACE: {
        Process *process = process_current();
        char path[FS_PATH_MAX];
        const uintptr_t user_buffer = frame->registers[11];
        const size_t length = (size_t)frame->registers[12];
        const int path_error = copy_fs_path(process->page_table, frame->registers[10], path);
        if (path_error < 0 || length > sizeof(fs_staging) ||
            !user_readable(process->page_table, user_buffer, length)) {
            result = path_error < 0 ? path_error : ERR_ADDRESS;
            break;
        }
        const int scope_error = fs_scope_enter();
        if (scope_error < 0) { result = scope_error; break; }
        result = user_copy_from(process->page_table, fs_staging, user_buffer, length);
        if (result == 0) result = fs_replace(path, fs_staging, length);
        const int release_error = fs_scope_leave();
        if (result >= 0 && release_error < 0) result = release_error;
        break;
    }
    default:
        result = ERR_NO_SYSCALL;
        break;
    }
    frame->registers[10] = (uint64_t)result;
}
