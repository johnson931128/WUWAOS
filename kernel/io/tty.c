#include "kernel/io/tty.h"
#include "kernel/io/console.h"
#include "kernel/proc/spinlock.h"
#include "drivers/uart/uart.h"
#include "syscall_numbers.h"
#include "arch/riscv/irq.h"

#define TTY_ENDPOINT_LIMIT 16U
#define INPUT_CAPACITY 1024U
#define OUTPUT_CAPACITY 8192U
#define DRAIN_CHUNK 256U
#define TTY_UART_SLOT 0U

typedef struct {
    uint32_t generation;
    unsigned used : 1;
    unsigned active : 1;
    unsigned uart : 1;
    unsigned skip_lf : 1;
    unsigned references;
    long raw_owner;
    unsigned char input[INPUT_CAPACITY];
    unsigned char output[OUTPUT_CAPACITY];
    uint32_t input_read, input_write, output_read, output_write;
    TtyOutputConsumer consumer;
    void *consumer_context;
    KernelEventSource input_event;
} TtyEndpoint;

static SpinLock tty_lock = SPINLOCK_INIT("tty");
static TtyEndpoint endpoints[TTY_ENDPOINT_LIMIT];
static int initialized;
static int uart_irq;

static TtyId make_id(unsigned slot, uint32_t generation) {
    return ((uint64_t)generation << 32) | (uint64_t)(slot + 1U);
}

static TtyEndpoint *get_endpoint_locked(TtyId id) {
    const uint32_t encoded_slot = (uint32_t)id;
    const uint32_t generation = (uint32_t)(id >> 32);
    if (encoded_slot == 0 || encoded_slot > TTY_ENDPOINT_LIMIT || generation == 0) return 0;
    TtyEndpoint *endpoint = &endpoints[encoded_slot - 1U];
    return endpoint->used && endpoint->generation == generation ? endpoint : 0;
}

static void uart_output(TtyId id, void *context, const unsigned char *bytes, size_t length) {
    (void)id; (void)context;
    console_write_uart_bytes(bytes, length);
}

void tty_init(void) {
    if (__atomic_load_n(&initialized, __ATOMIC_ACQUIRE)) return;
    int do_init = 0;
    spinlock_acquire(&tty_lock);
    if (!initialized) {
        TtyEndpoint *uart = &endpoints[TTY_UART_SLOT];
        *uart = (TtyEndpoint){
            .generation = 1,
            .used = 1,
            .active = 1,
            .uart = 1,
            .references = 1,
            .consumer = uart_output
        };
        do_init = 1;
        __atomic_store_n(&initialized, 1, __ATOMIC_RELEASE);
    }
    spinlock_release(&tty_lock);
    if (do_init) (void)event_source_init(&endpoints[TTY_UART_SLOT].input_event, 1);
}

static int uart_receive(int drain) {
    tty_init();
    TtyEndpoint *uart = &endpoints[TTY_UART_SLOT];
    unsigned char buf[64];
    size_t read_count = 0;
    for (unsigned i = 0; i < sizeof(buf); ++i) {
        if (!drain) {
            spinlock_acquire(&tty_lock);
            const int full = (uart->input_write - uart->input_read) + read_count >= INPUT_CAPACITY;
            spinlock_release(&tty_lock);
            if (full) break;
        }
        const int character = console_getc();
        if (character < 0) break;
        buf[read_count++] = (unsigned char)character;
    }
    if (!read_count) return 0;
    size_t copied = 0;
    spinlock_acquire(&tty_lock);
    for (size_t i = 0; i < read_count; ++i) {
        if (uart->input_write - uart->input_read < INPUT_CAPACITY) {
            uart->input[uart->input_write++ % INPUT_CAPACITY] = buf[i];
            ++copied;
        }
    }
    spinlock_release(&tty_lock);
    if (copied || read_count) event_source_notify(&uart->input_event, 0);
    return 1;
}

static int uart_rx_irq(void *endpoint) {
    (void)endpoint;
    return uart_receive(1);
}

void tty_register_irq(void) {
    uart_irq = irq_register_mmio(UART_MMIO_BASE, uart_rx_irq, &endpoints[TTY_UART_SLOT], "UART") == 0;
    if (uart_irq) uart_enable_rx_irq();
}

void tty_poll(void) {
    if (uart_irq && irq_enabled()) irq_dispatch();
    else (void)uart_receive(0);
}

TtyId tty_uart_id(void) {
    tty_init();
    return make_id(TTY_UART_SLOT, 1U);
}

