/* Build a small DTB with host memory standing in for MMIO pages. */
#include "drivers/virtio/mmio.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t blob[2048];
static size_t at;
static const char names[] = "#size-cells\0compatible\0reg";
enum { SIZE_CELLS = 0, COMPATIBLE = 12, REG = 23 };

static void put32(uint32_t word) {
    assert(at + 4 <= sizeof(blob));
    for (int shift = 24; shift >= 0; shift -= 8) blob[at++] = (uint8_t)(word >> shift);
}

static void prop(uint32_t name, uint32_t size) {
    put32(3); put32(size); put32(name);
}

static void device(const uint32_t *regs, uint32_t size, const char *compatible, size_t length) {
    const uint64_t address = (uintptr_t)regs;
    put32(1); put32(0x64657600); /* BEGIN_NODE "dev" */
    prop(COMPATIBLE, length);
    assert(at + length <= sizeof(blob));
    memcpy(blob + at, compatible, length);
    at = (at + length + 3) & ~(size_t)3;
    prop(REG, 16);
    put32(address >> 32); put32((uint32_t)address);
    put32(0); put32(size);
    put32(2);
}

int main(void) {
    uint32_t first[1024] = { 0x74726976, 2, VIRTIO_BLK };
    uint32_t second[1024] = { 0x74726976, 2, VIRTIO_BLK };
    uint32_t legacy[1024] = { 0x74726976, 1, VIRTIO_BLK };
    uint32_t gpu[1024] = { 0x74726976, 2, VIRTIO_GPU };
    uint32_t input[1024] = { 0x74726976, 2, VIRTIO_INPUT };
    const char list[] = "vendor,device\0virtio,mmio";
    at = 56; /* Header and empty reservation map. */
    put32(1); put32(0);
    prop(SIZE_CELLS, 4); put32(2);
    device(first, 0x100, list, sizeof(list)); /* No capacity registers. */
    device(second, 4096, list, sizeof(list) - 1); /* Unterminated string list. */
    device(legacy, 4096, list, sizeof(list));
    device(first, 4096, list, sizeof(list));
    device(input, 4096, list, sizeof(list));
    device(gpu, 4096, list, sizeof(list));
    device(second, 4096, list, sizeof(list));
    put32(2); put32(9);
    const uint32_t strings = at;
    memcpy(blob + at, names, sizeof(names));
    at = 0;
    put32(0xd00dfeed); put32(strings + sizeof(names)); put32(56); put32(strings);
    put32(40); put32(17); put32(16); put32(0); put32(sizeof(names)); put32(strings - 56);

    Fdt tree;
    assert(fdt_open(&tree, blob) == 0);
    unsigned int cursor = 0;
    assert(!virtio_next_mmio(NULL, &cursor, VIRTIO_BLK, 8));
    assert(virtio_next_mmio(&tree, &cursor, VIRTIO_BLK, 8) == (uintptr_t)first);
    assert(virtio_next_mmio(&tree, &cursor, VIRTIO_BLK, 8) == (uintptr_t)second);
    assert(!virtio_next_mmio(&tree, &cursor, VIRTIO_BLK, 8));
    cursor = 0;
    assert(virtio_next_mmio(&tree, &cursor, VIRTIO_GPU, 0) == (uintptr_t)gpu);
    cursor = 0;
    assert(virtio_next_mmio(&tree, &cursor, VIRTIO_INPUT, 136) == (uintptr_t)input);
    virtio_write_address(first, VIRTIO_QUEUE_DESC_LOW, 0xabcdef0112345678UL);
    assert(first[VIRTIO_QUEUE_DESC_LOW / 4] == 0x12345678);
    assert(first[VIRTIO_QUEUE_DESC_LOW / 4 + 1] == 0xabcdef01);
    blob[0] = 0;
    assert(fdt_open(&tree, blob) < 0);
    puts("PASS: FDT validation, VirtIO discovery order, register bounds and queue address");
}
