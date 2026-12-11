#!/usr/bin/env bash
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXTERNAL_DIR="$PROJECT_DIR/extern"
LIBC_DIR="$EXTERNAL_DIR/libc"
SYSROOT="$LIBC_DIR/riscv64-linux-musl"
TCC_DIR="$EXTERNAL_DIR/tcc"
SRC_DIR="$TCC_DIR/tinycc-src"
BUILD_DIR="$TCC_DIR/build"
ROOT_DIR="$TCC_DIR/usr"
USER_ELF="$PROJECT_DIR/user/tcc.elf"
USER_USR="$PROJECT_DIR/user/usr.tar"

TCC_REF="${TCC_REF:-79ba990875c3c316f8cd06672896063e38f40887}"
TCC_REPOS="https://github.com/TinyCC/tinycc.git https://repo.or.cz/tinycc.git"
HOST_CC="${HOST_CC:-gcc}"
CROSS="riscv64-linux-musl-"

echo "==> Starting TinyCC build and setup..."

if [ ! -f "$LIBC_DIR/bin/${CROSS}gcc" ]; then
  echo "Error: Compiler not found at: $LIBC_DIR/bin/${CROSS}gcc"
  echo "Run: ./scripts/install_musl.sh"
  exit 1
fi

if [ ! -f "$SYSROOT/lib/libc.a" ] || [ ! -f "$SYSROOT/include/stdio.h" ]; then
  echo "Error: musl sysroot is incomplete at: $SYSROOT"
  exit 1
fi

for tool in git make "$HOST_CC"; do
  if ! command -v "$tool" > /dev/null 2>&1; then
    echo "Error: host tool not found: $tool"
    exit 1
  fi
done

export PATH="$LIBC_DIR/bin:$PATH"

mkdir -p "$TCC_DIR"

if [ ! -d "$SRC_DIR/.git" ]; then
  echo "==> Initializing TinyCC source tree in $SRC_DIR..."
  rm -rf "$SRC_DIR"
  git init -q "$SRC_DIR"
fi

echo "==> Fetching TinyCC $TCC_REF..."
FETCHED=0
for repo in $TCC_REPOS; do
  if git -C "$SRC_DIR" fetch -q --depth 1 "$repo" "$TCC_REF"; then
    FETCHED=1
    break
  fi
  echo "Repository unreachable: $repo, trying next one..."
done

if [ "$FETCHED" -ne 1 ]; then
  echo "Error: could not fetch TinyCC $TCC_REF from any repository."
  exit 1
fi

git -C "$SRC_DIR" checkout -q --force FETCH_HEAD
git -C "$SRC_DIR" clean -q -fdx

echo "==> Patching the TinyCC linker for the absolute HI20/LO12 relocations used by musl's libc.a..."
git -C "$SRC_DIR" apply - << 'PATCH'
diff --git a/riscv64-link.c b/riscv64-link.c
index 48ae785..882f46c 100644
--- a/riscv64-link.c
+++ b/riscv64-link.c
@@ -55,6 +55,9 @@ ST_FUNC int code_reloc (int reloc_type)
     case R_RISCV_SUB_ULEB128:
     case R_RISCV_TPREL_HI20:
     case R_RISCV_TPREL_LO12_I:
+    case R_RISCV_HI20:
+    case R_RISCV_LO12_I:
+    case R_RISCV_LO12_S:
         return 0;
 
     case R_RISCV_CALL_PLT:
@@ -106,6 +109,9 @@ ST_FUNC int gotplt_entry_type (int reloc_type)
 
     case R_RISCV_TPREL_HI20:
     case R_RISCV_TPREL_LO12_I:
+    case R_RISCV_HI20:
+    case R_RISCV_LO12_I:
+    case R_RISCV_LO12_S:
         return NO_GOTPLT_ENTRY;
     }
     return -1;
@@ -284,6 +290,22 @@ ST_FUNC void relocate(TCCState *s1, ElfW_Rel *rel, int type, unsigned char *ptr,
                        | ((off32 & 0x01f) << 7));
         return;
 
