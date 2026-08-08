# --- Toolchain Selection ---
# Prefer the pinned Arm bare-metal toolchain in the user-local install path.
# Override ARM_GNU_ROOT or CROSS_COMPILE for another host or installation.
ARM_GNU_VERSION ?= 15.3.rel1
ARM_GNU_HOST    ?= $(shell uname -m)
ARM_GNU_BASE    ?= $(HOME)/.local/share/toolchains
ARM_GNU_NAME    := arm-gnu-toolchain-$(ARM_GNU_VERSION)-$(ARM_GNU_HOST)-aarch64-none-elf
ARM_GNU_ROOT    ?= $(ARM_GNU_BASE)/$(ARM_GNU_NAME)
CROSS_COMPILE   ?= $(strip $(if $(wildcard $(ARM_GNU_ROOT)/bin/aarch64-none-elf-gcc), \
                      $(ARM_GNU_ROOT)/bin/aarch64-none-elf-, aarch64-none-elf-))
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
CFLAGS += $(EXTRA_CFLAGS)

ASFLAGS = -march=armv8-a -ffreestanding -nostdlib

LDFLAGS = -T linker.ld -nostdlib -static

# --- User App Flags ---
APP_CFLAGS  = -march=armv8-a -ffreestanding -nostdlib -mgeneral-regs-only -O2 -Wall -std=c2x
APP_CFLAGS += -fstack-protector-strong
APP_CFLAGS += -I$(APP_DIR) -I$(APP_DIR)/libsilt
APP_ASFLAGS = -march=armv8-a -ffreestanding
APP_LDFLAGS = -n -T $(APP_DIR)/user.ld -nostdlib -static

HOST_CC ?= cc
HOST_TEST_BUILD = $(BUILD_DIR)/host-tests

# --- Kernel Source Files ---
SRCS_C   = core/kmain.c core/handle.c core/trap.c core/ipc_console.c adapters/arm64_pl011_uart.c adapters/arm64_fault_access.c core/scheduler.c core/ramfs.c core/mountvfs.c core/vfs_user_access.c core/lib.c core/memory.c core/system.c core/block.c core/block_user_access.c core/fat32.c core/ext4.c core/nevfs.c adapters/arm64_gicv3.c adapters/arm64_generic_timer.c core/pmm.c core/mmu.c core/user_access.c core/elf.c adapters/virtio_mmio.c adapters/arm64_virtio_blk.c adapters/arm64_virtio_gpu.c adapters/arm64_virtio_input.c adapters/arm64_fb_console.c adapters/arm64_multi_console.c adapters/arm64_virtio_console.c adapters/arm64_virtio_net.c core/nameserver.c core/irq.c core/driver.c core/dtb.c core/stack_protector.c core/signal.c core/spinlock.c core/cpulocal.c core/prng.c core/kmsg.c core/kmsg_file.c core/devfs.c core/procfs.c core/shm.c adapters/arm64_fbdev.c
SRCS_ASM = boot/boot.S boot/vectors.S

# --- User Apps ---
# Bootstrap apps embedded in kernel ramfs (recovery fallback)
BOOTSTRAP_APPS = nameserv init shell
# All user apps — built and placed in nevfs disk image
APPS = sysinfo nameserv init ps meminfo echo cp rm test test_fault test_signal test_sigsegv test_sigkill test_sleep test_user_access test_console_rights test_handle_close test_page_ownership ipc_parent ipc_child test_isolation test_fork test_exec ipc_buf_parent ipc_buf_child async_server async_client revoke_test nettest tcpipd nettest2 kmsg shell login passwd su id whoami adduser uname sleep mv touch hostname ln true false fastfetch wc head grep sort yes rev vi test_silt tcc compositord guitest terminal wm

# --- libsilt: Extended C library for complex userspace programs ---
LIBSILT_SRC = $(APP_DIR)/libsilt/heap.c $(APP_DIR)/libsilt/string.c \
              $(APP_DIR)/libsilt/stdio.c $(APP_DIR)/libsilt/stdlib.c \
              $(APP_DIR)/libsilt/ctype.c
LIBSILT_ASM = $(APP_DIR)/libsilt/setjmp.S
LIBSILT_OBJ = $(LIBSILT_SRC:$(APP_DIR)/libsilt/%.c=$(APP_BUILD)/libsilt/%.o) \
              $(LIBSILT_ASM:$(APP_DIR)/libsilt/%.S=$(APP_BUILD)/libsilt/%.o)

