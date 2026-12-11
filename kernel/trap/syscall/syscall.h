#ifndef RISC_V_SYSCALL_H
#define RISC_V_SYSCALL_H

#include "../trapframe.h"
#include "../../types.h"

enum Syscall {
    SYS_GETCWD = 17,
    SYS_DUP = 23,
    SYS_DUP3 = 24,
    SYS_FCNTL = 25,
    SYS_IOCTL = 29,
    SYS_MKDIRAT = 34,
    SYS_UNLINKAT = 35,
    SYS_SYMLINKAT = 36,
    SYS_FTRUNCATE = 46,
    SYS_FCHOWN = 55,
    SYS_FCHOWNAT = 54,
    SYS_PSELECT6 = 72,
    SYS_PPOLL = 73,
    SYS_FSYNC = 82,
    SYS_FDATASYNC = 83,
    SYS_GETGROUPS = 158,
    SYS_FACCESSAT = 48,
    SYS_CHDIR = 49,
    SYS_FCHMOD = 52,
    SYS_FCHMODAT = 53,
    SYS_OPENAT = 56,
    SYS_CLOSE = 57,
    SYS_PIPE2 = 59,
    SYS_GETDENTS64 = 61,
    SYS_LSEEK = 62,
    SYS_READ = 63,
    SYS_WRITE = 64,
    SYS_READV = 65,
    SYS_WRITEV = 66,
    SYS_PREAD64 = 67,
    SYS_PWRITE64 = 68,
    SYS_READLINKAT = 78,
    SYS_NEWFSTATAT = 79,
    SYS_FSTAT = 80,
    SYS_UTIMENSAT = 88,
    SYS_EXIT = 93,
    SYS_EXIT_GROUP = 94,
    SYS_SET_TID_ADDRESS = 96,
    SYS_FUTEX = 98,
    SYS_NANOSLEEP = 101,
    SYS_CLOCK_GETTIME = 113,
    SYS_CLOCK_GETRES = 114,
    SYS_SCHED_YIELD = 124,
    SYS_KILL = 129,
    SYS_TKILL = 130,
    SYS_TGKILL = 131,
    SYS_SIGALTSTACK = 132,
    SYS_RT_SIGACTION = 134,
    SYS_RT_SIGPROCMASK = 135,
    SYS_RT_SIGRETURN = 139,
    SYS_RT_SIGPENDING = 136,
    SYS_SETPGID = 154,
    SYS_GETPGID = 155,
    SYS_SETSID = 157,
    SYS_UNAME = 160,
    SYS_GETRUSAGE = 165,
    SYS_UMASK = 166,
    SYS_GETTIMEOFDAY = 169,
    SYS_GETPID = 172,
    SYS_GETPPID = 173,
    SYS_GETUID = 174,
    SYS_GETEUID = 175,
    SYS_GETGID = 176,
    SYS_GETEGID = 177,
    SYS_GETTID = 178,
    SYS_SYSINFO = 179,
    SYS_BRK = 214,
    SYS_MUNMAP = 215,
    SYS_MREMAP = 216,
    SYS_CLONE = 220,
    SYS_EXECVE = 221,
    SYS_MMAP = 222,
    SYS_MPROTECT = 226,
    SYS_MADVISE = 233,
    SYS_RISCV_FLUSH_ICACHE = 259,
    SYS_WAIT4 = 260,
    SYS_PRLIMIT64 = 261,
    SYS_RENAMEAT2 = 276,
    SYS_GETRANDOM = 278,
    SYS_RSEQ = 293,
    SYS_MEMBARRIER = 283,
    SYS_STATX = 291,
};

