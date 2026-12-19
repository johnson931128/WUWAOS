#include "drivers/virtio/block.h"
#include "kernel/io/console.h"
#include "kernel/proc/gate.h"
#include "kernel/proc/process.h"
#include "kernel/proc/spinlock.h"
#include "kernel/io/diagnostic.h"
#include "syscall_numbers.h"
#include "arch/riscv/clock.h"
#include "drivers/virtio/mmio.h"
#include "arch/riscv/irq.h"
#include <stddef.h>

#define FEATURE_FLUSH 9U
#define QUEUE_SIZE 8U
#define BLOCK_RESET_TIMEOUT_MS 100UL


typedef struct {
    uint16_t flags;
    volatile uint16_t index;
    uint16_t ring[QUEUE_SIZE];
    uint16_t used_event;
} VirtqAvailable;


typedef struct {
    uint16_t flags;
    volatile uint16_t index;
    VirtqUsedElement ring[QUEUE_SIZE];
    uint16_t available_event;
} VirtqUsed;

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} BlockRequest;

typedef enum {
    BLOCK_REQUEST_IDLE,
    BLOCK_REQUEST_IN_FLIGHT,
    BLOCK_REQUEST_RESETTING,
    BLOCK_REQUEST_DONE
} BlockRequestState;

typedef enum {
    BLOCK_OP_READ,
    BLOCK_OP_WRITE,
    BLOCK_OP_FLUSH
} BlockOperation;

typedef struct {
    volatile uint32_t *registers;
    volatile uint16_t consumed;
    uint16_t length;
    uint64_t capacity;
    uint64_t submitted, completed, io_errors, protocol_errors;
    uint32_t irq_events;
    int flush_supported;
    VirtqDescriptor descriptor[QUEUE_SIZE] __attribute__((aligned(16)));
    VirtqAvailable avail_ring __attribute__((aligned(2)));
    VirtqUsed used_ring __attribute__((aligned(4)));
    BlockRequest header __attribute__((aligned(16)));
    volatile uint8_t status;
    uint8_t bounce[512] __attribute__((aligned(16)));
    SpinLock lock;
    KernelGate gate;
    KernelEventSource completion;
    volatile BlockRequestState request_state;
    BlockOperation operation;
    uint32_t request_sector;
    uint64_t deadline;
    uint64_t reset_deadline;
    long request_result;
    long reset_result;
    unsigned offline : 1;
    unsigned diagnostic_pending : 1;
    unsigned diagnostic_uncertain : 1;
} BlockDevice;

static BlockDevice devices[2];
static BlockDevice *filesystem, *swap_disk;
static uintptr_t bases[2];
static unsigned int device_count;

