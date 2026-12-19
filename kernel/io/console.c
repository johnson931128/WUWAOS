#include "kernel/io/console.h"
#include "kernel/io/tty.h"
#include "kernel/proc/process.h"
#include "kernel/proc/spinlock.h"
#include "drivers/uart/uart.h"

static SpinLock uart_tx_lock = SPINLOCK_INIT("uart_tx");
static SpinLock uart_rx_lock = SPINLOCK_INIT("uart_rx");

static void uart_write_char_locked(char character) {
    if (character == '\n') {
        uart_putc_raw('\r');
    }
    uart_putc_raw(character);
}

void console_set_route_tty(TtyId id, long owner_pid) {
    Thread *thread = thread_current_or_null();
    if (!thread || (owner_pid != 0 && thread->process->pid != owner_pid)) return;
    thread->console_route_tty = id;
}

void console_putc(char character) {
    Thread *thread = hart_spinlock_depth() == 0 ? thread_current_or_null() : 0;
    if (thread && thread->console_route_tty != TTY_ID_INVALID) {
        const unsigned char byte = (unsigned char)character;
        (void)tty_output_write(thread->console_route_tty, &byte, 1);
        return;
    }
    if (spinlock_held(&uart_tx_lock)) {
        uart_write_char_locked(character);
        return;
    }
    spinlock_acquire(&uart_tx_lock);
    uart_write_char_locked(character);
    spinlock_release(&uart_tx_lock);
}

void console_puts(const char *text) {
    Thread *thread = hart_spinlock_depth() == 0 ? thread_current_or_null() : 0;
    if (thread && thread->console_route_tty != TTY_ID_INVALID) {
        while (*text != '\0') {
            console_putc(*text++);
        }
        return;
    }
    if (spinlock_held(&uart_tx_lock)) {
        while (*text != '\0') {
            uart_write_char_locked(*text++);
        }
        return;
    }
    spinlock_acquire(&uart_tx_lock);
    while (*text != '\0') {
        uart_write_char_locked(*text++);
    }
    spinlock_release(&uart_tx_lock);
}

void console_write_uart_bytes(const unsigned char *bytes, size_t length) {
    if (!bytes || length == 0) return;
    if (spinlock_held(&uart_tx_lock)) {
        for (size_t i = 0; i < length; ++i) uart_write_char_locked((char)bytes[i]);
        return;
    }
    spinlock_acquire(&uart_tx_lock);
    for (size_t i = 0; i < length; ++i) uart_write_char_locked((char)bytes[i]);
    spinlock_release(&uart_tx_lock);
}

void console_hex(unsigned long value) {
    static const char digits[] = "0123456789abcdef";
    console_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        console_putc(digits[(value >> shift) & 15]);
    }
}

void console_number(long value) {
    char digits[20];
    unsigned long number = (unsigned long)value;
    if (value < 0) {
        console_putc('-');
        number = 0UL - number;
    }
    int length = 0;
    do {
        digits[length++] = (char)('0' + number % 10);
        number /= 10;
    } while (number != 0);
    while (length > 0) {
        console_putc(digits[--length]);
    }
}

int console_getc(void) {
    spinlock_acquire(&uart_rx_lock);
    const int ch = uart_getc_raw();
    spinlock_release(&uart_rx_lock);
    return ch;
}

_Noreturn void kernel_idle(void) {
    for (;;) {
        __asm__ volatile("wfi");
    }
}