class SyscallHandler {
public:
    static void handle(TrapFrame* tf);

private:
    static uint64_t sys_exit(TrapFrame* tf);
    static uint64_t sys_getpid(TrapFrame* tf);
    static uint64_t sys_clone(TrapFrame* tf);
    static uint64_t sys_execve(TrapFrame* tf);
    static uint64_t sys_wait4(TrapFrame* tf);
    static uint64_t sys_read(TrapFrame* tf);
    static uint64_t sys_write(TrapFrame* tf);
    static uint64_t sys_openat(TrapFrame* tf);
    static uint64_t sys_close(TrapFrame* tf);
    static uint64_t sys_brk(TrapFrame* tf);
    static uint64_t sys_mmap(TrapFrame* tf);
    static uint64_t sys_munmap(TrapFrame* tf);
    static uint64_t sys_mprotect(TrapFrame* tf);
    static uint64_t sys_mremap(TrapFrame* tf);
    static uint64_t sys_riscv_flush_icache(TrapFrame* tf);
    static uint64_t sys_getcwd(TrapFrame* tf);
    static uint64_t sys_chdir(TrapFrame* tf);
    static uint64_t sys_fchmod(TrapFrame* tf);
    static uint64_t sys_fchmodat(TrapFrame* tf);
    static uint64_t sys_mkdirat(TrapFrame* tf);
    static uint64_t sys_fstat(TrapFrame* tf);
    static uint64_t sys_exit_group(TrapFrame* tf);
    static uint64_t sys_writev(TrapFrame* tf);
    static uint64_t sys_readv(TrapFrame* tf);
    static uint64_t sys_clock_gettime(TrapFrame* tf);
    static uint64_t sys_set_tid_address(TrapFrame* tf);
    static uint64_t sys_uname(TrapFrame* tf);
    static uint64_t sys_getuid(TrapFrame* tf);
    static uint64_t sys_geteuid(TrapFrame* tf);
    static uint64_t sys_getgid(TrapFrame* tf);
    static uint64_t sys_getegid(TrapFrame* tf);
    static uint64_t sys_lseek(TrapFrame* tf);
    static uint64_t sys_unlinkat(TrapFrame* tf);
    static uint64_t sys_futex(TrapFrame* tf);
    static uint64_t sys_sched_yield(TrapFrame* tf);
    static uint64_t sys_gettid(TrapFrame* tf);
    static uint64_t sys_nanosleep(TrapFrame* tf);
    static uint64_t sys_clock_getres(TrapFrame* tf);
    static uint64_t sys_getppid(TrapFrame* tf);
    static uint64_t sys_gettimeofday(TrapFrame* tf);
    static uint64_t sys_getrusage(TrapFrame* tf);
    static uint64_t sys_umask(TrapFrame* tf);
    static uint64_t sys_fcntl(TrapFrame* tf);
    static uint64_t sys_getdents64(TrapFrame* tf);
    static uint64_t sys_readlinkat(TrapFrame* tf);
    static uint64_t sys_newfstatat(TrapFrame* tf);
    static uint64_t sys_pread64(TrapFrame* tf);
    static uint64_t sys_pwrite64(TrapFrame* tf);
    static uint64_t sys_dup(TrapFrame* tf);
    static uint64_t sys_dup3(TrapFrame* tf);
    static uint64_t sys_ftruncate(TrapFrame* tf);
    static uint64_t sys_kill(TrapFrame* tf);
    static uint64_t sys_tkill(TrapFrame* tf);
    static uint64_t sys_tgkill(TrapFrame* tf);
    static uint64_t sys_rt_sigaction(TrapFrame* tf);
    static uint64_t sys_rt_sigprocmask(TrapFrame* tf);
    static uint64_t sys_rt_sigreturn(TrapFrame* tf);
    static uint64_t sys_rt_sigpending(TrapFrame* tf);
    static uint64_t sys_sigaltstack(TrapFrame* tf);
    static uint64_t sys_madvise(TrapFrame* tf);
    static uint64_t sys_prlimit64(TrapFrame* tf);
    static uint64_t sys_getrandom(TrapFrame* tf);
    static uint64_t sys_rseq(TrapFrame* tf);
    static uint64_t sys_membarrier(TrapFrame* tf);
    static uint64_t sys_statx(TrapFrame* tf);
    static uint64_t sys_ioctl(TrapFrame* tf);
    static uint64_t sys_pipe2(TrapFrame* tf);
    static uint64_t sys_setpgid(TrapFrame* tf);
    static uint64_t sys_getpgid(TrapFrame* tf);
    static uint64_t sys_setsid(TrapFrame* tf);
    static uint64_t sys_symlinkat(TrapFrame* tf);
    static uint64_t sys_faccessat(TrapFrame* tf);
    static uint64_t sys_utimensat(TrapFrame* tf);
    static uint64_t sys_renameat2(TrapFrame* tf);
    static uint64_t sys_sysinfo(TrapFrame* tf);
    static uint64_t sys_ppoll(TrapFrame* tf);
    static uint64_t sys_pselect6(TrapFrame* tf);
    static uint64_t sys_fsync(TrapFrame* tf);
    static uint64_t sys_fchown(TrapFrame* tf);
    static uint64_t sys_fchownat(TrapFrame* tf);
    static uint64_t sys_getgroups(TrapFrame* tf);
};

#endif