# libsilt compilation rules
$(APP_BUILD)/libsilt/%.o: $(APP_DIR)/libsilt/%.c
	@mkdir -p $(@D)
	$(CC) $(APP_CFLAGS) -c $< -o $@

$(APP_BUILD)/libsilt/%.o: $(APP_DIR)/libsilt/%.S
	@mkdir -p $(@D)
	$(CC) $(APP_ASFLAGS) -c $< -o $@

libsilt: $(LIBSILT_OBJ)

# Generate object file names
OBJS = $(SRCS_ASM:%.S=$(BUILD_DIR)/%.o) $(SRCS_C:%.c=$(BUILD_DIR)/%.o)

# --- Targets ---
TARGET = $(BUILD_DIR)/neva.elf

all: $(TARGET)

host-test-user-access: $(HOST_TEST_BUILD)/user_access_test
	$(HOST_TEST_BUILD)/user_access_test

host-test-handles: $(HOST_TEST_BUILD)/handle_test
	$(HOST_TEST_BUILD)/handle_test

host-test-elf: $(HOST_TEST_BUILD)/elf_test
	$(HOST_TEST_BUILD)/elf_test

fault-access-test:
	$(MAKE) BUILD_DIR=build/fault-access \
		EXTRA_CFLAGS=-DNEVA_FAULT_ACCESS_SELF_TEST all
	python3 tools/run_fault_access_test.py build/fault-access/neva.elf

$(HOST_TEST_BUILD)/user_access_test: core/user_access.c core/block_user_access.c tests/host/user_access_test.c
	@mkdir -p $(@D)
	$(HOST_CC) -std=c2x -Wall -Wextra -Wpedantic -Werror -Iports -Icore $^ -o $@

$(HOST_TEST_BUILD)/handle_test: core/handle.c core/spinlock.c tests/host/handle_test.c
	@mkdir -p $(@D)
	$(HOST_CC) -std=c2x -Wall -Wextra -Wpedantic -Werror -pthread \
		-DNEVA_HOST_TEST -Iports -Icore $^ -o $@

$(HOST_TEST_BUILD)/elf_test: core/elf.c tests/host/elf_test.c
	@mkdir -p $(@D)
	$(HOST_CC) -std=c2x -Wall -Wextra -Wpedantic -Werror \
		-DNEVA_HOST_TEST -Iports -Icore $^ -o $@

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

# Link apps that use libsilt: crt0.o + libneva.o + libsilt.o + app.o
$(APP_BUILD)/test_silt.o: $(APP_DIR)/test_silt.c $(LIBSILT_OBJ)
	@mkdir -p $(@D)
	$(CC) $(APP_CFLAGS) -c $< -o $@

$(APP_BUILD)/test_silt.elf: $(APP_BUILD)/crt0.o $(APP_BUILD)/libneva.o $(LIBSILT_OBJ) $(APP_BUILD)/test_silt.o
	@mkdir -p $(@D)
	$(LD) $(APP_LDFLAGS) $^ -o $@
	@echo "Silt app built: $@"

# ============================================================================
# TCC (Tiny C Compiler) Build
# ============================================================================

# TCC is compiled as a single translation unit with relaxed warnings
# Note: NO -mgeneral-regs-only — TCC uses double for float literal parsing
# No -mgeneral-regs-only: TCC uses double for float literal parsing
# Linking libgcc.a provides soft-float functions for long double arithmetic
TCC_DIR = ports/tcc
TCC_CFLAGS = -march=armv8-a -ffreestanding -nostdlib -O2
TCC_CFLAGS += -std=c2x -fstack-protector-strong
TCC_CFLAGS += -DTCC_TARGET_ARM64 -DCONFIG_TCC_STATIC
TCC_CFLAGS += -DCONFIG_TCC_BACKTRACE=0 -DCONFIG_TCC_BCHECK=0 -DCONFIG_TCC_ASM=0
TCC_CFLAGS += -DCONFIG_TCC_SEMLOCK=0 -DONE_SOURCE=1
TCC_CFLAGS += -I$(APP_DIR) -I$(APP_DIR)/libsilt -I$(APP_DIR)/tcc -I$(TCC_DIR) -isystem $(TCC_DIR)/silt-includes
TCC_CFLAGS += -include $(APP_DIR)/tcc/tcc_config.h
TCC_CFLAGS += -Wno-all -Wno-extra -Wno-pedantic -Wno-implicit-function-declaration

