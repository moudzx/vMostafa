CC     ?= gcc
CFLAGS ?= -std=gnu11 -O2 -g -Wall -Wextra -Wshadow

vmm-run: core/main.c
	$(CC) $(CFLAGS) -o $@ $<

.PHONY: run test clean
run: vmm-run
	./vmm-run hello

test: vmm-run
	bash tests/m1.sh

clean:
	rm -f vmm-run