static int init_device(BlockDevice *target, uintptr_t base) {
    volatile uint32_t *device = (volatile uint32_t *)base;
    spinlock_init(&target->lock, "virtio_blk");
    target->registers = device;
    if (kernel_gate_init(&target->gate) < 0 ||
        event_source_init(&target->completion, 1) < 0) {
        target->registers = 0;
        return -1;
    }
    if (!virtio_matches(device, VIRTIO_BLK)) {
        console_puts("[block] FDT device is not modern virtio-blk\n");
        target->registers = 0;
        return -1;
    }

    device[VIRTIO_STATUS / 4] = 0;
    device[VIRTIO_STATUS / 4] = DEVICE_ACKNOWLEDGE;
    device[VIRTIO_STATUS / 4] |= DEVICE_DRIVER;
    device[VIRTIO_DEVICE_FEATURES_SEL / 4] = 1;
    const uint32_t high_features = device[VIRTIO_DEVICE_FEATURES / 4];
    if ((high_features & 1U) == 0) {
        console_puts("[block] Device lacks VERSION_1 feature\n");
        target->registers = 0;
        return -1;
    }
    device[VIRTIO_DRIVER_FEATURES_SEL / 4] = 0;
    device[VIRTIO_DEVICE_FEATURES_SEL / 4] = 0;
    const uint32_t low_features = device[VIRTIO_DEVICE_FEATURES / 4];
    target->flush_supported = (low_features & (1U << FEATURE_FLUSH)) != 0;
    device[VIRTIO_DRIVER_FEATURES / 4] = target->flush_supported ? (1U << FEATURE_FLUSH) : 0;
    device[VIRTIO_DRIVER_FEATURES_SEL / 4] = 1;
    device[VIRTIO_DRIVER_FEATURES / 4] = 1U << FEATURE_VERSION_1;
    device[VIRTIO_STATUS / 4] |= DEVICE_FEATURES_OK;
    if ((device[VIRTIO_STATUS / 4] & DEVICE_FEATURES_OK) == 0) {
        console_puts("[block] Feature negotiation rejected\n");
        target->registers = 0;
        return -1;
    }

    device[VIRTIO_QUEUE_SEL / 4] = 0;
    const uint32_t maximum = device[VIRTIO_QUEUE_NUM_MAX / 4];
    if (maximum < 3) {
        console_puts("[block] Queue too small\n");
        target->registers = 0;
        return -1;
    }
    target->length = maximum < QUEUE_SIZE ? (uint16_t)maximum : QUEUE_SIZE;
    target->consumed = 0;
    target->avail_ring.index = 0;
    target->used_ring.index = 0;
    device[VIRTIO_QUEUE_NUM / 4] = target->length;
    virtio_write_address(device, VIRTIO_QUEUE_DESC_LOW, (uintptr_t)target->descriptor);
    virtio_write_address(device, VIRTIO_QUEUE_AVAIL_LOW, (uintptr_t)&target->avail_ring);
    virtio_write_address(device, VIRTIO_QUEUE_USED_LOW, (uintptr_t)&target->used_ring);
    device[VIRTIO_QUEUE_READY / 4] = 1;
    device[VIRTIO_STATUS / 4] |= DEVICE_DRIVER_OK;

    /* Read capacity from the little-endian configuration space. */
    volatile uint32_t *config = (volatile uint32_t *)((uintptr_t)device + VIRTIO_CONFIG);
    uint32_t generation_before, generation_after, low, high;
    do {
        generation_before = device[0xfc / 4];
        low = config[0];
        high = config[1];
        generation_after = device[0xfc / 4];
    } while (generation_before != generation_after);
    target->capacity = ((uint64_t)high << 32) | low;
    console_puts("[block] VirtIO block ready, sectors=");
    console_number((long)target->capacity);
    console_putc('\n');
    return target->capacity == 0 ? -1 : 0;
}

static _Noreturn void reset_fail_stop(BlockDevice *target) {
    kernel_diagnostic("block", "reset-unconfirmed", ERR_IO, 1,
                      (uintptr_t)target->request_sector);
    /* Reset was not acknowledged, so the device may still own every queue buffer. */
    __asm__ volatile("csrci sstatus, 2\ncsrw sie, zero" : : : "memory");
    kernel_idle();
}

static void begin_reset(BlockDevice *target, long result) {
    if (target->request_state != BLOCK_REQUEST_IN_FLIGHT) return;
    target->reset_result = result;
    target->reset_deadline = clock_ticks() + clock_ms_ticks(BLOCK_RESET_TIMEOUT_MS);
    target->request_state = BLOCK_REQUEST_RESETTING;
    /* Do not clear queue memory or return while reset ownership is uncertain. */
    __asm__ volatile("fence rw, rw" : : : "memory");
    target->registers[VIRTIO_STATUS / 4] = 0;
    __asm__ volatile("fence o, rw" : : : "memory");
}

static void poll_reset_locked(BlockDevice *target, int *notify_out, long *notify_result_out,
                              int *fail_stop_out) {
    if (target->registers[VIRTIO_STATUS / 4] == 0U) {
        __asm__ volatile("fence iorw, iorw" : : : "memory");
        target->offline = 1;
        target->request_result = target->reset_result;
        target->diagnostic_pending = 1;
        target->diagnostic_uncertain = target->operation != BLOCK_OP_READ;
        target->request_state = BLOCK_REQUEST_DONE;
        *notify_out = 1;
        *notify_result_out = target->request_result;
        return;
    }
    if ((int64_t)(clock_ticks() - target->reset_deadline) >= 0) {
        *fail_stop_out = 1;
    }
}