# Compile TCC adapter (POSIX compat layer + missing functions)
$(APP_BUILD)/tcc_adapter.o: $(APP_DIR)/tcc/tcc_adapter.c
	@mkdir -p $(@D)
	$(CC) $(TCC_CFLAGS) -c $< -o $@

# Compile TCC as single translation unit (tcc.c #includes everything)
$(APP_BUILD)/tcc.o: $(TCC_DIR)/tcc.c
	@mkdir -p $(@D)
	$(CC) $(TCC_CFLAGS) -c $< -o $@

# libgcc — soft-float functions needed by TCC (double/long double arithmetic)
LIBGCC = $(shell $(CC) -print-libgcc-file-name)

# Link TCC binary: crt0 + libneva + libsilt + adapter + tcc + libgcc
$(APP_BUILD)/tcc.elf: $(APP_BUILD)/crt0.o $(APP_BUILD)/libneva.o $(LIBSILT_OBJ) $(APP_BUILD)/tcc_adapter.o $(APP_BUILD)/tcc.o
	@mkdir -p $(@D)
	$(LD) $(APP_LDFLAGS) $^ $(LIBGCC) -o $@
	@echo "TCC built: $@"

# ============================================================================
# TCC Runtime Files (for TCC-compiled programs on Silt OS)
# ============================================================================

# Build Silt-specific CRT stubs for TCC
$(APP_BUILD)/silt_crti.o: $(APP_DIR)/tcc/silt_crtn.S
	@mkdir -p $(@D)
	$(CC) $(APP_ASFLAGS) -c $< -o $@

$(APP_BUILD)/silt_crtn.o: $(APP_DIR)/tcc/silt_crtn.S
	@mkdir -p $(@D)
	$(CC) $(APP_ASFLAGS) -c $< -o $@

$(APP_BUILD)/silt_libtcc1.o: $(APP_DIR)/tcc/silt_libtcc1.c
	@mkdir -p $(@D)
	$(CC) $(APP_CFLAGS) -c $< -o $@

# Create libtcc1.a (TCC support library)
$(APP_BUILD)/libtcc1.a: $(APP_BUILD)/silt_libtcc1.o
	$(CROSS_COMPILE)ar rcs $@ $<

# Create a combined libsilt static archive for TCC-compiled programs
$(APP_BUILD)/libsilt.a: $(LIBSILT_OBJ)
	$(CROSS_COMPILE)ar rcs $@ $^

# Create a libneva static archive for TCC-compiled programs
$(APP_BUILD)/libneva.a: $(APP_BUILD)/libneva.o
	$(CROSS_COMPILE)ar rcs $@ $^

# Create libc.a (combined libsilt+libneva) — TCC auto-links -lc
$(APP_BUILD)/libc.a: $(APP_BUILD)/libsilt.a $(APP_BUILD)/libneva.a
	@rm -rf /tmp/libc_merge && mkdir -p /tmp/libc_merge
	cd /tmp/libc_merge && $(CROSS_COMPILE)ar x $(CURDIR)/$(APP_BUILD)/libsilt.a && $(CROSS_COMPILE)ar x $(CURDIR)/$(APP_BUILD)/libneva.a && $(CROSS_COMPILE)ar rcs $(CURDIR)/$@ *.o
	@rm -rf /tmp/libc_merge

# TCC runtime: all files needed in /lib/ on the filesystem
tcc-runtime: $(APP_BUILD)/silt_crti.o $(APP_BUILD)/silt_crtn.o $(APP_BUILD)/libtcc1.a $(APP_BUILD)/libsilt.a $(APP_BUILD)/libneva.a $(APP_BUILD)/libc.a

# Generate C header with embedded ELF binary for ramfs
# ramfs.c includes this header to embed the app binary
$(APP_BUILD)/%_elf.h: $(APP_BUILD)/%.elf
	@mkdir -p $(@D)
	$(STRIP) --strip-all $<
	xxd -i $< > $@
	@echo "Generated: $@"

