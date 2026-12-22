# Kern build. Needs: Rust (with the rust-src component), xorriso, git, make, curl, gcc.
# Optional: qemu-system-x86_64 and OVMF to test without real hardware.

LIMINE_VERSION := v11.4.1-binary
MUSL_VERSION   := 1.2.5
MUSL_SHA256    := a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4
# Ported software, built against musl like the C programs.
LUA_VERSION    := 5.4.7
LUA_SHA256     := 9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
PROGRAMS       := init hello spin crash selftest ls cat mkdir rm echo ps sleep kill date wc mv df env
# C programs (user/c/NAME.c), built against musl.
C_PROGRAMS     := chello ctest
# Software from elsewhere, built by its own rule below.
PORTS          := lua
ISO            := kern.iso
TEST_ISO       := kern-test.iso
DISK           := disk.img
DISK_MIB       := 64
# Boot entry tweaks for the test ISO: no menu delay, selftest as pid 1, and
# QEMU exits with its result.
TEST_CMDLINE   := init=selftest qemu-exit

# Lets a stable toolchain use -Z build-std (core/alloc for a bare-metal target).
export RUSTC_BOOTSTRAP := 1

KERNEL   := kernel/target/x86_64-unknown-none/release/kern
# Staging area for the initramfs (unpacked into / at boot).
INITRD   := build/initrd
USER_DIR := user/target/x86_64-kern-user/release
# musl, ported to Kern: libc/overlay replaces its system-call layer (see
# libc/overlay/src/kern/syscall.c). musl-gcc wraps the host's gcc.
MUSL     := musl/install
MUSL_GCC := $(MUSL)/bin/musl-gcc
C_DIR    := build/c
# Baseline x86-64 whatever the host compiler defaults to (Ubuntu 26.04's
# targets x86-64-v3): Kern enables SSE but not AVX, so a VEX instruction is
# an invalid opcode there.
C_ARCH   := -march=x86-64 -mtune=generic
C_FLAGS  := -static -no-pie -O2 -Wall -Wextra $(C_ARCH)
OVMF     ?= $(firstword $(wildcard /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/x64/OVMF.4m.fd /usr/share/OVMF/OVMF_CODE_4M.fd))

.PHONY: all kernel user libc iso run run-uefi test clean distclean
all: $(ISO)

kernel:
	cd kernel && cargo build --release

user:
	cd user && cargo build --release

limine/limine:
	rm -rf limine
	git clone --depth 1 --branch $(LIMINE_VERSION) https://github.com/limine-bootloader/limine.git limine
	$(MAKE) -C limine

musl/musl-$(MUSL_VERSION).tar.gz:
	mkdir -p musl
	# Debian's copy is the same file; the checksum covers either source.
	curl -sSfL --connect-timeout 20 -o $@.part https://musl.libc.org/releases/musl-$(MUSL_VERSION).tar.gz || \
	  curl -sSfL --connect-timeout 20 -o $@.part https://deb.debian.org/debian/pool/main/m/musl/musl_$(MUSL_VERSION).orig.tar.gz
	echo "$(MUSL_SHA256)  $@.part" | sha256sum -c --quiet
	mv $@.part $@

musl/src/config.mak: musl/musl-$(MUSL_VERSION).tar.gz
	rm -rf musl/src && mkdir -p musl/src
	tar xzf $< -C musl/src --strip-components=1
	cd musl/src && ./configure --prefix=$(CURDIR)/$(MUSL) --disable-shared CC=gcc CFLAGS="$(C_ARCH)" >/dev/null

$(MUSL)/lib/libc.a: musl/src/config.mak $(shell find libc/overlay -type f)
	cp -r libc/overlay/. musl/src/
	$(MAKE) -C musl/src install >/dev/null

libc: $(MUSL)/lib/libc.a

# Lua: the interpreter (every source file but the compiler, luac.c), with
# the POSIX features musl gives it.
lua/lua-$(LUA_VERSION).tar.gz:
	mkdir -p lua
	curl -sSfL --connect-timeout 20 -o $@.part https://www.lua.org/ftp/lua-$(LUA_VERSION).tar.gz || \
	  curl -sSfL --connect-timeout 20 -o $@.part https://deb.debian.org/debian/pool/main/l/lua5.4/lua5.4_$(LUA_VERSION).orig.tar.gz
	echo "$(LUA_SHA256)  $@.part" | sha256sum -c --quiet
	mv $@.part $@

