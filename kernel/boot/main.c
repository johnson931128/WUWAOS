#include "kernel/io/console.h"
#include "kernel/proc/process.h"
#include "arch/riscv/trap.h"
#include "arch/riscv/hart.h"
#include "arch/riscv/fdt.h"
#include "arch/riscv/irq.h"
#include "kernel/mm/vm.h"
#include "ui/boot/splash.h"
#include "drivers/virtio/block.h"
#include "kernel/fs/fs.h"
#include "arch/riscv/timer.h"
#include "drivers/virtio/gpu.h"
#include "ui/desktop/desktop.h"
#include "drivers/virtio/input.h"
#include "kernel/io/tty.h"
#include "kernel/proc/event_hooks.h"

typedef struct {
    int block_ready;
    int gpu_found;
    int input_found;
} BootDevices;

static BootDevices probe_boot_devices(unsigned long hart_id, const Fdt *tree) {
    BootDevices devices;
    (void)irq_probe(tree, hart_id);
    for (unsigned int i = 0; i < irq_mmio_count(); ++i) vm_map_mmio(irq_mmio_base(i));
    devices.block_ready = block_init_from_fdt(tree) == 0;
    for (unsigned int i = 0; i < block_mmio_count(); ++i) vm_map_mmio(block_mmio_base(i));
    devices.gpu_found = gpu_probe(tree) == 0;
    if (devices.gpu_found) vm_map_mmio(gpu_mmio_base());
    devices.input_found = input_probe(tree) == 0;
    if (devices.input_found) {
        for (unsigned int i = 0; i < input_device_count(); ++i) {
            if (input_mmio_base(i)) vm_map_mmio(input_mmio_base(i));
        }
    }
    return devices;
}

static int start_desktop(const BootDevices *devices) {
    const int display_ready = devices->gpu_found && gpu_init() == 0;
    input_set_pointer_bounds(GPU_WIDTH - 1U, GPU_HEIGHT - 1U);
    const int input_ready = devices->input_found && input_init() == 0;
    if (display_ready) desktop_draw();
    return display_ready && input_ready;
}

static void start_kernel_services(int block_ready) {
    tty_init();
    if (block_ready && fs_init() < 0) {
        console_puts("[fs] Disk present but WUFS could not be mounted\n");
    }
    block_register_irqs();
    tty_register_irq();
    irq_start();
    timer_init();
    process_init();
}

void kernel_main(unsigned long hart_id, const void *fdt) {
    trap_init();
    boot_splash();
    console_puts("WUWAOS booting...\n");
    console_puts("[trap] Direct entry installed\n");

    /* The validated view borrows the DTB. VM still needs the original physical address. */
    static Fdt parsed; /* Keep the node index off the small boot stack. */
    const Fdt *tree = fdt_open(&parsed, fdt) == 0 ? &parsed : 0;
    const BootDevices devices = probe_boot_devices(hart_id, tree);
    vm_init(fdt);
    const int desktop_interactive = start_desktop(&devices);
    start_kernel_services(devices.block_ready);
    if (desktop_interactive) {
        process_register_ui_events(desktop_poll, desktop_event_source_active);
        desktop_start_cursor();
    }
    kernel_lock_acquire();
    hart_start_others(tree);
    process_start();
}
