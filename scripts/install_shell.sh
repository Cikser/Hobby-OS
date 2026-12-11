#!/usr/bin/env bash
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXTERNAL_DIR="$PROJECT_DIR/extern"
LIBC_DIR="$EXTERNAL_DIR/libc"
SHELL_DIR="$EXTERNAL_DIR/shell/busybox-src"
TARGET_DIR="$EXTERNAL_DIR/shell"

echo "==> Starting BusyBox build and setup..."

if [ ! -f "$LIBC_DIR/bin/riscv64-linux-musl-gcc" ]; then
  echo "Error: Compiler not found at: $LIBC_DIR/bin/riscv64-linux-musl-gcc"
  exit 1
fi

export PATH="$LIBC_DIR/bin:$PATH"

if [ ! -d "$SHELL_DIR/.git" ]; then
  echo "==> Cloning BusyBox repository from GitHub mirror into $SHELL_DIR..."
  git clone --depth 1 --branch 1_36_1 https://github.com/mirror/busybox.git "$SHELL_DIR"
fi

cd "$SHELL_DIR"

echo "==> Patching top to use the alternate screen..."
git checkout -- procps/top.c
git apply - << 'PATCH'
diff --git a/procps/top.c b/procps/top.c
index ff77542..ffab73b 100644
--- a/procps/top.c
+++ b/procps/top.c
@@ -763,8 +763,11 @@ static void clearmems(void)
 #if ENABLE_FEATURE_TOP_INTERACTIVE
 static void reset_term(void)
 {
-	if (!OPT_BATCH_MODE)
+	if (!OPT_BATCH_MODE) {
+		fflush_all();
+		full_write1_str(ESC"[?1049l");
 		tcsetattr_stdin_TCSANOW(&initial_settings);
+	}
 }
 
 static void sig_catcher(int sig)
@@ -1195,6 +1198,7 @@ int top_main(int argc UNUSED_PARAM, char **argv)
 		/* Turn on unbuffered input; turn off echoing, ^C ^Z etc */
 		set_termios_to_raw(STDIN_FILENO, &initial_settings, TERMIOS_CLEAR_ISIG);
 		die_func = reset_term;
+		full_write1_str(ESC"[?1049h");
 	}
 
 	bb_signals(BB_FATAL_SIGS, sig_catcher);
PATCH

rm -f .config .config.old

echo "==> Generating allnoconfig baseline (nothing enabled)..."
make ARCH=riscv CROSS_COMPILE="riscv64-linux-musl-" allnoconfig

echo "==> Enabling required applets..."

ENABLE_SYMS="
CONFIG_SH_IS_ASH
CONFIG_SHELL_ASH
CONFIG_ASH
CONFIG_ASH_OPTIMIZE_FOR_SIZE
CONFIG_ASH_INTERNAL_GLOB
CONFIG_ASH_BASH_COMPAT
CONFIG_FEATURE_EDITING
CONFIG_FEATURE_EDITING_WINCH
CONFIG_FEATURE_TAB_COMPLETION
CONFIG_LS
CONFIG_CAT
CONFIG_ECHO
CONFIG_PRINTF
CONFIG_MKDIR
CONFIG_RM
CONFIG_RMDIR
CONFIG_TOUCH
CONFIG_PWD
CONFIG_TRUE
CONFIG_FALSE
CONFIG_CP
CONFIG_MV
CONFIG_STAT
CONFIG_CHMOD
CONFIG_KILL
CONFIG_SLEEP
CONFIG_TIME
CONFIG_GREP
CONFIG_HEAD
CONFIG_TAIL
CONFIG_WC
CONFIG_SORT
CONFIG_UNIQ
CONFIG_TR
CONFIG_CUT
CONFIG_CMP
CONFIG_LN
CONFIG_READLINK
CONFIG_TEE
CONFIG_XARGS
CONFIG_FIND
CONFIG_SED
CONFIG_AWK
CONFIG_DIFF
CONFIG_NL
CONFIG_DIRNAME
CONFIG_BASENAME
CONFIG_ENV
CONFIG_PRINTENV
CONFIG_TIMEOUT
CONFIG_NOHUP
CONFIG_TAR
CONFIG_FEATURE_TAR_CREATE
CONFIG_GZIP
CONFIG_GUNZIP
CONFIG_PS
CONFIG_TOP
CONFIG_FEATURE_TOP_INTERACTIVE
CONFIG_FREE
CONFIG_UPTIME
CONFIG_PGREP
CONFIG_PKILL
CONFIG_PIDOF
CONFIG_KILLALL
CONFIG_PSTREE
CONFIG_INSTALL_APPLET_SYMLINKS
"

