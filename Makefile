X86_CC ?= gcc
X86_AS ?= as
X86_LD ?= gcc
GRUB_MKRESCUE ?= $(shell command -v grub2-mkrescue 2>/dev/null || command -v grub-mkrescue 2>/dev/null)

X86_CFLAGS = -m32 -ffreestanding -O2 -Wall -Wextra -Iinclude \
             -fno-builtin -fno-stack-protector -fno-pie -fno-pic \
             -fno-asynchronous-unwind-tables -fno-unwind-tables \
             -mno-mmx -mno-sse -mno-sse2 -MMD -MP
X86_ASFLAGS = --32
X86_LDFLAGS = -m32 -ffreestanding -O2 -nostdlib -no-pie -T linker.ld -Wl,--build-id=none

# Independent AArch64 bring-up target. The defaults use the installed
# cross-compiler in this environment; override them for a bare-metal toolchain.
AARCH64_CC ?= aarch64-linux-gnu-gcc
AARCH64_OBJCOPY ?= llvm-objcopy
AARCH64_READELF ?= aarch64-linux-gnu-readelf
# Clang supplies the sanitizer runtimes reliably on the development host.
HOST_CC ?= clang
AARCH64_CFLAGS = -ffreestanding -O2 -Wall -Wextra -Iinclude \
                 -Ikernel/arch/aarch64/boot -mcpu=cortex-a53 \
                 -mgeneral-regs-only -fno-builtin -fno-stack-protector \
                 -fno-pie -fno-asynchronous-unwind-tables -fno-unwind-tables
AARCH64_LDFLAGS = -nostdlib -nostartfiles -nodefaultlibs \
                  -Wl,--build-id=none -Wl,-z,max-page-size=0x1000

AARCH64_PI_OBJS = kernel/arch/aarch64/boot/boot.o \
                  kernel/arch/aarch64/boot/main-pi.o \
                  kernel/arch/aarch64/boot/pi_uart.o \
                  kernel/arch/aarch64/boot/pi_mailbox.o \
                  kernel/arch/aarch64/boot/pi_framebuffer.o \
                  kernel/arch/aarch64/boot/pi_console.o \
                  kernel/arch/aarch64/boot/pi_led.o
AARCH64_VIRT_OBJS = kernel/arch/aarch64/boot/boot.o \
                    kernel/arch/aarch64/boot/main-virt.o \
                    kernel/arch/aarch64/boot/virt_uart.o

KERNEL_OBJS = kernel/boot.o \
       kernel/arch/x86/gdt_flush.o \
       kernel/arch/x86/interrupt.o \
       kernel/arch/x86/switch.o \
       kernel/arch/x86/gdt.o \
       kernel/arch/x86/idt.o \
       kernel/arch/x86/pic.o \
       kernel/drivers/console.o \
       kernel/drivers/serial.o \
       kernel/drivers/timer.o \
       kernel/lib/string.o \
       kernel/lib/memory.o \
       kernel/lib/printf.o \
       kernel/lib/list.o \
       kernel/interrupts.o \
       kernel/log.o \
       kernel/futex.o \
       kernel/pmm.o \
       kernel/vmm.o \
       kernel/heap.o \
       kernel/sync/spinlock.o \
       kernel/sync/mutex.o \
       kernel/sync/waitqueue.o \
       kernel/syscall.o \
       kernel/uaccess.o \
       kernel/fs/vfs.o \
       kernel/fs/pipe.o \
       kernel/fs/ramfs.o \
       kernel/fs/devfs.o \
       kernel/fs/block.o \
       kernel/fs/ext2.o \
       kernel/drivers/ramdisk.o \
       kernel/exec.o \
       kernel/device.o \
       kernel/scheduler/process.o \
       kernel/scheduler/thread.o \
       kernel/scheduler/scheduler.o \
       kernel/scheduler/sleep.o \
       kernel/scheduler/kthread.o \
       kernel/net/net.o \
       kernel/net/dummy_nic.o \
       kernel/net/ethernet.o \
       kernel/net/arp.o \
       kernel/net/checksum.o \
       kernel/net/ipv4.o \
       kernel/net/icmp.o \
       kernel/net/udp.o \
       kernel/net/socket.o \
       kernel/kernel.o

