# RISC-V Hobby OS

A Unix-like operating system kernel built from scratch in C++ and Assembly, targeting the RISC-V 64-bit architecture (QEMU `virt` machine). The goal is Linux-syscall-compatible, POSIX-style behavior — capable of running real, unmodified userspace software such as musl libc programs, a BusyBox shell, the TinyCC C compiler and the GNU nano editor.

This is a personal systems-programming project, not a university assignment.

## Highlights

- Boots on QEMU (`virt` machine) with a VirtIO block device and UART console
- Runs **musl libc** binaries and a full **BusyBox `ash`** shell with interactive line editing (cursor movement, history, tab completion)
- Runs **dynamically linked** programs and shared libraries (including `dlopen`) through musl's dynamic linker
- Compiles and links C programs **inside the guest** with **TinyCC** (`tcc`) against musl
- Runs the full-screen **GNU nano** editor (ncurses) and BusyBox `top`, which use the terminal's alternate screen and restore it on exit
- Implements a growing subset of the **Linux syscall ABI**
- SV39 virtual memory with Copy-on-Write `fork()`
- A real filesystem (ext2) backed by a VirtIO block driver

## Architecture

### Memory Management
- SV39 three-level paging with higher-half kernel mapping
- Buddy allocator (page-granularity) + slab allocator (`kmalloc`/`KMemCache`) for kernel objects
- Copy-on-Write `fork()`, including COW-aware `mmap()` handling for shared/private mappings
- `mmap()` / `munmap()` / `mprotect()` with anonymous and file-backed, shared and private mappings
- Reference-counted physical pages (`PageRefCount`) for COW and shared mappings