+    case R_RISCV_HI20:
+        if ((int64_t)(val + 0x800) != (int32_t)(val + 0x800))
+          tcc_error_noabort("R_RISCV_HI20 relocation failed (val=%lx)", (long)val);
+        write32le(ptr, (read32le(ptr) & 0xfff)
+                       | ((val + 0x800) & 0xfffff000));
+        return;
+    case R_RISCV_LO12_I:
+        write32le(ptr, (read32le(ptr) & 0xfffff)
+                       | ((val & 0xfff) << 20));
+        return;
+    case R_RISCV_LO12_S:
+        write32le(ptr, (read32le(ptr) & ~0xfe000f80)
+                       | ((val & 0xfe0) << 20)
+                       | ((val & 0x01f) << 7));
+        return;
+
     case R_RISCV_RVC_BRANCH:
         off64 = (val - addr);
         if ((off64 + (1 << 8)) & ~(uint64_t)0x1fe)
PATCH

rm -rf "$BUILD_DIR" "$ROOT_DIR"
mkdir -p "$BUILD_DIR/host" "$BUILD_DIR/target"

echo "==> Building the riscv64 cross compiler and libtcc1.a on the host..."
cd "$BUILD_DIR/host"
"$SRC_DIR/configure" --source-path="$SRC_DIR" --cc="$HOST_CC" > configure.log
make -j"$(nproc)" cross-riscv64 ROOT-riscv64="$SYSROOT" > make.log

if [ ! -f riscv64-tcc ] || [ ! -f riscv64-libtcc1.a ]; then
  echo "Error: riscv64-tcc or riscv64-libtcc1.a was not built, see $BUILD_DIR/host/make.log"
  exit 1
fi

echo "==> Compiling TinyCC for riscv64 with musl (dynamic, no-PIE)..."
cd "$BUILD_DIR/target"
"$SRC_DIR/configure" \
  --source-path="$SRC_DIR" \
  --cpu=riscv64 \
  --cross-prefix="$CROSS" \
  --prefix=/usr \
  --config-musl \
  --config-backtrace=no \
  --config-bcheck=no \
  --sysincludepaths="{B}/include:/usr/include" \
  --libpaths="{B}:/usr/lib" \
  --crtprefix=/usr/lib \
  --extra-cflags="-O2 -march=rv64gc -mabi=lp64d -fno-pie" \
  --extra-ldflags="-no-pie" > configure.log

make c2str.exe CC="$HOST_CC" > make.log
make -j"$(nproc)" tcc >> make.log

if [ ! -f tcc ]; then
  echo "Error: TinyCC was not compiled successfully, see $BUILD_DIR/target/make.log"
  exit 1
fi

echo "==> Copying the TinyCC binary to $USER_ELF..."
cp "$BUILD_DIR/target/tcc" "$USER_ELF"

echo "==> Installing into $ROOT_DIR..."
mkdir -p "$ROOT_DIR/bin" "$ROOT_DIR/lib/tcc/include" "$ROOT_DIR/include" "$ROOT_DIR/share/examples"

