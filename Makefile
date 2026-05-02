# --- Toolchain Selection ---
# Assumes brew install aarch64-elf-gcc
CROSS_COMPILE = aarch64-elf-
CC      = $(CROSS_COMPILE)gcc
AS      = $(CROSS_COMPILE)gcc
LD      = $(CROSS_COMPILE)ld
OBJCOPY = $(CROSS_COMPILE)objcopy
STRIP   = $(CROSS_COMPILE)strip

# --- Project Structure ---
SRC_DIR = .
BUILD_DIR = build
APP_DIR = apps
APP_BUILD = $(BUILD_DIR)/apps

# --- Compilation Flags ---
# -std=c2x for C23 support in current GCC versions
CFLAGS  = -march=armv8-a -ffreestanding -nostdlib -mgeneral-regs-only
CFLAGS += -Wall -Wextra -Wpedantic -Werror -std=c2x -g
CFLAGS += -fstack-protector-strong
CFLAGS += -I$(SRC_DIR)/ports -I$(SRC_DIR)/core -I$(SRC_DIR)/adapters -I$(APP_BUILD)

ASFLAGS = -march=armv8-a -ffreestanding -nostdlib

LDFLAGS = -T linker.ld -nostdlib -static

# --- User App Flags ---
APP_CFLAGS  = -march=armv8-a -ffreestanding -nostdlib -mgeneral-regs-only -O2 -Wall -std=c2x
APP_CFLAGS += -fstack-protector-strong
APP_CFLAGS += -I$(APP_DIR)
APP_ASFLAGS = -march=armv8-a -ffreestanding
APP_LDFLAGS = -n -T $(APP_DIR)/user.ld -nostdlib -static

# --- Kernel Source Files ---
SRCS_C   = core/kmain.c core/handle.c core/trap.c adapters/arm64_pl011_uart.c core/scheduler.c core/ramfs.c core/mountvfs.c core/lib.c core/memory.c core/system.c core/block.c core/fat32.c core/ext4.c adapters/arm64_gicv3.c adapters/arm64_generic_timer.c core/pmm.c core/mmu.c core/elf.c adapters/virtio_mmio.c adapters/arm64_virtio_blk.c adapters/arm64_virtio_gpu.c adapters/arm64_virtio_input.c adapters/arm64_fb_console.c adapters/arm64_multi_console.c adapters/arm64_virtio_console.c adapters/arm64_virtio_net.c core/nameserver.c core/irq.c core/driver.c core/dtb.c core/stack_protector.c core/signal.c core/spinlock.c core/cpulocal.c core/prng.c core/kmsg.c core/kmsg_file.c core/devfs.c
SRCS_ASM = boot/boot.S boot/vectors.S

# --- User Apps ---
APPS = sysinfo nameserv init ps meminfo echo cp rm test test_fault test_signal test_sigsegv test_sigkill test_sleep ipc_parent ipc_child test_isolation test_fork test_exec ipc_buf_parent ipc_buf_child async_server async_client revoke_test nettest tcpipd nettest2 kmsg shell

# Generate object file names
OBJS = $(SRCS_ASM:%.S=$(BUILD_DIR)/%.o) $(SRCS_C:%.c=$(BUILD_DIR)/%.o)

# --- Targets ---
TARGET = $(BUILD_DIR)/neva.elf

all: $(TARGET)

# Build kernel (depends on generated app headers for ramfs embedding)
$(TARGET): $(OBJS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(OBJS) -o $(TARGET) $(LDFLAGS)
	@echo "Build Complete: $(TARGET)"

# Compile C files
$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

# Compile Assembly files
$(BUILD_DIR)/%.o: %.S
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) -c $< -o $@

# ============================================================================
# User Application Build
# ============================================================================

apps: $(foreach app,$(APPS),$(APP_BUILD)/$(app).elf)

# Compile user app C source
$(APP_BUILD)/%.o: $(APP_DIR)/%.c
	@mkdir -p $(@D)
	$(CC) $(APP_CFLAGS) -c $< -o $@

