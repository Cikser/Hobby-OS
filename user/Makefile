ARCH := riscv64-unknown-elf
CC   := $(ARCH)-gcc
LD   := $(ARCH)-ld

ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
LIBC_DIR := $(ROOT_DIR)/libc

MUSL_CC := $(LIBC_DIR)/bin/riscv64-linux-musl-gcc
MUSL_FLAGS := -static -march=rv64gc -mabi=lp64d

test.elf: test.c
	@if [ ! -x "$(MUSL_CC)" ]; then \
		echo "musl toolchain not found at $(MUSL_CC)"; \
		echo "run: ./scripts/install_musl.sh"; \
		exit 1; \
	fi
	$(MUSL_CC) $(MUSL_FLAGS) -o test.elf test.c

shell.elf: ../shell/shell
	@cp ../shell/shell shell.elf

tcc.elf: ../tcc/build/target/tcc
	@cp ../tcc/build/target/tcc tcc.elf

usr.tar: ../tcc/usr/lib/tcc/libtcc1.a
	@tar -cf usr.tar -C ../tcc/usr include lib share

ldso.elf: ../libc/riscv64-linux-musl/lib/libc.so
	@$(LIBC_DIR)/bin/riscv64-linux-musl-strip -o ldso.elf ../libc/riscv64-linux-musl/lib/libc.so

nano.elf: ../nano/build-nano/src/nano
	@$(LIBC_DIR)/bin/riscv64-linux-musl-strip -o nano.elf ../nano/build-nano/src/nano

clean:
	rm -f *.o *.elf *.tar