# Make ramfs.c depend on bootstrap app headers so it picks up fresh binaries
$(BUILD_DIR)/core/ramfs.o: $(foreach app,$(BOOTSTRAP_APPS),$(APP_BUILD)/$(app)_elf.h)

# Generate ramfs_entries.inc: auto-generates the root_dir[] table from BOOTSTRAP_APPS list
$(APP_BUILD)/ramfs_entries.inc: Makefile $(foreach app,$(BOOTSTRAP_APPS),$(APP_BUILD)/$(app)_elf.h)
	@mkdir -p $(@D)
	@echo '#pragma once' > $@
	@for app in $(BOOTSTRAP_APPS); do echo "#include \"$${app}_elf.h\"" >> $@; done
	@echo '' >> $@
	@echo 'static StaticFile root_dir[] = {' >> $@
	@echo '    {"etc/hello.txt", "Hello from Neva!\n", 17},' >> $@
	@echo '    {"etc/init.cfg", "service shell\n", 14},' >> $@
	@for app in $(BOOTSTRAP_APPS); do \
		var=$$(grep '^unsigned char ' $(APP_BUILD)/$${app}_elf.h \
		      | head -1 | sed 's/.*unsigned char //' | sed 's/\[.*//'); \
		echo "    {\"bin/$${app}\", (const char*)$${var}, sizeof($${var})}," >> $@; \
	done
	@echo '    {NULL, NULL, 0}' >> $@
	@echo '};' >> $@
	@echo "Generated: $@"

# ramfs.o also depends on the generated entries file
$(BUILD_DIR)/core/ramfs.o: $(APP_BUILD)/ramfs_entries.inc

clean:
	rm -rf $(BUILD_DIR)

# Utility to run in QEMU (UTM uses this under the hood)
run: all apps disk.img ext4.img
	python3 tools/mknevfs.py $(BUILD_DIR)/nevfs.img 8 --bin-dir $(APP_BUILD) --apps "$(APPS)"
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -nographic -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-drive file=$(BUILD_DIR)/nevfs.img,format=raw,if=none,id=hd2 -device virtio-blk-device,drive=hd2 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Run with single CPU (regression test)
run-smp1: all apps disk.img ext4.img
	python3 tools/mknevfs.py $(BUILD_DIR)/nevfs.img 8 --bin-dir $(APP_BUILD) --apps "$(APPS)"
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 1 -nographic -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-drive file=$(BUILD_DIR)/nevfs.img,format=raw,if=none,id=hd2 -device virtio-blk-device,drive=hd2 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Debug build with verbose QEMU logging (interrupts + CPU resets)
debug: CFLAGS += -DLOG_LEVEL=0
debug: clean all apps disk.img ext4.img nevfs.img
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -nographic \
		-d int,cpu_reset -kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
		-drive file=$(BUILD_DIR)/nevfs.img,format=raw,if=none,id=hd2 -device virtio-blk-device,drive=hd2 \
		-netdev user,id=net0 -device virtio-net-device,netdev=net0

# Run with GUI display window (drops -nographic, adds virtio-gpu)
# Always recreates nevfs.img for a clean filesystem
run-gui: all apps disk.img ext4.img
	python3 tools/mknevfs.py $(BUILD_DIR)/nevfs.img 8 --bin-dir $(APP_BUILD) --apps "$(APPS)"
	qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -smp 4 \
		-kernel $(TARGET) \
		-drive file=$(BUILD_DIR)/disk.img,format=raw,if=none,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-drive file=$(BUILD_DIR)/ext4.img,format=raw,if=none,id=hd1 \
		-device virtio-blk-device,drive=hd1 \
		-drive file=$(BUILD_DIR)/nevfs.img,format=raw,if=none,id=hd2 \
		-device virtio-blk-device,drive=hd2 \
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

# Create a nevfs disk image (with all app binaries)
nevfs.img: apps tcc-runtime
	python3 tools/mknevfs.py $(BUILD_DIR)/nevfs.img 8 --bin-dir $(APP_BUILD) --apps "$(APPS)" --populate tools/tcc_test

# Run automated test suite (build + QEMU headless + UART output check)
test: all disk.img ext4.img
	python3 tools/run_tests.py

.PHONY: all clean run run-smp1 run-gui debug apps test fault-access-test \
	host-test-handles disk.img ext4.img nevfs.img