static void poll_device_locked(BlockDevice *target, int *notify_out, long *notify_result_out,
                               int *fail_stop_out) {
    if (target == 0) return;
    if (target->request_state == BLOCK_REQUEST_RESETTING) {
        poll_reset_locked(target, notify_out, notify_result_out, fail_stop_out);
        return;
    }
    if (target->request_state != BLOCK_REQUEST_IN_FLIGHT) return;
    const uint16_t used_index = target->used_ring.index;
    if (used_index != target->consumed) {
        __asm__ volatile("fence r, rw" : : : "memory");
        const uint16_t delta = (uint16_t)(used_index - target->consumed);
        if (delta != 1U) {
            ++target->protocol_errors;
            begin_reset(target, ERR_IO);
            return;
        }
        const VirtqUsedElement *element = &target->used_ring.ring[target->consumed % target->length];
        if (element->id != 0U) {
            ++target->protocol_errors;
            begin_reset(target, ERR_IO);
            return;
        }
        const uint8_t status = target->status;
        if (status > 2U || element->length == 0U || element->length > 513U ||
            (target->operation != BLOCK_OP_READ && element->length != 1U) ||
            (target->operation == BLOCK_OP_READ && status == 0U && element->length != 513U)) {
            ++target->protocol_errors;
            begin_reset(target, ERR_IO);
            return;
        }
        ++target->completed;
        if (status != 0U) ++target->io_errors;
        ++target->consumed;
        target->request_result = status == 0U ? 0 : ERR_IO;
        if (target->request_result < 0) {
            target->diagnostic_pending = 1;
            target->diagnostic_uncertain = target->operation != BLOCK_OP_READ;
        }
        target->request_state = BLOCK_REQUEST_DONE;
        *notify_out = 1;
        *notify_result_out = target->request_result;
        return;
    }
    if ((int64_t)(clock_ticks() - target->deadline) >= 0 &&
        target->used_ring.index == target->consumed) {
        begin_reset(target, ERR_TIMED_OUT);
    }
}

static void poll_device(BlockDevice *target) {
    if (target == 0 || target->registers == 0) return;
    int notify = 0, fail_stop = 0;
    long notify_result = 0;
    spinlock_acquire(&target->lock);
    poll_device_locked(target, &notify, &notify_result, &fail_stop);
    spinlock_release(&target->lock);
    if (fail_stop) reset_fail_stop(target);
    if (notify) event_source_notify(&target->completion, notify_result);
}

/* ACK before PLIC complete; share validation with polling, without sleeping,
 * printing, releasing DMA buffers or switching away from the interrupted task. */
static int service_block_irq(void *context) {
    BlockDevice *target = context;
    int notify = 0, fail_stop = 0;
    long notify_result = 0;
    spinlock_acquire(&target->lock);
    const uint32_t events = target->registers[VIRTIO_INTERRUPT_STATUS / 4] & 3U;
    if (!events) {
        spinlock_release(&target->lock);
        return 0;
    }
    target->irq_events |= events;
    __asm__ volatile("fence iorw, iorw" : : : "memory");
    target->registers[VIRTIO_INTERRUPT_ACK / 4] = events;
    __asm__ volatile("fence iorw, iorw" : : : "memory");
    poll_device_locked(target, &notify, &notify_result, &fail_stop);
    spinlock_release(&target->lock);
    if (fail_stop) reset_fail_stop(target);
    if (notify) event_source_notify(&target->completion, notify_result);
    return 1;
}

void block_register_irqs(void) {
    for (unsigned int i = 0; i < device_count; ++i) {
        BlockDevice *target = &devices[i];
        if (target != filesystem && target != swap_disk) continue;
        const char *name = target == filesystem ? "WUFS" : "swap";
        if (irq_register_mmio((uintptr_t)target->registers, service_block_irq, target, name) < 0) {
            console_puts("[irq] No supported route for "); console_puts(name);
            console_puts(" disk; retaining polling\n");
        }
    }
}

void block_print_stats(void) {
    static const char *states[] = { "idle", "inflight", "resetting", "done" };
    for (unsigned int i = 0; i < device_count; ++i) {
        BlockDevice *target = &devices[i];
        if (target != filesystem && target != swap_disk) continue;
        spinlock_acquire(&target->lock);
        const BlockRequestState st = target->request_state;
        const uint64_t sub = target->submitted, comp = target->completed;
        const uint64_t ioe = target->io_errors, pe = target->protocol_errors;
        const unsigned off = target->offline;
        spinlock_release(&target->lock);
        console_puts("Block "); console_puts(target == filesystem ? "WUFS" : "swap");
        console_puts(" state="); console_puts(states[st]);
        console_puts(" submitted="); console_number((long)sub);
        console_puts(" completed="); console_number((long)comp);
        console_puts(" io_errors="); console_number((long)ioe);
        console_puts(" protocol_errors="); console_number((long)pe);
        console_puts(" offline="); console_number((long)off); console_putc('\n');
    }
}

void block_poll(void) {
    for (unsigned int i = 0; i < device_count; ++i) poll_device(&devices[i]);
}