lua/src/lua.c: lua/lua-$(LUA_VERSION).tar.gz
	rm -rf lua/src && mkdir -p lua/src
	tar xzf $< -C lua/src --strip-components=2 lua-$(LUA_VERSION)/src
	touch $@

$(C_DIR)/lua: lua/src/lua.c $(MUSL)/lib/libc.a
	mkdir -p $(C_DIR)
	$(MUSL_GCC) -static -no-pie -O2 $(C_ARCH) -DLUA_USE_POSIX -o $@ \
		$(filter-out lua/src/luac.c,$(wildcard lua/src/*.c)) -lm

$(C_DIR)/%: user/c/%.c $(MUSL)/lib/libc.a
	mkdir -p $(C_DIR)
	$(MUSL_GCC) $(C_FLAGS) -o $@ $<

# $(call make_iso,OUTPUT,COMMAND): stage everything in iso_root, run COMMAND
# (to adjust the staged limine.conf), then write a hybrid BIOS/UEFI ISO.
# Programs go into /bin of the initramfs, a ustar archive Limine loads;
# init, the shell, is there as sh too. Lua scripts go into /lib/lua.
define make_iso
	rm -rf iso_root $(INITRD)
	mkdir -p iso_root/boot/limine iso_root/EFI/BOOT $(INITRD)/bin
	cp $(KERNEL) iso_root/boot/kernel
	for p in $(PROGRAMS); do cp $(USER_DIR)/$$p $(INITRD)/bin/$$p; done
	for p in $(C_PROGRAMS) $(PORTS); do cp $(C_DIR)/$$p $(INITRD)/bin/$$p; done
	cp $(USER_DIR)/init $(INITRD)/bin/sh  # the shell, for sh -c (system, popen)
	mkdir -p $(INITRD)/lib/lua && cp user/lua/*.lua $(INITRD)/lib/lua/
	tar --format=ustar --owner=0 --group=0 --numeric-owner -cf iso_root/boot/initrd.tar -C $(INITRD) bin lib
	cp limine.conf limine/limine-bios.sys limine/limine-bios-cd.bin limine/limine-uefi-cd.bin iso_root/boot/limine/
	cp limine/BOOTX64.EFI limine/BOOTIA32.EFI iso_root/EFI/BOOT/
	$(2)
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(1) 2>/dev/null
	./limine/limine bios-install $(1) >/dev/null 2>&1
endef

C_BINS := $(addprefix $(C_DIR)/,$(C_PROGRAMS) $(PORTS))

LUA_SCRIPTS := $(wildcard user/lua/*.lua)

$(ISO): kernel user $(C_BINS) $(LUA_SCRIPTS) limine/limine limine.conf
	$(call make_iso,$(ISO),true)
	@echo "Built $(ISO). Write it to a USB stick (dd / Rufus in DD mode) to boot real hardware."

$(TEST_ISO): kernel user $(C_BINS) $(LUA_SCRIPTS) limine/limine limine.conf
	$(call make_iso,$(TEST_ISO),sed -i -e 's/^timeout:.*/timeout: 0/' \
		-e 's|^\(    path: .*\)|\1\n    cmdline: $(TEST_CMDLINE)|' iso_root/boot/limine/limine.conf)

# Boots both ISOs in QEMU; see tests/run.py.
test: $(ISO) $(TEST_ISO)
	python3 tests/run.py $(ISO) $(TEST_ISO)

# The disk `make run` attaches as an NVMe SSD, mounted at /disk. Created once
# and then kept: it holds your files. Delete it to start over.
$(DISK):
	python3 tools/kfs.py mkfs $(DISK) $(DISK_MIB)

QEMU_DISK := -drive file=$(DISK),format=raw,if=none,id=disk -device nvme,serial=kern,drive=disk

# Legacy BIOS boot in QEMU
run: $(ISO) $(DISK)
	qemu-system-x86_64 -M q35 -m 512M -smp 4 -cdrom $(ISO) $(QEMU_DISK) -serial stdio

# UEFI boot in QEMU (closer to modern laptops)
run-uefi: $(ISO) $(DISK)
	qemu-system-x86_64 -M q35 -m 512M -smp 4 -bios $(OVMF) -cdrom $(ISO) $(QEMU_DISK) -serial stdio

clean:
	rm -rf iso_root build $(ISO) $(TEST_ISO)
	cd kernel && cargo clean
	cd user && cargo clean

distclean: clean
	rm -rf limine musl lua