"${CROSS}strip" -o "$ROOT_DIR/bin/tcc" "$BUILD_DIR/target/tcc"
cp "$SRC_DIR"/include/*.h "$ROOT_DIR/lib/tcc/include/"
cp "$BUILD_DIR/host/riscv64-libtcc1.a" "$ROOT_DIR/lib/tcc/libtcc1.a"

echo "==> Copying the musl sysroot (headers without the GCC-only ones, crt files, libc.a)..."
(cd "$SYSROOT/include" && tar cf - \
    --exclude=./c++ \
    --exclude=./float.h \
    --exclude=./stdalign.h \
    --exclude=./stdarg.h \
    --exclude=./stdbool.h \
    --exclude=./stddef.h \
    --exclude=./stdnoreturn.h \
    --exclude=./stdc-predef.h .) | tar --no-same-owner -xf - -C "$ROOT_DIR/include"

ln -s ../../lib/libc.so "$ROOT_DIR/lib/libc.so"

for f in crt1.o crti.o crtn.o libc.a libm.a libdl.a libpthread.a librt.a libutil.a libcrypt.a libresolv.a libxnet.a; do
  cp "$SYSROOT/lib/$f" "$ROOT_DIR/lib/$f"
done

cat > "$ROOT_DIR/share/examples/hello.c" << 'EOF'
#include <stdio.h>

int main(int argc, char **argv) {
    printf("hello from tcc, argc=%d\n", argc);
    return 0;
}
EOF

echo "==> Verifying the installed tree..."
FILE_INFO="$("${CROSS}readelf" -hlW "$ROOT_DIR/bin/tcc")"
if ! echo "$FILE_INFO" | grep -q "Type:.*EXEC" || ! echo "$FILE_INFO" | grep -q "Machine:.*RISC-V"; then
  echo "Error: $ROOT_DIR/bin/tcc is not a RISC-V ET_EXEC binary."
  exit 1
fi
if ! echo "$FILE_INFO" | grep -q "Requesting program interpreter: /lib/ld-musl-riscv64.so.1"; then
  echo "Error: $ROOT_DIR/bin/tcc is not dynamically linked against /lib/ld-musl-riscv64.so.1."
  exit 1
fi

SMOKE_DIR="$BUILD_DIR/smoke"
mkdir -p "$SMOKE_DIR"
"$BUILD_DIR/host/riscv64-tcc" \
  -static -nostdinc -nostdlib \
  -B"$ROOT_DIR/lib/tcc" \
  -I"$ROOT_DIR/lib/tcc/include" -I"$ROOT_DIR/include" \
  "$ROOT_DIR/lib/crt1.o" "$ROOT_DIR/lib/crti.o" \
  "$ROOT_DIR/share/examples/hello.c" \
  "$ROOT_DIR/lib/libc.a" "$ROOT_DIR/lib/tcc/libtcc1.a" "$ROOT_DIR/lib/crtn.o" \
  -o "$SMOKE_DIR/hello"

SMOKE_INFO="$("${CROSS}readelf" -hlW "$SMOKE_DIR/hello")"
if ! echo "$SMOKE_INFO" | grep -q "Type:.*EXEC" || echo "$SMOKE_INFO" | grep -qE "INTERP|DYNAMIC"; then
  echo "Error: the smoke test program is not a static ET_EXEC binary."
  exit 1
fi
echo "==> Smoke test: riscv64-tcc linked a static hello world against the installed tree."

"$BUILD_DIR/host/riscv64-tcc" \
  -nostdinc -nostdlib \
  -B"$ROOT_DIR/lib/tcc" \
  -I"$ROOT_DIR/lib/tcc/include" -I"$ROOT_DIR/include" \
  -Wl,-dynamic-linker=/lib/ld-musl-riscv64.so.1 \
  "$ROOT_DIR/lib/crt1.o" "$ROOT_DIR/lib/crti.o" \
  "$ROOT_DIR/share/examples/hello.c" \
  "$SYSROOT/lib/libc.so" "$ROOT_DIR/lib/tcc/libtcc1.a" "$ROOT_DIR/lib/crtn.o" \
  -o "$SMOKE_DIR/hello_dyn"

SMOKE_DYN_INFO="$("${CROSS}readelf" -dlW "$SMOKE_DIR/hello_dyn")"
if ! echo "$SMOKE_DYN_INFO" | grep -q "Requesting program interpreter: /lib/ld-musl-riscv64.so.1" || ! echo "$SMOKE_DYN_INFO" | grep -q "Shared library: \[libc.so\]"; then
  echo "Error: the dynamic smoke test program does not use /lib/ld-musl-riscv64.so.1 and libc.so."
  exit 1
fi
echo "==> Smoke test: riscv64-tcc linked a dynamic hello world against musl's libc.so."

echo "==> Packing the guest /usr tree into $USER_USR..."
tar -cf "$USER_USR" -C "$ROOT_DIR" include lib share

echo "==> Build successful!"
echo "    disk image tcc:  $USER_ELF"
echo "    disk image /usr: $USER_USR"
echo "    tcc binary:      $ROOT_DIR/bin/tcc"
echo "    support files:   $ROOT_DIR/lib (crt files, libc.a, libc.so link, tcc/libtcc1.a, tcc/include)"
echo "    musl headers:    $ROOT_DIR/include"
echo "    The tree under $ROOT_DIR mirrors /usr in the guest."