for sym in $ENABLE_SYMS; do
  sed -i "/^# ${sym} is not set/d" .config
  sed -i "/^${sym}=/d" .config
  echo "${sym}=y" >> .config
done

VALUE_SYMS="
CONFIG_FEATURE_EDITING_MAX_LEN=1024
CONFIG_FEATURE_EDITING_HISTORY=64
"

for entry in $VALUE_SYMS; do
  sym="${entry%%=*}"
  sed -i "/^# ${sym} is not set/d" .config
  sed -i "/^${sym}=/d" .config
  echo "${entry}" >> .config
done

echo "==> Resolving dependencies..."
yes "" | make ARCH=riscv CROSS_COMPILE="riscv64-linux-musl-" oldconfig > /dev/null

echo "==> Verifying required applets are enabled..."
REQUIRED_SYMS="CONFIG_FEATURE_TOP_INTERACTIVE CONFIG_FEATURE_EDITING CONFIG_ASH CONFIG_ECHO CONFIG_CAT CONFIG_LS CONFIG_MKDIR CONFIG_TOUCH CONFIG_PWD CONFIG_TRUE CONFIG_FALSE CONFIG_RM CONFIG_CP CONFIG_MV"
MISSING=0
for sym in $REQUIRED_SYMS; do
  if ! grep -qxF "${sym}=y" .config; then
    echo "  MISSING: ${sym}"
    MISSING=1
  fi
done

if [ "$MISSING" -ne 0 ]; then
  echo "Error: one or more required applets are not enabled in .config."
  echo "Run: grep <SYMBOL> .config   to inspect why."
  exit 1
fi
echo "==> All required applets confirmed enabled."

echo "==> Compiling BusyBox dynamically (no-PIE, linked against the shared musl libc)..."
make ARCH=riscv CROSS_COMPILE="riscv64-linux-musl-" \
     CFLAGS="-march=rv64gc -mabi=lp64d -fno-pie -fno-PIC" \
     CONFIG_EXTRA_CFLAGS="-march=rv64gc -mabi=lp64d -fno-pie -fno-PIC" \
     CONFIG_EXTRA_LDFLAGS="-no-pie" \
     -j"$(nproc)"

if grep -qxF "CONFIG_STATIC=y" .config; then
  echo "Error: CONFIG_STATIC is enabled, BusyBox must be linked dynamically."
  exit 1
fi

if [ -f "busybox_unstripped" ]; then
  cp busybox_unstripped "$TARGET_DIR/shell"
  echo "==> Build successful! Unstripped binary located at: $TARGET_DIR/shell"
elif [ -f "busybox" ]; then
  echo "Warning: busybox_unstripped not found, falling back to stripped binary."
  cp busybox "$TARGET_DIR/shell"
  echo "==> Build successful! Binary located at: $TARGET_DIR/shell"
else
  echo "Error: BusyBox binary was not compiled successfully."
  exit 1
fi

if ! riscv64-linux-musl-readelf -lW "$TARGET_DIR/shell" | grep -q "Requesting program interpreter: /lib/ld-musl-riscv64.so.1"; then
  echo "Error: $TARGET_DIR/shell is not dynamically linked against /lib/ld-musl-riscv64.so.1."
  exit 1
fi
echo "==> Verified: $TARGET_DIR/shell is dynamically linked."
