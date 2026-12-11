ARCH := riscv64-unknown-elf
CC   := $(ARCH)-gcc
LD   := $(ARCH)-ld

ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
EXTERNAL_DIR := $(ROOT_DIR)/external
LIBC_DIR := $(EXTERNAL_DIR)/libc

MUSL_CC := $(LIBC_DIR)/bin/riscv64-linux-musl-gcc
MUSL_FLAGS := -no-pie -march=rv64gc -mabi=lp64d

test.elf: test.c
	@if [ ! -x "$(MUSL_CC)" ]; then \
		echo "musl toolchain not found at $(MUSL_CC)"; \
		echo "run: ./scripts/install_musl.sh"; \
		exit 1; \
	fi
	$(MUSL_CC) $(MUSL_FLAGS) -o test.elf test.c

shell.elf: $(EXTERNAL_DIR)/shell/shell
	@cp $(EXTERNAL_DIR)/shell/shell shell.elf

tcc.elf: $(EXTERNAL_DIR)/tcc/build/target/tcc
	@cp $(EXTERNAL_DIR)/tcc/build/target/tcc tcc.elf

usr.tar: $(EXTERNAL_DIR)/tcc/usr/lib/tcc/libtcc1.a
	@tar -cf usr.tar -C $(EXTERNAL_DIR)/tcc/usr include lib share

ldso.elf: $(LIBC_DIR)/riscv64-linux-musl/lib/libc.so
	@$(LIBC_DIR)/bin/riscv64-linux-musl-strip -o ldso.elf $(LIBC_DIR)/riscv64-linux-musl/lib/libc.so

nano.elf: $(EXTERNAL_DIR)/nano/build-nano/src/nano
	@$(LIBC_DIR)/bin/riscv64-linux-musl-strip -o nano.elf $(EXTERNAL_DIR)/nano/build-nano/src/nano

clean:
	rm -f *.o *.elf *.tar