### Process & Thread Model
- ELF64 loader with musl libc compatibility (program headers, AT_* auxv entries, argv/envp setup)
- Dynamic linking: the loader accepts `ET_EXEC` and PIE (`ET_DYN`) executables, honours `PT_INTERP` by mapping the interpreter (musl's `ld.so`, `/lib/ld-musl-riscv64.so.1`) and passing `AT_BASE`; the interpreter resolves `DT_NEEDED` libraries and `dlopen` in userspace
- POSIX process model: `fork`, `execve`, `wait4`/`waitpid`, process groups, sessions (`setpgid`, `setsid`)
- `clone()`-based threading (`CLONE_VM`, `CLONE_THREAD`, `CLONE_FILES`, `CLONE_SIGHAND`, TLS via `CLONE_SETTLS`)
- Futex-based synchronization primitives exposed to userspace (mutexes, semaphores, barriers)
- Round-robin scheduler with sleep/wake queues and per-thread time slicing
- POSIX signals: `sigaction`, `sigprocmask`, `sigpending`, `sigreturn`, process-group signal delivery, `SIGSTOP`/`SIGCONT` job control

### Filesystem
- Virtual File System (VFS) layer with inode and path caching (LRU-based)
- Full **ext2** driver: direct/indirect/double-indirect/triple-indirect block mapping, inode and block bitmaps
- Symlinks (fast symlinks via `i_block`), `readlink`, depth-limited path resolution
- File descriptor table shared/cloned across `fork()`/`clone()` per Linux semantics
- Pipes, `dup`/`dup2`/`dup3`, `fcntl`
- `devfs` mounted at `/dev` (`null`, `console`, `tty`) and `procfs` mounted at `/proc` (`self`, `stat`, `meminfo`, `uptime`, `loadavg`, and per-process `stat`, `status`, `cmdline`, `comm`, `exe`)
- `chmod`/`fchmod`/`fchmodat`, with modes honoured at file creation

### I/O & Drivers
- Interrupt-driven VirtIO block device driver with a block cache
- UART console driver with an interrupt-driven RX buffer
- TTY layer: termios (`TCGETS`/`TCSETS`), window size (`TIOCGWINSZ`, `SIGWINCH` on `TIOCSWINSZ`), foreground process group (`TIOCGPGRP`/`TIOCSPGRP`), controlling terminal and sessions, canonical/raw line discipline with `VMIN`/`VTIME`, `O_NONBLOCK` reads, XON/XOFF flow control, job-control signal generation (`INTR`, `QUIT`, `SUSP`) and `TIOCSTI` input injection
- I/O multiplexing (`ppoll`, `pselect6`) over pipes, the tty and regular files, with timeouts, signal-mask handling and `EINTR`; this is what lets ncurses programs wait for escape sequences and input
- Wall-clock time from the QEMU `virt` RTC (`CLOCK_REALTIME`) alongside a monotonic clock driven by the CLINT timer

### Syscall Surface

A steadily growing Linux-compatible syscall table, including (non-exhaustive): `read`/`write`/`readv`/`writev`, `openat`/`close`, `mmap`/`munmap`/`mprotect`/`brk`, `clone`/`execve`/`wait4`/`exit`/`exit_group`, `fork` via `clone`, `futex`, `getdents64`, `newfstatat`/`statx`, `pread64`/`pwrite64`, `ftruncate`, `symlinkat`/`readlinkat`/`faccessat`, `renameat2`, `rt_sigaction`/`rt_sigprocmask`/`rt_sigreturn`, `kill`/`tkill`/`tgkill`, `setpgid`/`getpgid`/`setsid`, `ioctl`, `pipe2`, `prlimit64`, `getrandom`, `mremap`, `fchmod`/`fchmodat`, `ppoll`/`pselect6`, `fsync`/`fdatasync` (accepted; data reaches the disk at shutdown), `fchown`/`fchownat` (accepted; ownership is not tracked), `getgroups`.

## Building & Running

### Prerequisites
- `riscv64-unknown-elf` GCC/binutils toolchain (kernel build)
- `qemu-system-riscv64`
- `mkfs.ext2`
- Host tools for the userspace builds: `gcc`, `make`, `git`, `curl`, `python3`, and `tic`/`infocmp` (the `ncurses-bin` package) for building nano

### Userspace Toolchain Setup

Before the first build, set up the musl cross-compiler, BusyBox, TinyCC, nano and the dynamic linker — **`install_musl.sh` must be run first**, since every other userspace build depends on the musl toolchain it produces. The other four scripts are independent of each other.

```bash
./scripts/install_musl.sh
```
Builds a `riscv64-linux-musl` GCC 12.4.0 / binutils 2.44 / musl 1.2.4 toolchain via `musl-cross-make` and installs it into `external/libc/`. This toolchain is used by `user/Makefile` to build musl-linked binaries (e.g. `hello_musl.elf`).

```bash
./scripts/install_shell.sh
```
Builds BusyBox against the toolchain installed above, linked dynamically against the shared musl `libc.so` (so `/lib/libc.so` from `install_dynlink.sh` must be on the disk image for the shell to start). The applets, `ash` line editing (cursor keys, history, tab completion) and the interactive `top` are enabled by this script. It also patches BusyBox `top` so that it switches to the terminal's alternate screen on start and restores the previous screen when it exits.

```bash
./scripts/install_tcc.sh
```
Builds [TinyCC](https://bellard.org/tcc/) for the guest (pinned commit, override with `TCC_REF`) into `external/tcc/`. The compiler itself is dynamically linked against the shared musl `libc.so`, and by default so are the programs it produces (interpreter `/lib/ld-musl-riscv64.so.1`, `NEEDED libc.so`); `-static` links against musl's `libc.a` instead. `/usr/lib/libc.so` is a link to `/lib/libc.so`. The `external/tcc/usr/{include,lib,share}` tree is packed into `user/usr.tar`, which is unpacked into `/usr` on the disk image (with the compiler itself at `/bin/tcc`) so programs can be compiled and linked inside the guest. The script patches TinyCC's riscv64 linker to accept the absolute `HI20`/`LO12` relocations used by musl's non-PIC `libc.a`.

```bash
./scripts/install_nano.sh
```
Cross-builds ncurses 6.5 (static library, wide-character) and GNU nano 8.6, and writes `user/nano.elf`, which is linked dynamically against the shared musl `libc.so`. The terminal descriptions for `vt100`, `linux`, `xterm`, `xterm-256color` and `screen` are compiled into ncurses, so no terminfo files are needed on the disk image. The kernel starts init with `TERM=xterm-256color`.

```bash
./scripts/install_dynlink.sh
```
Verifies the shared musl `libc.so` produced by the toolchain (RISC-V `ET_DYN` with an entry point and `dlopen`) and writes the stripped result to `user/ldso.elf`. `make` installs it on the disk image as `/lib/libc.so`, with `/lib/ld-musl-riscv64.so.1` linked to it. Dependencies of a program can be listed with `/lib/ld-musl-riscv64.so.1 --list <program>`.

### Build the kernel and disk image
```bash
make
```
This builds `kernel.elf`, builds the userspace test binaries and BusyBox shell, and assembles an ext2 `disk.img` containing `/lib` (`libc.so` and the `ld-musl-riscv64.so.1` interpreter link), `/bin` (the BusyBox shell and its applet symlinks, `tcc`, `nano` and the `kernel_test` suite), `/usr` (the TinyCC headers and the musl libraries), an empty `/tmp`, and test data files. `user/shell.elf` is only copied once, so after rebuilding BusyBox delete `user/shell.elf` and `disk.img` before running `make` again.

### Run in QEMU
```bash
make qemu
```

### Debug with GDB
```bash
make qemu-gdb   # in one terminal
make gdb-client # in another
```

## Using the Guest

The kernel starts `/bin/sh` (BusyBox `ash`) as PID 1 with `PATH=/bin:/usr/bin`, `TERM=xterm-256color` and `HOME=/`.

- **Line editing:** left/right arrows, Home/End, Delete, Ctrl-A/E/B/F/K/U/W, Ctrl-Left/Right, history with the up/down arrows, and tab completion. (When running under `make qemu`, QEMU captures Ctrl-A as its escape key, so press it twice to send one.)
- **`nano <file>`:** the full editor, including saving, searching and cursor keys. It uses the terminal's alternate screen, so the previous screen comes back when you exit.
- **`top`:** interactive BusyBox `top`; quit with `q` or Ctrl-C and the previous screen is restored.
- **`tcc`:** compile and link C programs in the guest, for example `tcc hello.c -o hello && ./hello`. TinyCC links dynamically against musl's `libc.so` by default (`tcc -static hello.c -o hello` for a static binary). `tcc -run` is not supported (the cross build does not produce `runmain.o`).

## Testing

`user/test.c` is a large, sequentially numbered regression test suite exercising most of the syscall surface: memory management, filesystem correctness, fork/exec semantics, signals, futex/threading, devfs/procfs, the tty line discipline, `poll`/`select`, and edge-case/bad-pointer handling. It is installed as `/bin/kernel_test`; run it from the shell and it prints a pass/fail summary. Several tty tests inject input with `TIOCSTI`, so the suite needs to run from the console. Each new userspace program ported to the kernel (musl hello world → musl test suite → BusyBox `ash` → TinyCC → nano) has served as an additional real-world regression harness that has surfaced and driven fixes for numerous kernel bugs.

## Known Limitations

- `wait4` ignores `WUNTRACED`, so a stopped child is never reported to the shell. The BusyBox shell is also built without job control, so Ctrl-Z, `jobs` and `fg` do not work.
- `linkat` is not implemented, so hard links (`ln` without `-s`) fail.
- `fsync` and `fdatasync` do not flush; dirty blocks are written back at shutdown.
- A program that is killed by a signal while it is on the alternate screen (for example `kill -9` on nano) leaves the screen as it was.

## Supported Shell Commands

The disk image symlinks the following BusyBox applets to `/bin/sh` (see `BUSYBOX_CMDS` in the top-level `Makefile`), in addition to the `ash` shell itself:

```
ls cat echo mkdir rm rmdir touch pwd true false cp mv stat chmod kill sleep
time grep head tail wc sort uniq tr cut cmp ln readlink tee xargs find sed awk
diff nl dirname basename env printenv timeout nohup tar gzip gunzip printf ps
top free uptime pgrep pkill pidof killall pstree
```

## Acknowledgments / Third-Party Licenses

This project builds and runs third-party software as part of its userspace, each under its own license:

- **[musl libc](https://musl.libc.org/)** — MIT License. Used as the C library for userspace binaries (via `riscv64-linux-musl`, built by `scripts/install_musl.sh`). See the [musl source repository](https://git.musl-libc.org/cgit/musl/tree/COPYRIGHT) for the full license text.
- **[BusyBox](https://busybox.net/)** — GNU General Public License v2.0. Provides the `ash` shell and the userland applets listed above. `scripts/install_shell.sh` clones and builds BusyBox from its upstream source ([mirror/busybox](https://github.com/mirror/busybox)) rather than vendoring a prebuilt binary, so source availability is preserved as required by the GPL. See the [BusyBox license](https://busybox.net/license.html) for details.

- **[TinyCC](https://repo.or.cz/tinycc.git)** — GNU Lesser General Public License v2.1. Provides the in-guest C compiler. `scripts/install_tcc.sh` fetches a pinned upstream commit and applies a small linker patch.
- **[GNU nano](https://www.nano-editor.org/)** — GNU General Public License v3 or later. `scripts/install_nano.sh` downloads the upstream source tarball and builds it.
- **[ncurses](https://invisible-island.net/ncurses/)** — X11-style license (see the `COPYING` file in the source tarball). The static library is linked into nano.

None of musl, BusyBox, TinyCC, nano or ncurses is linked into the kernel itself — they run as ordinary userspace programs communicating with the kernel through the syscall interface.

## Project Structure

```
kernel/       # kernel sources (mm, proc, fs, io, trap, hw)
user/         # userspace regression suite (test.c) and rules that stage the BusyBox, tcc and nano binaries
external/     # all third-party sources, builds and toolchains (git-ignored), created by the scripts in `scripts/`
  libc/       #   riscv64-linux-musl cross toolchain, created by scripts/install_musl.sh
  shell/      #   BusyBox source/build output, created by scripts/install_shell.sh
  tcc/        #   TinyCC source, build and guest /usr tree, created by scripts/install_tcc.sh
  nano/       #   nano and ncurses sources, builds and sysroot, created by scripts/install_nano.sh
scripts/      # userspace setup scripts (musl cross-compiler, BusyBox, TinyCC, nano, dynamic linker)
kernel.ld     # kernel linker script
Makefile      # top-level build (kernel + userspace + disk image)
```