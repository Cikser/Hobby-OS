#!/usr/bin/env bash
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXTERNAL_DIR="$PROJECT_DIR/extern"
LIBC_DIR="$EXTERNAL_DIR/libc"
NANO_ROOT="$EXTERNAL_DIR/nano"
SOURCES_DIR="$NANO_ROOT/sources"
NCURSES_SRC="$NANO_ROOT/ncurses-src"
NANO_SRC="$NANO_ROOT/nano-src"
NCURSES_BUILD="$NANO_ROOT/build-ncurses"
NANO_BUILD="$NANO_ROOT/build-nano"
PREFIX="$NANO_ROOT/sysroot"
SHIM_DIR="$NANO_ROOT/shim"
USER_ELF="$PROJECT_DIR/user/nano.elf"

NCURSES_VER="${NCURSES_VER:-6.5}"
NANO_VER="${NANO_VER:-8.6}"
FALLBACKS="${FALLBACKS:-vt100,linux,xterm,xterm-256color,screen}"
CROSS="riscv64-linux-musl-"
HOST_TRIPLE="riscv64-linux-musl"
CFLAGS_COMMON="-march=rv64gc -mabi=lp64d -fno-pie -fno-PIC -O2"

echo "==> Starting nano build and setup..."

if [ ! -f "$LIBC_DIR/bin/${CROSS}gcc" ]; then
  echo "Error: Compiler not found at: $LIBC_DIR/bin/${CROSS}gcc"
  echo "Run: ./scripts/install_musl.sh"
  exit 1
fi

for tool in tic infocmp gcc make curl tar; do
  if ! command -v "$tool" > /dev/null 2>&1; then
    echo "Error: host tool not found: $tool"
    exit 1
  fi
done

for term in $(echo "$FALLBACKS" | tr ',' ' '); do
  if ! infocmp "$term" > /dev/null 2>&1; then
    echo "Error: host terminfo has no entry for: $term"
    exit 1
  fi
done

export PATH="$LIBC_DIR/bin:$PATH"

mkdir -p "$SOURCES_DIR"

download() {
  local url="$1" archive="$2"
  if [ ! -f "$SOURCES_DIR/$archive" ]; then
    echo "==> Downloading $archive..."
    curl -fL --retry 3 -o "$SOURCES_DIR/$archive.part" "$url"
    mv "$SOURCES_DIR/$archive.part" "$SOURCES_DIR/$archive"
  fi
}

download "https://ftp.gnu.org/gnu/ncurses/ncurses-${NCURSES_VER}.tar.gz" "ncurses-${NCURSES_VER}.tar.gz"
download "https://ftp.gnu.org/gnu/nano/nano-${NANO_VER}.tar.xz" "nano-${NANO_VER}.tar.xz"

echo "==> Extracting sources..."
rm -rf "$NCURSES_SRC" "$NANO_SRC" "$NCURSES_BUILD" "$NANO_BUILD" "$PREFIX"
mkdir -p "$NCURSES_SRC" "$NANO_SRC" "$NCURSES_BUILD" "$NANO_BUILD" "$PREFIX"
tar -xf "$SOURCES_DIR/ncurses-${NCURSES_VER}.tar.gz" -C "$NCURSES_SRC" --strip-components=1
tar -xf "$SOURCES_DIR/nano-${NANO_VER}.tar.xz" -C "$NANO_SRC" --strip-components=1

echo "==> Configuring ncurses (static library, wide characters, fallback terminals: $FALLBACKS)..."
cd "$NCURSES_BUILD"
"$NCURSES_SRC/configure" \
  --build="$("$NCURSES_SRC/config.guess")" \
  --host="$HOST_TRIPLE" \
  --prefix="$PREFIX" \
  --with-build-cc=gcc \
  --without-shared --without-debug --without-normal-libs-shared \
  --without-cxx --without-cxx-binding --without-ada \
  --without-progs --without-tests --without-manpages \
  --without-gpm --without-sysmouse \
  --disable-database --disable-db-install \
  --disable-stripping \
  --enable-widec --enable-overwrite \
  --with-fallbacks="$FALLBACKS" \
  --with-tic-path="$(command -v tic)" \
  --with-infocmp-path="$(command -v infocmp)" \
  CC="${CROSS}gcc" CFLAGS="$CFLAGS_COMMON" LDFLAGS="-no-pie"

echo "==> Building ncurses..."
make -j"$(nproc)"
make install.libs install.includes

echo "==> Creating linux/vt.h shim (the musl toolchain has no kernel headers)..."
mkdir -p "$SHIM_DIR/linux"
cat > "$SHIM_DIR/linux/vt.h" << 'SHIM'
#ifndef NANO_SHIM_LINUX_VT_H
#define NANO_SHIM_LINUX_VT_H

#define VT_GETSTATE 0x5603

struct vt_stat {
    unsigned short v_active;
    unsigned short v_signal;
    unsigned short v_state;
};

#endif
SHIM

echo "==> Configuring nano..."
cd "$NANO_BUILD"
"$NANO_SRC/configure" \
  --build="$("$NANO_SRC/build-aux/config.guess")" \
  --host="$HOST_TRIPLE" \
  --prefix=/usr --sysconfdir=/etc \
  --disable-nls --disable-libmagic --disable-speller --disable-dependency-tracking \
  --enable-utf8 \
  CC="${CROSS}gcc" CFLAGS="$CFLAGS_COMMON" \
  CPPFLAGS="-I$SHIM_DIR -I$PREFIX/include -I$PREFIX/include/ncursesw" \
  LDFLAGS="-no-pie -L$PREFIX/lib" \
  NCURSESW_CFLAGS="-I$PREFIX/include -I$PREFIX/include/ncursesw" \
  NCURSESW_LIBS="-L$PREFIX/lib -lncursesw"

echo "==> Building nano..."
make -j"$(nproc)"

echo "==> Installing user/nano.elf..."
cp "$NANO_BUILD/src/nano" "$USER_ELF"
"${CROSS}strip" "$USER_ELF"

if ! "${CROSS}readelf" -lW "$USER_ELF" | grep -q "Requesting program interpreter: /lib/ld-musl-riscv64.so.1"; then
  echo "Error: $USER_ELF is not dynamically linked against /lib/ld-musl-riscv64.so.1."
  exit 1
fi

file "$USER_ELF"
ls -l "$USER_ELF"
echo "==> Build successful! Binary located at: $USER_ELF"