TtyId tty_session_create(TtyOutputConsumer consumer, void *context) {
    tty_init();
    for (unsigned slot = TTY_UART_SLOT + 1U; slot < TTY_ENDPOINT_LIMIT; ++slot) {
        TtyEndpoint *endpoint = &endpoints[slot];
        uint32_t generation = 0;
        spinlock_acquire(&tty_lock);
        if (endpoint->used || endpoint->generation == UINT32_MAX || endpoint->input_event.retired) {
            spinlock_release(&tty_lock);
            continue;
        }
        generation = endpoint->generation + 1U;
        const KernelEventSource previous_event = endpoint->input_event;
        *endpoint = (TtyEndpoint){
            .generation = generation,
            .used = 1,
            .active = 1,
            .references = 1,
            .consumer = consumer,
            .consumer_context = context,
            .input_event = previous_event
        };
        spinlock_release(&tty_lock);

        if (event_source_init(&endpoint->input_event, generation) < 0) {
            spinlock_acquire(&tty_lock);
            const KernelEventSource ev = endpoint->input_event;
            *endpoint = (TtyEndpoint){ .generation = generation, .input_event = ev };
            spinlock_release(&tty_lock);
            continue;
        }
        return make_id(slot, generation);
    }
    return TTY_ID_INVALID;
}

int tty_session_active(TtyId id) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    const int active = endpoint && endpoint->active;
    spinlock_release(&tty_lock);
    return active;
}

KernelEventSource *tty_input_event(TtyId id, uint32_t *generation) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || !endpoint->active) {
        spinlock_release(&tty_lock);
        return 0;
    }
    if (generation) *generation = endpoint->generation;
    KernelEventSource *source = &endpoint->input_event;
    spinlock_release(&tty_lock);
    return source;
}

int tty_retain(TtyId id) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || !endpoint->active || endpoint->references == UINT32_MAX) {
        spinlock_release(&tty_lock);
        return -1;
    }
    ++endpoint->references;
    spinlock_release(&tty_lock);
    return 0;
}

void tty_release(TtyId id) {
    tty_init();
    TtyEndpoint *to_free = 0;
    uint32_t generation = 0;
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || endpoint->references == 0 || (endpoint->uart && endpoint->references == 1)) {
        spinlock_release(&tty_lock);
        return;
    }
    if (--endpoint->references == 0) {
        /* Keep used=1 until event_source_close finishes so slot cannot be reused. */
        endpoint->active = 0;
        generation = endpoint->generation;
        to_free = endpoint;
    }
    spinlock_release(&tty_lock);
    if (to_free) {
        event_source_close(&to_free->input_event, ERR_IO);
        spinlock_acquire(&tty_lock);
        const KernelEventSource input_event = to_free->input_event;
        *to_free = (TtyEndpoint){ .generation = generation, .input_event = input_event };
        spinlock_release(&tty_lock);
    }
}

/* Always called without tty_lock; pops chunks under tty_lock and invokes consumer unlocked. */
static void drain_output(TtyId id) {
    unsigned char chunk[DRAIN_CHUNK];
    for (;;) {
        TtyOutputConsumer consumer = 0;
        void *context = 0;
        size_t length = 0;
        spinlock_acquire(&tty_lock);
        TtyEndpoint *endpoint = get_endpoint_locked(id);
        if (endpoint && endpoint->active && endpoint->consumer &&
            endpoint->output_read != endpoint->output_write) {
            const uint32_t available = endpoint->output_write - endpoint->output_read;
            length = available < sizeof(chunk) ? available : sizeof(chunk);
            for (size_t i = 0; i < length; ++i)
                chunk[i] = endpoint->output[(endpoint->output_read + i) % OUTPUT_CAPACITY];
            endpoint->output_read += (uint32_t)length;
            consumer = endpoint->consumer;
            context = endpoint->consumer_context;
        }
        spinlock_release(&tty_lock);
        if (!consumer || !length) return;
        consumer(id, context, chunk, length);
    }
}

int tty_set_output_consumer(TtyId id, TtyOutputConsumer consumer, void *context) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || !endpoint->active) {
        spinlock_release(&tty_lock);
        return -1;
    }
    endpoint->consumer = consumer;
    endpoint->consumer_context = context;
    spinlock_release(&tty_lock);
    drain_output(id);
    return 0;
}

void tty_unset_output_consumer(TtyId id) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (endpoint) {
        endpoint->consumer = 0;
        endpoint->consumer_context = 0;
    }
    spinlock_release(&tty_lock);
}

int tty_session_close(TtyId id) {
    tty_init();
    drain_output(id);
    KernelEventSource *close_event = 0;
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || endpoint->uart) {
        spinlock_release(&tty_lock);
        return -1;
    }
    if (endpoint->active) {
        endpoint->active = 0;
        endpoint->raw_owner = 0;
        endpoint->skip_lf = 0;
        endpoint->input_read = endpoint->input_write;
        endpoint->consumer = 0;
        endpoint->consumer_context = 0;
        close_event = &endpoint->input_event;
    }
    spinlock_release(&tty_lock);
    if (close_event) event_source_close(close_event, ERR_IO);
    return 0;
}

