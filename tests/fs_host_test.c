/* Exercise the real WUFS paths on a blank, memory-backed disk at boot. */
#include "kernel/fs/fs.h"
#include "kernel/io/io.h"
#include "kernel/io/console.h"
#include "kernel/mm/page.h"
#include "drivers/uart/uart.h"
#include "drivers/virtio/block.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t disk[4096][512];
static uint8_t journal[144 * PAGE_SIZE];
static Process unused;

uint32_t block_sector_count(void) { return sizeof(disk) / sizeof(disk[0]); }
int block_read(uint32_t sector, void *data) {
    assert(sector < block_sector_count());
    memcpy(data, disk[sector], sizeof(disk[0]));
    return 0;
}
int block_write(uint32_t sector, const void *data) {
    assert(sector < block_sector_count());
    memcpy(disk[sector], data, sizeof(disk[0]));
    return 0;
}
int block_flush_supported(void) { return 1; }
int block_flush(void) { return 0; }
uintptr_t page_alloc_contiguous(size_t pages) {
    assert(pages <= sizeof(journal) / PAGE_SIZE);
    return (uintptr_t)journal;
}
int vm_unmap_kernel_guard(uintptr_t address) { (void)address; abort(); }
Process *process_slot(int slot) { (void)slot; return &unused; }
int io_inode_is_open(uint32_t inode) { (void)inode; return 0; }
int thread_wait_allowed(void) { return 0; }
long thread_wait_event(KernelEventSource *source, uint32_t generation, uint64_t sequence,
                       uint64_t deadline, long result) {
    (void)source; (void)generation; (void)sequence; (void)deadline; (void)result;
    abort();
}
void thread_event_notify(KernelEventSource *source, uint32_t generation, long result) {
    (void)source; (void)generation; (void)result;
}
void console_puts(const char *s) { fputs(s, stdout); }
void console_putc(char c) { putchar(c); }
void console_number(long n) { printf("%ld", n); }
void uart_putc_raw(char c) { putchar(c); }
_Noreturn void kernel_idle(void) { abort(); }

int main(void) {
    assert(fs_init() == 0);
    assert(fs_mkdir("/test") >= 0);
    assert(fs_mkdir("/test/sub") >= 0);
    assert(fs_touch("/test/sub/file") >= 0);
    char data[700], out[700];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (char)i;
    assert(fs_write("/test/a", data, sizeof(data)) == sizeof(data));
    assert(fs_touch("/test/b") >= 0);
    assert(fs_touch("/test/c") >= 0);
    assert(fs_remove_tree("/test/sub") == 0);
    assert(fs_is_directory("/test/sub") < 0);
    assert(fs_size("/test/a") == sizeof(data));
    assert(fs_size("/test/b") == 0 && fs_size("/test/c") == 0);
    uint32_t ino, type;
    assert(fs_open_inode("/test/a", 0, &ino, &type) == 0);
    assert(fs_inode_size(ino) == sizeof(data));
    assert(fs_read("/test/a", 500, out, sizeof(out)) == 200);
    assert(memcmp(out, data + 500, 200) == 0);
    assert(fs_read_inode(ino, 0, out, sizeof(out)) == sizeof(out));
    assert(memcmp(out, data, sizeof(out)) == 0);
    assert(fs_remove("/test/b") == 0 && fs_size("/test/a") == sizeof(data));
    assert(fs_size("/test/c") == 0 && fs_remove_tree("/test") == 0);
    puts("PASS: WUFS sibling preservation, cross-sector reads by path and inode, cleanup");
}