# Compile user app assembly
$(APP_BUILD)/crt0.o: $(APP_DIR)/crt0.S
	@mkdir -p $(@D)
	$(CC) $(APP_ASFLAGS) -c $< -o $@

# Compile libneva.c (user-space library linked into all apps)
$(APP_BUILD)/libneva.o: $(APP_DIR)/libneva.c
	@mkdir -p $(@D)
	$(CC) $(APP_CFLAGS) -c $< -o $@

# Link user app ELF — links crt0.o + libneva.o + app.o
$(APP_BUILD)/%.elf: $(APP_BUILD)/crt0.o $(APP_BUILD)/libneva.o $(APP_BUILD)/%.o
	@mkdir -p $(@D)
	$(LD) $(APP_LDFLAGS) $^ -o $@
	@echo "App built: $@"

# Generate C header with embedded ELF binary for ramfs
# ramfs.c includes this header to embed the app binary
$(APP_BUILD)/%_elf.h: $(APP_BUILD)/%.elf
	@mkdir -p $(@D)
	$(STRIP) --strip-all $<
	xxd -i $< > $@
	@echo "Generated: $@"

# Make ramfs.c depend on all app headers so it picks up fresh binaries
$(BUILD_DIR)/core/ramfs.o: $(foreach app,$(APPS),$(APP_BUILD)/$(app)_elf.h)

# Generate ramfs_entries.inc: auto-generates the root_dir[] table from APPS list
$(APP_BUILD)/ramfs_entries.inc: $(foreach app,$(APPS),$(APP_BUILD)/$(app)_elf.h)
	@mkdir -p $(@D)
	@echo '#pragma once' > $@
	@for app in $(APPS); do echo "#include \"$${app}_elf.h\"" >> $@; done
	@echo '' >> $@
	@echo 'static StaticFile root_dir[] = {' >> $@
	@echo '    {"hello.txt", "Hello from Neva!\\n", 18},' >> $@
	@echo '    {"init.cfg", "service shell\\n", 14},' >> $@
	@for app in $(APPS); do \
		var=$$(grep 'unsigned char build_apps_' $(APP_BUILD)/$${app}_elf.h \
		      | head -1 | sed 's/.*unsigned char //' | sed 's/\[.*//'); \
		echo "    {\"$${app}\", (const char*)$${var}, sizeof($${var})}," >> $@; \
	done
	@echo '    {NULL, NULL, 0}' >> $@
	@echo '};' >> $@
	@echo "Generated: $@"

# ramfs.o also depends on the generated entries file
$(BUILD_DIR)/core/ramfs.o: $(APP_BUILD)/ramfs_entries.inc

clean:
	rm -rf $(BUILD_DIR)

# Utility to run in QEMU (UTM uses this under the hood)
run: all disk.img ext4.img
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -nographic -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Run with single CPU (regression test)
run-smp1: all disk.img ext4.img
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 1 -nographic -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Debug build with verbose QEMU logging (interrupts + CPU resets)
debug: CFLAGS += -DLOG_LEVEL=0
debug: clean all disk.img ext4.img
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -nographic \
		-d int,cpu_reset -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Run with GUI display window (drops -nographic, adds virtio-gpu)
run-gui: all disk.img ext4.img
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 \
		-kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 \
		-device virtio-blk-device,drive=hd1 \
		-device virtio-gpu-device \
		-device virtio-keyboard-device \
		-device virtio-mouse-device \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0 \
		-serial stdio

# Create a FAT32 disk image with test files
disk.img:
	python3 tools/mkfat32.py $(BUILD_DIR)/disk.img

# Create an ext4 disk image with test files
ext4.img:
	python3 tools/mkext4.py $(BUILD_DIR)/ext4.img

# Run automated test suite (build + QEMU headless + UART output check)
test: all disk.img ext4.img
	python3 tools/run_tests.py

.PHONY: all clean run run-smp1 run-gui debug apps test disk.img ext4.img