int tty_input_push(TtyId id, const unsigned char *bytes, size_t length) {
    tty_init();
    if (!bytes && length) return -1;
    size_t copied = 0;
    KernelEventSource *notify_event = 0;
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || !endpoint->active) {
        spinlock_release(&tty_lock);
        return -1;
    }
    while (copied < length && endpoint->input_write - endpoint->input_read < INPUT_CAPACITY)
        endpoint->input[endpoint->input_write++ % INPUT_CAPACITY] = bytes[copied++];
    if (copied) notify_event = &endpoint->input_event;
    spinlock_release(&tty_lock);
    if (notify_event) event_source_notify(notify_event, 0);
    return (int)copied;
}

int tty_input_read_byte(TtyId id) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    int result;
    if (!endpoint || !endpoint->active) result = TTY_READ_CLOSED;
    else if (endpoint->input_read == endpoint->input_write) result = -1;
    else result = endpoint->input[endpoint->input_read++ % INPUT_CAPACITY];
    spinlock_release(&tty_lock);
    return result;
}

long tty_output_write(TtyId id, const unsigned char *bytes, size_t length) {
    tty_init();
    if (!bytes && length) return ERR_INVALID;
    size_t copied = 0;
    while (copied < length) {
        size_t batch = 0;
        int inactive = 0;
        int full = 0;
        spinlock_acquire(&tty_lock);
        TtyEndpoint *endpoint = get_endpoint_locked(id);
        if (!endpoint || !endpoint->active) {
            inactive = 1;
        } else if (endpoint->output_write - endpoint->output_read >= OUTPUT_CAPACITY) {
            full = 1;
        } else {
            size_t available = OUTPUT_CAPACITY - (endpoint->output_write - endpoint->output_read);
            size_t until_wrap = OUTPUT_CAPACITY - (endpoint->output_write % OUTPUT_CAPACITY);
            batch = length - copied;
            if (batch > available) batch = available;
            if (batch > until_wrap) batch = until_wrap;
            for (size_t i = 0; i < batch; ++i)
                endpoint->output[(endpoint->output_write + i) % OUTPUT_CAPACITY] = bytes[copied + i];
            endpoint->output_write += (uint32_t)batch;
            copied += batch;
        }
        spinlock_release(&tty_lock);
        if (inactive) return copied ? (long)copied : ERR_BAD_FD;
        drain_output(id);
        if (full) {
            spinlock_acquire(&tty_lock);
            endpoint = get_endpoint_locked(id);
            const int still_full = !endpoint || !endpoint->active ||
                                   (endpoint->output_write - endpoint->output_read >= OUTPUT_CAPACITY);
            spinlock_release(&tty_lock);
            if (still_full) break;
        }
    }
    if (length == 0) {
        spinlock_acquire(&tty_lock);
        TtyEndpoint *endpoint = get_endpoint_locked(id);
        const int ok = endpoint && endpoint->active;
        spinlock_release(&tty_lock);
        return ok ? 0 : ERR_BAD_FD;
    }
    return copied ? (long)copied : ERR_IO;
}

long tty_raw_owner(TtyId id) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    const long owner = endpoint && endpoint->active ? endpoint->raw_owner : ERR_BAD_FD;
    spinlock_release(&tty_lock);
    return owner;
}

long tty_set_raw_owner(TtyId id, long tid, int enabled) {
    tty_init();
    if (tid <= 0 || (enabled != 0 && enabled != 1)) return ERR_BAD_FD;
    KernelEventSource *notify_event = 0;
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    if (!endpoint || !endpoint->active) {
        spinlock_release(&tty_lock);
        return ERR_BAD_FD;
    }
    if (endpoint->raw_owner != 0 && endpoint->raw_owner != tid) {
        spinlock_release(&tty_lock);
        return ERR_BUSY;
    }
    const long next_owner = enabled ? tid : 0;
    if (endpoint->raw_owner != next_owner) {
        endpoint->raw_owner = next_owner;
        notify_event = &endpoint->input_event;
    }
    spinlock_release(&tty_lock);
    if (notify_event) event_source_notify(notify_event, 0);
    return 0;
}

void tty_release_raw_owner(long tid) {
    tty_init();
    KernelEventSource *notify_list[TTY_ENDPOINT_LIMIT];
    unsigned count = 0;
    spinlock_acquire(&tty_lock);
    for (unsigned i = 0; i < TTY_ENDPOINT_LIMIT; ++i) {
        if (endpoints[i].used && endpoints[i].raw_owner == tid) {
            endpoints[i].raw_owner = 0;
            notify_list[count++] = &endpoints[i].input_event;
        }
    }
    spinlock_release(&tty_lock);
    for (unsigned i = 0; i < count; ++i) event_source_notify(notify_list[i], 0);
}

int tty_filter_crlf(TtyId id, int character, int raw) {
    tty_init();
    spinlock_acquire(&tty_lock);
    TtyEndpoint *endpoint = get_endpoint_locked(id);
    int skip;
    if (!endpoint || !endpoint->active) {
        skip = -1;
    } else if (character == '\n' && endpoint->skip_lf) {
        endpoint->skip_lf = 0;
        skip = 1;
    } else {
        endpoint->skip_lf = !raw && character == '\r';
        skip = 0;
    }
    spinlock_release(&tty_lock);
    return skip;
}
