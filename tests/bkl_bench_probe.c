#include "syscall_numbers.h"
#include "user/lib/api.h"
#include "user/lib/print.h"

#define MAX_WORKERS 4
#define DEFAULT_ITERS 20000UL
#define PAGE_BYTES 4096L

typedef enum {
    MODE_GETPID = 0,
    MODE_YIELD,
    MODE_PIPE,
    MODE_FAULT
} BenchMode;

static unsigned target_workers;
static unsigned long target_iters;
static BenchMode target_mode;
static unsigned ready_workers;
static unsigned start_flag;

static int str_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == 0 && *b == 0;
}

static unsigned long parse_uint(const char *s, unsigned long fallback) {
    if (!s || !*s) return fallback;
    unsigned long value = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return fallback;
        value = value * 10UL + (unsigned long)(*s - '0');
    }
    return value ? value : fallback;
}

static BenchMode parse_mode(const char *s) {
    if (str_eq(s, "yield")) return MODE_YIELD;
    if (str_eq(s, "pipe")) return MODE_PIPE;
    if (str_eq(s, "fault")) return MODE_FAULT;
    return MODE_GETPID;
}

static unsigned long read_time(void) {
    unsigned long ticks;
    __asm__ volatile("rdtime %0" : "=r"(ticks));
    return ticks;
}

static long thread_worker_run(void *unused) {
    (void)unused;
    __atomic_fetch_add(&ready_workers, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&start_flag, __ATOMIC_ACQUIRE) == 0) {}
    if (target_mode == MODE_YIELD) {
        for (unsigned long i = 0; i < target_iters; ++i) {
            if (yield() < 0) return 1;
        }
    } else {
        for (unsigned long i = 0; i < target_iters; ++i) {
            if (getpid() <= 0) return 1;
        }
    }
    return 0;
}

static int run_thread_bench(unsigned long *elapsed_out) {
    long tids[MAX_WORKERS];
    for (unsigned i = 1; i < target_workers; ++i) {
        tids[i] = thread_create(thread_worker_run, 0);
        if (tids[i] <= 0) {
            user_puts("FAIL: thread_create\n");
            return -1;
        }
    }
    while (__atomic_load_n(&ready_workers, __ATOMIC_ACQUIRE) + 1U < target_workers) {}
    const unsigned long start = read_time();
    __atomic_store_n(&start_flag, 1, __ATOMIC_RELEASE);

    long self_status = thread_worker_run(0);
    for (unsigned i = 1; i < target_workers; ++i) {
        long status = 1;
        if (thread_join(tids[i], &status) != tids[i] || status != 0) {
            user_puts("FAIL: thread_join\n");
            return -1;
        }
    }
    *elapsed_out = read_time() - start;
    if (self_status != 0) {
        user_puts("FAIL: worker\n");
        return -1;
    }
    return 0;
}

static _Noreturn void proc_child_run(long ready_w, long go_r) {
    char token = 'R';
    if (write(ready_w, &token, 1) != 1) exit(1);
    if (read(go_r, &token, 1) != 1) exit(2);
    close(ready_w);
    close(go_r);

    if (target_mode == MODE_PIPE) {
        long work[2];
        if (pipe(work) < 0) exit(3);
        char out = 'x', in = 0;
        for (unsigned long i = 0; i < target_iters; ++i) {
            if (write(work[1], &out, 1) != 1) exit(4);
            if (read(work[0], &in, 1) != 1 || in != out) exit(5);
        }
        close(work[0]);
        close(work[1]);
        exit(0);
    }

    /* MODE_FAULT: allocate, fault-in, and release one heap page per iteration. */
    for (unsigned long i = 0; i < target_iters; ++i) {
        long base = sbrk(PAGE_BYTES);
        if (base <= 0) exit(6);
        volatile char *page = (volatile char *)base;
        page[0] = (char)(i & 0x7f);
        if (page[0] != (char)(i & 0x7f)) exit(7);
        if (sbrk(-PAGE_BYTES) < 0) exit(8);
    }
    exit(0);
}

static int run_proc_bench(unsigned long *elapsed_out) {
    long ready_pipe[2], go_pipe[2];
    if (pipe(ready_pipe) < 0 || pipe(go_pipe) < 0) {
        user_puts("FAIL: barrier pipe\n");
        return -1;
    }
    for (unsigned i = 0; i < target_workers; ++i) {
        long pid = fork();
        if (pid < 0) {
            user_puts("FAIL: fork\n");
            return -1;
        }
        if (pid == 0) {
            close(ready_pipe[0]);
            close(go_pipe[1]);
            proc_child_run(ready_pipe[1], go_pipe[0]);
        }
    }
    close(ready_pipe[1]);
    close(go_pipe[0]);
    for (unsigned i = 0; i < target_workers; ++i) {
        char token = 0;
        if (read(ready_pipe[0], &token, 1) != 1) {
            user_puts("FAIL: ready barrier\n");
            return -1;
        }
    }
    close(ready_pipe[0]);

    const unsigned long start = read_time();
    char go[MAX_WORKERS] = { 'G', 'G', 'G', 'G' };
    if (write(go_pipe[1], go, target_workers) != (long)target_workers) {
        user_puts("FAIL: go barrier\n");
        return -1;
    }
    close(go_pipe[1]);

    for (unsigned i = 0; i < target_workers; ++i) {
        long status = 1;
        if (wait(WAIT_ANY_CHILD, &status) <= 0 || status != 0) {
            user_puts("FAIL: child wait\n");
            return -1;
        }
    }
    *elapsed_out = read_time() - start;
    return 0;
}

long user_main(long argc, const char *const argv[]) {
    unsigned long workers = argc > 1 ? parse_uint(argv[1], 1) : 1;
    if (workers < 1) workers = 1;
    if (workers > MAX_WORKERS) workers = MAX_WORKERS;
    target_workers = (unsigned)workers;
    target_iters = argc > 2 ? parse_uint(argv[2], DEFAULT_ITERS) : DEFAULT_ITERS;
    target_mode = argc > 3 ? parse_mode(argv[3]) : MODE_GETPID;

    unsigned long elapsed = 0;
    const int rc = (target_mode == MODE_PIPE || target_mode == MODE_FAULT)
        ? run_proc_bench(&elapsed)
        : run_thread_bench(&elapsed);
    if (rc < 0) return 1;

    user_puts("BKL BENCH RESULT threads=");
    user_number((long)target_workers);
    user_puts(" iters=");
    user_number((long)target_iters);
    user_puts(" total_calls=");
    user_number((long)(target_workers * target_iters));
    user_puts(" ticks=");
    user_number((long)elapsed);
    user_puts("\n");
    return 0;
}
