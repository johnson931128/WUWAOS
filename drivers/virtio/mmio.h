#ifndef WUWAOS_VIRTIO_MMIO_H
#define WUWAOS_VIRTIO_MMIO_H

#include "arch/riscv/fdt.h"

/* Modern VirtIO MMIO transport. Queue sizes and feature negotiation are
   device-specific. Register offsets are in bytes. */
#define VIRTIO_MAGIC 0x000U
#define VIRTIO_VERSION 0x004U
#define VIRTIO_DEVICE_ID 0x008U
#define VIRTIO_DEVICE_FEATURES 0x010U
#define VIRTIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_DRIVER_FEATURES 0x020U
#define VIRTIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_QUEUE_SEL 0x030U
#define VIRTIO_QUEUE_NUM_MAX 0x034U
#define VIRTIO_QUEUE_NUM 0x038U
#define VIRTIO_QUEUE_READY 0x044U
#define VIRTIO_QUEUE_NOTIFY 0x050U
#define VIRTIO_INTERRUPT_STATUS 0x060U
#define VIRTIO_INTERRUPT_ACK 0x064U
#define VIRTIO_STATUS 0x070U
#define VIRTIO_QUEUE_DESC_LOW 0x080U
#define VIRTIO_QUEUE_AVAIL_LOW 0x090U
#define VIRTIO_QUEUE_USED_LOW 0x0a0U
#define VIRTIO_CONFIG 0x100U

#define DEVICE_ACKNOWLEDGE 1U
#define DEVICE_DRIVER 2U
#define DEVICE_DRIVER_OK 4U
#define DEVICE_FEATURES_OK 8U
#define FEATURE_VERSION_1 0U

enum { VIRTIO_BLK = 2, VIRTIO_GPU = 16, VIRTIO_INPUT = 18 };

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
} VirtqDescriptor;

typedef struct { uint32_t id, length; } VirtqUsedElement;

_Static_assert(sizeof(VirtqDescriptor) == 16, "VirtIO descriptor size");
_Static_assert(sizeof(VirtqUsedElement) == 8, "VirtIO used element size");

static inline int virtio_matches(volatile uint32_t *regs, uint32_t id) {
    return regs && regs[VIRTIO_MAGIC / 4] == 0x74726976U &&
           regs[VIRTIO_VERSION / 4] == 2U && regs[VIRTIO_DEVICE_ID / 4] == id;
}

static inline void virtio_write_address(volatile uint32_t *regs, uint32_t offset, uintptr_t address) {
    regs[offset / 4] = (uint32_t)address;
    regs[offset / 4 + 1] = (uint32_t)(address >> 32);
}

/* Start *cursor at zero. Returns the next matching base or zero at the end. */
uintptr_t virtio_next_mmio(const Fdt *tree, unsigned int *cursor, uint32_t id, size_t config_bytes);

#endif
