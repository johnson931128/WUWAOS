CC := clang
QEMU := qemu-system-riscv64
CLI_HARTS ?= 1
OBJCOPY := llvm-objcopy
TARGET := build/kernel.elf

KERNEL_SOURCES := \
	kernel/boot/main.c drivers/uart/uart.c kernel/io/console.c \
	arch/riscv/hart.c arch/riscv/trap.c arch/riscv/sbi.c arch/riscv/timer.c arch/riscv/fdt.c arch/riscv/irq.c \
	kernel/mm/page.c kernel/mm/swap.c kernel/mm/vm.c \
	kernel/proc/process.c kernel/proc/thread.c kernel/proc/event.c kernel/proc/gate.c kernel/proc/scheduler.c kernel/ipc/sync.c kernel/proc/workstate.c \
	kernel/syscall/syscall.c kernel/exec/elf.c kernel/io/io.c ui/boot/splash.c \
	drivers/virtio/mmio.c drivers/virtio/block.c drivers/virtio/gpu.c ui/desktop/desktop.c drivers/virtio/input.c \
	kernel/fs/fs.c kernel/fs/path.c kernel/lib/memory.c kernel/io/tty.c \
	ui/graphics/primitives.c ui/terminal/vt.c ui/terminal/renderer.c ui/terminal/session.c ui/input/keymap.c
KERNEL_ASM_SOURCES := arch/riscv/entry.S arch/riscv/trap.S arch/riscv/swtch.S kernel/exec/user_image.S
KERNEL_OBJECTS := $(patsubst %.S,build/obj/%.asm.o,$(KERNEL_ASM_SOURCES)) $(patsubst %.c,build/obj/%.o,$(KERNEL_SOURCES))
BOOT_OBJECTS := build/obj/bootloader/entry.asm.o build/obj/bootloader/boot.o build/obj/drivers/uart/uart.o

USER_COMMON_OBJECTS := build/obj/user/lib/entry.asm.o build/obj/user/lib/thread.asm.o \
	build/obj/user/lib/api.o build/obj/user/lib/print.o
USER_OBJECTS := $(USER_COMMON_OBJECTS) build/obj/user/shell/main.o build/obj/user/shell/sync_demo.o \
	build/obj/user/shell/shell.o build/obj/user/shell/shell_exec.o
APP_OBJECTS := $(USER_COMMON_OBJECTS) build/obj/user/apps/demo/main.o
FAN_OBJECTS := $(USER_COMMON_OBJECTS) build/obj/user/apps/fan/main.o
WORKSTATE_OBJECTS := $(USER_COMMON_OBJECTS) build/obj/user/apps/workstate/main.o build/obj/user/apps/workstate/workstate.o
USER_IMAGES := build/user build/app build/fan build/workstate

ARCH_FLAGS := --target=riscv64-unknown-elf -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany -msmall-data-limit=0 -mno-relax
CFLAGS := $(ARCH_FLAGS) -std=c11 -O2 -g -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -I. -Iinclude -MMD -MP
LDFLAGS := $(ARCH_FLAGS) -fuse-ld=lld -nostdlib -static -Wl,--build-id=none

.PHONY: all run run-disk run-gui run-gui-vnc run-gui-vnc-session disk-image clean
all: $(TARGET)

HOST_CC ?= clang
HOST_CFLAGS := -std=c11 -O0 -g -Wall -Wextra -Werror -I. -Iinclude
.PHONY: test-host test-kmutex test-thread-core test-virtio test-wufs
test-host: test-thread-core test-kmutex test-virtio test-wufs

# Optional POSIX host stress test. Keep Windows host tests independent of pthreads.
.PHONY: test-scheduler-stress
test-scheduler-stress: tests/scheduler_stress.c kernel/proc/scheduler.c | build
	$(HOST_CC) $(HOST_CFLAGS) -O2 -pthread $^ -o build/scheduler-stress
	./build/scheduler-stress

