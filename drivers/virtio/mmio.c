#include "drivers/virtio/mmio.h"

uintptr_t virtio_next_mmio(const Fdt *tree, unsigned int *cursor, uint32_t id, size_t config_bytes) {
    while (tree && *cursor < tree->count) {
        const unsigned int node = (*cursor)++;
        uint64_t address, size;
        if (!fdt_compatible(tree, node, "virtio,mmio") ||
            fdt_reg(tree, node, &address, &size) < 0) continue;
        if (!address || (address & 3U) || size < VIRTIO_CONFIG ||
            size - VIRTIO_CONFIG < config_bytes || size - 1 > UINTPTR_MAX - address) continue;
        if (virtio_matches((volatile uint32_t *)(uintptr_t)address, id)) return (uintptr_t)address;
    }
    return 0;
}