int block_poll_pending(void) {
    for (unsigned int i = 0; i < device_count; ++i) {
        if (devices[i].registers == 0) continue;
        spinlock_acquire(&devices[i].lock);
        const int pending = devices[i].request_state == BLOCK_REQUEST_IN_FLIGHT ||
                            devices[i].request_state == BLOCK_REQUEST_RESETTING;
        spinlock_release(&devices[i].lock);
        if (pending) return 1;
    }
    return 0;
}

static int submit_request(BlockDevice *target, uint32_t sector, const void *buffer,
                          BlockOperation operation) {
    if (target == 0 || target->registers == 0 || target->offline ||
        (operation != BLOCK_OP_FLUSH && (buffer == 0 || sector >= target->capacity)) ||
        (operation == BLOCK_OP_FLUSH && !target->flush_supported)) return ERR_IO;
    const int maintenance = process_runtime_started() && !thread_current_or_null() && !irq_in_handler();
    if (process_runtime_started() && !thread_wait_allowed() && !maintenance) return ERR_BUSY;

    const int gate_result = maintenance ? kernel_gate_try_enter(&target->gate) : kernel_gate_enter(&target->gate);
    if (gate_result < 0) return gate_result;
    const int defer_result = thread_cancel_defer_enter();
    if (defer_result < 0) {
        (void)kernel_gate_leave(&target->gate);
        return defer_result;
    }

    uint32_t generation;
    uint64_t sequence;
    if (event_source_snapshot(&target->completion, &generation, &sequence) < 0) {
        (void)kernel_gate_leave(&target->gate);
        (void)thread_cancel_defer_leave();
        return ERR_IO;
    }
    /* Request storage and the data DMA target remain owned until collect. */
    spinlock_acquire(&target->lock);
    if (target->request_state != BLOCK_REQUEST_IDLE || target->offline) {
        const int err = target->offline ? ERR_IO : ERR_BUSY;
        spinlock_release(&target->lock);
        (void)kernel_gate_leave(&target->gate);
        (void)thread_cancel_defer_leave();
        return err;
    }
    if (operation == BLOCK_OP_WRITE) {
        const uint8_t *source = buffer;
        for (unsigned int i = 0; i < sizeof(target->bounce); ++i) target->bounce[i] = source[i];
    }
    target->operation = operation;
    target->request_sector = sector;
    target->request_result = ERR_IO;
    target->header.type = operation == BLOCK_OP_READ ? 0U :
                          operation == BLOCK_OP_WRITE ? 1U : 4U;
    target->header.reserved = 0;
    target->header.sector = sector;
    target->status = 0xffU;
    target->descriptor[0] = (VirtqDescriptor){ (uintptr_t)&target->header, sizeof(target->header), 1U, 1U };
    const int has_data = operation != BLOCK_OP_FLUSH;
    if (has_data) {
        target->descriptor[1] = (VirtqDescriptor){ (uintptr_t)target->bounce, 512U,
            (uint16_t)(1U | (operation == BLOCK_OP_READ ? 2U : 0U)), 2U };
        target->descriptor[2] = (VirtqDescriptor){ (uintptr_t)&target->status, 1U, 2U, 0U };
    } else {
        target->descriptor[1] = (VirtqDescriptor){ (uintptr_t)&target->status, 1U, 2U, 0U };
    }
    const uint16_t index = target->avail_ring.index;
    target->avail_ring.ring[index % target->length] = 0;
    target->deadline = clock_ticks() + clock_ms_ticks(BLOCK_IO_TIMEOUT_MS);
    target->request_state = BLOCK_REQUEST_IN_FLIGHT;
    ++target->submitted;
    __asm__ volatile("fence rw, w" : : : "memory");
    target->avail_ring.index = (uint16_t)(index + 1U);
    __asm__ volatile("fence w, o" : : : "memory");
    target->registers[VIRTIO_QUEUE_NOTIFY / 4] = 0;
    spinlock_release(&target->lock);

    for (;;) {
        spinlock_acquire(&target->lock);
        const int done = target->request_state == BLOCK_REQUEST_DONE;
        spinlock_release(&target->lock);
        if (done) break;
        if (!process_runtime_started() || maintenance) {
            poll_device(target);
            continue;
        }
        (void)thread_wait_event(&target->completion, generation, sequence, 0, ERR_TIMED_OUT);
        (void)event_source_snapshot(&target->completion, &generation, &sequence);
    }

    const int result = (int)target->request_result;
    if (target->diagnostic_pending) {
        const char *operation_name = target->operation == BLOCK_OP_READ ? "read" :
                                     target->operation == BLOCK_OP_WRITE ? "write" : "flush";
        kernel_diagnostic("block", operation_name, result,
                          target->diagnostic_uncertain,
                          (uintptr_t)target->request_sector);
        target->diagnostic_pending = 0;
        target->diagnostic_uncertain = 0;
    }
    if (result == 0 && operation == BLOCK_OP_READ) {
        uint8_t *destination = (uint8_t *)buffer;
        for (unsigned int i = 0; i < sizeof(target->bounce); ++i) destination[i] = target->bounce[i];
    }
    spinlock_acquire(&target->lock);
    target->request_state = BLOCK_REQUEST_IDLE;
    spinlock_release(&target->lock);
    (void)kernel_gate_leave(&target->gate);
    (void)thread_cancel_defer_leave();
    return result;
}

