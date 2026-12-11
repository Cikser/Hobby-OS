#!/usr/bin/env bash
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXTERNAL_DIR="$PROJECT_DIR/extern"
LIBC_DIR="$EXTERNAL_DIR/libc"
SYSROOT="$LIBC_DIR/riscv64-linux-musl"
USER_ELF="$PROJECT_DIR/user/ldso.elf"
CROSS="riscv64-linux-musl-"

echo "==> Starting dynamic linker setup..."

if [ ! -f "$LIBC_DIR/bin/${CROSS}gcc" ]; then
  echo "Error: Compiler not found at: $LIBC_DIR/bin/${CROSS}gcc"
  echo "Run: ./scripts/install_musl.sh"
  exit 1
fi

if [ ! -f "$SYSROOT/lib/libc.so" ]; then
  echo "Error: shared musl libc not found at: $SYSROOT/lib/libc.so"
  echo "Run: ./scripts/install_musl.sh"
  exit 1
fi

export PATH="$LIBC_DIR/bin:$PATH"

echo "==> Verifying $SYSROOT/lib/libc.so..."
HEADER="$(${CROSS}readelf -h "$SYSROOT/lib/libc.so")"
SYMBOLS="$(${CROSS}readelf --dyn-syms -W "$SYSROOT/lib/libc.so")"

if ! echo "$HEADER" | grep -q "Type:.*DYN"; then
  echo "Error: libc.so is not a shared object (ET_DYN)"
  exit 1
fi
if ! echo "$HEADER" | grep -q "Machine:.*RISC-V"; then
  echo "Error: libc.so is not a RISC-V binary"
  exit 1
fi
if echo "$HEADER" | grep -q "Entry point address:.*0x0$"; then
  echo "Error: libc.so has no entry point, so it cannot act as the dynamic linker"
  exit 1
fi
if ! echo "$SYMBOLS" | grep -qw "dlopen"; then
  echo "Error: libc.so does not export dlopen"
  exit 1
fi

echo "==> Installing user/ldso.elf..."
${CROSS}strip -o "$USER_ELF" "$SYSROOT/lib/libc.so"

file "$USER_ELF"
ls -l "$USER_ELF"
echo "==> Done. Binary located at: $USER_ELF (installed as /lib/libc.so, with /lib/ld-musl-riscv64.so.1 linked to it)"
