CC      ?= gcc
OBJCOPY ?= objcopy
CFLAGS  ?= -O2 -g

HOST_FLAGS  := -std=gnu11 -Wall -Wextra -Wshadow -Iinclude
GUEST_FLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Iinclude \
               -ffreestanding -fno-pie -fno-stack-protector -mno-red-zone \
               -mgeneral-regs-only -fcf-protection=none \
               -fno-asynchronous-unwind-tables -fno-omit-frame-pointer \
               -fno-tree-loop-distribute-patterns
GUEST_LINK  := -nostdlib -static -no-pie -Wl,--build-id=none \
               -Wl,-z,max-page-size=4096 -T testos/linker.ld

CORE_SRC   := $(wildcard core/*.c)
TESTOS_OBJ := $(patsubst testos/%,build/%.o,testos/boot.S testos/lib.c \
                testos/interrupts.c testos/memory.c testos/disk.c \
                testos/disktest.c testos/selftest.c testos/main.c)

.PHONY: all run linux guest test fuzz clean
all: vmm-run build/testos.bin

vmm-run: $(CORE_SRC) $(wildcard core/*.h) include/vmm_abi.h
	$(CC) $(HOST_FLAGS) $(CFLAGS) -pthread -o $@ $(CORE_SRC) $(LDFLAGS)

build:
	mkdir -p build

build/%.S.o: testos/%.S | build
	$(CC) $(GUEST_FLAGS) -c -o $@ $<

build/%.c.o: testos/%.c testos/kernel.h include/vmm_abi.h | build
	$(CC) $(GUEST_FLAGS) -c -o $@ $<

build/testos.elf: $(TESTOS_OBJ) testos/linker.ld
	$(CC) $(GUEST_LINK) -o $@ $(TESTOS_OBJ)

build/mkimage: testos/mkimage.c include/vmm_abi.h | build
	$(CC) $(HOST_FLAGS) -O2 -o $@ $<

build/testos.bin: build/testos.elf build/mkimage
	$(OBJCOPY) -O binary $< $@.tmp
	./build/mkimage $@.tmp
	mv $@.tmp $@

run: all
	./vmm-run --kernel build/testos.bin --cmd selftest

# Boot Linux and open a shell in it. Files in /disk are kept in disk.img.
linux: vmm-run disk.img
	@test -f guest/out/bzImage || { echo "run 'make guest' first"; exit 1; }
	./vmm-run --kernel guest/out/bzImage --mem 256M \
	          --initrd guest/out/initramfs.cpio.gz --disk disk.img

# An empty 256 MB disk with a file system. It takes space only when used.
disk.img:
	truncate -s 256M $@.tmp
	PATH="$$PATH:/usr/sbin:/sbin" mkfs.ext4 -q -F $@.tmp
	mv $@.tmp $@

# Build the Linux kernel and root system for the VM. See guest/build.sh.
guest:
	bash guest/build.sh

test: all
	bash tests/m1.sh
	bash tests/m2.sh
	bash tests/m3.sh
	bash tests/m4.sh

# The hypervisor with checks for memory errors, attacked for some minutes.
MINUTES ?= 60
build/vmm-run-checked: $(CORE_SRC) $(wildcard core/*.h) include/vmm_abi.h | build
	$(CC) $(HOST_FLAGS) -O1 -g -fsanitize=address,undefined \
	      -fno-sanitize-recover=all -pthread -o $@ $(CORE_SRC)

fuzz: build/testos.bin build/vmm-run-checked
	bash tests/fuzz.sh $(MINUTES)

clean:
	rm -rf vmm-run build