static int transfer(BlockDevice *target, uint32_t sector, void *buffer, int write) {
    return submit_request(target, sector, buffer, write ? BLOCK_OP_WRITE : BLOCK_OP_READ);
}

static int has_magic(const uint8_t *header, const char *magic) {
    for (unsigned int i = 0; i < 8; ++i) if (header[i] != (uint8_t)magic[i]) return 0;
    return 1;
}

int block_init_from_fdt(const Fdt *tree) {
    unsigned int cursor = 0;
    while (device_count < sizeof(bases) / sizeof(bases[0])) {
        const uintptr_t base = virtio_next_mmio(tree, &cursor, VIRTIO_BLK, sizeof(uint64_t));
        if (!base) break;
        bases[device_count++] = base;
    }
    if (!device_count) {
        console_puts("[block] No modern VirtIO block device in FDT\n");
        return -1;
    }
    BlockDevice *unmarked = 0;
    unsigned int unknown_count = 0;
    for (unsigned int i = 0; i < device_count; ++i) {
        BlockDevice *target = &devices[i];
        if (init_device(target, bases[i]) < 0) continue;
        uint8_t header[512];
        if (transfer(target, 0, header, 0) < 0) continue;
        if (has_magic(header, "WUSWAP01")) {
            if (swap_disk != 0) {
                console_puts("[block] Duplicate swap disks; refusing boot\n");
                kernel_idle();
            }
            swap_disk = target;
        } else if (has_magic(header, "WUFS0001") || has_magic(header, "WUFS0002") || has_magic(header, "WUFS0003")) {
            if (filesystem != 0) {
                console_puts("[block] Duplicate WUFS disks; refusing boot\n");
                kernel_idle();
            }
            filesystem = target;
        } else {
            unmarked = target;
            ++unknown_count;
        }
    }
    if (filesystem == 0 && unknown_count == 1) filesystem = unmarked;
    console_puts("[block] WUFS disk="); console_number(filesystem != 0);
    console_puts(" swap disk="); console_number(swap_disk != 0); console_putc('\n');
    return filesystem != 0 ? 0 : -1;
}

unsigned int block_mmio_count(void) { return device_count; }
uintptr_t block_mmio_base(unsigned int index) { return index < device_count ? bases[index] : 0; }
int block_read(uint32_t sector, void *buffer) {
    return transfer(filesystem, sector, buffer, 0);
}
int block_write(uint32_t sector, const void *buffer) {
    return transfer(filesystem, sector, (void *)buffer, 1);
}
static int flush_device(BlockDevice *target) {
    return submit_request(target, 0, 0, BLOCK_OP_FLUSH);
}
int block_flush(void) { return flush_device(filesystem); }
int block_flush_supported(void) {
    return filesystem != 0 && filesystem->flush_supported;
}
uint32_t block_sector_count(void) {
    return filesystem == 0 ? 0 : filesystem->capacity > UINT32_MAX ? UINT32_MAX : (uint32_t)filesystem->capacity;
}
int block_swap_read(uint32_t sector, void *buffer) {
    return transfer(swap_disk, sector, buffer, 0);
}
int block_swap_write(uint32_t sector, const void *buffer) {
    return transfer(swap_disk, sector, (void *)buffer, 1);
}
uint32_t block_swap_sector_count(void) {
    return swap_disk == 0 ? 0 : swap_disk->capacity > UINT32_MAX ? UINT32_MAX : (uint32_t)swap_disk->capacity;
}