.DEFAULT_GOAL := all
KERNEL_DEPS = $(filter %.d,$(KERNEL_OBJS:.o=.d))

USERSPACE_APP_NAMES = init cat echo wc test memtest memfault tlstest \
                      threadtest pthreadtest pipetest fdtest pipetest2 \
                      blocktest socktest
USERSPACE_APP_BINS = $(addprefix tests/userspace_apps/,$(USERSPACE_APP_NAMES))
USERSPACE_BLOBS = $(patsubst %,tests/userspace/%_blob.h,$(USERSPACE_APP_NAMES))

CRT_SRCS = runtime/crt/crt0.S runtime/crt/syscall.s runtime/crt/Makefile
LIBATLAS_SRCS = $(wildcard runtime/libatlas/src/*/*.c) \
                $(wildcard runtime/libatlas/include/atlas/*.h) \
                runtime/libatlas/Makefile
LIBC_SRCS = $(wildcard runtime/libc/src/*/*.c) \
            runtime/libc/libc_init.c \
            $(wildcard runtime/libc/include/*.h) \
            $(wildcard runtime/libc/include/*/*.h) \
            runtime/libc/Makefile
USERSPACE_APP_SRCS = $(wildcard tests/userspace_apps/*.c) \
                     tests/userspace_apps/Makefile
AETHER_DEPS = $(wildcard runtime/ld/Makefile) \
              $(wildcard runtime/ld/core/*.c) \
              $(wildcard runtime/ld/core/runtime/*.c) \
              $(wildcard runtime/ld/core/util/*.c) \
              $(wildcard runtime/ld/core/*.S) \
              $(wildcard runtime/ld/platform/atlas/*.c) \
              $(wildcard runtime/ld/platform/atlas/*.h) \
              $(wildcard runtime/ld/platform/atlas/*.S) \
              $(wildcard runtime/ld/platform/atlas/*.s) \
              $(wildcard runtime/ld/arch/i386/*.c) \
              $(wildcard runtime/ld/format/elf32/*.c) \
              $(wildcard runtime/ld/instrumentation/*.c) \
              $(wildcard runtime/ld/runtime/*.c) \
              $(wildcard runtime/ld/runtime/*.h) \
              $(filter-out runtime/ld/include/config.h,$(wildcard runtime/ld/include/*.h))

all: atlas.iso

-include $(KERNEL_DEPS)

.PHONY: all check-deps clean clean-aether qemu \
	arm64 arm64-pi arm64-pi-package arm64-virt qemu-arm64 \
	test-arm64-host clean-arm64

check-deps:
	@missing=0; \
	for tool in $(X86_CC) $(X86_AS) ar xxd mke2fs debugfs e2fsck xorriso qemu-system-i386; do \
		if ! command -v $$tool >/dev/null 2>&1; then \
			echo "MISSING: $$tool"; missing=1; \
		else \
			echo "OK: $$tool ($$(command -v $$tool))"; \
		fi; \
	done; \
	if [ -z "$(GRUB_MKRESCUE)" ]; then \
		echo "MISSING: grub2-mkrescue or grub-mkrescue"; missing=1; \
	else \
		echo "OK: grub mkrescue ($(GRUB_MKRESCUE))"; \
	fi; \
	if echo 'int x;' | $(X86_CC) -m32 -ffreestanding -c -x c - -o /dev/null 2>/dev/null; then \
		echo "OK: 32-bit freestanding compile ($(X86_CC) -m32)"; \
	else \
		echo "MISSING: 32-bit freestanding compiler support ($(X86_CC) -m32)"; missing=1; \
	fi; \
	if [ -d runtime/ld/platform/atlas ]; then \
		echo "OK: runtime/ld/platform/atlas present"; \
	else \
		echo "MISSING: runtime/ld/platform/atlas (run: git submodule update --init runtime/ld)"; missing=1; \
	fi; \
	exit $$missing

arm64: arm64-pi

arm64-pi: kernel8.img

arm64-pi-package: kernel8.img
	AARCH64_READELF=$(AARCH64_READELF) \
		PI_FIRMWARE_COMMIT=12eeaa12865869b07db760f4bbb7507ec6f1976c \
		./scripts/package_raspberry_pi.sh kernel8.img kernel8.elf arm64/config.txt \
		build/raspberry-pi-3b-plus

arm64-virt: atlas-arm64-virt.elf atlas-arm64-virt.bin

kernel8.elf: $(AARCH64_PI_OBJS) kernel/arch/aarch64/linker.ld
	$(AARCH64_CC) $(AARCH64_CFLAGS) $(AARCH64_LDFLAGS) \
		-Wl,-T,kernel/arch/aarch64/linker.ld \
		-Wl,-Map,kernel8.map -o $@ $(AARCH64_PI_OBJS)

kernel8.img: kernel8.elf
	$(AARCH64_OBJCOPY) -O binary $< $@

atlas-arm64-virt.elf: $(AARCH64_VIRT_OBJS) kernel/arch/aarch64/linker-virt.ld
	$(AARCH64_CC) $(AARCH64_CFLAGS) $(AARCH64_LDFLAGS) \
		-Wl,-T,kernel/arch/aarch64/linker-virt.ld \
		-Wl,-Map,atlas-arm64-virt.map -o $@ $(AARCH64_VIRT_OBJS)

atlas-arm64-virt.bin: atlas-arm64-virt.elf
	$(AARCH64_OBJCOPY) -O binary $< $@

qemu-arm64: atlas-arm64-virt.bin
	qemu-system-aarch64 -M virt -cpu cortex-a53 -nographic \
		-monitor none -serial stdio -kernel $<

test-arm64-host:
	mkdir -p build/arm64-host-tests
	$(HOST_CC) -std=c11 -O1 -g -Wall -Wextra -Werror \
		-fsanitize=address,undefined -fno-omit-frame-pointer \
		-Ikernel/arch/aarch64/boot \
		tests/arm64_host/test_arm64_host.c \
		kernel/arch/aarch64/boot/pi_framebuffer.c \
		kernel/arch/aarch64/boot/pi_console.c \
		-o build/arm64-host-tests/test_arm64_host
	build/arm64-host-tests/test_arm64_host

kernel/arch/aarch64/boot/%.o: kernel/arch/aarch64/boot/%.S
	$(AARCH64_CC) $(AARCH64_CFLAGS) -c $< -o $@

kernel/arch/aarch64/boot/%.o: kernel/arch/aarch64/boot/%.c
	$(AARCH64_CC) $(AARCH64_CFLAGS) -c $< -o $@

kernel/arch/aarch64/boot/main-pi.o: kernel/arch/aarch64/boot/main.c
	$(AARCH64_CC) $(AARCH64_CFLAGS) -DATLAS_PI -c $< -o $@

kernel/arch/aarch64/boot/main-virt.o: kernel/arch/aarch64/boot/main.c
	$(AARCH64_CC) $(AARCH64_CFLAGS) -c $< -o $@

clean-arm64:
	rm -f $(AARCH64_PI_OBJS) $(AARCH64_VIRT_OBJS)
	rm -f kernel8.elf kernel8.img kernel8.map
	rm -f atlas-arm64-virt.elf atlas-arm64-virt.bin atlas-arm64-virt.map

# Explicit x86 kernel compilation rules (kept separate from AArch64 targets)
kernel/boot.o kernel/arch/x86/gdt_flush.o kernel/arch/x86/interrupt.o kernel/arch/x86/switch.o: %.o: %.s
	$(X86_AS) $(X86_ASFLAGS) $< -o $@

$(filter-out kernel/boot.o kernel/arch/x86/gdt_flush.o kernel/arch/x86/interrupt.o kernel/arch/x86/switch.o,$(KERNEL_OBJS)): %.o: %.c
	$(X86_CC) $(X86_CFLAGS) -c $< -o $@

kernel/aether_blob.h: $(AETHER_DEPS)
	@if [ ! -d runtime/ld/platform/atlas ]; then \
		echo "ERROR: runtime/ld/platform/atlas is missing." >&2; \
		echo "Initialize the pinned Aether submodule: git submodule update --init runtime/ld" >&2; \
		exit 1; \
	fi
	$(MAKE) -C runtime/ld PLATFORM=atlas ARCH=i386 aether
	cp runtime/ld/aether aether_bin
	xxd -i aether_bin | sed -e 's/^unsigned char /const unsigned char /' -e 's/^unsigned int /const unsigned int /' > $@.tmp
	mv $@.tmp $@

runtime/crt/crt0.o runtime/crt/syscall.o &: $(CRT_SRCS)
	$(MAKE) -C runtime/crt

runtime/libatlas/libatlas.a: $(LIBATLAS_SRCS)
	$(MAKE) -C runtime/libatlas

runtime/libc/libc.a: $(LIBC_SRCS)
	$(MAKE) -C runtime/libc

$(USERSPACE_APP_BINS) &: $(USERSPACE_APP_SRCS) runtime/crt/crt0.o runtime/crt/syscall.o runtime/libatlas/libatlas.a runtime/libc/libc.a
	$(MAKE) -C tests/userspace_apps

tests/userspace/%_blob.h: tests/userspace_apps/%
	@mkdir -p tests/userspace
	xxd -i $< | sed -e 's/^unsigned char /const unsigned char /' -e 's/^unsigned int /const unsigned int /' > $@.tmp
	mv $@.tmp $@

tests/userspace/ext2_blob.h: scripts/build_ext2.sh
	./scripts/build_ext2.sh $@

# Explicit dependencies for kernel objects that include generated blobs
kernel/kernel.o: kernel/aether_blob.h $(USERSPACE_BLOBS)
kernel/drivers/ramdisk.o: tests/userspace/ext2_blob.h

atlas.bin: $(KERNEL_OBJS) linker.ld
	$(X86_LD) $(X86_LDFLAGS) -o $@ $(KERNEL_OBJS)

atlas.iso: atlas.bin grub.cfg
	@if [ -z "$(GRUB_MKRESCUE)" ]; then \
		echo "ERROR: neither grub2-mkrescue nor grub-mkrescue found in PATH" >&2; \
		exit 1; \
	fi
	mkdir -p iso/boot/grub
	cp atlas.bin iso/boot/atlas.bin
	cp grub.cfg iso/boot/grub/grub.cfg
	$(GRUB_MKRESCUE) -o atlas.iso iso

qemu: atlas.iso
	qemu-system-i386 -cdrom atlas.iso -serial stdio

clean:
	rm -f $(KERNEL_OBJS) $(KERNEL_DEPS) atlas.bin atlas.iso
	$(MAKE) clean-arm64
	rm -rf iso/boot/grub
	rm -f iso/boot/atlas.bin
	rm -f kernel/aether_blob.h kernel/aether_blob.h.tmp aether_bin
	rm -f $(USERSPACE_BLOBS) $(addsuffix .tmp,$(USERSPACE_BLOBS))
	rm -f tests/userspace/ext2_blob.h tests/userspace/ext2_blob.h.tmp
	$(MAKE) -C runtime/crt clean
	$(MAKE) -C runtime/libatlas clean
	$(MAKE) -C runtime/libc clean
	$(MAKE) -C tests/userspace_apps clean

clean-aether:
	@if [ -f runtime/ld/Makefile ]; then \
		$(MAKE) -C runtime/ld clean PLATFORM=atlas ARCH=i386; \
	fi
