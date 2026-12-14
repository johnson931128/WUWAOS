/* POSIX host: one BKL owner and seven idle balancers contend on real queues. */
#include "kernel/proc/scheduler.h"
#include "arch/riscv/hart.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static atomic_uint started, stop;
unsigned long hart_online_mask(void) { return (1UL << HART_LIMIT) - 1; }
void console_puts(const char *s) { fputs(s, stderr); }
void console_putc(char c) { (void)c; }
void console_number(long n) { (void)n; }
uint64_t timer_interrupt_count(void) { return 0; }
_Noreturn void kernel_idle(void) { abort(); }

static void *balance(void *arg) {
    unsigned hart = *(unsigned *)arg;
    scheduler_balance_idle(hart);
    ++started;
    while (!stop) scheduler_balance_idle(hart);
    return NULL;
}

int main(void) {
    Thread tasks[THREAD_LIMIT] = {0};
    pthread_t peers[HART_LIMIT];
    unsigned ids[HART_LIMIT];
    scheduler_init();
    for (unsigned i = 0; i < THREAD_LIMIT; ++i) {
        tasks[i].state = THREAD_READY;
        tasks[i].dispatches = 1; /* Start with all tasks on hart zero. */
        scheduler_enqueue(&tasks[i]);
    }
    for (unsigned i = 1; i < HART_LIMIT; ++i) {
        ids[i] = i;
        if (pthread_create(&peers[i], NULL, balance, &ids[i])) abort();
    }
    while (started != HART_LIMIT - 1) {}
    for (unsigned i = 0; i < 50000; ++i) {
        Thread *t = scheduler_next(i % HART_LIMIT);
        if (!t || t->ready_queued) abort();
        scheduler_enqueue(t);
        if (i % 17 == 0) {
            Thread *victim = &tasks[i % THREAD_LIMIT];
            scheduler_remove(victim);
            if (scheduler_ready_count() != THREAD_LIMIT - 1) abort();
            scheduler_enqueue(victim);
        }
    }
    stop = 1;
    for (unsigned i = 1; i < HART_LIMIT; ++i)
        if (pthread_join(peers[i], NULL)) abort();
    unsigned seen[THREAD_LIMIT] = {0};
    for (unsigned i = 0; i < THREAD_LIMIT; ++i) {
        Thread *t = scheduler_next(0);
        if (!t || seen[t - tasks]++) abort();
    }
    if (scheduler_ready_count() || scheduler_next(0)) abort();
    puts("PASS: 50000 dispatch cycles with concurrent idle balancing and removal");
    return 0;
}
