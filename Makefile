CC      ?= gcc
OBJCOPY ?= objcopy
CFLAGS  ?= -O2 -g

HOST_FLAGS  := -std=gnu11 -Wall -Wextra -Wshadow -Iinclude -Icommon -Icore -Icli -Idetect -Ilab
GUEST_FLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Iinclude \
               -ffreestanding -fno-pie -fno-stack-protector -mno-red-zone \
               -mgeneral-regs-only -fcf-protection=none \
               -fno-asynchronous-unwind-tables -fno-omit-frame-pointer \
               -fno-tree-loop-distribute-patterns
GUEST_LINK  := -nostdlib -static -no-pie -Wl,--build-id=none \
               -Wl,-z,max-page-size=4096 -T testos/linker.ld

CORE_SRC   := $(wildcard core/*.c) common/json.c common/saved.c common/cluster.c common/secure.c
CLI_SRC    := $(wildcard cli/*.c lab/*.c detect/*.c) common/json.c common/saved.c common/cluster.c common/secure.c
HEADERS    := $(wildcard core/*.h cli/*.h common/*.h lab/*.h detect/*.h) include/vmm_abi.h
TESTOS_OBJ := $(patsubst testos/%,build/%.o,testos/boot.S testos/lib.c \
                testos/interrupts.c testos/memory.c testos/virtio.c \
                testos/disk.c testos/net.c testos/disktest.c \
                testos/nettest.c testos/abuse.c testos/selftest.c \
                testos/main.c)

.PHONY: all menu run linux guest test test-lab fuzz debian test-apps compare soak model-data install uninstall clean

# The window is optional, because it needs a package that not everybody has.
GUI_PACKAGES := gtk+-3.0 webkit2gtk-4.1
GUI := $(shell pkg-config --exists $(GUI_PACKAGES) 2>/dev/null && echo vmm-gui)
all: vmm-run vmm build/testos.bin $(GUI)
ifeq ($(GUI),)
	@echo "There is no window (vmm-gui). For it: sudo apt install libwebkit2gtk-4.1-dev"
endif

vmm-gui: gui/vmm-gui.c
	$(CC) -std=gnu11 -Wall -Wextra -Wshadow $(CFLAGS) \
	      $$(pkg-config --cflags $(GUI_PACKAGES)) -o $@ $< $(LDFLAGS) \
	      $$(pkg-config --libs $(GUI_PACKAGES))

vmm-run: $(CORE_SRC) $(HEADERS)
	$(CC) $(HOST_FLAGS) $(CFLAGS) -pthread -o $@ $(CORE_SRC) $(LDFLAGS) -lssl -lcrypto

vmm: $(CLI_SRC) $(HEADERS) cli/dashboard.html
	$(CC) $(HOST_FLAGS) $(CFLAGS) -pthread -o $@ $(CLI_SRC) $(LDFLAGS) -lm -lssl -lcrypto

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

test: all build/netcheck build/damage build/vmm-run-checked build/vmm-checked \
      build/faults/vmm-run build/faults/vmm build/ruletest build/modeltest build/securetest build/sandbox
	bash tests/m1.sh
	bash tests/m2.sh
	bash tests/m3.sh
	bash tests/m4.sh
	bash tests/m5.sh
	bash tests/m6.sh
	bash tests/m7.sh
	bash tests/m9-rules.sh
	bash tests/m10.sh
	bash tests/m11.sh
	bash tests/m11b.sh

# A small program that runs in the VM and on the host, to test the network.
build/netcheck: tests/netcheck.c | build
	$(CC) $(HOST_FLAGS) -O2 -static -pthread -o $@ $<

# Damages saved VMs, to test that they are refused.
build/damage: tests/damage.c common/saved.c common/saved.h | build
	$(CC) $(HOST_FLAGS) -O2 -o $@ tests/damage.c common/saved.c

# Measures the hosts of the lab.
build/labprobe: tests/labprobe.c | build
	$(CC) $(HOST_FLAGS) -O2 -pthread -o $@ $<

# The rules and the policy for sick hosts, with invented hosts. It is built with
# checks for memory errors, because it also reads damaged reports.
build/ruletest: tests/ruletest.c $(wildcard detect/*.c) detect/detect.h | build
	$(CC) $(HOST_FLAGS) -O2 -g -fsanitize=address,undefined \
	      -fno-sanitize-recover=all -o $@ tests/ruletest.c \
	      $(wildcard detect/*.c) -lm

# The fault lab, and sick hosts in it. This needs root rights, so it is not part
# of "make test".
test-lab: all build/netcheck build/labprobe
	bash tests/m8.sh
	bash tests/m9.sh

# The model: customers for the apps, and recorded reports for the real rules.
build/load: ml/load.c | build
	$(CC) $(HOST_FLAGS) -O2 -pthread -o $@ $< -lm

build/replay: ml/replay.c $(wildcard detect/*.c) detect/detect.h | build
	$(CC) $(HOST_FLAGS) -O2 -o $@ ml/replay.c $(wildcard detect/*.c) -lm

build/modeltest: tests/modeltest.c $(wildcard detect/*.c) detect/detect.h | build
	$(CC) $(HOST_FLAGS) -O2 -o $@ tests/modeltest.c $(wildcard detect/*.c) -lm

# Encrypted connections, alone and for tests that know no TLS.
build/securetest: tests/secure.c common/secure.c common/cluster.c common/json.c $(HEADERS) | build
	$(CC) $(HOST_FLAGS) -O2 -pthread -o $@ tests/secure.c common/secure.c \
	      common/cluster.c common/json.c -lssl -lcrypto

build/sandbox: tests/sandbox.c core/sandbox.c core/sandbox.h | build
	$(CC) $(HOST_FLAGS) -O2 -pthread -o $@ tests/sandbox.c core/sandbox.c

# Collects the data for the model in the fault lab. This takes 2.5 hours. See
# ml/run.sh.
model-data: all build/load
	bash ml/run.sh

# Measures disk and network, in our VMs and in those of QEMU.
build/bench: tests/bench.c | build
	$(CC) $(HOST_FLAGS) -O2 -static -pthread -o $@ $<

# A disk image with Debian, Redis, Nginx and PostgreSQL. See guest/debian.sh.
debian:
	sudo --preserve-env=SIZE,PACKAGES,SSH_KEY,DISTRO,MIRROR \
	     bash guest/debian.sh

# The release tests of v0.2. They take longer than "make test".
test-apps: all
	bash tests/own-network.sh bash tests/apps.sh

compare: all build/bench
	bash tests/own-network.sh python3 tests/compare.py

soak: all build/netcheck
	MINUTES=$(MINUTES) bash tests/own-network.sh bash tests/soak.sh

# The hypervisor with checks for memory errors, attacked for some minutes.
MINUTES ?= 60
build/vmm-run-checked: $(CORE_SRC) $(HEADERS) | build
	$(CC) $(HOST_FLAGS) -O1 -g -fsanitize=address,undefined \
	      -fno-sanitize-recover=all -pthread -o $@ $(CORE_SRC) -lssl -lcrypto

build/vmm-checked: $(CLI_SRC) $(HEADERS) cli/dashboard.html | build
	$(CC) $(HOST_FLAGS) -O1 -g -fsanitize=address,undefined \
	      -fno-sanitize-recover=all -pthread -o $@ $(CLI_SRC) -lm -lssl -lcrypto

# A hypervisor that can be broken at exact points. Only for the tests.
build/faults/vmm-run: $(CORE_SRC) $(HEADERS) | build
	mkdir -p build/faults
	$(CC) $(HOST_FLAGS) $(CFLAGS) -DVMM_FAULTS -pthread -o $@ $(CORE_SRC) -lssl -lcrypto

build/faults/vmm: vmm | build
	mkdir -p build/faults
	cp vmm $@

fuzz: all build/vmm-run-checked build/vmm-checked build/damage
	bash tests/fuzz.sh $(MINUTES)

# Afterwards, "vmm" works in every folder. Needs sudo for /usr/local.
PREFIX ?= /usr/local
SHARE  := $(PREFIX)/share
ICONS  := $(SHARE)/icons/hicolor/scalable/apps
install:
	@test -x vmm && test -x vmm-run && test -f guest/out/bzImage || \
		{ echo "run 'make' and 'make guest' first"; exit 1; }
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib/vmm
	install -m 755 vmm vmm-run $(DESTDIR)$(PREFIX)/bin
	install -m 644 guest/out/bzImage guest/out/initramfs.cpio.gz ml/forest.model \
		$(DESTDIR)$(PREFIX)/lib/vmm

	@test ! -x vmm-gui || { set -e; \
		install -d $(DESTDIR)$(SHARE)/applications $(DESTDIR)$(ICONS); \
		install -m 755 vmm-gui $(DESTDIR)$(PREFIX)/bin; \
		install -m 644 gui/vmm.desktop $(DESTDIR)$(SHARE)/applications; \
		install -m 644 gui/vmm.svg $(DESTDIR)$(ICONS); }

# An icon in the menu of this user, for vmm-gui in this folder. No sudo needed.
MENU := $(or $(XDG_DATA_HOME),$(HOME)/.local/share)
menu: vmm vmm-gui
	install -d "$(MENU)/applications" "$(MENU)/icons/hicolor/scalable/apps"
	install -m 644 gui/vmm.svg "$(MENU)/icons/hicolor/scalable/apps"
	sed 's|^Exec=.*|Exec="$(CURDIR)/vmm-gui"|' gui/vmm.desktop \
		> "$(MENU)/applications/vmm.desktop"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/vmm-gui \
		$(DESTDIR)$(SHARE)/applications/vmm.desktop $(DESTDIR)$(ICONS)/vmm.svg
	rm -f $(DESTDIR)$(PREFIX)/bin/vmm $(DESTDIR)$(PREFIX)/bin/vmm-run
	rm -rf $(DESTDIR)$(PREFIX)/lib/vmm

clean:
	rm -rf vmm-run vmm vmm-gui build