# The standalone mutex prototype is compiled only by its host test.
test-kmutex: tests/kmutex_test.c kernel/proc/kmutex.c | build
	$(HOST_CC) $(HOST_CFLAGS) -DWUWAOS_KMUTEX_TEST $^ -o build/kmutex-host-test.exe
	./build/kmutex-host-test.exe

test-thread-core: tests/thread_core_test.c kernel/proc/thread.c kernel/proc/scheduler.c kernel/proc/gate.c kernel/proc/event.c kernel/ipc/sync.c | build
	$(HOST_CC) $(HOST_CFLAGS) $^ -o build/thread-core-host-test.exe
	./build/thread-core-host-test.exe

test-virtio: tests/virtio_mmio_test.c drivers/virtio/mmio.c arch/riscv/fdt.c | build
	$(HOST_CC) $(HOST_CFLAGS) $^ -o build/virtio-host-test.exe
	./build/virtio-host-test.exe

test-wufs: tests/fs_host_test.c kernel/fs/fs.c kernel/proc/thread.c kernel/proc/gate.c kernel/proc/event.c | build
	$(HOST_CC) -Itests/host $(HOST_CFLAGS) $^ -o build/wufs-host-test.exe
	./build/wufs-host-test.exe

.PHONY: test-cow
test-cow:
	python3 -B tools/test_cow.py

build:
	mkdir -p $@

# Preserve the size budget without changing flags for unrelated objects.
SIZE_OBJECTS := build/obj/user/shell/shell.o build/obj/user/shell/shell_exec.o \
	build/obj/user/shell/sync_demo.o build/obj/user/lib/api.o build/obj/user/apps/workstate/workstate.o
$(SIZE_OBJECTS): private CFLAGS += -Oz
build/obj/tests/%.o: private CFLAGS += -Oz

build/obj/%.o: %.c
	mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

build/obj/%.asm.o: %.S
	mkdir -p $(@D)
	$(CC) $(ARCH_FLAGS) -g -I. -Iinclude -MMD -MP -c $< -o $@

$(TARGET): $(KERNEL_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,-T,arch/riscv/linker.ld -Wl,-Map,build/kernel.map $(KERNEL_OBJECTS) -o $@

build/user.elf: $(USER_OBJECTS)
build/app.elf: $(APP_OBJECTS)
build/fan.elf: $(FAN_OBJECTS)
build/workstate.elf: $(WORKSTATE_OBJECTS)
build/thread-stage-a-probe.elf: $(USER_COMMON_OBJECTS) build/obj/tests/thread_stage_a_probe.o

$(addsuffix .elf,$(USER_IMAGES)) build/thread-stage-a-probe.elf: user/linker.ld
	$(CC) $(LDFLAGS) -Wl,-T,user/linker.ld $(filter %.o,$^) -o $@

build/exec_fd_probe.elf: $(USER_COMMON_OBJECTS) build/obj/tests/exec_fd_probe.o tests/exec_fd_probe.ld
	$(CC) $(LDFLAGS) -Wl,-T,tests/exec_fd_probe.ld $(filter %.o,$^) -o $@

build/%_probe.elf: $(USER_COMMON_OBJECTS) build/obj/tests/%_probe.o user/linker.ld
	$(CC) $(LDFLAGS) -Wl,-T,user/linker.ld $(filter %.o,$^) -o $@

$(addsuffix .bin,$(USER_IMAGES)): %.bin: %.elf
	$(OBJCOPY) -O binary $< $@

build/obj/kernel/exec/user_image.asm.o: $(addsuffix .bin,$(USER_IMAGES))

build/kernel-disk.elf: $(TARGET)
	$(OBJCOPY) --strip-all $< $@

build/bootloader.elf: $(BOOT_OBJECTS) bootloader/linker.ld
	$(CC) $(LDFLAGS) -Wl,-T,bootloader/linker.ld $(BOOT_OBJECTS) -o $@

build/boot-flash.img: build/bootloader.elf
	$(OBJCOPY) -O binary $< $@.tmp
	truncate -s 32M $@.tmp
	mv -f $@.tmp $@

DISK_IMAGE ?= build/wuwaos.img
SWAP_IMAGE ?= build/wuwaos-swap.img
BOOT_DISK_IMAGE ?= build/wuwaos-cli.img

disk-image: build/kernel-disk.elf tools/make_disk.py tools/make_swap.py | build
	python3 tools/make_disk.py --image $(DISK_IMAGE) --kernel build/kernel-disk.elf
	python3 tools/make_swap.py --image $(SWAP_IMAGE)

QEMU_DISKS = -drive file=$(DISK_IMAGE),if=none,format=raw,id=wuwaos,cache=writeback -device virtio-blk-device,drive=wuwaos \
	-drive file=$(SWAP_IMAGE),if=none,format=raw,id=swap,cache=writeback -device virtio-blk-device,drive=swap
QEMU_GUI_DEVICES := -device virtio-gpu-device -device virtio-tablet-device -device virtio-keyboard-device

run: $(TARGET) disk-image
	$(QEMU) -machine virt -smp $(CLI_HARTS) -m 128M -nographic -bios default -kernel $(TARGET) -global virtio-mmio.force-legacy=false $(QEMU_DISKS)

run-disk: build/boot-flash.img build/kernel-disk.elf tools/make_disk.py
	python3 tools/make_disk.py --image "$(BOOT_DISK_IMAGE)" --kernel build/kernel-disk.elf
	$(QEMU) -machine virt -smp $(CLI_HARTS) -m 128M -nographic -bios default \
		-drive if=pflash,unit=0,format=raw,readonly=on,file=build/boot-flash.img \
		-global virtio-mmio.force-legacy=false \
		-drive file="$(BOOT_DISK_IMAGE)",if=none,format=raw,id=wuwaos,cache=writeback \
		-device virtio-blk-device,drive=wuwaos

run-gui: $(TARGET) disk-image
	$(QEMU) -machine virt -smp 1 -m 128M -display $(GUI_DISPLAY) -bios default -kernel $(TARGET) -global virtio-mmio.force-legacy=false $(QEMU_GUI_DEVICES) $(QEMU_DISKS)

GUI_QEMU_COMMAND = $(QEMU) -name $(GUI_VM_NAME) $(if $(GUI_PIDFILE),-pidfile $(GUI_PIDFILE)) -machine virt -smp 1 -m 128M -display none -bios default -kernel $(TARGET) -global virtio-mmio.force-legacy=false $(QEMU_GUI_DEVICES) -vnc 127.0.0.1:$(GUI_VNC_DISPLAY) -qmp tcp:127.0.0.1:$(GUI_QMP_PORT),server=on,wait=off -monitor none -serial $(GUI_SERIAL) $(QEMU_DISKS)

run-gui-vnc: $(TARGET) disk-image
	$(GUI_QEMU_COMMAND)

run-gui-vnc-session: $(TARGET)
	$(GUI_QEMU_COMMAND)

GUI_DISPLAY ?= gtk
GUI_VNC_DISPLAY ?= 1
GUI_QMP_PORT ?= 4451
GUI_VM_NAME ?= wuwaos
GUI_SERIAL ?= stdio
GUI_PIDFILE ?=

clean:
	if [ -d build/obj ]; then find build/obj -type f \( -name '*.o' -o -name '*.d' \) -delete; fi
	rm -f build/*.o build/*.d build/kernel.elf build/kernel-disk.elf build/kernel.map $(addsuffix .elf,$(USER_IMAGES)) $(addsuffix .bin,$(USER_IMAGES))
	rm -f build/bootloader.elf build/boot-flash.img build/boot-flash.img.tmp
	rm -f build/thread-stage-a-probe.elf $(patsubst tests/%.c,build/%.elf,$(wildcard tests/*_probe.c))
	rm -f build/kmutex-host-test.exe build/thread-core-host-test.exe build/virtio-host-test.exe build/wufs-host-test.exe

-include $(patsubst %.o,%.d,$(KERNEL_OBJECTS) $(BOOT_OBJECTS) $(USER_OBJECTS) $(APP_OBJECTS) $(FAN_OBJECTS) $(WORKSTATE_OBJECTS))
-include $(wildcard build/obj/tests/*.d)
