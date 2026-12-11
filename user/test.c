/*
 * init.c — kernel stress test suite, built against musl libc.
 *
 * Everything goes through musl wrappers. Raw syscall() (still musl's) is
 * used only where the musl wrapper would hide the kernel behaviour under
 * test:
 *   - brk:            musl brk() always fails with ENOMEM by design
 *   - futex:          no public wrapper
 *   - set_tid_address, statx (musl < 1.2.5): no public wrapper
 *   - bad-pointer cases where musl touches the buffer itself (fstat/stat
 *     copy through a local kstat, gettimeofday goes via clock_gettime,
 *     getcwd(NULL) allocates, mprotect rounds the range, readlink with
 *     bufsize 0 substitutes a dummy buffer, dup3/dup2 handle old==new in
 *     userspace)
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/membarrier.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>

/* futex ops (musl has no public <linux/futex.h> equivalent) */
#ifndef FUTEX_WAIT
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#endif

/* statx: own struct + raw syscall, so this builds on musl 1.2.4 and
 * does not clash with struct statx from musl >= 1.2.5. */
#ifndef STATX_ALL
#define STATX_ALL 0x00000FFFU
#endif

struct kstatx_timestamp {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    uint32_t _pad;
};

struct kstatx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t _pad1;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct kstatx_timestamp stx_atime;
    struct kstatx_timestamp stx_btime;
    struct kstatx_timestamp stx_ctime;
    struct kstatx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t _spare[14];
};

/* Linux ABI: stx_ino at 0x20, 0x100 bytes total */
_Static_assert(offsetof(struct kstatx, stx_ino) == 0x20, "statx layout");
_Static_assert(offsetof(struct kstatx, stx_atime) == 0x40, "statx layout");
_Static_assert(sizeof(struct kstatx) == 0x100, "statx layout");

/* ------------------------------------------------------------------ */
/*  thin raw-syscall helpers (musl syscall(): -1 + errno on failure)   */
/* ------------------------------------------------------------------ */

static void* sys_brk(void* addr) {
    return (void*)syscall(SYS_brk, addr);
}

static long futex(uint32_t* uaddr, int op, uint32_t val, long timeout) {
    return syscall(SYS_futex, uaddr, op, val, timeout, 0, 0);
}

static int sys_statx(int dirfd, const char* path, int flags,
                     unsigned int mask, struct kstatx* buf) {
    return (int)syscall(SYS_statx, dirfd, path, flags, mask, buf);
}

/* argv[1] marker for the execve tests: the re-executed init exits 0 */
#define REEXEC_ARG "--reexec-test"

#define PASS "\033[32mPASS\033[0m"
#define FAIL "\033[31mFAIL\033[0m"

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char* name) {
    if (cond) {
        printf("  [" PASS "] %s\n", name);
        g_pass++;
    } else {
        printf("  [" FAIL "] %s\n", name);
        g_fail++;
    }
}

static void section(const char* title) {
    printf("\n========================================\n");
    printf("  %s\n", title);
    printf("========================================\n");
}

static void print_summary(void) {
    printf("\n========================================\n");
    printf("  SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    printf("========================================\n");
}

/* ------------------------------------------------------------------ */
/*  helpers                                                             */
/* ------------------------------------------------------------------ */

static int file_write_str(int fd, const char* s) {
    return (int)write(fd, s, strlen(s));
}

static int file_read_all(int fd, char* buf, int cap) {
    int total = 0;
    while (total < cap - 1) {
        int n = (int)read(fd, buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

/* ------------------------------------------------------------------ */
/*  1. getpid, getuid, geteuid, getgid, getegid                        */
/* ------------------------------------------------------------------ */

static void test_identity(void) {
    section("1. Identity syscalls");

    pid_t pid = getpid();
    check(pid >= 0, "getpid returns non-negative");

    check(getuid()  == 0, "getuid  == 0");
    check(geteuid() == 0, "geteuid == 0");
    check(getgid()  == 0, "getgid  == 0");
    check(getegid() == 0, "getegid == 0");

    printf("    pid=%d uid=%u euid=%u gid=%u egid=%u\n",
           (int)pid, (unsigned)getuid(), (unsigned)geteuid(),
           (unsigned)getgid(), (unsigned)getegid());
}

/* ------------------------------------------------------------------ */
/*  2. set_tid_address                                                  */
/* ------------------------------------------------------------------ */

static void test_set_tid_address(void) {
    section("2. set_tid_address");

    /* static, not stack: the kernel keeps the pointer for the thread's
       lifetime and clears it on exit */
    static int tid_word = 0;
    static int tid_word2 = 0;

    pid_t ret = (pid_t)syscall(SYS_set_tid_address, &tid_word);
    check(ret == getpid(), "set_tid_address returns current pid");
    check(ret == gettid(), "set_tid_address returns gettid()");

    ret = (pid_t)syscall(SYS_set_tid_address, &tid_word2);
    check(ret >= 0, "set_tid_address second call");
}

/* ------------------------------------------------------------------ */
/*  3. uname                                                            */
/* ------------------------------------------------------------------ */

static void test_uname(void) {
    section("3. uname");

    struct utsname u;
    int r = uname(&u);
    check(r == 0, "uname succeeds");
    check(strlen(u.sysname)  > 0, "sysname non-empty");
    check(strlen(u.machine)  > 0, "machine non-empty");
    check(strlen(u.release)  > 0, "release non-empty");
    printf("    sysname=%s nodename=%s release=%s version=%s machine=%s\n",
           u.sysname, u.nodename, u.release, u.version, u.machine);

    int bad = uname((struct utsname*)0);
    check(bad < 0, "uname(NULL) fails");

    int bad2 = uname((struct utsname*)0x10);
    check(bad2 < 0, "uname(bad ptr) fails");
}

/* ------------------------------------------------------------------ */
/*  4. clock_gettime                                                    */
/* ------------------------------------------------------------------ */

static void test_clock_gettime(void) {
    section("4. clock_gettime");

    struct timespec ts1, ts2;
    int r = clock_gettime(CLOCK_MONOTONIC, &ts1);
    check(r == 0, "clock_gettime CLOCK_MONOTONIC ok");

    r = clock_gettime(CLOCK_REALTIME, &ts2);
    check(r == 0, "clock_gettime CLOCK_REALTIME ok");

    check(ts1.tv_sec >= 0 && ts1.tv_nsec >= 0, "monotonic values non-negative");

    int bad = clock_gettime(CLOCK_MONOTONIC, (struct timespec*)0);
    check(bad < 0, "clock_gettime(NULL) fails");

    int bad2 = clock_gettime(CLOCK_MONOTONIC, (struct timespec*)0x8);
    check(bad2 < 0, "clock_gettime(bad ptr) fails");

    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    volatile long spin = 0;
    for (long i = 0; i < 5000000L; i++) spin++;
    clock_gettime(CLOCK_MONOTONIC, &after);
    uint64_t ms_before = (uint64_t)before.tv_sec * 1000 + before.tv_nsec / 1000000;
    uint64_t ms_after  = (uint64_t)after.tv_sec  * 1000 + after.tv_nsec  / 1000000;
    check(ms_after >= ms_before, "time is monotonically non-decreasing");
}

/* ------------------------------------------------------------------ */
/*  5. write, read via stdout/stderr                                    */
/* ------------------------------------------------------------------ */

static void test_write_read_basic(void) {
    section("5. write / read basic");

    ssize_t w = write(STDOUT_FILENO, "hello stdout\n", 13);
    check(w == 13, "write 13 bytes to stdout");

    w = write(STDERR_FILENO, "hello stderr\n", 13);
    check(w == 13, "write 13 bytes to stderr");

    w = write(STDOUT_FILENO, "", 0);
    check(w == 0, "write 0 bytes returns 0");

    w = write(-1, "x", 1);
    check(w < 0, "write to invalid fd fails");

    w = write(STDOUT_FILENO, (void*)0, 10);
    check(w < 0, "write with NULL buf fails");
}

/* ------------------------------------------------------------------ */
/*  6. writev / readv                                                   */
/* ------------------------------------------------------------------ */

static void test_writev_readv(void) {
    section("6. writev / readv");

    const char* p1 = "Hello, ";
    const char* p2 = "writev ";
    const char* p3 = "world!\n";

    struct iovec iov[3];
    iov[0].iov_base = (void*)p1; iov[0].iov_len = strlen(p1);
    iov[1].iov_base = (void*)p2; iov[1].iov_len = strlen(p2);
    iov[2].iov_base = (void*)p3; iov[2].iov_len = strlen(p3);

    ssize_t w = writev(STDOUT_FILENO, iov, 3);
    check(w == (ssize_t)(strlen(p1)+strlen(p2)+strlen(p3)), "writev 3 iovecs to stdout");

    int fd = open("/writev_test.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        const char* a = "AAAA";
        const char* b = "BBBB";
        struct iovec wv[2];
        wv[0].iov_base = (void*)a; wv[0].iov_len = 4;
        wv[1].iov_base = (void*)b; wv[1].iov_len = 4;
        w = writev(fd, wv, 2);
        check(w == 8, "writev 8 bytes to file");

        lseek(fd, 0, SEEK_SET);

        char ra[4], rb[4];
        struct iovec rv[2];
        rv[0].iov_base = ra; rv[0].iov_len = 4;
        rv[1].iov_base = rb; rv[1].iov_len = 4;
        ssize_t r = readv(fd, rv, 2);
        check(r == 8, "readv 8 bytes from file");
        check(memcmp(ra, "AAAA", 4) == 0 && memcmp(rb, "BBBB", 4) == 0,
              "readv data matches writev data");
        close(fd);
    } else {
        check(0, "writev/readv file open failed");
        check(0, "writev 8 bytes to file - skipped");
        check(0, "readv 8 bytes from file - skipped");
        check(0, "readv data matches writev data - skipped");
    }

    ssize_t bad = writev(-1, iov, 3);
    check(bad < 0, "writev to bad fd fails");
}

/* ------------------------------------------------------------------ */
/*  7. open, close, creat                                               */
/* ------------------------------------------------------------------ */

static void test_open_close(void) {
    section("7. open / close / creat");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open existing file O_RDONLY");
    if (fd >= 0) {
        check(close(fd) == 0, "close valid fd");
    }

    fd = open("/nonexistent_file_xyz.txt", O_RDONLY);
    check(fd < 0, "open nonexistent file fails");

    fd = creat("/creat_test.txt", 0644);
    check(fd >= 0, "creat new file");
    if (fd >= 0) close(fd);

    fd = open("/creat_test.txt", O_RDONLY);
    check(fd >= 0, "open newly created file");
    if (fd >= 0) close(fd);

    fd = open("/readme.txt", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        int bad = close(fd);
        check(bad < 0, "double close fails");
    }

    int bad_close = close(-1);
    check(bad_close < 0, "close(-1) fails");

    int bad_close2 = close(999);
    check(bad_close2 < 0, "close(999) fails");

    fd = open((const char*)0, O_RDONLY);
    check(fd < 0, "open(NULL) fails");

    fd = open((const char*)0xFFFFFFFFFFFFFFFFULL, O_RDONLY);
    check(fd < 0, "open(invalid ptr) fails");
}

/* ------------------------------------------------------------------ */
/*  8. lseek                                                            */
/* ------------------------------------------------------------------ */

static void test_lseek(void) {
    section("8. lseek");

    int fd = open("/readme.txt", O_RDONLY);
    if (fd < 0) { check(0, "lseek: open failed"); return; }

    int64_t pos = lseek(fd, 0, SEEK_END);
    check(pos > 0, "lseek SEEK_END > 0");
    printf("    file size via lseek: %ld\n", (long)pos);

    int64_t pos2 = lseek(fd, 0, SEEK_SET);
    check(pos2 == 0, "lseek SEEK_SET to 0");

    int64_t pos3 = lseek(fd, 5, SEEK_CUR);
    check(pos3 == 5, "lseek SEEK_CUR +5");

    int64_t pos4 = lseek(fd, -2, SEEK_CUR);
    check(pos4 == 3, "lseek SEEK_CUR -2 => 3");

    int64_t bad = lseek(-1, 0, SEEK_SET);
    check(bad < 0, "lseek on bad fd fails");

    int64_t bad2 = lseek(fd, 0, 99);
    check(bad2 < 0, "lseek with invalid whence fails");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  9. fstat                                                            */
/* ------------------------------------------------------------------ */

static void test_fstat(void) {
    section("9. fstat");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "fstat: open ok");
    if (fd < 0) return;

    struct stat st;
    int r = fstat(fd, &st);
    check(r == 0, "fstat returns 0");
    check(st.st_size > 0, "fstat st_size > 0");
    check(st.st_ino > 0, "fstat st_ino > 0");
    printf("    ino=%llu size=%lld mode=%u nlink=%u\n",
           (unsigned long long)st.st_ino, (long long)st.st_size,
           st.st_mode, st.st_nlink);

    /* musl fstat copies through a local kstat -> raw syscall for bad ptrs */
    r = (int)syscall(SYS_fstat, fd, (struct stat*)0);
    check(r < 0, "fstat(fd, NULL) fails");

    r = (int)syscall(SYS_fstat, fd, (struct stat*)0x10);
    check(r < 0, "fstat(fd, bad ptr) fails");

    r = fstat(-1, &st);
    check(r < 0, "fstat(-1, st) fails");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  10. getcwd, chdir, mkdir                                            */
/* ------------------------------------------------------------------ */

static void test_fs_dirs(void) {
    section("10. getcwd / chdir / mkdir");

    char cwd[256];
    char* p = getcwd(cwd, 256);
    check(p == cwd, "getcwd in root");
    check(p && cwd[0] == '/', "cwd starts with /");
    if (p) printf("    initial cwd: %s\n", cwd);

    int r = mkdir("/test_dir_a", 0755);
    check(r == 0, "mkdir /test_dir_a");

    r = mkdir("/test_dir_a", 0755);
    check(r < 0, "mkdir duplicate fails");

    r = mkdir("/test_dir_b/nested", 0755);
    check(r < 0, "mkdir without parent fails");

    r = chdir("/test_dir_a");
    check(r == 0, "chdir into /test_dir_a");

    p = getcwd(cwd, 256);
    check(p == cwd, "getcwd after chdir");
    check(p && strcmp(cwd, "/test_dir_a") == 0, "cwd == /test_dir_a");

    r = chdir("/test_dir_a");
    check(r == 0, "chdir same dir ok");

    r = mkdir("subdir_rel", 0755);
    check(r == 0, "mkdir relative path");

    r = chdir("subdir_rel");
    check(r == 0, "chdir relative");

    p = getcwd(cwd, 256);
    check(p == cwd, "getcwd after relative chdir");
    check(p && strcmp(cwd, "/test_dir_a/subdir_rel") == 0, "cwd == /test_dir_a/subdir_rel");

    r = chdir("..");
    check(r == 0, "chdir ..");
    p = getcwd(cwd, 256);
    check(p && strcmp(cwd, "/test_dir_a") == 0, "cwd back to /test_dir_a");

    r = chdir("/");
    check(r == 0, "chdir /");

    r = chdir("/nonexistent_xyz");
    check(r < 0, "chdir nonexistent fails");

    r = chdir((const char*)0);
    check(r < 0, "chdir(NULL) fails");

    /* musl getcwd(NULL, n) allocates a buffer -> raw syscall */
    r = (int)syscall(SYS_getcwd, (char*)0, 256);
    check(r < 0, "getcwd(NULL) fails (raw syscall)");

    p = getcwd(cwd, 1);
    check(p == NULL, "getcwd buffer too small fails");

    /* musl extension path: getcwd(NULL, 0) returns a malloc'd copy */
    char* dyn = getcwd(NULL, 0);
    check(dyn != NULL && dyn[0] == '/', "getcwd(NULL, 0) returns malloc'd path (musl)");
    free(dyn);

    r = mkdir((const char*)0, 0755);
    check(r < 0, "mkdir(NULL) fails");

    rmdir("/test_dir_a/subdir_rel");
    rmdir("/test_dir_a");
}

/* ------------------------------------------------------------------ */
/*  11. file read/write/seek/trunc cycle                                */
/* ------------------------------------------------------------------ */

static void test_file_rw(void) {
    section("11. file read/write/seek cycle");

    int fd = open("/rwtest.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open O_RDWR|O_CREAT|O_TRUNC");
    if (fd < 0) return;

    const char* msg = "0123456789ABCDEF";
    ssize_t w = write(fd, msg, 16);
    check(w == 16, "write 16 bytes");

    int64_t pos = lseek(fd, 0, SEEK_SET);
    check(pos == 0, "seek to start");

    char buf[256];
    ssize_t r = read(fd, buf, 16);
    check(r == 16, "read 16 bytes back");
    check(memcmp(buf, msg, 16) == 0, "read data matches written data");

    r = read(fd, buf, 16);
    check(r <= 0, "read at EOF returns <=0");

    lseek(fd, 4, SEEK_SET);
    w = write(fd, "XXXX", 4);
    check(w == 4, "overwrite 4 bytes at offset 4");

    lseek(fd, 0, SEEK_SET);
    r = read(fd, buf, 16);
    buf[16] = '\0';
    check(r == 16 && memcmp(buf+4, "XXXX", 4) == 0, "overwrite verified");

    lseek(fd, 0, SEEK_END);
    w = write(fd, "TAIL", 4);
    check(w == 4, "append 4 bytes at end");

    struct stat st;
    fstat(fd, &st);
    check(st.st_size == 20, "file size is 20 after append");

    lseek(fd, 100, SEEK_SET);
    w = write(fd, "X", 1);
    check(w == 1, "write past end creates sparse area");
    fstat(fd, &st);
    check(st.st_size == 101, "file size 101 after sparse write");

    lseek(fd, 16, SEEK_SET);
    r = read(fd, buf, 84);
    check(r > 0, "read over sparse area succeeds");

    r = read(-1, buf, 10);
    check(r < 0, "read on bad fd fails");

    w = write(-1, "x", 1);
    check(w < 0, "write on bad fd fails");

    close(fd);

    fd = open("/rwtest_append.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
    check(fd >= 0, "open O_APPEND");
    if (fd >= 0) {
        write(fd, "aaa", 3);
        write(fd, "bbb", 3);
        close(fd);
        fd = open("/rwtest_append.txt", O_RDONLY);
        r = read(fd, buf, 32);
        check(r == 6 && memcmp(buf, "aaabbb", 6) == 0, "O_APPEND data correct");
        close(fd);
        unlink("/rwtest_append.txt");
    }

    fd = open("/large_rw.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char block[512];
        memset(block, 0xAB, 512);
        int blocks = 20;
        for (int i = 0; i < blocks; i++) write(fd, block, 512);
        fstat(fd, &st);
        check(st.st_size == blocks * 512, "large sequential write size correct");
        lseek(fd, 0, SEEK_SET);
        int ok = 1;
        for (int i = 0; i < blocks; i++) {
            char rbuf[512];
            r = read(fd, rbuf, 512);
            if (r != 512 || memcmp(rbuf, block, 512) != 0) { ok = 0; break; }
        }
        check(ok, "large sequential read matches write");
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/*  12. O_CREAT creates new file, verifiable via fstat                  */
/* ------------------------------------------------------------------ */

static void test_creat_fstat(void) {
    section("12. creat + fstat consistency");

    const char* path = "/fstat_creat.txt";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file for creat+fstat test");
    if (fd < 0) return;

    write(fd, "hello", 5);

    struct stat st;
    fstat(fd, &st);
    check(st.st_size == 5, "fstat after write: size == 5");

    int fd2 = open(path, O_RDONLY);
    struct stat st2;
    fstat(fd2, &st2);
    check(st2.st_ino == st.st_ino, "same inode from two fds");
    check(st2.st_size == 5, "size consistent across two fds");
    close(fd2);
    close(fd);
}

/* ------------------------------------------------------------------ */
/*  13. fd exhaustion                                                   */
/* ------------------------------------------------------------------ */

static void test_fd_limit(void) {
    section("13. fd exhaustion");

    int fds[128];
    int count = 0;
    for (int i = 0; i < 128; i++) {
        fds[i] = open("/readme.txt", O_RDONLY);
        if (fds[i] < 0) break;
        count++;
    }
    check(count > 0, "opened at least one fd");
    printf("    opened %d fds before exhaustion\n", count);

    int extra = open("/readme.txt", O_RDONLY);
    check(extra < 0, "open after exhaustion fails");

    for (int i = 0; i < count; i++) close(fds[i]);

    int recov = open("/readme.txt", O_RDONLY);
    check(recov >= 0, "fd available after all closed");
    close(recov);
}

/* ------------------------------------------------------------------ */
/*  14. brk                                                             */
/* ------------------------------------------------------------------ */

static void test_brk(void) {
    section("14. brk");

    uint64_t initial = (uint64_t)sys_brk((void*)0);
    check(initial > 0, "brk(0) returns current break");
    printf("    initial brk: 0x%lx\n", (unsigned long)initial);

    uint64_t target = initial + 4096;
    uint64_t res = (uint64_t)sys_brk((void*)target);
    check(res == target, "brk grow by 4096");

    char* p = (char*)initial;
    for (int i = 0; i < 4096; i++) p[i] = (char)(i & 0xFF);
    int ok = 1;
    for (int i = 0; i < 4096; i++) if (p[i] != (char)(i & 0xFF)) { ok = 0; break; }
    check(ok, "brk memory writable and readable");

    res = (uint64_t)sys_brk((void*)initial);
    check(res == initial, "brk shrink back to initial");

    res = (uint64_t)sys_brk((void*)0x7FFFFFFFFFFFFFFFULL);
    check(res != 0x7FFFFFFFFFFFFFFFULL, "extreme brk rejected");

    res = (uint64_t)sys_brk((void*)0x100);
    check(res != 0x100, "brk below heap base rejected");

    uint64_t cur = (uint64_t)sys_brk((void*)0);
    check(cur == initial, "brk still at initial after failed attempts");

    uint64_t mb = initial;
    int allocs = 0;
    while (1) {
        uint64_t next = mb + (1024 * 1024);
        uint64_t r2 = (uint64_t)sys_brk((void*)next);
        if (r2 != next) break;
        mb = next;
        allocs++;
        if (allocs > 200) break;
    }
    printf("    brk grew %d MB before OOM or limit\n", allocs);
    check(allocs > 0, "brk can allocate at least 1 MB");

    uint64_t reset = (uint64_t)sys_brk((void*)initial);
    check(reset == initial, "brk reset to initial after stress");
}

/* ------------------------------------------------------------------ */
/*  15. mmap / mprotect / munmap                                        */
/* ------------------------------------------------------------------ */

static void test_mmap(void) {
    section("15. mmap / mprotect / munmap");

    void* p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED && p != (void*)0, "mmap anon page");

    char* cp = (char*)p;
    for (int i = 0; i < 4096; i++) cp[i] = (char)(i & 0x7F);
    int ok = 1;
    for (int i = 0; i < 4096; i++) if (cp[i] != (char)(i & 0x7F)) { ok = 0; break; }
    check(ok, "mmap page writable/readable");

    int r = munmap(p, 4096);
    check(r == 0, "munmap single page");

    p = mmap((void*)0, 4096 * 8, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap 8 pages");
    if (p != MAP_FAILED) {
        memset(p, 0xCC, 4096 * 8);
        check(((unsigned char*)p)[0] == 0xCC, "mmap 8 pages writable");
        check(munmap(p, 4096 * 8) == 0, "munmap 8 pages");
    }

    p = mmap((void*)0, 0, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p == MAP_FAILED, "mmap length=0 fails");

    p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
             MAP_ANONYMOUS, -1, 0);
    check(p == MAP_FAILED, "mmap without MAP_PRIVATE|MAP_SHARED fails");

    p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, 5, 0);
    check(p == MAP_FAILED, "mmap MAP_ANONYMOUS with valid fd fails");

    p = mmap((void*)0, 4096 * 4, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap for mprotect test");
    if (p != MAP_FAILED) {
        memset(p, 0xBB, 4096 * 4);
        r = mprotect(p, 4096 * 4, PROT_READ);
        check(r == 0, "mprotect PROT_READ");
        check(((unsigned char*)p)[100] == 0xBB, "mprotect PROT_READ still readable");

        r = mprotect(p, 4096 * 4, PROT_READ | PROT_WRITE);
        check(r == 0, "mprotect back to RW");
        ((unsigned char*)p)[0] = 0xAA;
        check(((unsigned char*)p)[0] == 0xAA, "writable after mprotect back to RW");

        r = mprotect(p, 4096 * 4, PROT_NONE);
        check(r == 0, "mprotect PROT_NONE");

        munmap(p, 4096 * 4);
    }

    r = munmap((void*)0x1000, 4096);
    check(r == 0, "munmap unmapped region returns 0");

    r = munmap((void*)0x1001, 4096);
    check(r < 0, "munmap unaligned addr fails");

    r = munmap((void*)0, 0);
    check(r < 0, "munmap length=0 fails");

    /* musl mprotect rounds start down to a page -> raw syscall */
    r = (int)syscall(SYS_mprotect, (void*)0x1, 4096, PROT_READ);
    check(r < 0, "mprotect unaligned fails");
}

/* ------------------------------------------------------------------ */
/*  16. mmap file-backed                                                */
/* ------------------------------------------------------------------ */

static void test_mmap_file(void) {
    section("16. mmap file-backed");

    const char* path = "/mmap_file_test.bin";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create mmap test file");
    if (fd < 0) return;

    char wbuf[4096];
    for (int i = 0; i < 4096; i++) wbuf[i] = (char)(i & 0xFF);
    write(fd, wbuf, 4096);

    void* p = mmap((void*)0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    check(p != MAP_FAILED, "mmap file-backed private read");
    if (p != MAP_FAILED) {
        int match = memcmp(p, wbuf, 4096) == 0;
        check(match, "mmap file-backed data matches file content");
        munmap(p, 4096);
    }

    p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    check(p != MAP_FAILED, "mmap file-backed private rw");
    if (p != MAP_FAILED) {
        ((char*)p)[0] = 0xFF;
        check(((char*)p)[0] == 0xFF, "private mmap write visible in mapping");
        lseek(fd, 0, SEEK_SET);
        char check_byte;
        read(fd, &check_byte, 1);
        check((unsigned char)check_byte == 0x00,
              "private mmap write NOT visible in file (COW)");
        munmap(p, 4096);
    }

    void* bad = mmap((void*)0, 4096, PROT_READ, MAP_PRIVATE, -1, 0);
    check(bad == MAP_FAILED, "mmap non-anon with fd=-1 fails");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  17. fork basic                                                      */
/* ------------------------------------------------------------------ */

static void test_fork_basic(void) {
    section("17. fork basic");

    pid_t parent_pid = getpid();
    pid_t child = fork();

    if (child == 0) {
        check(getpid() != parent_pid, "child has different pid");
        check(getpid() > 0, "child pid > 0");
        _exit(42);
    }

    check(child > 0, "fork returns child pid > 0 to parent");
    int status = 0;
    pid_t w = waitpid(child, &status, 0);
    check(w == child, "waitpid returns correct child pid");
    check(WEXITSTATUS(status) == 42, "child exit code == 42");
}

/* ------------------------------------------------------------------ */
/*  18. fork memory isolation                                           */
/* ------------------------------------------------------------------ */

static void test_fork_memory(void) {
    section("18. fork memory isolation");

    int shared_before = 999;
    pid_t child = fork();

    if (child == 0) {
        shared_before = 0;
        _exit(0);
    }

    waitpid(child, (int*)0, 0);
    check(shared_before == 999, "parent variable unaffected by child write");

    char* heap = (char*)malloc(4096);
    if (heap) {
        memset(heap, 0xAA, 4096);
        child = fork();
        if (child == 0) {
            memset(heap, 0xBB, 4096);
            _exit(0);
        }
        waitpid(child, (int*)0, 0);
        int ok = 1;
        for (int i = 0; i < 4096; i++) if ((unsigned char)heap[i] != 0xAA) { ok = 0; break; }
        check(ok, "parent heap unmodified after child overwrote its copy");
        free(heap);
    }

    void* mp = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mp != MAP_FAILED) {
        ((char*)mp)[0] = 0x11;
        child = fork();
        if (child == 0) {
            ((char*)mp)[0] = 0x22;
            _exit((int)(unsigned char)((char*)mp)[0]);
        }
        int st = 0;
        waitpid(child, &st, 0);
        check(WEXITSTATUS(st) == 0x22, "child saw its own mmap write");
        check(((unsigned char*)mp)[0] == 0x11, "parent mmap unaffected by child");
        munmap(mp, 4096);
    }
}

/* ------------------------------------------------------------------ */
/*  19. fork + file descriptor inheritance                              */
/* ------------------------------------------------------------------ */

static void test_fork_fd_inherit(void) {
    section("19. fork fd inheritance");

    int fd = open("/fork_fd_test.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file for fork fd test");
    if (fd < 0) return;
    write(fd, "parent", 6);

    pid_t child = fork();
    if (child == 0) {
        lseek(fd, 0, SEEK_SET);
        char buf[8];
        int r = (int)read(fd, buf, 6);
        _exit(r == 6 ? 0 : 1);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "child can read from inherited fd");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  20. fork chain (grandchild)                                         */
/* ------------------------------------------------------------------ */

static void test_fork_chain(void) {
    section("20. fork chain (grandchild)");

    pid_t c1 = fork();
    if (c1 == 0) {
        pid_t c2 = fork();
        if (c2 == 0) {
            _exit(77);
        }
        int st = 0;
        waitpid(c2, &st, 0);
        _exit(WEXITSTATUS(st) == 77 ? 0 : 1);
    }
    int st = 0;
    waitpid(c1, &st, 0);
    check(WEXITSTATUS(st) == 0, "fork chain: grandchild exit propagates correctly");
}

/* ------------------------------------------------------------------ */
/*  21. wait on no children                                             */
/* ------------------------------------------------------------------ */

static void test_wait_no_children(void) {
    section("21. wait on no children");

    pid_t r = waitpid(-1, (int*)0, 0);
    check(r < 0, "waitpid with no children returns <0");

    r = waitpid(99999, (int*)0, 0);
    check(r < 0, "waitpid nonexistent pid returns <0");
}

/* ------------------------------------------------------------------ */
/*  22. exit codes full range                                           */
/* ------------------------------------------------------------------ */

static void test_exit_codes(void) {
    section("22. exit code range");

    int codes[] = { 0, 1, 2, 7, 42, 100, 127, 255 };
    int n = (int)(sizeof(codes)/sizeof(codes[0]));
    for (int i = 0; i < n; i++) {
        pid_t c = fork();
        if (c == 0) _exit(codes[i]);
        int st = 0;
        waitpid(c, &st, 0);
        check(WEXITSTATUS(st) == codes[i], "exit code round-trip");
    }
}

/* ------------------------------------------------------------------ */
/*  23. execve                                                          */
/* ------------------------------------------------------------------ */

static void test_execve(void) {
    section("23. execve");

    pid_t child = fork();
    if (child == 0) {
        const char* argv[] = { "/bin/kernel_test", REEXEC_ARG, 0 };
        const char* envp[] = { 0 };
        int r = execve("/bin/kernel_test", (char* const*)argv, (char* const*)envp);
        _exit(r < 0 ? 200 : 201);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "execve /bin/kernel_test succeeds (exits 0)");

    child = fork();
    if (child == 0) {
        const char* argv[] = { 0 };
        const char* envp[] = { 0 };
        execve("/nonexistent_binary", (char* const*)argv, (char* const*)envp);
        _exit(123);
    }
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 123, "execve nonexistent binary fails, falls through");

    child = fork();
    if (child == 0) {
        execve((const char*)0, (char* const*)0, (char* const*)0);
        _exit(124);
    }
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 124, "execve NULL path fails");
}

/* ------------------------------------------------------------------ */
/*  24. fork bomb limit                                                 */
/* ------------------------------------------------------------------ */

static void test_fork_bomb(void) {
    section("24. fork bomb / process limit");

    int pids[512];
    int count = 0;
    for (int i = 0; i < 512; i++) {
        pids[i] = (int)fork();
        if (pids[i] < 0) break;
        if (pids[i] == 0) _exit(i & 0xFF);
        count++;
    }
    printf("    forked %d children\n", count);
    check(count > 0, "fork bomb: at least one fork succeeded");

    int reaped = 0;
    for (int i = 0; i < count; i++) {
        int st = 0;
        pid_t r = waitpid(pids[i], &st, 0);
        if (r == (pid_t)pids[i]) reaped++;
    }
    check(reaped == count, "fork bomb: all children reaped");
}

/* ------------------------------------------------------------------ */
/*  25. fork + mmap shared                                              */
/* ------------------------------------------------------------------ */

static void test_fork_mmap_shared(void) {
    section("25. fork + MAP_SHARED");

    void* p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        check(0, "mmap MAP_SHARED anon for fork test");
        return;
    }
    check(1, "mmap MAP_SHARED anon for fork test");

    ((char*)p)[0] = 0x01;

    pid_t child = fork();
    if (child == 0) {
        int saw = ((unsigned char*)p)[0];
        ((char*)p)[0] = 0x02;
        _exit(saw == 0x01 ? 0 : 1);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "child read parent value in shared mapping");
    check(((unsigned char*)p)[0] == 0x02, "parent sees child write via MAP_SHARED");

    munmap(p, 4096);
}

/* ------------------------------------------------------------------ */
/*  26. recursive fork tree (scheduler stress)                         */
/* ------------------------------------------------------------------ */

static void fork_tree(int depth) {
    if (depth == 0) { _exit(0); }
    pid_t a = fork();
    if (a == 0) fork_tree(depth - 1);
    pid_t b = fork();
    if (b == 0) fork_tree(depth - 1);
    int s;
    waitpid(a, &s, 0);
    waitpid(b, &s, 0);
    _exit(0);
}

static void test_fork_tree(void) {
    section("26. fork tree (scheduler stress)");

    pid_t root = fork();
    if (root == 0) fork_tree(4);
    int st = 0;
    waitpid(root, &st, 0);
    check(st == 0, "fork tree depth 4 (16 leaves) completes");

    root = fork();
    if (root == 0) fork_tree(5);
    waitpid(root, &st, 0);
    check(st == 0, "fork tree depth 5 (32 leaves) completes");
}

/* ------------------------------------------------------------------ */
/*  27. memory stress: alloc/free patterns via brk                     */
/* ------------------------------------------------------------------ */

static void test_memory_stress(void) {
    section("27. memory stress via brk");

    uint64_t base = (uint64_t)sys_brk((void*)0);
    uint64_t cur  = base;

    for (int i = 0; i < 16; i++) {
        uint64_t nb = cur + 1024 * 1024;
        uint64_t r  = (uint64_t)sys_brk((void*)nb);
        if (r != nb) { printf("    OOM at %d MB\n", i+1); break; }
        char* p = (char*)cur;
        for (int j = 0; j < 1024 * 1024; j++) p[j] = (char)((i + j) & 0xFF);
        cur = nb;
    }

    int ok = 1;
    uint64_t scan = base;
    for (int i = 0; scan < cur; i++) {
        char* p = (char*)scan;
        for (int j = 0; j < 1024 * 1024 && scan + j < cur; j++) {
            if (p[j] != (char)((i + j) & 0xFF)) { ok = 0; break; }
        }
        scan += 1024 * 1024;
        if (!ok) break;
    }
    check(ok, "brk stress: all written data verified");

    uint64_t r = (uint64_t)sys_brk((void*)base);
    check(r == base, "brk stress: full reset succeeds");

    uint64_t after = (uint64_t)sys_brk((void*)0);
    check(after == base, "brk back to base after stress");
}

/* ------------------------------------------------------------------ */
/*  28. mmap stress: many small mappings                               */
/* ------------------------------------------------------------------ */

static void test_mmap_stress(void) {
    section("28. mmap stress: many small mappings");

    void* ptrs[64];
    int mapped = 0;
    for (int i = 0; i < 64; i++) {
        ptrs[i] = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptrs[i] == MAP_FAILED) break;
        memset(ptrs[i], i & 0xFF, 4096);
        mapped++;
    }
    printf("    mapped %d pages\n", mapped);
    check(mapped > 0, "mmap stress: mapped at least 1 page");

    int ok = 1;
    for (int i = 0; i < mapped; i++) {
        unsigned char* p = (unsigned char*)ptrs[i];
        for (int j = 0; j < 4096; j++) {
            if (p[j] != (unsigned char)(i & 0xFF)) { ok = 0; break; }
        }
    }
    check(ok, "mmap stress: all pages contain correct data");

    for (int i = 0; i < mapped; i++) munmap(ptrs[i], 4096);

    void* p = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap succeeds after freeing all mappings");
    if (p != MAP_FAILED) munmap(p, 4096);
}

/* ------------------------------------------------------------------ */
/*  29. mmap large contiguous region                                   */
/* ------------------------------------------------------------------ */

static void test_mmap_large(void) {
    section("29. mmap large contiguous region");

    size_t size = 4096 * 256;
    void* p = mmap((void*)0, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap 256 pages contiguous");
    if (p == MAP_FAILED) return;

    char* cp = (char*)p;
    for (size_t i = 0; i < size; i++) cp[i] = (char)(i & 0x7F);

    int ok = 1;
    for (size_t i = 0; i < size; i++) {
        if (cp[i] != (char)(i & 0x7F)) { ok = 0; break; }
    }
    check(ok, "mmap large: data correct");

    int r = mprotect(p, size / 2, PROT_READ);
    check(r == 0, "mprotect first half PROT_READ");

    r = mprotect(p, size / 2, PROT_READ | PROT_WRITE);
    check(r == 0, "mprotect first half back to RW");

    r = munmap(p, size / 2);
    check(r == 0, "munmap first half");

    r = munmap((char*)p + size / 2, size / 2);
    check(r == 0, "munmap second half");
}

/* ------------------------------------------------------------------ */
/*  30. concurrent mmap/brk in child                                   */
/* ------------------------------------------------------------------ */

static void test_mmap_fork_isolation(void) {
    section("30. mmap/brk isolation across fork");

    void* parent_map = mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(parent_map != MAP_FAILED, "parent mmap before fork");

    if (parent_map == MAP_FAILED) return;
    ((char*)parent_map)[0] = 0x55;

    uint64_t parent_brk = (uint64_t)sys_brk((void*)0);

    pid_t child = fork();
    if (child == 0) {
        ((char*)parent_map)[0] = 0x66;
        uint64_t nb = parent_brk + 4096 * 16;
        sys_brk((void*)nb);
        munmap(parent_map, 4096);
        _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);

    check(((unsigned char*)parent_map)[0] == 0x55,
          "parent mmap value unchanged after child modified its copy");

    uint64_t after_brk = (uint64_t)sys_brk((void*)0);
    check(after_brk == parent_brk,
          "parent brk unaffected by child brk call");

    munmap(parent_map, 4096);
}

/* ------------------------------------------------------------------ */
/*  31. filesystem: unlink                                              */
/* ------------------------------------------------------------------ */

static void test_unlink(void) {
    section("31. filesystem unlink");

    int fd = open("/to_delete.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file to unlink");
    if (fd >= 0) {
        write(fd, "bye", 3);
        close(fd);
    }

    int fd_before = open("/to_delete.txt", O_RDONLY);
    check(fd_before >= 0, "file exists before unlink");
    if (fd_before >= 0) close(fd_before);

    int r = unlink("/to_delete.txt");

    if (r == 0) {
        int fd_after = open("/to_delete.txt", O_RDONLY);
        check(fd_after < 0, "file gone after unlink");
        if (fd_after >= 0) close(fd_after);
    }
}

/* ------------------------------------------------------------------ */
/*  32. readv/writev stress                                             */
/* ------------------------------------------------------------------ */

static void test_readv_writev_stress(void) {
    section("32. readv/writev stress");

    int fd = open("/iov_stress.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open file for iov stress");
    if (fd < 0) return;

    char bufs[8][64];
    struct iovec wv[8];
    for (int i = 0; i < 8; i++) {
        memset(bufs[i], 'A' + i, 64);
        wv[i].iov_base = bufs[i];
        wv[i].iov_len  = 64;
    }

    ssize_t w = writev(fd, wv, 8);
    check(w == 512, "writev 8 x 64 = 512 bytes");

    lseek(fd, 0, SEEK_SET);

    char rbufs[8][64];
    struct iovec rv[8];
    for (int i = 0; i < 8; i++) {
        rbufs[i][0] = 0;
        rv[i].iov_base = rbufs[i];
        rv[i].iov_len  = 64;
    }
    ssize_t r = readv(fd, rv, 8);
    check(r == 512, "readv 8 x 64 = 512 bytes");

    int ok = 1;
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 64; j++) {
            if ((unsigned char)rbufs[i][j] != (unsigned char)('A' + i)) { ok = 0; break; }
        }
    }
    check(ok, "readv data matches writev data");

    struct iovec bad_iov[2];
    bad_iov[0].iov_base = (void*)0;
    bad_iov[0].iov_len  = 10;
    bad_iov[1].iov_base = (void*)0;
    bad_iov[1].iov_len  = 10;
    ssize_t br = readv(fd, bad_iov, 2);
    check(br < 0, "readv with NULL iov_base fails");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  33. deep directory traversal                                       */
/* ------------------------------------------------------------------ */

static void test_deep_path(void) {
    section("33. deep directory traversal");

    mkdir("/deep", 0755);
    mkdir("/deep/a", 0755);
    mkdir("/deep/a/b", 0755);
    mkdir("/deep/a/b/c", 0755);
    mkdir("/deep/a/b/c/d", 0755);

    int r = chdir("/deep/a/b/c/d");
    check(r == 0, "chdir to depth-5 directory");

    char cwd[256];
    getcwd(cwd, 256);
    check(strcmp(cwd, "/deep/a/b/c/d") == 0, "cwd correct at depth 5");

    r = chdir("../..");
    check(r == 0, "chdir ../.. from depth 5");
    getcwd(cwd, 256);
    check(strcmp(cwd, "/deep/a/b") == 0, "cwd correct after ../.. from depth 5");

    int fd = open("/deep/a/b/c/d/file.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file at depth 5");
    if (fd >= 0) {
        write(fd, "deep", 4);
        close(fd);
    }

    fd = open("/deep/a/b/c/d/file.txt", O_RDONLY);
    check(fd >= 0, "reopen file at depth 5 by absolute path");
    if (fd >= 0) {
        char buf[8];
        int n = (int)read(fd, buf, 8);
        check(n == 4 && memcmp(buf, "deep", 4) == 0, "content correct");
        close(fd);
    }
    rmdir("/deep/a/b/c/d");
    rmdir("/deep/a/b/c");
    rmdir("/deep/a/b");
    rmdir("/deep/a");
    rmdir("/deep");

    chdir("/");
}

/* ------------------------------------------------------------------ */
/*  34. many small file creates                                         */
/* ------------------------------------------------------------------ */

static void test_many_files(void) {
    section("34. many file creates");

    mkdir("/many", 0755);
    int created = 0;
    char path[256];

    for (int i = 0; i < 64; i++) {
        snprintf(path, sizeof(path), "/many/f%d.txt", i);

        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) break;
        char hdr[4];
        hdr[0] = 'F'; hdr[1] = (char)i; hdr[2] = 0; hdr[3] = 0;
        write(fd, hdr, 4);
        close(fd);
        created++;
    }
    printf("    created %d files\n", created);
    check(created >= 32, "created at least 32 files in /many");

    int ok = 1;
    for (int i = 0; i < created; i++) {
        snprintf(path, sizeof(path), "/many/f%d.txt", i);

        int fd = open(path, O_RDONLY);
        if (fd < 0) { ok = 0; break; }
        char buf[4];
        int n = (int)read(fd, buf, 4);
        if (n != 4 || buf[0] != 'F' || (unsigned char)buf[1] != (unsigned char)i)
            { ok = 0; close(fd); break; }
        close(fd);
    }
    check(ok, "all created files have correct content");
}

/* ------------------------------------------------------------------ */
/*  35. large file (multi-block / indirect blocks)                     */
/* ------------------------------------------------------------------ */

static void test_large_file(void) {
    section("35. large file (indirect blocks)");

    int fd = open("/large_indirect.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create large file");
    if (fd < 0) return;

    const int BLOCK = 1024;
    const int NBLOCKS = 20;
    char wbuf[BLOCK];
    for (int i = 0; i < NBLOCKS; i++) {
        memset(wbuf, (char)i, BLOCK);
        ssize_t w = write(fd, wbuf, BLOCK);
        if (w != BLOCK) {
            printf("    write failed at block %d\n", i);
            check(0, "large file: all blocks written");
            close(fd);
            return;
        }
    }
    check(1, "large file: all blocks written");

    struct stat st;
    fstat(fd, &st);
    check(st.st_size == BLOCK * NBLOCKS, "large file: size correct");

    lseek(fd, 0, SEEK_SET);
    int ok = 1;
    for (int i = 0; i < NBLOCKS; i++) {
        char rbuf[BLOCK];
        ssize_t r = read(fd, rbuf, BLOCK);
        if (r != BLOCK) { ok = 0; break; }
        for (int j = 0; j < BLOCK; j++) {
            if ((unsigned char)rbuf[j] != (unsigned char)i) { ok = 0; break; }
        }
        if (!ok) break;
    }
    check(ok, "large file: all blocks verified on sequential read");

    for (int i = NBLOCKS - 1; i >= 0; i--) {
        lseek(fd, (int64_t)i * BLOCK, SEEK_SET);
        char rbuf[BLOCK];
        ssize_t r = read(fd, rbuf, BLOCK);
        if (r != BLOCK || (unsigned char)rbuf[0] != (unsigned char)i) { ok = 0; break; }
    }
    check(ok, "large file: all blocks verified on reverse random read");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  36. read-only flag enforcement                                      */
/* ------------------------------------------------------------------ */

static void test_flags_enforcement(void) {
    section("36. read/write flag enforcement");

    int fd = open("/rwtest.txt", O_RDONLY);
    check(fd >= 0, "open O_RDONLY");
    if (fd >= 0) {
        ssize_t w = write(fd, "x", 1);
        check(w < 0, "write to O_RDONLY fd fails");
        close(fd);
    }

    fd = open("/flags_wo.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open O_WRONLY");
    if (fd >= 0) {
        write(fd, "hello", 5);
        lseek(fd, 0, SEEK_SET);
        char buf[8];
        ssize_t r = read(fd, buf, 5);
        check(r < 0, "read from O_WRONLY fd fails");
        close(fd);
    }

    fd = open("/flags_rw.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open O_RDWR");
    if (fd >= 0) {
        ssize_t w = write(fd, "data", 4);
        check(w == 4, "write to O_RDWR ok");
        lseek(fd, 0, SEEK_SET);
        char buf[8];
        ssize_t r = read(fd, buf, 4);
        check(r == 4, "read from O_RDWR ok");
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/*  37. malloc / free / calloc / realloc                               */
/* ------------------------------------------------------------------ */

static void test_malloc(void) {
    section("37. malloc / calloc / realloc / free");

    /* implementation-defined; musl returns a unique freeable pointer */
    void* p = malloc(0);
    check(1, "malloc(0) does not crash");
    free(p);
    check(1, "free(malloc(0)) does not crash");

    p = malloc(64);
    check(p != (void*)0, "malloc(64) non-null");
    if (p) {
        memset(p, 0xAA, 64);
        check(((unsigned char*)p)[63] == 0xAA, "malloc memory writable");
        free(p);
    }

    p = calloc(16, 8);
    check(p != (void*)0, "calloc(16,8) non-null");
    if (p) {
        int ok = 1;
        for (int i = 0; i < 128; i++) if (((unsigned char*)p)[i] != 0) { ok = 0; break; }
        check(ok, "calloc memory is zero-initialized");
        free(p);
    }

    p = malloc(32);
    check(p != (void*)0, "malloc(32) for realloc test");
    if (p) {
        memset(p, 0xBB, 32);
        void* p2 = realloc(p, 128);
        check(p2 != (void*)0, "realloc to larger size");
        if (p2) {
            int ok = 1;
            for (int i = 0; i < 32; i++) if (((unsigned char*)p2)[i] != 0xBB) { ok = 0; break; }
            check(ok, "realloc preserves original data");
            memset(p2, 0xCC, 128);
            check(((unsigned char*)p2)[127] == 0xCC, "realloc extra space writable");
            free(p2);
        }
    }

    free((void*)0);
    check(1, "free(NULL) does not crash");

    void* ptrs[32];
    int ok2 = 1;
    for (int i = 0; i < 32; i++) {
        ptrs[i] = malloc(64 * (i + 1));
        if (!ptrs[i]) { ok2 = 0; break; }
        memset(ptrs[i], (char)i, 64 * (i + 1));
    }
    check(ok2, "32 sequential mallocs all succeed");

    int ok3 = 1;
    for (int i = 0; i < 32; i++) {
        if (!ptrs[i]) continue;
        unsigned char* p3 = (unsigned char*)ptrs[i];
        for (int j = 0; j < 64 * (i + 1); j++) {
            if (p3[j] != (unsigned char)i) { ok3 = 0; break; }
        }
        if (!ok3) break;
    }
    check(ok3, "all malloc'd regions contain correct data");
    for (int i = 0; i < 32; i++) if (ptrs[i]) free(ptrs[i]);

    void* p4 = malloc(64);
    void* p5 = malloc(64);
    check(p4 != (void*)0 && p5 != (void*)0, "malloc works after mass free");
    if (p4) free(p4);
    if (p5) free(p5);
}

/* ------------------------------------------------------------------ */
/*  38. string functions                                                */
/* ------------------------------------------------------------------ */

static void test_string_ops(void) {
    section("38. string utility functions");

    check(strlen("hello") == 5, "strlen basic");
    check(strlen("") == 0,      "strlen empty");

    check(strcmp("abc", "abc") == 0,  "strcmp equal");
    check(strcmp("abc", "abd") <  0,  "strcmp less");
    check(strcmp("abd", "abc") >  0,  "strcmp greater");
    check(strcmp("",    "a")   <  0,  "strcmp empty vs non");

    check(strncmp("abcX", "abcY", 3) == 0, "strncmp first 3 equal");
    check(strncmp("abcX", "abcY", 4) != 0, "strncmp 4 differs");

    char dst[32];
    strcpy(dst, "hello");
    check(strcmp(dst, "hello") == 0, "strcpy");

    strncpy(dst, "world!!", 5);
    dst[5] = '\0';
    check(strcmp(dst, "world") == 0, "strncpy");

    strcpy(dst, "hello");
    strcat(dst, " world");
    check(strcmp(dst, "hello world") == 0, "strcat");

    const char* p = strchr("hello", 'l');
    check(p != (const char*)0 && *p == 'l', "strchr found");
    p = strchr("hello", 'z');
    check(p == (const char*)0, "strchr not found returns NULL");

    check(abs(-5)  == 5,  "abs(-5)");
    check(abs(5)   == 5,  "abs(5)");
    check(labs(-9999999L) == 9999999L, "labs");

    char numbuf[32];
    snprintf(numbuf, sizeof(numbuf), "%d", 12345);
    check(strcmp(numbuf, "12345") == 0, "snprintf decimal");
    snprintf(numbuf, sizeof(numbuf), "%x", 255);
    check(strcmp(numbuf, "ff") == 0, "snprintf hex");
    snprintf(numbuf, sizeof(numbuf), "%d", -42);
    check(strcmp(numbuf, "-42") == 0, "snprintf negative");
    int n = snprintf(numbuf, 4, "%s", "truncated");
    check(n == 9 && strcmp(numbuf, "tru") == 0, "snprintf truncates, returns full length");

    check(atoi("42")    == 42,    "atoi positive");
    check(atoi("-7")    == -7,    "atoi negative");
    check(atoi("0")     == 0,     "atoi zero");
    check(atol("99999") == 99999L, "atol large");
    check(strtol("0x1f", NULL, 16) == 31, "strtol hex");

    char* dup = strdup("dup me");
    check(dup != NULL && strcmp(dup, "dup me") == 0, "strdup");
    free(dup);
}

/* ------------------------------------------------------------------ */
/*  39. bad pointer stress for every syscall                           */
/* ------------------------------------------------------------------ */

static void test_bad_pointers(void) {
    section("39. bad pointer stress");

    char cwd[256];

    check(read(-1, cwd, 10) < 0,  "read  bad fd");
    check(write(-1, cwd, 10) < 0, "write bad fd");

    check(read(0, (void*)0, 10) < 0,                    "read  NULL buf");
    check(write(1, (void*)0, 10) < 0,                   "write NULL buf");
    check(read(0, (void*)0xDEADBEEFULL, 10) < 0,        "read  bad buf");
    check(write(1, (void*)0xDEADBEEFULL, 10) < 0,       "write bad buf");

    check(open((const char*)0, O_RDONLY) < 0,            "open NULL path");
    check(open((const char*)0xDEAD, O_RDONLY) < 0,       "open bad path");
    check(mkdir((const char*)0, 0755) < 0,               "mkdir NULL path");
    check(chdir((const char*)0) < 0,                     "chdir NULL path");
    check(execve((const char*)0, (char* const*)0, (char* const*)0) < 0,
          "execve NULL path");

    /* raw syscalls where musl would fault or short-circuit in userspace */
    check(syscall(SYS_fstat, 0, (struct stat*)0) < 0,    "fstat NULL stat");
    check(syscall(SYS_fstat, 0, (struct stat*)0x8) < 0,  "fstat bad stat");

    check(syscall(SYS_getcwd, (char*)0, 256) < 0,        "getcwd NULL buf");
    check(syscall(SYS_getcwd, cwd, 0) < 0,               "getcwd size 0");

    check(uname((struct utsname*)0) < 0,                 "uname NULL");
    check(clock_gettime(CLOCK_REALTIME, (struct timespec*)0) < 0, "clock_gettime NULL");

    check(syscall(SYS_mprotect, (void*)1, 4096, PROT_READ) < 0, "mprotect unaligned");
    check(munmap((void*)1, 4096) < 0,                    "munmap unaligned");

    struct iovec bad_iov;
    bad_iov.iov_base = (void*)0;
    bad_iov.iov_len  = 10;
    check(writev(1, &bad_iov, 1) < 0, "writev NULL iov_base");

    check(lseek(-1, 0, SEEK_SET) < 0, "lseek bad fd");
    check(close(-1) < 0,              "close -1");
    check(close(9999) < 0,            "close oob fd");
}

/* ------------------------------------------------------------------ */
/*  40. concurrent children sharing same file                          */
/* ------------------------------------------------------------------ */

static void test_concurrent_file_access(void) {
    section("40. concurrent children, same file");

    int fd = open("/concurrent.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file for concurrent test");
    if (fd < 0) return;

    char zero[256];
    memset(zero, 0, 256);
    write(fd, zero, 256);
    close(fd);

    int N = 4;
    pid_t pids[4];
    for (int i = 0; i < N; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            int cfd = open("/concurrent.txt", O_RDWR);
            if (cfd < 0) _exit(1);
            lseek(cfd, i * 64, SEEK_SET);
            char buf[64];
            memset(buf, 'A' + i, 64);
            write(cfd, buf, 64);
            close(cfd);
            _exit(0);
        }
    }

    int ok = 1;
    for (int i = 0; i < N; i++) {
        int st = 0;
        waitpid(pids[i], &st, 0);
        if (WEXITSTATUS(st) != 0) ok = 0;
    }
    check(ok, "all concurrent children exited 0");

    fd = open("/concurrent.txt", O_RDONLY);
    if (fd >= 0) {
        char rbuf[256];
        read(fd, rbuf, 256);
        ok = 1;
        for (int i = 0; i < N; i++) {
            for (int j = 0; j < 64; j++) {
                if ((unsigned char)rbuf[i * 64 + j] != (unsigned char)('A' + i))
                    { ok = 0; break; }
            }
        }
        check(ok, "all concurrent writes at non-overlapping offsets correct");
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/*  41. futex basic: WAIT/WAKE, EAGAIN, bad pointers                   */
/* ------------------------------------------------------------------ */

static void test_futex_basic(void) {
    section("41. futex — basic WAIT / WAKE");

    uint32_t* fw = (uint32_t*)mmap((void*)0, 4096,
                                    PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(fw != MAP_FAILED, "mmap shared futex word");
    if (fw == MAP_FAILED) return;
    *fw = 0;

    pid_t child = fork();
    if (child == 0) {
        futex(fw, FUTEX_WAIT, 0, 0);
        _exit(*fw == 1 ? 0 : 1);
    }

    volatile long s = 0;
    for (long i = 0; i < 3000000L; i++) s++;

    *fw = 1;
    long woken = futex(fw, FUTEX_WAKE, 1, 0);
    check(woken == 1, "FUTEX_WAKE returns 1 (one waiter)");

    int st = 0;
    waitpid(child, &st, 0);
    check(st == 0, "child woke correctly and saw *fw == 1");

    errno = 0;
    long r = futex(fw, FUTEX_WAIT, 0, 0);
    check(r == -1 && errno == EAGAIN, "FUTEX_WAIT returns EAGAIN when *uaddr != val");

    long w = futex(fw, FUTEX_WAKE, 1, 0);
    check(w == 0, "FUTEX_WAKE with no waiters returns 0");

    errno = 0;
    r = futex((uint32_t*)0, FUTEX_WAIT, 0, 0);
    check(r == -1 && errno == EINVAL, "futex(NULL) → EINVAL");
    errno = 0;
    r = futex((uint32_t*)0x3, FUTEX_WAIT, 0, 0);
    check(r == -1 && errno == EINVAL, "futex(unaligned) → EINVAL");
    errno = 0;
    r = futex((uint32_t*)-1L, FUTEX_WAIT, 0, 0);
    check(r == -1 && errno == EINVAL, "futex(0xfff…) → EINVAL");

    munmap(fw, 4096);
}

/* ------------------------------------------------------------------ */
/*  42. futex: multiple waiters, wake-all, wake-N                      */
/* ------------------------------------------------------------------ */

static void test_futex_multi_wake(void) {
    section("42. futex — multiple waiters");

    uint32_t* fw = (uint32_t*)mmap((void*)0, 4096,
                                    PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(fw != MAP_FAILED, "mmap shared futex word");
    if (fw == MAP_FAILED) return;
    *fw = 0;

    uint32_t* counter = (uint32_t*)(fw + 1);
    *counter = 0;

    const int N = 4;
    pid_t pids[4];
    for (int i = 0; i < N; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            futex(fw, FUTEX_WAIT, 0, 0);
            __sync_fetch_and_add(counter, 1);
            _exit(0);
        }
    }

    volatile long sp = 0;
    for (long i = 0; i < 5000000L; i++) sp++;

    long w = futex(fw, FUTEX_WAKE, 2, 0);
    check(w == 2, "FUTEX_WAKE(2) wakes exactly 2");

    w = futex(fw, FUTEX_WAKE, ~0, 0);
    check(w == 2, "FUTEX_WAKE(INT_MAX) wakes remaining 2");

    for (int i = 0; i < N; i++) {
        int st = 0;
        waitpid(pids[i], &st, 0);
    }
    check((int)*counter == N, "all 4 children incremented counter");

    munmap(fw, 4096);
}

/* ------------------------------------------------------------------ */
/*  43. futex: EAGAIN race — value changes before kernel queues us     */
/* ------------------------------------------------------------------ */

static void test_futex_eagain_race(void) {
    section("43. futex — EAGAIN race window");

    uint32_t* fw = (uint32_t*)mmap((void*)0, 4096,
                                    PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(fw != MAP_FAILED, "mmap");
    if (fw == MAP_FAILED) return;

    *fw = 42;

    errno = 0;
    long r = futex(fw, FUTEX_WAIT, 0, 0);
    check(r == -1 && errno == EAGAIN, "EAGAIN when val doesn't match on entry");

    pid_t child = fork();
    if (child == 0) {
        long rc = futex(fw, FUTEX_WAIT, 42, 0);
        _exit(rc == 0 ? 0 : 1);
    }

    volatile long sp = 0;
    for (long i = 0; i < 2000000L; i++) sp++;

    *fw = 99;
    futex(fw, FUTEX_WAKE, 1, 0);

    int st = 0;
    waitpid(child, &st, 0);
    check(st == 0, "child correctly waited on val==42 and was woken");

    munmap(fw, 4096);
}

/* ------------------------------------------------------------------ */
/*  44. pthread: basic thread creation, gettid vs getpid               */
/* ------------------------------------------------------------------ */

struct tid_info {
    pid_t tid;
    pid_t pid;
};

static void* thread_record_tid(void* arg) {
    struct tid_info* out = (struct tid_info*)arg;
    out->tid = gettid();
    out->pid = getpid();
    sched_yield();
    return (void*)0x1234;
}

static void test_clone_basic(void) {
    section("44. pthread — basic thread, gettid vs getpid");

    struct tid_info info = { 0, 0 };
    pthread_t t;
    int r = pthread_create(&t, NULL, thread_record_tid, &info);
    check(r == 0, "pthread_create succeeds");
    if (r != 0) return;

    void* ret = NULL;
    r = pthread_join(t, &ret);
    check(r == 0, "pthread_join succeeds");
    check(ret == (void*)0x1234, "pthread_join returns thread's return value");

    check(info.tid != 0,         "child TID was recorded");
    check(info.tid != gettid(),  "child TID != parent TID");
    check(info.pid == getpid(),  "thread getpid() == parent getpid() (CLONE_THREAD)");
    check(getpid() == gettid(),  "in main thread, getpid() == gettid()");
}

/* ------------------------------------------------------------------ */
/*  45. pthread: thread sees shared address space                      */
/* ------------------------------------------------------------------ */

static volatile uint32_t g_shared_var = 0;

static void* thread_write_shared(void* arg) {
    (void)arg;
    g_shared_var = 0xDEADBEEF;
    return NULL;
}

static void test_clone_shared_memory(void) {
    section("45. pthread — shared address space (CLONE_VM)");

    g_shared_var = 0;

    pthread_t t;
    int r = pthread_create(&t, NULL, thread_write_shared, NULL);
    check(r == 0, "pthread_create");
    if (r == 0) pthread_join(t, NULL);

    check(g_shared_var == 0xDEADBEEF,
          "parent sees thread's write to global variable");
}

/* ------------------------------------------------------------------ */
/*  46. pthread: shared fd table (CLONE_FILES)                         */
/* ------------------------------------------------------------------ */

static int   g_fd_shared  = -1;
static char  g_fd_buf[16] = {0};

static void* thread_read_fd(void* arg) {
    (void)arg;
    ssize_t n = read(g_fd_shared, g_fd_buf, 5);
    return (void*)(intptr_t)n;
}

static void test_clone_shared_fds(void) {
    section("46. pthread — shared fd table (CLONE_FILES)");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open file for fd-sharing test");
    if (fd < 0) return;
    g_fd_shared = fd;
    memset(g_fd_buf, 0, sizeof(g_fd_buf));

    pthread_t t;
    void* ret = NULL;
    int r = pthread_create(&t, NULL, thread_read_fd, NULL);
    check(r == 0, "pthread_create for fd test");
    if (r == 0) pthread_join(t, &ret);

    check((intptr_t)ret == 5 && g_fd_buf[0] != 0,
          "thread successfully read from parent's fd");

    close(fd);
    g_fd_shared = -1;
}

/* ------------------------------------------------------------------ */
/*  47. pthread mutex: lock/unlock, no data races                      */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_mutex       = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_mutex_count = 0;

static void* thread_mutex_increment(void* arg) {
    int iters = *(int*)arg;
    for (int i = 0; i < iters; i++) {
        pthread_mutex_lock(&g_mutex);
        uint32_t v = g_mutex_count;
        sched_yield();
        g_mutex_count = v + 1;
        pthread_mutex_unlock(&g_mutex);
    }
    return NULL;
}

static void test_mutex_basic(void) {
    section("47. pthread mutex — lock/unlock, no data races");

    g_mutex_count = 0;
    int iters = 200;

    pthread_t threads[4];
    int created = 0;
    for (int i = 0; i < 4; i++) {
        int r = pthread_create(&threads[i], NULL, thread_mutex_increment, &iters);
        check(r == 0, "create mutex-test thread");
        if (r == 0) created++;
    }
    for (int i = 0; i < created; i++) pthread_join(threads[i], NULL);

    check((int)g_mutex_count == 4 * iters,
          "mutex: final count == 4 * iters (no lost updates)");

    check(pthread_mutex_trylock(&g_mutex) == 0, "trylock on free mutex succeeds");
    check(pthread_mutex_trylock(&g_mutex) == EBUSY, "trylock on held mutex returns EBUSY");
    pthread_mutex_unlock(&g_mutex);
}

/* ------------------------------------------------------------------ */
/*  48. pthread mutex: contention stress                               */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_stress_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_stress_count = 0;

static void* thread_stress_lock(void* arg) {
    int n = *(int*)arg;
    for (int i = 0; i < n; i++) {
        pthread_mutex_lock(&g_stress_mutex);
        g_stress_count++;
        pthread_mutex_unlock(&g_stress_mutex);
    }
    return NULL;
}

static void test_mutex_stress(void) {
    section("48. pthread mutex — contention stress");

    g_stress_count = 0;
    int iters = 500;
    const int NT = 4;
    pthread_t tt[4];
    int created = 0;

    for (int i = 0; i < NT; i++) {
        int r = pthread_create(&tt[i], NULL, thread_stress_lock, &iters);
        check(r == 0, "create stress thread");
        if (r == 0) created++;
    }
    for (int i = 0; i < created; i++)
        pthread_join(tt[i], NULL);

    check((int)g_stress_count == NT * iters,
          "stress: count == NT * iters");
}

/* ------------------------------------------------------------------ */
/*  49. POSIX semaphore: producer / consumer                           */
/* ------------------------------------------------------------------ */

#define PIPE_LEN 16

static sem_t           g_empty;
static sem_t           g_full;
static pthread_mutex_t g_pipe_mutex = PTHREAD_MUTEX_INITIALIZER;
static int             g_pipe[PIPE_LEN];
static int             g_pipe_head = 0;
static int             g_pipe_tail = 0;
static int             g_pipe_total_consumed = 0;
static int             g_pipe_order_ok = 1;

#define PROD_ITEMS 64

static void* thread_producer(void* arg) {
    (void)arg;
    for (int i = 0; i < PROD_ITEMS; i++) {
        sem_wait(&g_empty);
        pthread_mutex_lock(&g_pipe_mutex);
        g_pipe[g_pipe_tail % PIPE_LEN] = i;
        g_pipe_tail++;
        pthread_mutex_unlock(&g_pipe_mutex);
        sem_post(&g_full);
    }
    return NULL;
}

static void* thread_consumer(void* arg) {
    (void)arg;
    for (int i = 0; i < PROD_ITEMS; i++) {
        sem_wait(&g_full);
        pthread_mutex_lock(&g_pipe_mutex);
        int v = g_pipe[g_pipe_head % PIPE_LEN];
        if (v != i) g_pipe_order_ok = 0;
        g_pipe_head++;
        g_pipe_total_consumed++;
        pthread_mutex_unlock(&g_pipe_mutex);
        sem_post(&g_empty);
    }
    return NULL;
}

static void test_semaphore_producer_consumer(void) {
    section("49. sem_t — producer / consumer pipeline");

    check(sem_init(&g_empty, 0, PIPE_LEN) == 0, "sem_init empty");
    check(sem_init(&g_full,  0, 0) == 0,        "sem_init full");
    g_pipe_head = g_pipe_tail = g_pipe_total_consumed = 0;
    g_pipe_order_ok = 1;

    pthread_t prod, cons;
    int rp = pthread_create(&prod, NULL, thread_producer, NULL);
    int rc = pthread_create(&cons, NULL, thread_consumer, NULL);
    check(rp == 0, "create producer");
    check(rc == 0, "create consumer");
    if (rp == 0) pthread_join(prod, NULL);
    if (rc == 0) pthread_join(cons, NULL);

    check(g_pipe_total_consumed == PROD_ITEMS,
          "consumer received all produced items");
    check(g_pipe_order_ok, "items consumed in FIFO order");
    check(g_pipe_head == g_pipe_tail,
          "pipe is empty at end");

    int v = -1;
    sem_getvalue(&g_empty, &v);
    check(v == PIPE_LEN, "empty-slot semaphore back to PIPE_LEN");
    check(sem_trywait(&g_full) == -1 && errno == EAGAIN,
          "sem_trywait on zero semaphore fails with EAGAIN");

    sem_destroy(&g_empty);
    sem_destroy(&g_full);
}

/* ------------------------------------------------------------------ */
/*  50. POSIX semaphore: multi-producer multi-consumer                 */
/* ------------------------------------------------------------------ */

static sem_t           g_mc_empty;
static sem_t           g_mc_full;
static pthread_mutex_t g_mc_mutex = PTHREAD_MUTEX_INITIALIZER;
static int             g_mc_produced = 0;
static int             g_mc_consumed = 0;
#define MC_ITEMS 50
#define MC_PRODS 2
#define MC_CONS  2

static void* thread_mc_producer(void* arg) {
    (void)arg;
    for (int i = 0; i < MC_ITEMS; i++) {
        sem_wait(&g_mc_empty);
        pthread_mutex_lock(&g_mc_mutex);
        g_mc_produced++;
        pthread_mutex_unlock(&g_mc_mutex);
        sem_post(&g_mc_full);
    }
    return NULL;
}

static void* thread_mc_consumer(void* arg) {
    (void)arg;
    for (int i = 0; i < MC_ITEMS; i++) {
        sem_wait(&g_mc_full);
        pthread_mutex_lock(&g_mc_mutex);
        g_mc_consumed++;
        pthread_mutex_unlock(&g_mc_mutex);
        sem_post(&g_mc_empty);
    }
    return NULL;
}

static void test_semaphore_multi(void) {
    section("50. sem_t — multi-producer multi-consumer");

    sem_init(&g_mc_empty, 0, PIPE_LEN);
    sem_init(&g_mc_full,  0, 0);
    g_mc_produced = g_mc_consumed = 0;

    pthread_t prods[MC_PRODS], cons[MC_CONS];
    int okp[MC_PRODS], okc[MC_CONS];
    for (int i = 0; i < MC_PRODS; i++) {
        okp[i] = pthread_create(&prods[i], NULL, thread_mc_producer, NULL) == 0;
        check(okp[i], "create mc producer");
    }
    for (int i = 0; i < MC_CONS; i++) {
        okc[i] = pthread_create(&cons[i], NULL, thread_mc_consumer, NULL) == 0;
        check(okc[i], "create mc consumer");
    }
    for (int i = 0; i < MC_PRODS; i++) if (okp[i]) pthread_join(prods[i], NULL);
    for (int i = 0; i < MC_CONS;  i++) if (okc[i]) pthread_join(cons[i], NULL);

    check(g_mc_produced == MC_PRODS * MC_ITEMS, "total produced correct");
    check(g_mc_consumed == MC_CONS  * MC_ITEMS, "total consumed correct");
    check(g_mc_produced == g_mc_consumed,       "produced == consumed");

    sem_destroy(&g_mc_empty);
    sem_destroy(&g_mc_full);
}

/* ------------------------------------------------------------------ */
/*  51. pthread: stack isolation + thread-local storage                */
/* ------------------------------------------------------------------ */

static volatile uint32_t g_tl_shared = 0;
static __thread int      t_tls_var   = 7;
static volatile int      g_tls_seen_in_thread = -1;

static void* thread_tl_write(void* arg) {
    (void)arg;
    volatile uint32_t local = 0xCAFEBABE;
    g_tl_shared = 0xBEEFCAFE;
    g_tls_seen_in_thread = t_tls_var;   /* fresh copy: initial value */
    t_tls_var = 1000;
    sched_yield();
    if (local != 0xCAFEBABE) {
        g_tl_shared = 0;
    }
    return NULL;
}

static void test_clone_thread_local(void) {
    section("51. pthread — stack isolation + TLS");

    g_tl_shared = 0;
    t_tls_var = 42;

    pthread_t t;
    int r = pthread_create(&t, NULL, thread_tl_write, NULL);
    check(r == 0, "pthread_create");
    if (r == 0) pthread_join(t, NULL);

    check(g_tl_shared == 0xBEEFCAFE,
          "parent sees thread's write to shared global");
    check(g_tls_seen_in_thread == 7, "thread sees its own __thread copy (initial value)");
    check(t_tls_var == 42, "thread's __thread write not visible in main thread");
}

/* ------------------------------------------------------------------ */
/*  52. pthread_barrier: N-thread barrier                              */
/* ------------------------------------------------------------------ */

#define BARRIER_N 4

static pthread_barrier_t g_barrier;
static pthread_mutex_t   g_barrier_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t          g_barrier_cnt    = 0;
static uint32_t          g_barrier_serial = 0;
static volatile int      g_barrier_broken = 0;

static void* thread_barrier(void* arg) {
    int rounds = *(int*)arg;
    for (int r = 0; r < rounds; r++) {
        pthread_mutex_lock(&g_barrier_mutex);
        g_barrier_cnt++;
        pthread_mutex_unlock(&g_barrier_mutex);

        int rc = pthread_barrier_wait(&g_barrier);
        if (rc == PTHREAD_BARRIER_SERIAL_THREAD) {
            pthread_mutex_lock(&g_barrier_mutex);
            g_barrier_serial++;
            /* everyone must have arrived for this round */
            if (g_barrier_cnt < (uint32_t)(BARRIER_N * (r + 1))) g_barrier_broken = 1;
            pthread_mutex_unlock(&g_barrier_mutex);
        } else if (rc != 0) {
            g_barrier_broken = 1;
        }

        /* second barrier so the serial thread's check runs before the
           next round's increments */
        pthread_barrier_wait(&g_barrier);
    }
    return NULL;
}

static void test_clone_futex_barrier(void) {
    section("52. pthread_barrier — N-thread barrier");

    g_barrier_cnt = 0;
    g_barrier_serial = 0;
    g_barrier_broken = 0;

    int r = pthread_barrier_init(&g_barrier, NULL, BARRIER_N);
    check(r == 0, "pthread_barrier_init");
    if (r != 0) return;

    int rounds = 3;
    pthread_t threads[BARRIER_N];
    int created = 0;
    for (int i = 0; i < BARRIER_N; i++) {
        r = pthread_create(&threads[i], NULL, thread_barrier, &rounds);
        check(r == 0, "create barrier thread");
        if (r == 0) created++;
    }
    for (int i = 0; i < created; i++)
        pthread_join(threads[i], NULL);

    check(created == BARRIER_N, "all barrier threads created");
    check((int)g_barrier_serial == rounds,
          "exactly one SERIAL_THREAD per round");
    check((int)g_barrier_cnt == BARRIER_N * rounds,
          "all threads participated in every round");
    check(!g_barrier_broken, "no thread passed the barrier early");

    pthread_barrier_destroy(&g_barrier);
}

/* ------------------------------------------------------------------ */
/*  53. nanosleep                                                       */
/* ------------------------------------------------------------------ */

static void test_nanosleep(void) {
    section("53. nanosleep");

    struct timespec req = { 0, 10 * 1000000 };
    int r = nanosleep(&req, (struct timespec*)0);
    check(r == 0, "nanosleep 10ms returns 0");

    struct timespec zero = { 0, 0 };
    r = nanosleep(&zero, (struct timespec*)0);
    check(r == 0, "nanosleep 0 returns 0");

    struct timespec rem = { 99, 99 };
    req.tv_sec = 0; req.tv_nsec = 5 * 1000000;
    r = nanosleep(&req, &rem);
    check(r == 0, "nanosleep with rem ptr returns 0");
    check(rem.tv_sec == 0 && rem.tv_nsec == 0, "rem is zero after normal completion");

    struct timespec bad = { 0, -1 };
    r = nanosleep(&bad, (struct timespec*)0);
    check(r < 0, "nanosleep negative nsec fails");

    bad.tv_nsec = 1000000000LL;
    r = nanosleep(&bad, (struct timespec*)0);
    check(r < 0, "nanosleep nsec>=1e9 fails");

    r = nanosleep((struct timespec*)0, (struct timespec*)0);
    check(r < 0, "nanosleep NULL req fails");

    struct timespec t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    req.tv_sec = 0; req.tv_nsec = 20 * 1000000;
    nanosleep(&req, (struct timespec*)0);
    clock_gettime(CLOCK_MONOTONIC, &t2);
    uint64_t ms1 = (uint64_t)t1.tv_sec * 1000 + t1.tv_nsec / 1000000;
    uint64_t ms2 = (uint64_t)t2.tv_sec * 1000 + t2.tv_nsec / 1000000;
    check(ms2 >= ms1 + 10, "time advanced by at least 10ms after 20ms nanosleep");
}

/* ------------------------------------------------------------------ */
/*  54. clock_getres                                                    */
/* ------------------------------------------------------------------ */

static void test_clock_getres(void) {
    section("54. clock_getres");

    struct timespec res;

    int r = clock_getres(CLOCK_MONOTONIC, &res);
    check(r == 0, "clock_getres CLOCK_MONOTONIC returns 0");
    check(res.tv_sec == 0, "resolution tv_sec == 0");
    check(res.tv_nsec > 0, "resolution tv_nsec > 0");
    check(res.tv_nsec <= 1000000000LL, "resolution tv_nsec <= 1s");
    printf("    CLOCK_MONOTONIC resolution: %ld ns\n", (long)res.tv_nsec);

    r = clock_getres(CLOCK_REALTIME, &res);
    check(r == 0, "clock_getres CLOCK_REALTIME returns 0");

    r = clock_getres(CLOCK_MONOTONIC, (struct timespec*)0);
    check(r == 0, "clock_getres NULL res returns 0 (clock exists check)");

    r = clock_getres(CLOCK_MONOTONIC, (struct timespec*)0x10);
    check(r < 0, "clock_getres bad ptr fails");
}

/* ------------------------------------------------------------------ */
/*  55. getppid                                                         */
/* ------------------------------------------------------------------ */

static void test_getppid(void) {
    section("55. getppid");

    pid_t ppid = getppid();
    check(ppid >= 0, "getppid returns non-negative");

    if (getpid() == 1) {
        check(ppid == 0 || ppid == 1, "init ppid is 0 or 1");
    }

    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        pid_t child_ppid = getppid();
        _exit(child_ppid == parent ? 0 : 1);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "child getppid == parent getpid");

    check(getppid() != getpid(), "ppid != pid");
}

/* ------------------------------------------------------------------ */
/*  56. gettimeofday                                                    */
/* ------------------------------------------------------------------ */

static void test_gettimeofday(void) {
    section("56. gettimeofday");

    struct timeval tv;
    int r = gettimeofday(&tv, (void*)0);
    check(r == 0, "gettimeofday returns 0");
    check(tv.tv_sec >= 0, "tv_sec non-negative");
    check(tv.tv_usec >= 0 && tv.tv_usec < 1000000, "tv_usec in [0, 1e6)");
    printf("    gettimeofday: sec=%ld usec=%ld\n", (long)tv.tv_sec, (long)tv.tv_usec);

    /* musl gettimeofday() is clock_gettime() + userspace copy, so the
       kernel's own gettimeofday is exercised through the raw syscall */
    r = (int)syscall(SYS_gettimeofday, &tv, (void*)0);
    check(r == 0, "raw SYS_gettimeofday returns 0");

    r = (int)syscall(SYS_gettimeofday, (struct timeval*)0, (void*)0);
    check(r == 0, "gettimeofday NULL tv returns 0");

    r = (int)syscall(SYS_gettimeofday, (struct timeval*)0x8, (void*)0);
    check(r < 0, "gettimeofday bad ptr fails");

    struct timeval tv2;
    gettimeofday(&tv, (void*)0);
    volatile long spin = 0;
    for (long i = 0; i < 2000000L; i++) spin++;
    gettimeofday(&tv2, (void*)0);
    uint64_t us1 = (uint64_t)tv.tv_sec  * 1000000 + (uint64_t)tv.tv_usec;
    uint64_t us2 = (uint64_t)tv2.tv_sec * 1000000 + (uint64_t)tv2.tv_usec;
    check(us2 >= us1, "gettimeofday is non-decreasing");

    struct timespec ts;
    gettimeofday(&tv, (void*)0);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    check(tv.tv_sec >= 0 && ts.tv_sec >= 0, "gettimeofday and clock_gettime both work");
}

/* ------------------------------------------------------------------ */
/*  57. getrusage                                                       */
/* ------------------------------------------------------------------ */

static void test_getrusage(void) {
    section("57. getrusage");

    struct rusage ru;
    int r = getrusage(RUSAGE_SELF, &ru);
    check(r == 0, "getrusage RUSAGE_SELF returns 0");
    check(ru.ru_utime.tv_sec >= 0, "ru_utime.tv_sec non-negative");
    check(ru.ru_stime.tv_sec >= 0, "ru_stime.tv_sec non-negative");

    r = getrusage(RUSAGE_CHILDREN, &ru);
    check(r == 0, "getrusage RUSAGE_CHILDREN returns 0");

    r = getrusage(RUSAGE_SELF, (struct rusage*)0);
    check(r < 0, "getrusage NULL fails");

    r = getrusage(RUSAGE_SELF, (struct rusage*)0x10);
    check(r < 0, "getrusage bad ptr fails");
}

/* ------------------------------------------------------------------ */
/*  58. umask                                                           */
/* ------------------------------------------------------------------ */

static void test_umask(void) {
    section("58. umask");

    mode_t old = umask(022);
    check(old <= 0777u, "umask returns valid old mask");

    mode_t cur = umask(022);
    check(cur == 022, "umask(022) round-trip");

    mode_t prev = umask(077);
    check(prev == 022, "umask previous value correct after change");

    umask(old);
    mode_t restored = umask(old);
    check(restored == old, "umask restored to original");
}

/* ------------------------------------------------------------------ */
/*  59. fcntl                                                           */
/* ------------------------------------------------------------------ */

static void test_fcntl(void) {
    section("59. fcntl");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open file for fcntl test");
    if (fd < 0) return;

    int r = fcntl(fd, F_GETFD, 0);
    check(r >= 0, "F_GETFD returns >= 0");

    r = fcntl(fd, F_SETFD, FD_CLOEXEC);
    check(r == 0, "F_SETFD FD_CLOEXEC returns 0");

    r = fcntl(fd, F_GETFL, 0);
    check(r >= 0, "F_GETFL returns >= 0");

    r = fcntl(fd, F_SETFL, 0);
    check(r == 0, "F_SETFL returns 0");

    int fd2 = fcntl(fd, F_DUPFD, 0);
    check(fd2 >= 0, "F_DUPFD returns valid fd");
    check(fd2 != fd, "F_DUPFD returns different fd");
    if (fd2 >= 0) {
        char buf[4];
        ssize_t n = read(fd2, buf, 1);
        check(n >= 0, "F_DUPFD result fd is readable");
        close(fd2);
    }

    r = fcntl(-1, F_GETFD, 0);
    check(r < 0, "fcntl on bad fd fails");

    r = fcntl(999, F_GETFD, 0);
    check(r < 0, "fcntl on oob fd fails");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  60. dup / dup2                                                      */
/* ------------------------------------------------------------------ */

static void test_dup_dup2(void) {
    section("60. dup / dup2");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open for dup test");
    if (fd < 0) return;

    int fd2 = dup(fd);
    check(fd2 >= 0, "dup returns valid fd");
    check(fd2 != fd, "dup returns different fd");

    if (fd2 >= 0) {
        char b1[8], b2[8];
        lseek(fd,  0, SEEK_SET);
        lseek(fd2, 0, SEEK_SET);
        read(fd,  b1, 4);
        read(fd2, b2, 4);
        check(memcmp(b1, b2, 4) == 0, "dup fd reads same content");
        close(fd2);
    }

    check(dup(-1) < 0, "dup(-1) fails");
    check(dup(999) < 0, "dup(999) fails");

    int fd3 = open("/readme.txt", O_RDONLY);
    check(fd3 >= 0, "second open for dup2 test");
    if (fd3 >= 0) {
        int target = fd3 + 1;
        close(target);

        int r = dup2(fd, target);
        check(r == target, "dup2 returns target fd");
        if (r == target) {
            char buf[4];
            lseek(target, 0, SEEK_SET);
            ssize_t n = read(target, buf, 4);
            check(n > 0, "dup2 target fd is readable");
            close(target);
        }
        close(fd3);
    }

    /* POSIX: dup2(fd, fd) is a no-op returning fd (musl checks this in
       userspace); the kernel-side rule is dup3(fd, fd) -> EINVAL */
    check(dup2(fd, fd) == fd, "dup2 oldfd==newfd returns fd");
    check(dup2(999, 999) < 0, "dup2(bad, bad) fails");
    long r3 = syscall(SYS_dup3, fd, fd, 0);
    check(r3 < 0, "dup3 oldfd==newfd fails (raw)");

    close(fd);
}

/* ------------------------------------------------------------------ */
/*  61. pread / pwrite                                                  */
/* ------------------------------------------------------------------ */

static void test_pread_pwrite(void) {
    section("61. pread / pwrite");

    int fd = open("/preadwrite_test.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file for pread/pwrite test");
    if (fd < 0) return;

    const char* data = "ABCDEFGHIJ";
    ssize_t w = pwrite(fd, data, 10, 0);
    check(w == 10, "pwrite 10 bytes at offset 0");

    w = pwrite(fd, "KLMNOP", 6, 10);
    check(w == 6, "pwrite 6 bytes at offset 10");

    int64_t pos = lseek(fd, 0, SEEK_CUR);
    check(pos == 0, "file position unchanged after pwrite");

    char buf[16];
    ssize_t r = pread(fd, buf, 10, 0);
    check(r == 10, "pread 10 bytes from offset 0");
    check(memcmp(buf, "ABCDEFGHIJ", 10) == 0, "pread data matches pwrite at offset 0");

    r = pread(fd, buf, 6, 10);
    check(r == 6, "pread 6 bytes from offset 10");
    check(memcmp(buf, "KLMNOP", 6) == 0, "pread data matches pwrite at offset 10");

    pos = lseek(fd, 0, SEEK_CUR);
    check(pos == 0, "file position unchanged after pread");

    lseek(fd, 5, SEEK_SET);
    pread(fd, buf, 4, 2);
    pos = lseek(fd, 0, SEEK_CUR);
    check(pos == 5, "pread does not change seeked position");

    r = pread(fd, buf, 4, -1);
    check(r < 0, "pread negative offset fails");

    w = pwrite(fd, "X", 1, -1);
    check(w < 0, "pwrite negative offset fails");

    r = pread(-1, buf, 4, 0);
    check(r < 0, "pread bad fd fails");

    w = pwrite(-1, "X", 1, 0);
    check(w < 0, "pwrite bad fd fails");

    r = pread(fd, (void*)0, 4, 0);
    check(r < 0, "pread NULL buf fails");

    close(fd);
    unlink("/preadwrite_test.txt");
}

/* ------------------------------------------------------------------ */
/*  62. ftruncate                                                       */
/* ------------------------------------------------------------------ */

static void test_ftruncate(void) {
    section("62. ftruncate");

    int fd = open("/trunc_test.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create file for ftruncate test");
    if (fd < 0) return;

    write(fd, "Hello, World!", 13);

    struct stat st;
    fstat(fd, &st);
    check(st.st_size == 13, "initial size == 13");

    int r = ftruncate(fd, 0);
    check(r == 0, "ftruncate to 0 returns 0");

    fstat(fd, &st);
    check(st.st_size == 0, "size == 0 after ftruncate(0)");

    lseek(fd, 0, SEEK_SET);
    char buf[8];
    ssize_t n = read(fd, buf, 8);
    check(n <= 0, "read after truncate returns EOF");

    lseek(fd, 0, SEEK_SET);
    write(fd, "XXXXXXXX", 8);
    fstat(fd, &st);
    check(st.st_size == 8, "size == 8 after write");

    r = ftruncate(fd, 0);
    check(r == 0, "second ftruncate(0) returns 0");
    fstat(fd, &st);
    check(st.st_size == 0, "size == 0 after second ftruncate");

    r = ftruncate(fd, -1);
    check(r < 0, "ftruncate negative length fails");

    r = ftruncate(-1, 0);
    check(r < 0, "ftruncate bad fd fails");

    close(fd);
    unlink("/trunc_test.txt");
}

/* ------------------------------------------------------------------ */
/*  63. readlink                                                        */
/* ------------------------------------------------------------------ */

static void test_readlink(void) {
    section("63. readlink");

    char buf[256];
    ssize_t r = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    check(r > 0, "readlink /proc/self/exe returns > 0 bytes");
    if (r > 0) {
        buf[r] = '\0';
        check(buf[0] == '/', "readlink result starts with /");
        printf("    /proc/self/exe -> %s\n", buf);
    }

    char small[4];
    r = readlink("/proc/self/exe", small, sizeof(small));
    check(r == (ssize_t)sizeof(small), "readlink truncates to bufsize");

    r = readlink("/nonexistent_link_xyz", buf, sizeof(buf));
    check(r < 0, "readlink nonexistent fails");

    r = readlink((const char*)0, buf, sizeof(buf));
    check(r < 0, "readlink NULL path fails");

    r = readlink("/proc/self/exe", (char*)0, 10);
    check(r < 0, "readlink NULL buf fails");

    /* musl readlink substitutes a 1-byte dummy buffer for bufsize 0 */
    r = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD, "/proc/self/exe", buf, 0);
    check(r < 0, "readlink bufsize=0 fails (raw)");
}

/* ------------------------------------------------------------------ */
/*  64. newfstatat                                                      */
/* ------------------------------------------------------------------ */

static void test_newfstatat(void) {
    section("64. newfstatat / stat");

    struct stat st;
    int r = stat("/readme.txt", &st);
    check(r == 0, "stat /readme.txt returns 0");
    check(st.st_size > 0, "stat st_size > 0");
    check(st.st_ino > 0,  "stat st_ino > 0");

    uint64_t readme_ino = st.st_ino;

    struct stat st_dir;
    r = stat("/", &st_dir);
    check(r == 0, "stat / returns 0");
    check((st_dir.st_mode & 0xF000) == 0x4000, "stat / mode is dir");

    struct stat st_bad;
    r = stat("/no_such_file_xyz.txt", &st_bad);
    check(r < 0, "stat nonexistent fails");

    r = fstatat(AT_FDCWD, "readme.txt", &st, 0);
    check(r == 0 || r < 0, "fstatat AT_FDCWD does not crash");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open for AT_EMPTY_PATH test");
    if (fd >= 0) {
        struct stat st2;
        r = fstatat(fd, "", &st2, AT_EMPTY_PATH);
        check(r == 0, "fstatat AT_EMPTY_PATH on fd returns 0");
        check(st2.st_ino == readme_ino, "AT_EMPTY_PATH ino matches readme.txt ino");

        /* musl only takes the SYS_fstat shortcut for exactly
           flag==AT_EMPTY_PATH; the raw newfstatat path is tested here */
        struct stat st3;
        r = (int)syscall(SYS_newfstatat, fd, "", &st3, AT_EMPTY_PATH);
        check(r == 0 && st3.st_ino == readme_ino, "raw newfstatat AT_EMPTY_PATH");
        close(fd);
    }

    /* musl stat copies through a local kstat -> raw syscall for bad ptrs */
    r = (int)syscall(SYS_newfstatat, AT_FDCWD, "/readme.txt", (struct stat*)0, 0);
    check(r < 0, "stat NULL statbuf fails");

    r = (int)syscall(SYS_newfstatat, AT_FDCWD, "/readme.txt", (struct stat*)0x10, 0);
    check(r < 0, "stat bad statbuf fails");

    r = stat((const char*)0, &st);
    check(r < 0, "stat NULL path fails");
}

/* ------------------------------------------------------------------ */
/*  65. getdents64                                                      */
/* ------------------------------------------------------------------ */

static void test_getdents64(void) {
    section("65. getdents64");

    int fd = open("/", O_RDONLY);
    check(fd >= 0, "open / for getdents64");
    if (fd < 0) return;

    char buf[2048];
    ssize_t r = getdents(fd, (struct dirent*)buf, sizeof(buf));
    check(r > 0, "getdents64 / returns > 0 bytes");

    int count = 0;
    int found_readme = 0;
    ssize_t pos = 0;
    while (pos < r) {
        struct dirent* d = (struct dirent*)(buf + pos);
        if (d->d_reclen == 0) break;
        if (strcmp(d->d_name, "readme.txt") == 0) found_readme = 1;
        count++;
        pos += d->d_reclen;
    }
    check(count > 0, "getdents64 returned at least one entry");
    check(found_readme, "getdents64 found readme.txt in /");
    printf("    root dir entries: %d\n", count);

    r = getdents(fd, (struct dirent*)buf, sizeof(buf));
    check(r >= 0, "second getdents64 call succeeds (0 = EOF ok)");

    lseek(fd, 0, SEEK_SET);
    r = getdents(fd, (struct dirent*)buf, sizeof(buf));
    check(r > 0, "getdents64 after lseek(0) works again");

    close(fd);

    fd = open("/", O_RDONLY);
    if (fd >= 0) {
        char tiny[4];
        r = getdents(fd, (struct dirent*)tiny, sizeof(tiny));
        check(r < 0, "getdents64 buffer too small fails");
        close(fd);
    }

    r = getdents(-1, (struct dirent*)buf, sizeof(buf));
    check(r < 0, "getdents64 bad fd fails");

    fd = open("/", O_RDONLY);
    if (fd >= 0) {
        r = getdents(fd, (struct dirent*)0, sizeof(buf));
        check(r < 0, "getdents64 NULL buf fails");
        close(fd);
    }

    mkdir("/dents_test", 0755);
    int f1 = open("/dents_test/aaa.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int f2 = open("/dents_test/bbb.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (f1 >= 0) close(f1);
    if (f2 >= 0) close(f2);

    fd = open("/dents_test", O_RDONLY);
    check(fd >= 0, "open /dents_test");
    if (fd >= 0) {
        r = getdents(fd, (struct dirent*)buf, sizeof(buf));
        check(r > 0, "getdents64 on new dir returns > 0");

        int found_a = 0, found_b = 0;
        pos = 0;
        while (pos < r) {
            struct dirent* d = (struct dirent*)(buf + pos);
            if (d->d_reclen == 0) break;
            if (strcmp(d->d_name, "aaa.txt") == 0) found_a = 1;
            if (strcmp(d->d_name, "bbb.txt") == 0) found_b = 1;
            pos += d->d_reclen;
        }
        check(found_a, "getdents64 found aaa.txt");
        check(found_b, "getdents64 found bbb.txt");
        close(fd);
    }

    /* the same directory through musl opendir/readdir */
    DIR* dir = opendir("/dents_test");
    check(dir != NULL, "opendir /dents_test");
    if (dir) {
        int seen_a = 0, seen_b = 0, seen_dot = 0, entries = 0;
        struct dirent* de;
        while ((de = readdir(dir)) != NULL) {
            entries++;
            if (strcmp(de->d_name, "aaa.txt") == 0) seen_a = 1;
            if (strcmp(de->d_name, "bbb.txt") == 0) seen_b = 1;
            if (strcmp(de->d_name, ".") == 0) seen_dot = 1;
        }
        check(seen_a && seen_b, "readdir finds aaa.txt and bbb.txt");
        check(seen_dot, "readdir returns .");
        check(entries == 4, "readdir returns 4 entries (., .., aaa, bbb)");

        rewinddir(dir);
        check(readdir(dir) != NULL, "readdir works after rewinddir");
        check(closedir(dir) == 0, "closedir");
    }

    unlink("/dents_test/aaa.txt");
    unlink("/dents_test/bbb.txt");
    rmdir("/dents_test");
}

/* ================================================================== */
/*  Signal syscall test suite — add to init.c                         */
/*  Tests: kill, sigaction, sigprocmask, sigpending, sigreturn,       */
/*         SIGKILL/SIGTERM default actions, sa_mask, inheritance      */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/*  Shared volatile state for signal handlers                         */
/* ------------------------------------------------------------------ */

static volatile int g_sig_received  = 0;
static volatile int g_sig_number    = 0;
static volatile int g_handler_calls = 0;

static void sig_record(int sig) {
    g_sig_received = 1;
    g_sig_number   = sig;
    g_handler_calls++;
}

static void sig_noop(int sig) {
    (void)sig;
}

static void set_action(struct sigaction* sa, void (*handler)(int)) {
    memset(sa, 0, sizeof(*sa));
    sa->sa_handler = handler;
    sigemptyset(&sa->sa_mask);
}

static int sigset_is_empty(const sigset_t* s) {
    for (int sig = 1; sig < 65; sig++)
        if (sigismember(s, sig) == 1) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/*  66. kill(self) + sigaction — basic delivery                       */
/* ------------------------------------------------------------------ */

static void test_signal_basic(void) {
    section("66. kill(self) + sigaction — basic delivery");

    g_sig_received  = 0;
    g_sig_number    = 0;
    g_handler_calls = 0;

    check(signal(SIGUSR1, sig_record) != SIG_ERR, "signal(SIGUSR1, handler) succeeds");

    int r = kill(getpid(), SIGUSR1);
    check(r == 0, "kill(self, SIGUSR1) returns 0");

    check(g_sig_received  == 1,       "handler called exactly once");
    check(g_sig_number    == SIGUSR1, "handler received correct signum");
    check(g_handler_calls == 1,       "handler_calls == 1");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  67. SIG_IGN — ignored signal is not delivered                     */
/* ------------------------------------------------------------------ */

static void test_signal_ign(void) {
    section("67. SIG_IGN — signal is ignored");

    g_sig_received = 0;

    signal(SIGUSR2, SIG_IGN);
    kill(getpid(), SIGUSR2);

    check(g_sig_received == 0, "SIG_IGN: handler not called");

    signal(SIGUSR2, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  68. sigaction: oldact returns previous handler                    */
/* ------------------------------------------------------------------ */

static void test_sigaction_oldact(void) {
    section("68. sigaction — oldact returns previous handler");

    struct sigaction first, second, old;
    set_action(&first,  sig_record);
    set_action(&second, sig_noop);

    sigaction(SIGUSR1, &first,  NULL);
    sigaction(SIGUSR1, &second, &old);

    check(old.sa_handler == sig_record,
          "oldact.sa_handler == first handler");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  69. sigaction on SIGKILL/SIGSTOP must return error                */
/* ------------------------------------------------------------------ */

static void test_sigaction_unblockable(void) {
    section("69. sigaction(SIGKILL/SIGSTOP) returns error");

    struct sigaction act;
    set_action(&act, sig_noop);

    int r1 = sigaction(SIGKILL, &act, NULL);
    check(r1 < 0, "sigaction(SIGKILL, handler) returns error");

    int r2 = sigaction(SIGSTOP, &act, NULL);
    check(r2 < 0, "sigaction(SIGSTOP, handler) returns error");
}

/* ------------------------------------------------------------------ */
/*  70. sigprocmask — blocking and unblocking                         */
/* ------------------------------------------------------------------ */

static void test_sigprocmask(void) {
    section("70. sigprocmask — blocking and unblocking");

    g_sig_received = 0;
    signal(SIGUSR1, sig_record);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);

    int r = sigprocmask(SIG_BLOCK, &mask, (sigset_t*)0);
    check(r == 0, "sigprocmask(SIG_BLOCK) returns 0");

    kill(getpid(), SIGUSR1);
    check(g_sig_received == 0, "masked SIGUSR1 not delivered");

    r = sigprocmask(SIG_UNBLOCK, &mask, (sigset_t*)0);
    check(r == 0, "sigprocmask(SIG_UNBLOCK) returns 0");
    check(g_sig_received == 1, "SIGUSR1 delivered after unblocking");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  71. sigprocmask: SIG_SETMASK                                      */
/* ------------------------------------------------------------------ */

static void test_sigprocmask_setmask(void) {
    section("71. sigprocmask(SIG_SETMASK)");

    sigset_t full, empty, old;
    sigfillset(&full);
    sigemptyset(&empty);

    sigprocmask(SIG_SETMASK, &full, &old);
    check(sigset_is_empty(&old), "old mask was empty");

    sigset_t cur;
    sigprocmask(SIG_SETMASK, NULL, &cur);
    check(sigismember(&cur, SIGUSR1) && sigismember(&cur, SIGTERM),
          "SIG_SETMASK(full) is visible in query");

    sigprocmask(SIG_SETMASK, &empty, NULL);

    sigprocmask(SIG_SETMASK, NULL, &cur);
    check(sigset_is_empty(&cur), "mask is empty again after SIG_SETMASK(empty)");
}

/* ------------------------------------------------------------------ */
/*  72. sigpending — pending signal visible while masked              */
/* ------------------------------------------------------------------ */

static void test_sigpending(void) {
    section("72. sigpending — visibility of pending signals");

    g_sig_received = 0;
    signal(SIGUSR2, sig_record);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    sigprocmask(SIG_BLOCK, &mask, (sigset_t*)0);
    kill(getpid(), SIGUSR2);

    sigset_t pending;
    sigemptyset(&pending);
    int r = sigpending(&pending);
    check(r == 0,              "sigpending returns 0");
    check(sigismember(&pending, SIGUSR2) == 1, "SIGUSR2 shows up in sigpending set");
    check(g_sig_received == 0, "signal not yet delivered while masked");

    sigprocmask(SIG_UNBLOCK, &mask, (sigset_t*)0);
    check(g_sig_received == 1, "signal delivered after unblocking");

    signal(SIGUSR2, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  73. Multiple signals in sequence — each delivered at least once   */
/* ------------------------------------------------------------------ */

static void test_signal_multiple(void) {
    section("73. multiple successive signals");

    g_handler_calls = 0;
    signal(SIGUSR1, sig_record);

    for (int i = 0; i < 5; i++)
        kill(getpid(), SIGUSR1);

    /* Standard UNIX semantics: signals are not queued, only one
       pending bit per signal number, so at least 1 delivery. */
    check(g_handler_calls >= 1,
          "handler called at least once for 5 kills");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  74. SIGTERM default action in child — parent sees exit code       */
/* ------------------------------------------------------------------ */

static void test_sigterm_default(void) {
    section("74. SIGTERM — default action terminates process");

    pid_t child = fork();
    if (child == 0) {
        kill(getpid(), SIGTERM);
        _exit(200);  /* must never be reached */
    }

    int st = 0;
    pid_t w = waitpid(child, &st, 0);
    check(w == child, "waitpid returns child pid");
    check(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "child did not reach _exit(200)");
}

/* ------------------------------------------------------------------ */
/*  75. SIGKILL cannot be blocked or caught                           */
/* ------------------------------------------------------------------ */

static void test_sigkill_uncatchable(void) {
    section("75. SIGKILL — cannot be caught or blocked");

    check(signal(SIGKILL, sig_noop) == SIG_ERR, "signal(SIGKILL, handler) returns error");

    sigset_t mask, cur;
    sigemptyset(&mask);
    sigaddset(&mask, SIGKILL);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sigprocmask(SIG_SETMASK, NULL, &cur);
    check(!sigismember(&cur, SIGKILL), "SIGKILL not in mask after SIG_BLOCK");
    sigprocmask(SIG_UNBLOCK, &mask, NULL);

    pid_t child = fork();
    if (child == 0) {
        signal(SIGKILL, sig_noop);  /* must be rejected */
        kill(getpid(), SIGKILL);
        _exit(77);  /* must never be reached */
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "child killed by SIGKILL (did not reach _exit(77))");
}

/* ------------------------------------------------------------------ */
/*  76. sa_mask — additional signals blocked during handler           */
/* ------------------------------------------------------------------ */

static volatile int g_nested = 0;
static volatile int g_in_handler = 0;
static volatile int g_nested_during = 0;
static volatile int g_nested_after = 0;

static void handler_check_nested(int sig) {
    g_in_handler = 1;
    kill(getpid(), SIGUSR2);
    for (volatile int i = 0; i < 100000; i++);
    g_nested_during = g_nested;
    g_in_handler = 0;
    (void)sig;
}

static void handler_sigusr2_nested(int sig) {
    if (g_in_handler) g_nested_during = 1;
    g_nested = 1;
    (void)sig;
}

static void test_sa_mask(void) {
    section("76. sa_mask — signals blocked during handler execution");

    g_nested = 0;
    g_nested_during = 0;
    g_in_handler = 0;
    signal(SIGUSR2, handler_sigusr2_nested);

    struct sigaction act;
    set_action(&act, handler_check_nested);
    sigaddset(&act.sa_mask, SIGUSR2);

    sigaction(SIGUSR1, &act, NULL);
    kill(getpid(), SIGUSR1);

    check(g_nested_during == 0,
          "SIGUSR2 not delivered during SIGUSR1 handler (sa_mask works)");
    check(g_nested == 1,
          "SIGUSR2 delivered after returning from handler");

    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  77. sigreturn restores full register context                      */
/* ------------------------------------------------------------------ */

static volatile uint64_t g_val_before = 0;
static volatile uint64_t g_val_after  = 0;

static void handler_ctx(int sig) {
    (void)sig;
}

static void test_sigreturn_context(void) {
    section("77. sigreturn restores register context");

    signal(SIGUSR1, handler_ctx);

    uint64_t val = 0xDEADBEEFCAFEBABEULL;
    g_val_before = val;

    register uint64_t s1_reg __asm__("s1") = val;
    __asm__ volatile ("" : "+r"(s1_reg));  /* pin value in s1 */

    kill(getpid(), SIGUSR1);

    uint64_t s1_after;
    __asm__ volatile ("mv %0, s1" : "=r"(s1_after));
    g_val_after = s1_after;

    check(g_val_after == g_val_before,
          "sigreturn: callee-saved register s1 restored correctly");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  78. fork — child inherits handlers but not pending signals        */
/* ------------------------------------------------------------------ */

static void test_signal_fork_inherit(void) {
    section("78. fork — handler inherited, pending signals not");

    signal(SIGUSR1, sig_record);

    /* Make SIGUSR1 pending in the parent before forking. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, (sigset_t*)0);
    kill(getpid(), SIGUSR1);

    pid_t child = fork();
    if (child == 0) {
        g_sig_received = 0;
        sigprocmask(SIG_UNBLOCK, &mask, (sigset_t*)0);
        for (volatile int i = 0; i < 50000; i++);
        _exit(g_sig_received == 0 ? 0 : 1);
    }

    sigprocmask(SIG_UNBLOCK, &mask, (sigset_t*)0);

    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "child did not inherit pending SIGUSR1");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  79. execve resets handlers to SIG_DFL                            */
/* ------------------------------------------------------------------ */

static void test_signal_exec_reset(void) {
    section("79. execve resets signal handlers to SIG_DFL");

    pid_t child = fork();
    if (child == 0) {
        signal(SIGUSR1, sig_noop);
        const char* argv[] = { "/bin/kernel_test", REEXEC_ARG, 0 };
        const char* envp[] = { 0 };
        execve("/bin/kernel_test", (char* const*)argv, (char* const*)envp);
        _exit(99);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "execve child exits 0 (/bin/kernel_test re-executed)");
}

/* ------------------------------------------------------------------ */
/*  80. kill with invalid signum returns error                        */
/* ------------------------------------------------------------------ */

static void test_kill_invalid(void) {
    section("80. kill — invalid signum and pid");

    int r1 = kill(getpid(), -1);
    check(r1 < 0, "kill(self, -1) returns error");

    int r2 = kill(getpid(), 65 + 1);   /* > _NSIG */
    check(r2 < 0, "kill(self, _NSIG+1) returns error");

    int r3 = kill(getpid(), 0);
    check(r3 == 0, "kill(self, 0) returns 0 (validity check only)");
}

/* ------------------------------------------------------------------ */
/*  81. sigaction with NULL act — query only                          */
/* ------------------------------------------------------------------ */

static void test_sigaction_query(void) {
    section("81. sigaction(NULL act) — query current disposition");

    struct sigaction installed;
    set_action(&installed, sig_record);
    sigaction(SIGUSR1, &installed, NULL);

    struct sigaction queried;
    int r = sigaction(SIGUSR1, NULL, &queried);
    check(r == 0, "sigaction(SIGUSR1, NULL, &old) returns 0");
    check(queried.sa_handler == sig_record,
          "queried handler matches installed handler");

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  82. SIGCHLD — parent receives signal when child exits             */
/* ------------------------------------------------------------------ */

static volatile int g_sigchld_count = 0;

static void handler_sigchld(int sig) {
    g_sigchld_count++;
    (void)sig;
}

static void test_sigchld(void) {
    section("82. SIGCHLD delivered to parent when child exits");

    g_sigchld_count = 0;
    signal(SIGCHLD, handler_sigchld);

    pid_t child = fork();
    if (child == 0) _exit(0);

    int st = 0;
    waitpid(child, &st, 0);

    for (volatile int i = 0; i < 200000; i++);
    check(g_sigchld_count >= 1, "SIGCHLD delivered at least once");

    signal(SIGCHLD, SIG_DFL);
}

/* ------------------------------------------------------------------ */
/*  83. Stress: 20 forked children killed with SIGTERM                */
/* ------------------------------------------------------------------ */

static void test_signal_stress(void) {
    section("83. stress — 20 children killed with SIGTERM");

    const int N = 5;
    pid_t pids[5];

    for (int i = 0; i < N; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            for (;;) sched_yield();
        }
    }

    for (int i = 0; i < N; i++)
        kill(pids[i], SIGTERM);

    int ok = 1;
    for (int i = 0; i < N; i++) {
        int st = 0;
        pid_t r = waitpid(pids[i], &st, 0);
        if (r != pids[i] || !(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)) { ok = 0; }
    }
    check(ok, "all children terminated by SIGTERM and reaped");
}

static void test_madvise(void) {
    section("84. madvise");

    void* p = mmap((void*)0, 4096 * 4, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap for madvise test");
    if (p == MAP_FAILED) return;

    memset(p, 0xAA, 4096 * 4);

    int r = madvise(p, 4096 * 4, MADV_NORMAL);
    check(r == 0, "madvise MADV_NORMAL returns 0");

    r = madvise(p, 4096 * 4, MADV_DONTNEED);
    check(r == 0, "madvise MADV_DONTNEED returns 0");

    r = madvise(p, 4096 * 4, MADV_FREE);
    check(r == 0, "madvise MADV_FREE returns 0");

    r = madvise((void*)0, 4096, MADV_NORMAL);
    check(r == 0, "madvise NULL addr returns 0 (kernel ignores)");

    r = madvise((char*)p + 1, 4096, MADV_NORMAL);
    check(r == 0 || r < 0, "madvise unaligned does not crash");

    munmap(p, 4096 * 4);
}

/* ------------------------------------------------------------------ */
/*  85. prlimit64                                                       */
/* ------------------------------------------------------------------ */

static void test_prlimit(void) {
    section("85. prlimit64");

    struct rlimit lim;

    int r = prlimit(0, RLIMIT_STACK, (struct rlimit*)0, &lim);
    check(r == 0, "prlimit RLIMIT_STACK returns 0");
    check(lim.rlim_cur > 0, "RLIMIT_STACK cur > 0");
    check(lim.rlim_max > 0, "RLIMIT_STACK max > 0");
    printf("    RLIMIT_STACK: cur=%llu max=%llu\n",
           (unsigned long long)lim.rlim_cur,
           (unsigned long long)lim.rlim_max);

    r = prlimit(0, RLIMIT_NOFILE, (struct rlimit*)0, &lim);
    check(r == 0, "prlimit RLIMIT_NOFILE returns 0");
    check(lim.rlim_cur > 0, "RLIMIT_NOFILE cur > 0");
    printf("    RLIMIT_NOFILE: cur=%llu max=%llu\n",
           (unsigned long long)lim.rlim_cur,
           (unsigned long long)lim.rlim_max);

    r = prlimit(0, RLIMIT_AS, (struct rlimit*)0, &lim);
    check(r == 0, "prlimit RLIMIT_AS returns 0");
    printf("    RLIMIT_AS: cur=%llu max=%llu\n",
           (unsigned long long)lim.rlim_cur,
           (unsigned long long)lim.rlim_max);

    r = prlimit(0, RLIMIT_STACK, (struct rlimit*)0, (struct rlimit*)0);
    check(r == 0, "prlimit NULL old_lim returns 0");

    r = prlimit(0, RLIMIT_STACK, (struct rlimit*)0, (struct rlimit*)0x10);
    check(r < 0, "prlimit bad ptr fails");

    r = prlimit(0, 999, (struct rlimit*)0, &lim);
    check(r == 0, "prlimit unknown resource returns 0 (infinity)");
    check(lim.rlim_cur == RLIM_INFINITY, "unknown resource returns RLIM_INFINITY");
}

/* ------------------------------------------------------------------ */
/*  86. getrandom                                                       */
/* ------------------------------------------------------------------ */

static void test_getrandom(void) {
    section("86. getrandom");

    uint8_t buf1[32];
    ssize_t r = getrandom(buf1, 32, 0);
    check(r == 32, "getrandom 32 bytes returns 32");

    int all_zero = 1;
    for (int i = 0; i < 32; i++) if (buf1[i] != 0) { all_zero = 0; break; }
    check(!all_zero, "getrandom output is not all zeros");

    uint8_t buf2[32];
    getrandom(buf2, 32, 0);
    int same = 1;
    for (int i = 0; i < 32; i++) if (buf1[i] != buf2[i]) { same = 0; break; }
    check(!same, "two getrandom calls return different data");

    uint8_t one = 0;
    r = getrandom(&one, 1, 0);
    check(r == 1, "getrandom 1 byte returns 1");

    uint8_t buf3[16];
    r = getrandom(buf3, 16, GRND_NONBLOCK);
    check(r == 16, "getrandom GRND_NONBLOCK returns 16");

    uint8_t big[256];
    r = getrandom(big, 256, 0);
    check(r == 256, "getrandom 256 bytes returns 256");

    r = getrandom((void*)0, 16, 0);
    check(r < 0, "getrandom NULL buf fails");

    r = getrandom(buf1, 0, 0);
    check(r < 0, "getrandom len=0 fails");

    r = getrandom((void*)0xDEAD, 16, 0);
    check(r < 0, "getrandom bad ptr fails");
}

/* ------------------------------------------------------------------ */
/*  87. statx                                                           */
/* ------------------------------------------------------------------ */

static void test_statx(void) {
    section("87. statx");

    struct kstatx sx;

    int r = sys_statx(AT_FDCWD, "/readme.txt", 0, STATX_ALL, &sx);
    check(r == 0, "statx /readme.txt returns 0");
    check(sx.stx_ino > 0,  "statx stx_ino > 0");
    check(sx.stx_size > 0, "statx stx_size > 0");
    check((sx.stx_mode & 0xF000) == 0x8000, "statx mode is regular file");
    printf("    statx: ino=%llu size=%llu mode=0x%x\n",
           (unsigned long long)sx.stx_ino,
           (unsigned long long)sx.stx_size,
           sx.stx_mode);

    uint64_t readme_ino  = sx.stx_ino;
    uint64_t readme_size = sx.stx_size;

    struct kstatx sx_dir;
    r = sys_statx(AT_FDCWD, "/", 0, STATX_ALL, &sx_dir);
    check(r == 0, "statx / returns 0");
    check((sx_dir.stx_mode & 0xF000) == 0x4000, "statx / mode is directory");

    int fd = open("/readme.txt", O_RDONLY);
    check(fd >= 0, "open for statx AT_EMPTY_PATH");
    if (fd >= 0) {
        struct kstatx sx2;
        r = sys_statx(fd, "", AT_EMPTY_PATH, STATX_ALL, &sx2);
        check(r == 0, "statx AT_EMPTY_PATH on fd returns 0");
        check(sx2.stx_ino == readme_ino,
              "statx AT_EMPTY_PATH ino matches path-based statx");
        close(fd);
    }

    r = sys_statx(AT_FDCWD, "/nonexistent_xyz.txt", 0, STATX_ALL, &sx);
    check(r < 0, "statx nonexistent returns error");

    r = sys_statx(AT_FDCWD, "/readme.txt", 0, STATX_ALL, (struct kstatx*)0);
    check(r < 0, "statx NULL buf fails");

    r = sys_statx(AT_FDCWD, "/readme.txt", 0, STATX_ALL, (struct kstatx*)0x10);
    check(r < 0, "statx bad buf ptr fails");

    r = sys_statx(AT_FDCWD, (const char*)0, 0, STATX_ALL, &sx);
    check(r < 0, "statx NULL path fails");

    fd = open("/readme.txt", O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        fstat(fd, &st);
        struct kstatx sx3;
        sys_statx(fd, "", AT_EMPTY_PATH, STATX_ALL, &sx3);
        check(sx3.stx_ino  == st.st_ino,
              "statx ino matches fstat ino");
        check(sx3.stx_size == (uint64_t)st.st_size,
              "statx size matches fstat size");
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/*  88. membarrier                                                      */
/* ------------------------------------------------------------------ */

static void test_membarrier(void) {
    section("88. membarrier");

    int r = membarrier(0, 0);
    check(r >= 0, "membarrier QUERY returns >= 0");

    r = membarrier(1, 0);
    check(r == 0, "membarrier GLOBAL returns 0");

    r = membarrier(999, 0);
    check(r == 0, "membarrier unknown cmd returns 0 (stub)");
}

/* ------------------------------------------------------------------ */
/*  89. ioctl basic                                                     */
/* ------------------------------------------------------------------ */

static void test_ioctl(void) {
    section("89. ioctl");

    struct winsize ws;
    int tty = open("/dev/tty", O_RDWR);
    check(tty >= 0, "open /dev/tty");
    int r = tty >= 0 ? ioctl(tty, TIOCGWINSZ, &ws) : -1;
    check(r == 0, "ioctl TIOCGWINSZ on tty succeeds");
    check(r == 0 && ws.ws_row > 0 && ws.ws_col > 0, "winsize has sane values");
    if (tty >= 0) close(tty);

    int fd = open("/readme.txt", O_RDONLY);
    if (fd >= 0) {
        r = ioctl(fd, TIOCGWINSZ, &ws);
        check(r < 0, "ioctl TIOCGWINSZ on regular file fails");
        close(fd);
    }

    r = ioctl(-1, TIOCGWINSZ, 0);
    check(r < 0, "ioctl on bad fd fails");
}

/* ------------------------------------------------------------------ */
/*  90. pipe / pipe2                                                    */
/* ------------------------------------------------------------------ */

static void test_pipe(void) {
    section("90. pipe / pipe2");

    int fds[2];
    
    /* 1. Basic pipe creation and close */
    int r = pipe(fds);
    check(r == 0, "pipe creation succeeds");
    if (r == 0) {
        check(fds[0] >= 0 && fds[1] >= 0, "pipe returns valid fds");
        check(fds[0] != fds[1], "pipe fds are distinct");
        close(fds[0]);
        close(fds[1]);
    }

    /* 2. Basic read / write (single process) */
    r = pipe(fds);
    if (r == 0) {
        const char* msg = "hello pipe!";
        ssize_t w = write(fds[1], msg, 11);
        check(w == 11, "write 11 bytes to pipe writer");

        char buf[32];
        ssize_t rd = read(fds[0], buf, 32);
        check(rd == 11, "read 11 bytes from pipe reader");
        if (rd > 0) buf[rd] = '\0';
        check(strcmp(buf, msg) == 0, "pipe read data matches write data");

        close(fds[0]);
        close(fds[1]);
    }

    /* 3. Inter-process communication via fork */
    r = pipe(fds);
    if (r == 0) {
        pid_t child = fork();
        if (child == 0) {
            /* Child closes read end, writes to pipe */
            close(fds[0]);
            file_write_str(fds[1], "child to parent");
            close(fds[1]);
            _exit(0);
        }

        /* Parent closes write end, reads from pipe */
        close(fds[1]);
        char buf[64];
        int total = file_read_all(fds[0], buf, sizeof(buf));
        close(fds[0]);

        int st = 0;
        waitpid(child, &st, 0);
        check(WEXITSTATUS(st) == 0, "pipe IPC child exited 0");
        check(total == 15 && strcmp(buf, "child to parent") == 0, 
              "parent received correct string from child via pipe");
    }

    /* 4. EOF detection when writer is closed */
    r = pipe(fds);
    if (r == 0) {
        write(fds[1], "data", 4);
        close(fds[1]); /* Close write end */

        char buf[16];
        ssize_t rd1 = read(fds[0], buf, 16);
        check(rd1 == 4, "read buffered data before EOF");

        ssize_t rd2 = read(fds[0], buf, 16);
        check(rd2 == 0, "read on pipe with closed write end returns 0 (EOF)");

        close(fds[0]);
    }

    /* 5. Invalid arguments / Bad pointers */
    int bad_r = pipe((int*)0);
    check(bad_r < 0, "pipe(NULL) fails");

    bad_r = pipe((int*)0x1);
    check(bad_r < 0, "pipe(unaligned/bad ptr) fails");

    /* 6. pipe2 flags testing (O_CLOEXEC, O_NONBLOCK) */
#ifdef O_NONBLOCK
    r = pipe2(fds, O_NONBLOCK);
    check(r == 0, "pipe2 with O_NONBLOCK succeeds");
    if (r == 0) {
        char buf[16];
        ssize_t empty_rd = read(fds[0], buf, 16);
        check(empty_rd < 0, "read on empty O_NONBLOCK pipe fails (EAGAIN/EWOULDBLOCK)");

        close(fds[0]);
        close(fds[1]);
    }
#endif

    /* 7. Stress / Large Data Chunk transfer through Pipe */
    r = pipe(fds);
    if (r == 0) {
        pid_t child = fork();
        if (child == 0) {
            close(fds[0]);
            char chunk[1024];
            memset(chunk, 0xAB, 1024);
            /* Write 16KB of data */
            for (int i = 0; i < 16; i++) {
                write(fds[1], chunk, 1024);
            }
            close(fds[1]);
            _exit(0);
        }

        close(fds[1]);
        char rbuf[1024];
        int total_bytes = 0;
        int pattern_ok = 1;

        while (1) {
            ssize_t n = read(fds[0], rbuf, 1024);
            if (n <= 0) break;
            total_bytes += n;
            for (ssize_t i = 0; i < n; i++) {
                if ((unsigned char)rbuf[i] != 0xAB) {
                    pattern_ok = 0;
                    break;
                }
            }
        }
        close(fds[0]);

        int st = 0;
        waitpid(child, &st, 0);
        check(total_bytes == 16 * 1024, "large pipe transfer: total bytes match (16KB)");
        check(pattern_ok, "large pipe transfer: data pattern intact");
    }
}

static void test_wait_wnohang(void) {
    section("91. waitpid WNOHANG");

    pid_t child = fork();
    if (child == 0) {
        for (volatile long i = 0; i < 5000000L; i++);
        _exit(0);
    }

    int status = 0;
    pid_t r = waitpid(child, &status, WNOHANG);
    check(r == 0, "WNOHANG returns 0 immediately while child alive");

    r = waitpid(child, &status, 0);
    check(r == child, "blocking waitpid reaps child eventually");
    check(WEXITSTATUS(status) == 0, "child exit status correct");

    r = waitpid(child, &status, WNOHANG);
    check(r < 0, "WNOHANG on already-reaped child returns error");
}

static volatile int g_cont_seen = 0;
static void handler_sigcont(int sig) { g_cont_seen = 1; (void)sig; }

static void test_sigstop_sigcont(void) {
    section("92. SIGSTOP + SIGCONT");

    pid_t child = fork();
    if (child == 0) {
        signal(SIGCONT, handler_sigcont);
        while (!g_cont_seen) sched_yield();
        _exit(55);
    }

    for (volatile long i = 0; i < 2000000L; i++);

    kill(child, SIGSTOP);
    for (volatile long i = 0; i < 2000000L; i++);

    kill(child, SIGCONT);

    int status = 0;
    pid_t w = waitpid(child, &status, 0);
    check(w == child, "child eventually reaped after STOP+CONT");
    check(WEXITSTATUS(status) == 55, "child resumed and exited with correct code after SIGCONT");
}

static void test_symlink(void) {
    section("93. symlink / readlink");

    unlink("/symlink_target.txt");
    unlink("/symlink_link.txt");
    unlink("/dangling_link");

    int fd = open("/symlink_target.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "create symlink target file");
    if (fd >= 0) {
        write(fd, "hello via symlink", 17);
        close(fd);
    }

    int r = symlink("/symlink_target.txt", "/symlink_link.txt");
    check(r == 0, "symlink() creates link");

    char buf[64];
    ssize_t n = readlink("/symlink_link.txt", buf, sizeof(buf));
    check(n == (ssize_t)strlen("/symlink_target.txt"), "readlink returns correct length");
    if (n > 0) {
        buf[n] = '\0';
        check(strcmp(buf, "/symlink_target.txt") == 0, "readlink content correct");
    }

    int lfd = open("/symlink_link.txt", O_RDONLY);
    check(lfd >= 0, "open() follows symlink");
    if (lfd >= 0) {
        char rbuf[32];
        int rn = (int)read(lfd, rbuf, 32);
        check(rn == 17 && memcmp(rbuf, "hello via symlink", 17) == 0,
              "content read through symlink matches target");
        close(lfd);
    }

    r = symlink("/nonexistent_target_xyz", "/dangling_link");
    check(r == 0, "symlink to nonexistent target still succeeds (lazy)");

    int dfd = open("/dangling_link", O_RDONLY);
    check(dfd < 0, "opening dangling symlink fails");

    r = symlink("/symlink_target.txt", "/symlink_link.txt");
    check(r < 0, "symlink() on existing path fails");

    unlink("/symlink_target.txt");
    unlink("/symlink_link.txt");
    unlink("/dangling_link");
}

static void test_access(void) {
    section("94. access / faccessat");

    int r = access("/readme.txt", F_OK);
    check(r == 0, "access F_OK on existing file succeeds");

    r = access("/no_such_file_xyz.txt", F_OK);
    check(r < 0, "access F_OK on missing file fails");

    r = access("/readme.txt", R_OK | W_OK);
    check(r == 0, "access R_OK|W_OK stub succeeds (no permission model)");
}

/* ------------------------------------------------------------------ */
/*  95. devfs                                                           */
/* ------------------------------------------------------------------ */

static void test_devfs(void) {
    section("95. devfs (/dev mount)");

    struct stat sr, sd, sn, sc, st, sp;
    int r = stat("/", &sr);
    check(r == 0, "stat / succeeds");
    r = stat("/dev", &sd);
    check(r == 0, "stat /dev succeeds");
    r = stat("/dev/null", &sn);
    check(r == 0, "stat /dev/null succeeds");

    check(sd.st_dev != sr.st_dev, "/dev is on a different device than /");
    check(sn.st_dev == sd.st_dev, "/dev/null is on the devfs device");
    check((sd.st_mode & S_IFMT) == S_IFDIR, "/dev is a directory");
    check((sn.st_mode & S_IFMT) == S_IFCHR, "/dev/null is a char device");
    check(sn.st_rdev == ((1 << 8) | 3), "/dev/null rdev is 1:3");

    int rc = stat("/dev/console", &sc);
    int rt = stat("/dev/tty", &st);
    check(rc == 0 && rt == 0, "stat /dev/console and /dev/tty succeed");
    check(sd.st_ino != sn.st_ino && sd.st_ino != sc.st_ino && sd.st_ino != st.st_ino &&
          sn.st_ino != sc.st_ino && sn.st_ino != st.st_ino && sc.st_ino != st.st_ino,
          "st_ino unique within devfs");

    r = stat("/dev/..", &sp);
    check(r == 0 && sp.st_dev == sr.st_dev && sp.st_ino == sr.st_ino,
          "/dev/.. resolves to / (crosses mount boundary)");

    /* getdents64 over /dev */
    int fd = open("/dev", O_RDONLY);
    check(fd >= 0, "open /dev");
    if (fd >= 0) {
        char buf[1024];
        ssize_t n = getdents(fd, (struct dirent*)buf, sizeof(buf));
        int count = 0, dot = 0, dotdot = 0, has_null = 0, has_console = 0, has_tty = 0;
        int null_ino_ok = 0;
        ssize_t pos = 0;
        while (pos < n) {
            struct dirent* d = (struct dirent*)(buf + pos);
            if (d->d_reclen == 0) break;
            if (strcmp(d->d_name, ".") == 0) dot = 1;
            else if (strcmp(d->d_name, "..") == 0) dotdot = 1;
            else if (strcmp(d->d_name, "null") == 0) {
                has_null = 1;
                null_ino_ok = (d->d_ino == sn.st_ino);
            }
            else if (strcmp(d->d_name, "console") == 0) has_console = 1;
            else if (strcmp(d->d_name, "tty") == 0) has_tty = 1;
            count++;
            pos += d->d_reclen;
        }
        printf("    /dev entries: %d\n", count);
        check(count == 5, "getdents64 /dev returns 5 entries");
        check(dot && dotdot, "/dev contains . and ..");
        check(has_null && has_console && has_tty, "/dev contains null, console, tty");
        check(null_ino_ok, "d_ino of null matches stat st_ino");

        n = getdents(fd, (struct dirent*)buf, sizeof(buf));
        check(n == 0, "second getdents64 on /dev returns EOF");
        close(fd);
    }

    /* /dev/null I/O */
    fd = open("/dev/null", O_RDWR);
    check(fd >= 0, "open /dev/null O_RDWR");
    if (fd >= 0) {
        check(write(fd, "discard me", 10) == 10, "write to /dev/null returns full length");
        char c = 'x';
        check(read(fd, &c, 1) == 0, "read from /dev/null returns EOF");
        struct stat sf;
        check(fstat(fd, &sf) == 0 && sf.st_ino == sn.st_ino && sf.st_dev == sn.st_dev,
              "fstat on /dev/null fd matches stat");
        close(fd);
    }

    fd = open("/dev/null", O_WRONLY | O_TRUNC);
    check(fd >= 0, "open /dev/null with O_TRUNC succeeds");
    if (fd >= 0) close(fd);

    int ok = 1;
    for (int i = 0; i < 64; i++) {
        int f = open("/dev/null", O_RDONLY);
        if (f < 0) { ok = 0; break; }
        int f2 = dup(f);
        if (f2 < 0) { ok = 0; close(f); break; }
        close(f);
        close(f2);
    }
    check(ok, "64x open/dup/close of /dev/null (cache refcount)");

    /* /dev/tty shares the console TTY with stdin */
    fd = open("/dev/tty", O_RDWR);
    check(fd >= 0, "open /dev/tty");
    if (fd >= 0) {
        struct winsize ws;
        r = ioctl(fd, TIOCGWINSZ, &ws);
        check(r == 0 && ws.ws_col > 0, "ioctl TIOCGWINSZ through /dev/tty");

        if (isatty(STDIN_FILENO)) {
            int pg_stdin = -1, pg_tty = -2;
            ioctl(STDIN_FILENO, TIOCGPGRP, &pg_stdin);
            ioctl(fd, TIOCGPGRP, &pg_tty);
            check(pg_stdin == pg_tty, "/dev/tty and stdin share foreground pgid");
        }
        close(fd);
    }

    fd = open("/dev/null", O_RDONLY);
    if (fd >= 0) {
        struct winsize ws;
        check(ioctl(fd, TIOCGWINSZ, &ws) < 0, "ioctl TIOCGWINSZ on /dev/null fails");
        close(fd);
    }

    /* cwd across the mount boundary */
    char cwd[64];
    check(chdir("/dev") == 0, "chdir /dev");
    check(getcwd(cwd, sizeof(cwd)) == cwd && strcmp(cwd, "/dev") == 0, "getcwd is /dev");
    fd = open("null", O_RDONLY);
    check(fd >= 0, "relative open of null inside /dev");
    if (fd >= 0) close(fd);
    check(chdir("..") == 0, "chdir .. from /dev");
    check(getcwd(cwd, sizeof(cwd)) == cwd && strcmp(cwd, "/") == 0, "getcwd is / again");
    r = stat("readme.txt", &sp);
    check(r == 0 && sp.st_dev == sr.st_dev, "relative lookup after chdir .. hits root fs");

    /* devfs is read-only, /dev is busy */
    unlink("/devnull_moved");
    fd = open("/dev/newfile", O_RDWR | O_CREAT, 0644);
    check(fd < 0, "O_CREAT inside /dev fails");
    if (fd >= 0) close(fd);
    check(mkdir("/dev/sub", 0755) < 0, "mkdir inside /dev fails");
    check(unlink("/dev/null") < 0, "unlink /dev/null fails");
    check(rename("/dev/null", "/devnull_moved") < 0, "rename across mounts fails");
    check(rename("/dev/null", "/dev/zero") < 0, "rename inside devfs fails");
    errno = 0;
    r = rmdir("/dev");
    check(r == -1 && errno == EBUSY, "rmdir /dev returns EBUSY");
    check(rename("/dev", "/dev_moved") < 0, "rename of mount point fails");
    check(stat("/dev/null", &sn) == 0, "/dev/null still present after failed mutations");
    check(stat("/devnull_moved", &sp) < 0, "nothing leaked onto root fs");
}

/* ------------------------------------------------------------------ */
/*  96. procfs                                                          */
/* ------------------------------------------------------------------ */

static int read_small(const char* path, char* buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return n;
}

/* Parses "pid (comm) S ppid ..." from /proc/<pid>/stat. */
static int parse_proc_stat(const char* buf, int* pid, char* comm, int comm_cap, char* state, int* ppid) {
    const char* open_p = strchr(buf, '(');
    const char* close_p = 0;
    for (const char* q = buf; *q; q++)
        if (*q == ')') close_p = q;
    if (!open_p || !close_p || close_p < open_p || close_p[1] != ' ') return -1;

    *pid = atoi(buf);
    int len = (int)(close_p - open_p - 1);
    if (len >= comm_cap) len = comm_cap - 1;
    memcpy(comm, open_p + 1, len);
    comm[len] = '\0';
    *state = close_p[2];
    *ppid = atoi(close_p + 4);
    return 0;
}

static long meminfo_field(const char* buf, const char* key) {
    size_t klen = strlen(key);
    const char* p = buf;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == ':') {
            p += klen + 1;
            while (*p == ' ' || *p == '\t') p++;
            return atol(p);
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return -1;
}

static void test_procfs(void) {
    section("96. procfs (/proc mount)");

    struct stat sr, sp, sd;
    int r = stat("/proc", &sp);
    check(r == 0 && (sp.st_mode & S_IFMT) == S_IFDIR, "stat /proc is a directory");
    stat("/", &sr);
    stat("/dev", &sd);
    check(sp.st_dev != sr.st_dev && sp.st_dev != sd.st_dev, "/proc is its own device");

    /* /proc/self */
    char buf[1024];
    char pidstr[16];
    snprintf(pidstr, sizeof(pidstr), "%d", (int)getpid());
    ssize_t n = readlink("/proc/self", buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0';
    check(n > 0 && strcmp(buf, pidstr) == 0, "readlink /proc/self == getpid()");

    struct stat sl;
    check(lstat("/proc/self", &sl) == 0 && (sl.st_mode & S_IFMT) == S_IFLNK, "lstat /proc/self is a symlink");

    /* /proc/self/stat goes through an intermediate relative symlink */
    int spid = -1, sppid = -1;
    char comm[32], state = '?';
    r = read_small("/proc/self/stat", buf, sizeof(buf));
    check(r > 0, "read /proc/self/stat");
    if (r > 0) {
        check(parse_proc_stat(buf, &spid, comm, sizeof(comm), &state, &sppid) == 0, "/proc/self/stat parses");
        check(spid == getpid(), "stat pid matches getpid()");
        check(sppid == getppid(), "stat ppid matches getppid()");
        check(state == 'R', "own state is R");
    }

    char comm2[32];
    r = read_small("/proc/self/comm", comm2, sizeof(comm2));
    if (r > 0 && comm2[r - 1] == '\n') comm2[r - 1] = '\0';
    check(r > 0 && strcmp(comm, comm2) == 0, "/proc/self/comm matches stat comm");

    r = read_small("/proc/self/cmdline", buf, sizeof(buf));
    check(r > 0 && buf[r - 1] == '\0', "/proc/self/cmdline is NUL terminated");

    n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0';
    check(n > 0 && buf[0] == '/', "readlink /proc/self/exe is absolute");
    struct stat se;
    check(n > 0 && stat(buf, &se) == 0 && se.st_dev == sr.st_dev, "exe target exists on root fs");

    /* readdir */
    int fd = open("/proc", O_RDONLY);
    check(fd >= 0, "open /proc");
    if (fd >= 0) {
        char dbuf[2048];
        int has_self = 0, has_stat = 0, has_meminfo = 0, has_me = 0, sorted = 1;
        long last = 0;
        ssize_t got;
        while ((got = getdents(fd, (struct dirent*)dbuf, sizeof(dbuf))) > 0) {
            ssize_t pos = 0;
            while (pos < got) {
                struct dirent* d = (struct dirent*)(dbuf + pos);
                if (d->d_reclen == 0) break;
                if (strcmp(d->d_name, "self") == 0) has_self = 1;
                else if (strcmp(d->d_name, "stat") == 0) has_stat = 1;
                else if (strcmp(d->d_name, "meminfo") == 0) has_meminfo = 1;
                else if (d->d_name[0] >= '0' && d->d_name[0] <= '9') {
                    long v = atol(d->d_name);
                    if (v <= last) sorted = 0;
                    last = v;
                    if (strcmp(d->d_name, pidstr) == 0) has_me = 1;
                }
                pos += d->d_reclen;
            }
        }
        check(has_self && has_stat && has_meminfo, "/proc lists self, stat, meminfo");
        check(has_me, "/proc lists own pid");
        check(sorted, "pid entries are in ascending order");
        close(fd);
    }

    /* child lifecycle and exec info */
    pid_t child = fork();
    if (child == 0) {
        const char* argv[] = { "sleep", "1", 0 };
        const char* envp[] = { 0 };
        execve("/bin/sleep", (char* const*)argv, (char* const*)envp);
        _exit(127);
    }
    struct timespec ts = { 0, 300 * 1000 * 1000 };
    nanosleep(&ts, 0);

    char path[64], cpid[16];
    snprintf(cpid, sizeof(cpid), "%d", (int)child);

    strcpy(path, "/proc/"); strcat(path, cpid); strcat(path, "/stat");
    r = read_small(path, buf, sizeof(buf));
    check(r > 0, "read /proc/<child>/stat");
    if (r > 0) {
        int cp = -1, cpp = -1;
        char cs = '?';
        parse_proc_stat(buf, &cp, comm, sizeof(comm), &cs, &cpp);
        check(cp == child && cpp == getpid(), "child stat has right pid and ppid");
        check(strcmp(comm, "sleep") == 0, "child comm is sleep after execve");
        check(cs == 'S' || cs == 'R', "child is sleeping or runnable");
    }

    strcpy(path, "/proc/"); strcat(path, cpid); strcat(path, "/cmdline");
    r = read_small(path, buf, sizeof(buf));
    check(r == 8 && memcmp(buf, "sleep\0" "1\0", 8) == 0, "child cmdline is \"sleep\\01\\0\"");

    strcpy(path, "/proc/"); strcat(path, cpid); strcat(path, "/exe");
    n = readlink(path, buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0';
    check(n > 0 && strcmp(buf, "/bin/sleep") == 0, "child exe is /bin/sleep");

    int st = 0;
    waitpid(child, &st, 0);
    check(WEXITSTATUS(st) == 0, "child sleep exits 0");

    strcpy(path, "/proc/"); strcat(path, cpid);
    check(stat(path, &se) < 0, "/proc/<child> is gone after reap");

    /* global files */
    r = read_small("/proc/meminfo", buf, sizeof(buf));
    long total = meminfo_field(buf, "MemTotal");
    long freekb = meminfo_field(buf, "MemFree");
    printf("    MemTotal=%d kB MemFree=%d kB\n", (int)total, (int)freekb);
    check(r > 0 && total > 0 && freekb > 0 && freekb <= total, "/proc/meminfo has sane totals");

    r = read_small("/proc/stat", buf, sizeof(buf));
    check(r > 0 && strncmp(buf, "cpu ", 4) == 0, "/proc/stat starts with cpu line");

    r = read_small("/proc/uptime", buf, sizeof(buf));
    check(r > 0 && strchr(buf, '.') != 0, "/proc/uptime has seconds.fraction");

    r = read_small("/proc/loadavg", buf, sizeof(buf));
    check(r > 0 && strchr(buf, '/') != 0, "/proc/loadavg has running/total");

    struct sysinfo si;
    r = sysinfo(&si);
    check(r == 0 && si.totalram > 0 && si.freeram <= si.totalram && si.procs >= 1, "sysinfo succeeds");
    check(si.mem_unit > 0 && (long)(si.totalram * si.mem_unit / 1024) == total,
          "sysinfo totalram agrees with MemTotal");

    /* top pattern: chdir("/proc") and open relative names */
    check(chdir("/proc") == 0, "chdir /proc");
    r = read_small("stat", buf, sizeof(buf));
    check(r > 0 && strncmp(buf, "cpu", 3) == 0, "relative open of stat inside /proc");
    chdir("/");

    /* read-only */
    check(open("/proc/newfile", O_RDWR | O_CREAT, 0644) < 0, "O_CREAT in /proc fails");
    fd = open("/proc/self/stat", O_RDWR);
    if (fd >= 0) {
        check(write(fd, "x", 1) < 0, "write to /proc/self/stat fails");
        close(fd);
    }
    check(mkdir("/proc/sub", 0755) < 0, "mkdir in /proc fails");
    errno = 0;
    r = rmdir("/proc");
    check(r == -1 && errno == EBUSY, "rmdir /proc returns EBUSY");
}

/* ------------------------------------------------------------------ */
/*  tty helpers                                                       */
/* ------------------------------------------------------------------ */

static volatile int g_tty_sig;

static void handler_tty_sig(int sig) {
    g_tty_sig = sig;
}

static void tty_inject(int fd, const char* s) {
    while (*s) {
        ioctl(fd, TIOCSTI, s);
        s++;
    }
}

static int tty_pending(int fd) {
    int n = -1;
    ioctl(fd, FIONREAD, &n);
    return n;
}

static long tty_elapsed_ms(struct timespec* from) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - from->tv_sec) * 1000L + (now.tv_nsec - from->tv_nsec) / 1000000L;
}

static int tty_open(struct termios* saved) {
    int fd = open("/dev/tty", O_RDWR);
    if (fd < 0) return -1;

    struct termios t;
    tcgetattr(fd, saved);
    t = *saved;
    t.c_lflag &= ~ECHO;
    tcsetattr(fd, TCSAFLUSH, &t);
    return fd;
}

static void tty_close(int fd, const struct termios* saved) {
    tcsetattr(fd, TCSAFLUSH, saved);
    close(fd);
}

static void tty_raw(int fd, const struct termios* saved, int vmin, int vtime) {
    struct termios t = *saved;
    t.c_lflag &= ~(ECHO | ICANON);
    t.c_cc[VMIN] = vmin;
    t.c_cc[VTIME] = vtime;
    tcsetattr(fd, TCSAFLUSH, &t);
}

static int tty_run_foreground(int fd, int (*body)(int)) {
    pid_t shell_pgrp = getpgrp();
    pid_t child = fork();
    if (child == 0) {
        int before = g_fail;
        if (setpgid(0, 0) != 0) _exit(255);
        signal(SIGTTOU, SIG_IGN);
        if (tcsetpgrp(fd, getpgrp()) != 0) _exit(254);
        signal(SIGTTOU, SIG_DFL);

        body(fd);

        if (tcsetpgrp(fd, shell_pgrp) != 0) _exit(253);
        _exit(g_fail - before);
    }

    int status = 0;
    pid_t w = waitpid(child, &status, 0);
    if (w != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}
/* ------------------------------------------------------------------ */
/*  97. tty termios defaults                                          */
/* ------------------------------------------------------------------ */

static void test_tty_termios(void) {
    section("97. tty termios defaults");

    int fd = open("/dev/tty", O_RDWR);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    struct termios saved, t;

    check(isatty(fd), "isatty on /dev/tty");
    check(tcgetattr(fd, &saved) == 0, "tcgetattr succeeds");
    check((saved.c_lflag & (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN)) ==
          (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN), "default c_lflag");
    check((saved.c_iflag & (ICRNL | IXON)) == (ICRNL | IXON), "default c_iflag");
    check((saved.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR), "default c_oflag");
    check(saved.c_cc[VINTR] == 3 && saved.c_cc[VERASE] == 127 && saved.c_cc[VEOF] == 4 &&
          saved.c_cc[VKILL] == 21 && saved.c_cc[VWERASE] == 23 && saved.c_cc[VLNEXT] == 22,
          "default control characters");

    int rf = open("/readme.txt", O_RDONLY);
    if (rf >= 0) {
        errno = 0;
        check(ioctl(rf, TCGETS, &t) == -1 && errno == ENOTTY, "TCGETS on regular file is ENOTTY");
        check(!isatty(rf), "isatty on regular file is false");
        close(rf);
    }

    t = saved;
    t.c_lflag &= ~ECHO;
    check(tcsetattr(fd, TCSANOW, &t) == 0, "tcsetattr disables ECHO");
    check(tcgetattr(fd, &t) == 0 && !(t.c_lflag & ECHO) && (t.c_lflag & ICANON), "tcgetattr returns what was set");

    tty_close(fd, &saved);

    fd = open("/dev/tty", O_RDWR);
    check(fd >= 0 && tcgetattr(fd, &t) == 0 && t.c_lflag == saved.c_lflag, "terminal settings restored");
    close(fd);
}
/* ------------------------------------------------------------------ */
/*  98. tty canonical editing                                         */
/* ------------------------------------------------------------------ */

static void test_tty_canonical(void) {
    section("98. tty canonical editing");

    struct termios saved;
    char buf[64];
    int r;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    tty_inject(fd, "hello\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 6 && memcmp(buf, "hello\n", 6) == 0, "canonical read returns a line, ICRNL maps CR to NL");

    tty_inject(fd, "abx\x7f" "c\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 4 && memcmp(buf, "abc\n", 4) == 0, "VERASE removes the previous character");

    tty_inject(fd, "\x7f\x7f" "ok\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 3 && memcmp(buf, "ok\n", 3) == 0, "VERASE on an empty line does nothing");

    tty_inject(fd, "junk\x15" "ok\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 3 && memcmp(buf, "ok\n", 3) == 0, "VKILL discards the whole line");

    tty_inject(fd, "foo bar\x17" "baz\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 8 && memcmp(buf, "foo baz\n", 8) == 0, "VWERASE removes the previous word");

    tty_inject(fd, "a\x16\x03" "b\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 4 && memcmp(buf, "a\x03" "b\n", 4) == 0, "VLNEXT quotes the next character");

    tty_inject(fd, "hello\r");
    r = read(fd, buf, 2);
    check(r == 2 && memcmp(buf, "he", 2) == 0, "short canonical read returns part of the line");
    r = read(fd, buf, sizeof(buf));
    check(r == 4 && memcmp(buf, "llo\n", 4) == 0, "rest of the line is read next");

    tty_inject(fd, "a\rb\r");
    r = read(fd, buf, sizeof(buf));
    check(r == 2 && memcmp(buf, "a\n", 2) == 0, "canonical read stops at the end of the first line");
    r = read(fd, buf, sizeof(buf));
    check(r == 2 && memcmp(buf, "b\n", 2) == 0, "second line is read separately");

    tty_inject(fd, "abc\x04");
    r = read(fd, buf, sizeof(buf));
    check(r == 3 && memcmp(buf, "abc", 3) == 0, "VEOF terminates a partial line without a newline");
    tty_inject(fd, "\x04");
    check(read(fd, buf, sizeof(buf)) == 0, "VEOF on an empty line reads as end of file");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  99. tty input flags, FIONREAD, TCFLSH                             */
/* ------------------------------------------------------------------ */

static void test_tty_input_flags(void) {
    section("99. tty input flags, FIONREAD, TCFLSH");

    struct termios saved, t;
    char buf[64];
    int r;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    tty_inject(fd, "abc");
    check(tty_pending(fd) == 0, "FIONREAD ignores an unterminated line in canonical mode");
    tty_inject(fd, "\r");
    check(tty_pending(fd) == 4, "FIONREAD counts a completed line");
    tcflush(fd, TCIFLUSH);
    check(tty_pending(fd) == 0, "TCFLSH discards pending input");

    tcgetattr(fd, &t);
    t.c_iflag &= ~ICRNL;
    tcsetattr(fd, TCSANOW, &t);
    tty_inject(fd, "x\r\n");
    r = read(fd, buf, sizeof(buf));
    check(r == 3 && memcmp(buf, "x\r\n", 3) == 0, "without ICRNL a CR is ordinary data");

    t.c_iflag |= IGNCR;
    tcsetattr(fd, TCSANOW, &t);
    tty_inject(fd, "x\r\n");
    r = read(fd, buf, sizeof(buf));
    check(r == 2 && memcmp(buf, "x\n", 2) == 0, "IGNCR drops CR");

    t.c_iflag = saved.c_iflag;
    tcsetattr(fd, TCSANOW, &t);
    tty_inject(fd, "xy");
    t.c_lflag &= ~ICANON;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &t);
    check(tty_pending(fd) == 2, "switching to non-canonical makes a partial line readable");
    r = read(fd, buf, sizeof(buf));
    check(r == 2 && memcmp(buf, "xy", 2) == 0, "partial line is delivered after the mode switch");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  100. tty non-canonical VMIN / VTIME                               */
/* ------------------------------------------------------------------ */

static void test_tty_vmin_vtime(void) {
    section("100. tty non-canonical VMIN / VTIME");

    struct termios saved;
    struct timespec t0;
    char buf[64];
    int r;
    long ms;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    tty_raw(fd, &saved, 1, 0);
    tty_inject(fd, "xyz");
    r = read(fd, buf, 2);
    check(r == 2, "VMIN=1 read is limited by the buffer size");
    r = read(fd, buf, sizeof(buf));
    check(r == 1 && buf[0] == 'z', "VMIN=1 read returns what is available");

    tty_raw(fd, &saved, 3, 0);
    tty_inject(fd, "ab");
    check(tty_pending(fd) == 2, "FIONREAD counts bytes in non-canonical mode");
    tty_inject(fd, "cde");
    r = read(fd, buf, sizeof(buf));
    check(r == 5 && memcmp(buf, "abcde", 5) == 0, "VMIN=3 read returns everything available once VMIN is met");

    tty_raw(fd, &saved, 0, 0);
    check(read(fd, buf, sizeof(buf)) == 0, "VMIN=0 VTIME=0 read returns 0 without data");
    tty_inject(fd, "q");
    check(read(fd, buf, sizeof(buf)) == 1 && buf[0] == 'q', "VMIN=0 VTIME=0 read returns available data");

    tty_raw(fd, &saved, 0, 3);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = read(fd, buf, sizeof(buf));
    ms = tty_elapsed_ms(&t0);
    check(r == 0 && ms >= 250 && ms < 2000, "VMIN=0 VTIME=3 read times out after 300ms");
    tty_inject(fd, "w");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = read(fd, buf, sizeof(buf));
    check(r == 1 && tty_elapsed_ms(&t0) < 200, "VMIN=0 VTIME=3 read returns at once when data is there");

    tty_raw(fd, &saved, 5, 3);
    tty_inject(fd, "ab");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = read(fd, buf, sizeof(buf));
    ms = tty_elapsed_ms(&t0);
    check(r == 2 && ms >= 250 && ms < 2000, "VMIN=5 VTIME=3 read returns after the inter-byte timeout");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  101. tty O_NONBLOCK and XON/XOFF                                  */
/* ------------------------------------------------------------------ */

static void test_tty_nonblock_flow(void) {
    section("101. tty O_NONBLOCK and XON/XOFF");

    struct termios saved, t;
    char buf[64];
    int r;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    tty_raw(fd, &saved, 1, 0);
    int flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    errno = 0;
    check(read(fd, buf, sizeof(buf)) == -1 && errno == EAGAIN, "O_NONBLOCK read without data is EAGAIN");
    tty_inject(fd, "n");
    check(read(fd, buf, sizeof(buf)) == 1, "O_NONBLOCK read with data succeeds");

    tty_inject(fd, "\x13");
    errno = 0;
    r = write(fd, "", 0);
    int stopped_errno = errno;
    tty_inject(fd, "\x11");
    check(r == -1 && stopped_errno == EAGAIN, "VSTOP stops output");
    check(write(fd, "", 0) == 0, "VSTART resumes output");

    tcgetattr(fd, &t);
    t.c_iflag &= ~IXON;
    tcsetattr(fd, TCSANOW, &t);
    tty_inject(fd, "\x13");
    check(write(fd, "", 0) == 0 && tty_pending(fd) == 1, "without IXON VSTOP is ordinary input");

    fcntl(fd, F_SETFL, flags);
    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  102. tty signal characters                                        */
/* ------------------------------------------------------------------ */

static int tty_signal_body(int fd) {
    struct termios saved, t;
    struct sigaction sa;
    char buf[64];
    int r;

    tcgetattr(fd, &saved);
    tty_raw(fd, &saved, 1, 0);
    tcgetattr(fd, &t);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);

    g_tty_sig = 0;
    tty_inject(fd, "\x03");
    check(g_tty_sig == SIGINT, "VINTR sends SIGINT to the foreground group");
    g_tty_sig = 0;
    tty_inject(fd, "\x1c");
    check(g_tty_sig == SIGQUIT, "VQUIT sends SIGQUIT");
    g_tty_sig = 0;
    tty_inject(fd, "\x1a");
    check(g_tty_sig == SIGTSTP, "VSUSP sends SIGTSTP");

    tty_inject(fd, "abc\x03");
    check(tty_pending(fd) == 0, "signal characters flush pending input");

    t.c_lflag |= NOFLSH;
    tcsetattr(fd, TCSANOW, &t);
    tty_inject(fd, "abc\x03");
    check(tty_pending(fd) == 3, "NOFLSH keeps pending input");
    tcflush(fd, TCIFLUSH);

    t.c_lflag &= ~(ISIG | NOFLSH);
    tcsetattr(fd, TCSANOW, &t);
    g_tty_sig = 0;
    tty_inject(fd, "\x03");
    r = read(fd, buf, sizeof(buf));
    check(g_tty_sig == 0 && r == 1 && buf[0] == 3, "without ISIG the INTR character is ordinary input");

    tcsetattr(fd, TCSAFLUSH, &saved);
    return 0;
}

static void test_tty_signal_chars(void) {
    section("102. tty signal characters");

    struct termios saved;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    pid_t shell_pgrp = getpgrp();
    check(tty_run_foreground(fd, tty_signal_body) == 0, "signal character checks in a foreground group");
    check(tcgetpgrp(fd) == shell_pgrp, "terminal handed back to the original group");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  103. tty window size                                              */
/* ------------------------------------------------------------------ */

static int tty_winsize_body(int fd) {
    struct sigaction sa;
    struct winsize ws, old;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;
    sigaction(SIGWINCH, &sa, NULL);

    check(ioctl(fd, TIOCGWINSZ, &old) == 0 && old.ws_row == 24 && old.ws_col == 80, "default window size is 24x80");
    ws = old;
    ws.ws_row = 40;
    ws.ws_col = 132;
    g_tty_sig = 0;
    check(ioctl(fd, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ succeeds");
    check(g_tty_sig == SIGWINCH, "a size change sends SIGWINCH");
    memset(&ws, 0, sizeof(ws));
    check(ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 40 && ws.ws_col == 132, "TIOCGWINSZ returns the new size");
    g_tty_sig = 0;
    ioctl(fd, TIOCSWINSZ, &ws);
    check(g_tty_sig == 0, "an unchanged size sends no signal");
    ioctl(fd, TIOCSWINSZ, &old);
    return 0;
}

static void test_tty_winsize(void) {
    section("103. tty window size");

    struct termios saved;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    check(tty_run_foreground(fd, tty_winsize_body) == 0, "window size checks in a foreground group");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  104. tty background job control                                   */
/* ------------------------------------------------------------------ */

static int tty_background_child(int fd) {
    int mask = 0;
    char c;
    struct termios t;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;

    if (setpgid(0, 0) != 0) return 0;

    signal(SIGTTIN, SIG_IGN);
    errno = 0;
    if (read(fd, &c, 1) == -1 && errno == EIO) mask |= 1;

    sigaction(SIGTTIN, &sa, NULL);
    g_tty_sig = 0;
    errno = 0;
    if (read(fd, &c, 1) == -1 && errno == EINTR && g_tty_sig == SIGTTIN) mask |= 2;

    signal(SIGTTOU, SIG_IGN);
    if (write(fd, "\0", 1) == 1) mask |= 4;

    sigaction(SIGTTOU, &sa, NULL);
    g_tty_sig = 0;
    errno = 0;
    if (write(fd, "\0", 1) == -1 && errno == EINTR && g_tty_sig == SIGTTOU) mask |= 8;

    tcgetattr(fd, &t);
    g_tty_sig = 0;
    errno = 0;
    if (tcsetattr(fd, TCSANOW, &t) == -1 && errno == EINTR && g_tty_sig == SIGTTOU) mask |= 16;

    signal(SIGTTOU, SIG_IGN);
    if (tcsetattr(fd, TCSANOW, &t) == 0) mask |= 32;

    if (tcsetpgrp(fd, getpgrp()) == 0) mask |= 64;
    if (tcgetpgrp(fd) == getpgrp()) mask |= 128;

    return mask;
}

static void test_tty_background(void) {
    section("104. tty background job control");

    struct termios saved, t;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    pid_t shell_pgrp = getpgrp();
    t = saved;
    t.c_lflag &= ~ECHO;
    t.c_lflag |= TOSTOP;
    tcsetattr(fd, TCSAFLUSH, &t);

    signal(SIGTTOU, SIG_IGN);
    pid_t child = fork();
    if (child == 0) _exit(tty_background_child(fd));
    int status = 0;
    pid_t w = waitpid(child, &status, 0);
    check(w == child && WIFEXITED(status), "background child ran to completion");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 1), "background read with SIGTTIN ignored is EIO");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 2), "background read with SIGTTIN caught is EINTR");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 4), "background write with SIGTTOU ignored succeeds under TOSTOP");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 8), "background write with SIGTTOU caught is EINTR under TOSTOP");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 16), "background tcsetattr with SIGTTOU caught is EINTR");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 32), "background tcsetattr with SIGTTOU ignored succeeds");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 64), "background tcsetpgrp with SIGTTOU ignored succeeds");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 128), "tcgetpgrp returns the group set by tcsetpgrp");
    check(tcgetpgrp(fd) == child, "terminal now belongs to the child's group");

    check(tcsetpgrp(fd, shell_pgrp) == 0, "shell-style tcsetpgrp takes the terminal back");
    signal(SIGTTOU, SIG_DFL);
    check(tcgetpgrp(fd) == shell_pgrp, "foreground group is ours again");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  105. tty sessions and controlling terminal                        */
/* ------------------------------------------------------------------ */

static int tty_session_child(int fd) {
    int mask = 0;
    int value;
    char c;
    struct termios t;

    if (setsid() < 0) return 0;

    errno = 0;
    if (ioctl(fd, TIOCGPGRP, &value) == -1 && errno == ENOTTY) mask |= 1;
    errno = 0;
    if (ioctl(fd, TIOCGSID, &value) == -1 && errno == ENOTTY) mask |= 2;
    errno = 0;
    if (ioctl(fd, TIOCSCTTY, 0) == -1 && errno == EPERM) mask |= 4;

    tcgetattr(fd, &t);
    t.c_lflag &= ~ICANON;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) == 0) mask |= 8;
    if (read(fd, &c, 1) == 0) mask |= 16;

    return mask;
}

static void test_tty_session(void) {
    section("105. tty sessions and controlling terminal");

    struct termios saved;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    pid_t child = fork();
    if (child == 0) _exit(tty_session_child(fd));
    int status = 0;
    pid_t w = waitpid(child, &status, 0);
    check(w == child && WIFEXITED(status) && WEXITSTATUS(status) == 31, "new session has no controlling terminal");
    tcsetattr(fd, TCSAFLUSH, &saved);

    int sid = -1;
    check(ioctl(fd, TIOCGSID, &sid) == 0 && sid > 0, "TIOCGSID returns the session of the terminal");

    errno = 0;
    check(ioctl(fd, TIOCSCTTY, 0) == -1 && errno == EPERM, "TIOCSCTTY by a non session leader is EPERM");
    errno = 0;
    check(tcsetpgrp(fd, 0) == -1 && errno == EINVAL, "tcsetpgrp with pgrp 0 is EINVAL");
    errno = 0;
    check(tcsetpgrp(fd, 99999) == -1 && errno == EPERM, "tcsetpgrp to a group outside the session is EPERM");

    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  106. tty interrupted reads                                        */
/* ------------------------------------------------------------------ */

static void test_tty_interrupted_read(void) {
    section("106. tty interrupted reads");

    struct termios saved;
    struct sigaction sa;
    char buf[64];
    int r;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;
    sigaction(SIGUSR1, &sa, NULL);

    pid_t child = fork();
    if (child == 0) {
        struct timespec ts = { 0, 200 * 1000000L };
        nanosleep(&ts, NULL);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    g_tty_sig = 0;
    errno = 0;
    r = read(fd, buf, sizeof(buf));
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "a signal interrupts a blocked canonical read");
    waitpid(child, NULL, 0);

    tty_raw(fd, &saved, 1, 0);
    child = fork();
    if (child == 0) {
        struct timespec ts = { 0, 200 * 1000000L };
        nanosleep(&ts, NULL);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    g_tty_sig = 0;
    errno = 0;
    r = read(fd, buf, sizeof(buf));
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "a signal interrupts a blocked non-canonical read");
    waitpid(child, NULL, 0);

    signal(SIGUSR1, SIG_DFL);
    tty_close(fd, &saved);
}
/* ------------------------------------------------------------------ */
/*  main                                                                */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/*  107. mremap: shrink, grow in place, move                            */
/* ------------------------------------------------------------------ */

#define MR_PAGE 4096UL

static void* mr_anon(size_t len) {
    return mmap((void*)0, len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static void mr_mark(char* p, int pages) {
    for (int i = 0; i < pages; i++) {
        p[i * MR_PAGE] = (char)('a' + i);
        p[i * MR_PAGE + MR_PAGE - 1] = (char)('A' + i);
    }
}

static int mr_marked(const char* p, int from, int to) {
    for (int i = from; i < to; i++) {
        if (p[i * MR_PAGE] != (char)('a' + i)) return 0;
        if (p[i * MR_PAGE + MR_PAGE - 1] != (char)('A' + i)) return 0;
    }
    return 1;
}

static int mr_zeroed(const char* p, size_t len) {
    for (size_t i = 0; i < len; i++) if (p[i]) return 0;
    return 1;
}

static int mr_faults(volatile char* p) {
    pid_t child = fork();
    if (child == 0) {
        *p = 1;
        _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
}

static void test_mremap_basic(void) {
    section("107. mremap shrink / grow / move");

    char* a = (char*)mr_anon(8 * MR_PAGE);
    mr_mark(a, 8);
    char* r = (char*)mremap(a, 8 * MR_PAGE, 2 * MR_PAGE, 0);
    check(r == a, "shrink keeps the address");
    check(mr_marked(a, 0, 2), "shrink keeps the head data");
    check(mr_faults(a + 2 * MR_PAGE), "shrink unmaps the tail");
    r = (char*)mremap(a, 2 * MR_PAGE, 2 * MR_PAGE, 0);
    check(r == a, "same size returns the same address");
    munmap(a, 2 * MR_PAGE);

    a = (char*)mr_anon(8 * MR_PAGE);
    mr_mark(a, 8);
    munmap(a + 4 * MR_PAGE, 4 * MR_PAGE);
    r = (char*)mremap(a, 4 * MR_PAGE, 8 * MR_PAGE, 0);
    check(r == a, "grow in place without MAYMOVE");
    check(mr_marked(a, 0, 4), "grow in place keeps the data");
    check(mr_zeroed(a + 4 * MR_PAGE, 4 * MR_PAGE), "grown tail is zero filled");
    a[8 * MR_PAGE - 1] = 9;
    check(a[8 * MR_PAGE - 1] == 9, "grown tail is writable");
    munmap(a, 8 * MR_PAGE);

    char* guard = (char*)mr_anon(MR_PAGE);
    char* b = (char*)mr_anon(2 * MR_PAGE);
    mr_mark(b, 2);
    errno = 0;
    r = (char*)mremap(b, 2 * MR_PAGE, 6 * MR_PAGE, 0);
    check(r == MAP_FAILED && errno == ENOMEM, "blocked grow without MAYMOVE is ENOMEM");
    check(mr_marked(b, 0, 2), "failed grow leaves the mapping intact");

    r = (char*)mremap(b, 2 * MR_PAGE, 6 * MR_PAGE, MREMAP_MAYMOVE);
    check(r != MAP_FAILED && r != b, "blocked grow with MAYMOVE relocates");
    if (r != MAP_FAILED && r != b) {
        check(mr_marked(r, 0, 2), "moved mapping keeps the data");
        check(mr_zeroed(r + 2 * MR_PAGE, 4 * MR_PAGE), "moved mapping tail is zero filled");
        r[6 * MR_PAGE - 1] = 7;
        check(r[6 * MR_PAGE - 1] == 7, "moved mapping tail is writable");
        check(mr_faults(b), "old range is unmapped after the move");
        munmap(r, 6 * MR_PAGE);
    }
    munmap(guard, MR_PAGE);
}

/* ------------------------------------------------------------------ */
/*  108. mremap: MREMAP_FIXED, partial ranges, errors                   */
/* ------------------------------------------------------------------ */

static void test_mremap_fixed(void) {
    section("108. mremap FIXED / partial range / errors");

    char* t = (char*)mr_anon(16 * MR_PAGE);
    munmap(t, 16 * MR_PAGE);
    char* a = (char*)mr_anon(2 * MR_PAGE);
    mr_mark(a, 2);
    char* r = (char*)mremap(a, 2 * MR_PAGE, 4 * MR_PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, t);
    check(r == t, "MREMAP_FIXED lands on the requested address");
    check(r == t && mr_marked(t, 0, 2), "MREMAP_FIXED keeps the data");
    check(r == t && mr_zeroed(t + 2 * MR_PAGE, 2 * MR_PAGE), "MREMAP_FIXED grown tail is zero filled");
    check(mr_faults(a), "MREMAP_FIXED unmaps the old range");
    munmap(t, 4 * MR_PAGE);

    char* c = (char*)mr_anon(4 * MR_PAGE);
    memset(c, 'z', 4 * MR_PAGE);
    a = (char*)mr_anon(2 * MR_PAGE);
    mr_mark(a, 2);
    r = (char*)mremap(a, 2 * MR_PAGE, 2 * MR_PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, c);
    check(r == c, "MREMAP_FIXED over an existing mapping");
    check(r == c && mr_marked(c, 0, 2), "target range holds the moved data");
    check(c[2 * MR_PAGE] == 'z' && c[4 * MR_PAGE - 1] == 'z', "rest of the target mapping survives");
    munmap(c, 4 * MR_PAGE);

    a = (char*)mr_anon(8 * MR_PAGE);
    mr_mark(a, 8);
    r = (char*)mremap(a + 2 * MR_PAGE, 2 * MR_PAGE, 4 * MR_PAGE, MREMAP_MAYMOVE);
    check(r != MAP_FAILED, "move of a range inside a larger mapping");
    if (r != MAP_FAILED) {
        check(r[0] == 'c' && r[MR_PAGE - 1] == 'C' && r[MR_PAGE] == 'd' && r[2 * MR_PAGE - 1] == 'D',
              "partial range data moved");
        check(mr_zeroed(r + 2 * MR_PAGE, 2 * MR_PAGE), "partial range tail is zero filled");
        check(mr_marked(a, 0, 2) && mr_marked(a, 4, 8), "pages around the moved range stay put");
        check(mr_faults(a + 2 * MR_PAGE), "moved range is a hole in the old mapping");
        munmap(r, 4 * MR_PAGE);
    }
    munmap(a, 2 * MR_PAGE);
    munmap(a + 4 * MR_PAGE, 4 * MR_PAGE);

    a = (char*)mr_anon(2 * MR_PAGE);
    errno = 0;
    check(mremap(a + 1, MR_PAGE, MR_PAGE, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL,
          "unaligned address is EINVAL");
    errno = 0;
    check(mremap(a, MR_PAGE, 0, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL,
          "new size 0 is EINVAL");
    errno = 0;
    check(mremap(a, MR_PAGE, MR_PAGE, 0x100) == MAP_FAILED && errno == EINVAL,
          "unknown flag is EINVAL");
    errno = 0;
    check(mremap(a, MR_PAGE, MR_PAGE, MREMAP_FIXED, t) == MAP_FAILED && errno == EINVAL,
          "FIXED without MAYMOVE is EINVAL");
    errno = 0;
    check(mremap(a, 2 * MR_PAGE, 4 * MR_PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, a + MR_PAGE) == MAP_FAILED
          && errno == EINVAL, "FIXED target overlapping the old range is EINVAL");
    errno = 0;
    check(mremap(a - 100 * MR_PAGE, MR_PAGE, MR_PAGE, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT,
          "unmapped address is EFAULT");
    munmap(a, 2 * MR_PAGE);
}

/* ------------------------------------------------------------------ */
/*  109. partial munmap, mremap with realloc / fork / MAP_SHARED         */
/* ------------------------------------------------------------------ */

static void test_mremap_interactions(void) {
    section("109. partial munmap, mremap with realloc / fork / MAP_SHARED");

    char* a = (char*)mr_anon(4 * MR_PAGE);
    mr_mark(a, 4);
    munmap(a + MR_PAGE, MR_PAGE);
    check(a[0] == 'a' && a[2 * MR_PAGE] == 'c' && a[3 * MR_PAGE] == 'd',
          "munmap of a middle page keeps the neighbours");
    check(mr_faults(a + MR_PAGE), "munmap of a middle page leaves a hole");
    munmap(a, MR_PAGE);
    munmap(a + 2 * MR_PAGE, 2 * MR_PAGE);

    a = (char*)mr_anon(4 * MR_PAGE);
    mr_mark(a, 4);
    munmap(a + 2 * MR_PAGE, 2 * MR_PAGE);
    check(mr_marked(a, 0, 2), "munmap of the tail keeps the head");
    munmap(a, 2 * MR_PAGE);

    a = (char*)mr_anon(4 * MR_PAGE);
    mr_mark(a, 4);
    munmap(a, 2 * MR_PAGE);
    check(mr_marked(a, 2, 4), "munmap of the head keeps the tail");
    munmap(a + 2 * MR_PAGE, 2 * MR_PAGE);

    size_t sizes[] = { 400 * 1024, 800 * 1024, 1600 * 1024, 300 * 1024 };
    size_t cur = 200 * 1024;
    char* m = (char*)malloc(cur);
    int ok = m != NULL;
    if (m) memset(m, 'x', cur);
    for (int i = 0; ok && i < 4; i++) {
        m = (char*)realloc(m, sizes[i]);
        if (!m) { ok = 0; break; }
        size_t keep = cur < sizes[i] ? cur : sizes[i];
        for (size_t k = 0; k < keep; k += 509) if (m[k] != 'x') ok = 0;
        memset(m, 'x', sizes[i]);
        cur = sizes[i];
    }
    check(ok, "realloc chain through large sizes keeps the contents");
    free(m);

    a = (char*)mr_anon(2 * MR_PAGE);
    mr_mark(a, 2);
    char* r = (char*)mremap(a, 2 * MR_PAGE, 4 * MR_PAGE, MREMAP_MAYMOVE);
    check(r != MAP_FAILED, "mremap before fork");
    if (r != MAP_FAILED) {
        r[4 * MR_PAGE - 1] = 'q';
        pid_t child = fork();
        if (child == 0) {
            int good = mr_marked(r, 0, 2) && r[4 * MR_PAGE - 1] == 'q';
            r[0] = '!';
            _exit(good ? 0 : 1);
        }
        int st = 0;
        waitpid(child, &st, 0);
        check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork child sees the remapped data");
        check(mr_marked(r, 0, 2), "child write to the remapped mapping stays private");
        munmap(r, 4 * MR_PAGE);
    }

    char* s = (char*)mmap((void*)0, 2 * MR_PAGE, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mr_mark(s, 2);
    char* s2 = (char*)mremap(s, 2 * MR_PAGE, 4 * MR_PAGE, MREMAP_MAYMOVE);
    check(s2 != MAP_FAILED && mr_marked(s2, 0, 2), "MAP_SHARED mapping grows and keeps its data");
    if (s2 != MAP_FAILED) {
        check(mr_zeroed(s2 + 2 * MR_PAGE, 2 * MR_PAGE), "MAP_SHARED grown tail is zero filled");
        pid_t child = fork();
        if (child == 0) {
            s2[3 * MR_PAGE] = 'K';
            s2[0] = 'J';
            _exit(0);
        }
        waitpid(child, NULL, 0);
        check(s2[3 * MR_PAGE] == 'K' && s2[0] == 'J', "MAP_SHARED grown mapping is shared with the child");
        munmap(s2, 4 * MR_PAGE);
    }

    char buf[1024];
    int n = read_small("/proc/meminfo", buf, sizeof(buf));
    long before = n > 0 ? meminfo_field(buf, "MemFree") : -1;
    for (int i = 0; i < 100; i++) {
        char* q = (char*)mr_anon(16 * MR_PAGE);
        q[0] = 1;
        q = (char*)mremap(q, 16 * MR_PAGE, 64 * MR_PAGE, MREMAP_MAYMOVE);
        q[63 * MR_PAGE] = 1;
        q = (char*)mremap(q, 64 * MR_PAGE, 8 * MR_PAGE, 0);
        munmap(q, 8 * MR_PAGE);
    }
    n = read_small("/proc/meminfo", buf, sizeof(buf));
    long after = n > 0 ? meminfo_field(buf, "MemFree") : -1;
    printf("    MemFree before=%ld kB after=%ld kB\n", before, after);
    check(before > 0 && after > 0 && before - after < 256, "mmap/mremap/munmap cycles do not leak memory");
}

/* ------------------------------------------------------------------ */
/*  110. chmod / fchmod / fchmodat and creation modes                   */
/* ------------------------------------------------------------------ */

static int mode_of(const char* path) {
    struct stat st;
    if (stat(path, &st) < 0) return -1;
    return (int)(st.st_mode & 07777);
}

static void test_chmod(void) {
    section("110. chmod / fchmod / fchmodat and creation modes");

    const char* path = "/chmod_test.txt";
    const char* dir = "/chmod_dir";
    const char* link = "/chmod_link";
    struct stat st;
    unlink(path);
    unlink(link);
    rmdir(dir);

    mode_t old_umask = umask(022);
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    check(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0644,
          "O_CREAT 0666 under umask 022 creates 0644");
    close(fd);
    unlink(path);

    umask(077);
    fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    check(fd >= 0 && mode_of(path) == 0600, "O_CREAT 0666 under umask 077 creates 0600");
    close(fd);
    unlink(path);

    umask(0);
    fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    check(fd >= 0 && mode_of(path) == 0755, "O_CREAT 0755 under umask 0 keeps the execute bits");
    close(fd);

    umask(077);
    fd = open(path, O_CREAT | O_RDWR, 0666);
    check(fd >= 0 && mode_of(path) == 0755, "O_CREAT on an existing file leaves its mode alone");
    close(fd);
    unlink(path);

    umask(022);
    fd = creat(path, 0640);
    check(fd >= 0 && mode_of(path) == 0640, "creat 0640 under umask 022 creates 0640");
    close(fd);

    check(mkdir(dir, 0777) == 0 && mode_of(dir) == 0755, "mkdir 0777 under umask 022 creates 0755");
    check(stat(dir, &st) == 0 && S_ISDIR(st.st_mode), "mkdir result is a directory");
    rmdir(dir);
    umask(0);
    check(mkdir(dir, 0700) == 0 && mode_of(dir) == 0700, "mkdir 0700 under umask 0 creates 0700");
    umask(old_umask);

    check(chmod(path, 0600) == 0 && mode_of(path) == 0600, "chmod to 0600");
    check(stat(path, &st) == 0 && S_ISREG(st.st_mode), "chmod keeps the file type");
    check(chmod(path, 0755) == 0 && mode_of(path) == 0755, "chmod to 0755");
    check(chmod(path, S_IFDIR | 0640) == 0 && mode_of(path) == 0640
          && stat(path, &st) == 0 && S_ISREG(st.st_mode), "type bits in the mode argument are ignored");
    check(chmod(path, 0) == 0 && mode_of(path) == 0, "chmod to 0");

    fd = open(path, O_RDWR);
    check(fd >= 0, "open a file whose mode is 0");
    check(fd >= 0 && fchmod(fd, 0444) == 0 && fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0444,
          "fchmod through an open descriptor");
    check(mode_of(path) == 0444, "fchmod is visible through the path");
    close(fd);

    check(chdir("/") == 0 && fchmodat(AT_FDCWD, "chmod_test.txt", 0664, 0) == 0
          && mode_of(path) == 0664, "fchmodat with a relative path");
    check(fchmodat(AT_FDCWD, path, 0600, 0) == 0 && mode_of(path) == 0600,
          "fchmodat with an absolute path");

    check(symlink(path, link) == 0, "create a symlink");
    check(chmod(link, 0620) == 0 && mode_of(path) == 0620, "chmod follows a symlink");
    check(lstat(link, &st) == 0 && S_ISLNK(st.st_mode), "the symlink stays a symlink");

    check(chmod(dir, 0555) == 0 && mode_of(dir) == 0555, "chmod on a directory");
    check(stat(dir, &st) == 0 && S_ISDIR(st.st_mode), "chmod keeps the directory type");

    errno = 0;
    check(chmod("/chmod_no_such_file", 0644) == -1 && errno == ENOENT, "chmod of a missing file is ENOENT");
    errno = 0;
    check(chmod("", 0644) == -1 && errno == ENOENT, "chmod of an empty path is ENOENT");
    errno = 0;
    check(fchmod(9999, 0644) == -1 && errno == EBADF, "fchmod of a bad descriptor is EBADF");
    errno = 0;
    check(syscall(SYS_fchmodat, AT_FDCWD, (void*)0, 0644) == -1 && errno == EFAULT,
          "fchmodat with a NULL path is EFAULT");
    errno = 0;
    check(chmod("/proc/uptime", 0777) == -1 && errno == EPERM, "chmod on procfs is EPERM");

    check(chmod(path, 0644) == 0 && mode_of(path) == 0644, "restore the file mode");
    chmod(dir, 0755);
    unlink(link);
    unlink(path);
    rmdir(dir);
}

/* ------------------------------------------------------------------ */
/*  111. riscv_flush_icache and executable mappings                     */
/* ------------------------------------------------------------------ */

static void jit_emit(uint32_t* code, uint32_t value) {
    code[0] = 0x00000513u | (value << 20);
    code[1] = 0x00008067u;
}

static int jit_call(void* code) {
    return ((int (*)(void))code)();
}

static long flush_icache(void* start, void* end, unsigned long flags) {
    return syscall(SYS_riscv_flush_icache, start, end, flags);
}

static void test_flush_icache(void) {
    section("111. riscv_flush_icache and executable mappings");

    uint32_t* code = (uint32_t*)mmap((void*)0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(code != MAP_FAILED, "mmap a read/write/execute page");
    if (code == MAP_FAILED) return;

    jit_emit(code, 42);
    check(flush_icache(code, code + 2, 0) == 0, "riscv_flush_icache(start, end, 0) returns 0");
    check(jit_call(code) == 42, "freshly written code runs");

    jit_emit(code, 7);
    check(flush_icache(code, code + 2, 1) == 0, "riscv_flush_icache with the local flag returns 0");
    check(jit_call(code) == 7, "rewritten code runs the new instructions");

    check(flush_icache(NULL, NULL, 0) == 0, "the address range is not validated");

    errno = 0;
    check(flush_icache(code, code + 2, 2) == -1 && errno == EINVAL, "an unknown flag is EINVAL");
    errno = 0;
    check(flush_icache(code, code + 2, ~0UL) == -1 && errno == EINVAL, "all flag bits set is EINVAL");

    jit_emit(code, 9);
    __builtin___clear_cache((char*)code, (char*)(code + 2));
    check(jit_call(code) == 9, "__builtin___clear_cache leaves the code runnable");

    pid_t child = fork();
    if (child == 0) {
        int a = jit_call(code);
        jit_emit(code, 5);
        flush_icache(code, code + 2, 0);
        int b = jit_call(code);
        _exit(a == 9 && b == 5 ? 0 : 1);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork child runs inherited code and rewrites its own copy");
    check(jit_call(code) == 9, "parent code is unaffected by the child rewrite");
    munmap(code, 4096);

    uint32_t* rw = (uint32_t*)mmap((void*)0, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(rw != MAP_FAILED, "mmap a read/write page");
    if (rw == MAP_FAILED) return;
    jit_emit(rw, 99);
    check(mprotect(rw, 4096, PROT_READ | PROT_EXEC) == 0, "mprotect to read/execute");
    check(flush_icache(rw, rw + 2, 0) == 0, "flush after mprotect");
    check(jit_call(rw) == 99, "code runs after mprotect to read/execute");
    check(mprotect(rw, 4096, PROT_READ | PROT_WRITE) == 0, "mprotect back to read/write");
    jit_emit(rw, 11);
    check(mprotect(rw, 4096, PROT_READ | PROT_EXEC) == 0, "mprotect to read/execute again");
    flush_icache(rw, rw + 2, 0);
    check(jit_call(rw) == 11, "code runs after the second mprotect cycle");
    munmap(rw, 4096);
}

/* ------------------------------------------------------------------ */
/*  112. wall clock and clock ids                                       */
/* ------------------------------------------------------------------ */

static int64_t ts_ns(const struct timespec* t) {
    return (int64_t)t->tv_sec * 1000000000LL + (int64_t)t->tv_nsec;
}

static int64_t abs64(int64_t v) {
    return v < 0 ? -v : v;
}

static void test_wall_clock(void) {
    section("112. wall clock and clock ids");

    struct timespec rt, mono;
    int ok = clock_gettime(CLOCK_REALTIME, &rt) == 0 && clock_gettime(CLOCK_MONOTONIC, &mono) == 0;
    check(ok, "read CLOCK_REALTIME and CLOCK_MONOTONIC");
    printf("    realtime=%lld.%09ld monotonic=%lld.%09ld\n",
           (long long)rt.tv_sec, (long)rt.tv_nsec, (long long)mono.tv_sec, (long)mono.tv_nsec);
    check(rt.tv_sec > 1700000000LL, "CLOCK_REALTIME is a real date");
    check(rt.tv_sec > mono.tv_sec + 1000000, "CLOCK_REALTIME is far ahead of CLOCK_MONOTONIC");
    check(rt.tv_nsec >= 0 && rt.tv_nsec < 1000000000L && mono.tv_nsec >= 0 && mono.tv_nsec < 1000000000L,
          "tv_nsec stays below one second");
    check(time(NULL) - rt.tv_sec >= 0 && time(NULL) - rt.tv_sec < 2, "time() agrees with CLOCK_REALTIME");

    struct timespec r1, r2, m1, m2;
    clock_gettime(CLOCK_REALTIME, &r1);
    clock_gettime(CLOCK_MONOTONIC, &m1);
    struct timespec req = { 0, 50 * 1000000L };
    nanosleep(&req, NULL);
    clock_gettime(CLOCK_REALTIME, &r2);
    clock_gettime(CLOCK_MONOTONIC, &m2);
    int64_t dr = ts_ns(&r2) - ts_ns(&r1);
    int64_t dm = ts_ns(&m2) - ts_ns(&m1);
    check(dr >= 40000000LL && dm >= 40000000LL, "both clocks advance across a 50 ms sleep");
    check(abs64(dr - dm) < 5000000LL, "realtime and monotonic advance in step");
    check(dm < 500000000LL, "a 50 ms sleep does not take half a second");

    struct timeval tv;
    check(syscall(SYS_gettimeofday, &tv, (void*)0) == 0, "raw gettimeofday returns 0");
    clock_gettime(CLOCK_REALTIME, &rt);
    int64_t tv_ns = (int64_t)tv.tv_sec * 1000000000LL + (int64_t)tv.tv_usec * 1000LL;
    check(tv.tv_usec >= 0 && tv.tv_usec < 1000000 && abs64(ts_ns(&rt) - tv_ns) < 1000000000LL,
          "gettimeofday agrees with CLOCK_REALTIME");

    int ids[] = { CLOCK_MONOTONIC_RAW, CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME };
    ok = 1;
    for (int i = 0; i < 4; i++) {
        struct timespec t;
        if (clock_gettime(ids[i], &t) != 0 || t.tv_sec < 0) ok = 0;
    }
    check(ok, "RAW, COARSE and BOOTTIME clocks are readable");

    struct timespec junk;
    errno = 0;
    check(clock_gettime(12345, &junk) == -1 && errno == EINVAL, "clock_gettime with an unknown id is EINVAL");
    errno = 0;
    check(clock_gettime(-1, &junk) == -1 && errno == EINVAL, "clock_gettime with a negative id is EINVAL");
    errno = 0;
    check(clock_getres(12345, &junk) == -1 && errno == EINVAL, "clock_getres with an unknown id is EINVAL");
    errno = 0;
    check(clock_gettime(CLOCK_REALTIME, (struct timespec*)0x8) == -1 && errno == EFAULT,
          "clock_gettime with a bad pointer is EFAULT");

    struct timespec res;
    check(clock_getres(CLOCK_REALTIME, &res) == 0 && res.tv_sec == 0 && res.tv_nsec > 0 && res.tv_nsec <= 1000000,
          "CLOCK_REALTIME resolution is at most 1 ms");
    check(clock_getres(CLOCK_PROCESS_CPUTIME_ID, &res) == 0 && res.tv_nsec > 0, "CPU time clock has a resolution");

    struct timespec c1, c2, c3, w1, w2;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1);
    clock_gettime(CLOCK_MONOTONIC, &w1);
    volatile long spin = 0;
    for (long i = 0; i < 10000000L; i++) spin++;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c2);
    clock_gettime(CLOCK_MONOTONIC, &w2);
    int64_t cpu = ts_ns(&c2) - ts_ns(&c1);
    int64_t wall = ts_ns(&w2) - ts_ns(&w1);
    printf("    spin: cpu=%lld ns wall=%lld ns\n", (long long)cpu, (long long)wall);
    check(cpu > 0, "CLOCK_PROCESS_CPUTIME_ID advances while computing");
    check(cpu <= wall + 5000000LL, "CPU time does not exceed wall time");

    nanosleep(&req, NULL);
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c3);
    check(ts_ns(&c3) - ts_ns(&c2) < 25000000LL, "sleeping does not consume CPU time");
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c3);
    check(ts_ns(&c3) > 0 && ts_ns(&c3) < ts_ns(&w2), "CLOCK_THREAD_CPUTIME_ID is readable and below uptime");
    check(clock() > 0 && clock() < (clock_t)(ts_ns(&w2) / 1000), "clock() reports CPU time, not uptime");

    struct sysinfo si;
    clock_gettime(CLOCK_MONOTONIC, &m1);
    check(sysinfo(&si) == 0 && abs64((int64_t)si.uptime - (int64_t)m1.tv_sec) <= 1, "sysinfo uptime follows CLOCK_MONOTONIC");

    char buf[1024];
    int n = read_small("/proc/uptime", buf, sizeof(buf));
    clock_gettime(CLOCK_MONOTONIC, &m2);
    double up = n > 0 ? strtod(buf, NULL) : -1;
    check(up > 0 && abs64((int64_t)(up * 1000.0) - ts_ns(&m2) / 1000000) < 2000, "/proc/uptime follows CLOCK_MONOTONIC");

    n = read_small("/proc/stat", buf, sizeof(buf));
    char* b = n > 0 ? strstr(buf, "btime ") : NULL;
    long long btime = b ? atoll(b + 6) : -1;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &m2);
    printf("    btime=%lld\n", btime);
    check(btime > 1700000000LL && abs64(btime - (rt.tv_sec - m2.tv_sec)) <= 2, "/proc/stat btime is the boot date");
}

/* ------------------------------------------------------------------ */
/*  113. poll / ppoll                                                  */
/* ------------------------------------------------------------------ */

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void kill_parent_after(long ms, int sig) {
    pid_t child = fork();
    if (child == 0) {
        sleep_ms(ms);
        kill(getppid(), sig);
        _exit(0);
    }
}

static void test_poll(void) {
    section("113. poll / ppoll");

    int p[2];
    struct pollfd pf[2];
    uint64_t t;
    int r;

    pipe(p);
    pf[0] = (struct pollfd){ p[0], POLLIN, 0 };
    pf[1] = (struct pollfd){ p[1], POLLOUT, 0 };
    r = poll(pf, 2, 0);
    check(r == 1, "empty pipe: only the write end is ready");
    check(!(pf[0].revents & POLLIN) && (pf[1].revents & POLLOUT), "empty pipe: revents are POLLOUT on the write end only");

    pf[0].revents = 0;
    r = poll(pf, 1, 0);
    check(r == 0 && pf[0].revents == 0, "zero timeout on an empty pipe returns 0");

    t = mono_ms();
    r = poll(pf, 1, 200);
    t = mono_ms() - t;
    check(r == 0, "timeout on an empty pipe returns 0");
    check(t >= 190 && t < 600, "poll waits for the timeout");
    printf("    200 ms timeout took %llu ms\n", (unsigned long long)t);

    write(p[1], "x", 1);
    t = mono_ms();
    r = poll(pf, 1, 2000);
    t = mono_ms() - t;
    check(r == 1 && (pf[0].revents & POLLIN), "pipe with data reports POLLIN");
    check(t < 100, "ready descriptor returns without waiting");

    pf[0].events = POLLOUT;
    pf[0].revents = 0;
    check(poll(pf, 1, 0) == 0, "read end never reports POLLOUT");
    pf[0].events = POLLIN;
    pf[1].events = POLLIN;
    pf[1].revents = 0;
    check(poll(pf + 1, 1, 0) == 0, "write end never reports POLLIN");

    pf[0].events = 0;
    pf[0].revents = 0;
    check(poll(pf, 1, 0) == 0 && pf[0].revents == 0, "empty event mask reports nothing");
    close(p[0]);
    close(p[1]);

    pipe(p);
    close(p[1]);
    pf[0] = (struct pollfd){ p[0], POLLIN, 0 };
    r = poll(pf, 1, 0);
    check(r == 1 && (pf[0].revents & POLLIN), "EOF on a pipe reports POLLIN");
    close(p[0]);

    pipe2(p, O_NONBLOCK);
    int filled = 0;
    while (write(p[1], "f", 1) == 1) filled++;
    pf[1] = (struct pollfd){ p[1], POLLOUT, 0 };
    check(errno == EAGAIN && filled > 0, "fill the pipe until EAGAIN");
    check(poll(pf + 1, 1, 0) == 0, "full pipe is not writable");
    char drain[64];
    read(p[0], drain, 1);
    check(poll(pf + 1, 1, 0) == 1 && (pf[1].revents & POLLOUT), "draining makes the pipe writable");
    close(p[0]);
    close(p[1]);

    struct pollfd bad[3] = { { -1, POLLIN, 7 }, { 999, POLLIN, 0 }, { 0, 0, 0 } };
    r = poll(bad, 2, 0);
    check(r == 1, "invalid descriptor counts as one ready entry");
    check(bad[0].revents == 0, "negative fd is ignored and revents is cleared");
    check(bad[1].revents == POLLNVAL, "closed fd reports POLLNVAL");

    int fd = open("/poll_reg", O_CREAT | O_RDWR, 0644);
    struct pollfd rf = { fd, POLLIN | POLLOUT, 0 };
    r = poll(&rf, 1, 0);
    check(r == 1 && rf.revents == (POLLIN | POLLOUT), "regular file is always ready");
    close(fd);
    unlink("/poll_reg");

    t = mono_ms();
    r = poll(NULL, 0, 100);
    t = mono_ms() - t;
    check(r == 0 && t >= 90 && t < 500, "poll with no descriptors sleeps for the timeout");

    pipe(p);
    pf[0] = (struct pollfd){ p[0], POLLIN, 0 };
    pid_t child = fork();
    if (child == 0) {
        sleep_ms(150);
        write(p[1], "w", 1);
        _exit(0);
    }
    t = mono_ms();
    r = poll(pf, 1, -1);
    t = mono_ms() - t;
    check(r == 1 && (pf[0].revents & POLLIN), "blocked poll wakes when another process writes");
    check(t >= 100 && t < 1000, "blocked poll waited for the writer");
    waitpid(child, NULL, 0);

    read(p[0], drain, 1);
    pf[0].revents = 0;
    child = fork();
    if (child == 0) {
        sleep_ms(150);
        close(p[1]);
        _exit(0);
    }
    close(p[1]);
    r = poll(pf, 1, 3000);
    check(r == 1 && (pf[0].revents & POLLIN), "blocked poll wakes when the last writer closes");
    waitpid(child, NULL, 0);
    close(p[0]);

    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;
    sigaction(SIGUSR1, &sa, &old);

    pipe(p);
    pf[0] = (struct pollfd){ p[0], POLLIN, 0 };
    g_tty_sig = 0;
    kill_parent_after(150, SIGUSR1);
    errno = 0;
    r = poll(pf, 1, -1);
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "a signal interrupts a blocked poll with EINTR");
    wait(NULL);

    g_tty_sig = 0;
    kill_parent_after(100, SIGUSR1);
    errno = 0;
    r = poll(NULL, 0, 3000);
    check(r == -1 && errno == EINTR, "a signal interrupts a poll with no descriptors");
    wait(NULL);

    sigset_t block, none, cur;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigemptyset(&none);
    g_tty_sig = 0;
    kill_parent_after(100, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, NULL);
    sigset_t mask = block;
    t = mono_ms();
    r = ppoll(pf, 1, &(struct timespec){ 0, 400 * 1000000L }, &none);
    t = mono_ms() - t;
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "ppoll mask unblocks a signal while waiting");
    wait(NULL);
    sigprocmask(SIG_SETMASK, &none, NULL);

    g_tty_sig = 0;
    kill_parent_after(100, SIGUSR1);
    t = mono_ms();
    r = ppoll(pf, 1, &(struct timespec){ 0, 400 * 1000000L }, &mask);
    t = mono_ms() - t;
    check(r == 0 && t >= 380, "ppoll mask keeps a blocked signal from interrupting the wait");
    sigprocmask(SIG_SETMASK, &none, &cur);
    check(sigismember(&cur, SIGUSR1) == 0, "ppoll restores the caller's signal mask");
    wait(NULL);
    sigaction(SIGUSR1, &old, NULL);

    t = mono_ms();
    r = ppoll(pf, 1, &(struct timespec){ 0, 150 * 1000000L }, NULL);
    t = mono_ms() - t;
    check(r == 0 && t >= 140 && t < 600, "ppoll honours a timespec timeout");

    errno = 0;
    r = ppoll(pf, 1, &(struct timespec){ 0, 1000000000L }, NULL);
    check(r == -1 && errno == EINVAL, "ppoll rejects tv_nsec >= 1e9");
    errno = 0;
    r = ppoll(pf, 1, &(struct timespec){ -1, 0 }, NULL);
    check(r == -1 && errno == EINVAL, "ppoll rejects a negative tv_sec");
    errno = 0;
    r = (int)syscall(SYS_ppoll, pf, 1, NULL, &none, 4);
    check(r == -1 && errno == EINVAL, "ppoll rejects a wrong sigsetsize");
    errno = 0;
    r = (int)syscall(SYS_ppoll, (void*)1, 1, NULL, NULL, 8);
    check(r == -1 && errno == EFAULT, "ppoll with a bad fds pointer fails with EFAULT");
    errno = 0;
    r = (int)syscall(SYS_ppoll, pf, 1, (void*)1, NULL, 8);
    check(r == -1 && errno == EFAULT, "ppoll with a bad timeout pointer fails with EFAULT");
    errno = 0;
    r = (int)syscall(SYS_ppoll, pf, 1, NULL, (void*)1, 8);
    check(r == -1 && errno == EFAULT, "ppoll with a bad sigmask pointer fails with EFAULT");
    errno = 0;
    r = poll(pf, 100000, 0);
    check(r == -1 && errno == EINVAL, "poll with an enormous nfds fails with EINVAL");
    close(p[0]);
    close(p[1]);

    struct termios saved;
    char c;
    fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    struct pollfd tf = { fd, POLLIN, 0 };
    tty_raw(fd, &saved, 1, 0);
    check(poll(&tf, 1, 0) == 0, "raw tty without input is not readable");
    tty_inject(fd, "a");
    tf.revents = 0;
    check(poll(&tf, 1, 0) == 1 && (tf.revents & POLLIN), "raw tty with input is readable");
    check(read(fd, &c, 1) == 1 && c == 'a', "poll does not consume tty input");
    check(poll(&tf, 1, 0) == 0, "tty is not readable once drained");

    child = fork();
    if (child == 0) {
        sleep_ms(150);
        ioctl(fd, TIOCSTI, "z");
        _exit(0);
    }
    t = mono_ms();
    tf.revents = 0;
    r = poll(&tf, 1, 3000);
    t = mono_ms() - t;
    check(r == 1 && (tf.revents & POLLIN) && t >= 100 && t < 2000, "blocked poll wakes on tty input");
    waitpid(child, NULL, 0);
    read(fd, &c, 1);

    tf.events = POLLOUT;
    tf.revents = 0;
    check(poll(&tf, 1, 0) == 1 && (tf.revents & POLLOUT), "tty is writable");
    tf.events = POLLIN;

    struct termios t2 = saved;
    t2.c_lflag &= ~ECHO;
    t2.c_lflag |= ICANON;
    tcsetattr(fd, TCSAFLUSH, &t2);
    tty_inject(fd, "abc");
    check(poll(&tf, 1, 0) == 0, "canonical tty is not readable before a newline");
    tty_inject(fd, "\n");
    tf.revents = 0;
    check(poll(&tf, 1, 0) == 1 && (tf.revents & POLLIN), "canonical tty is readable after a newline");

    tcflush(fd, TCIFLUSH);
    tty_close(fd, &saved);
}

/* ------------------------------------------------------------------ */
/*  114. select / pselect6                                             */
/* ------------------------------------------------------------------ */

static void test_select(void) {
    section("114. select / pselect6");

    int p[2];
    fd_set rs, ws, es;
    struct timeval tv;
    uint64_t t;
    int r;
    char drain[8];

    pipe(p);

    FD_ZERO(&rs);
    FD_ZERO(&ws);
    FD_SET(p[0], &rs);
    FD_SET(p[1], &ws);
    tv = (struct timeval){ 0, 0 };
    r = select(p[1] + 1, &rs, &ws, NULL, &tv);
    check(r == 1, "empty pipe: select reports only the write end");
    check(!FD_ISSET(p[0], &rs) && FD_ISSET(p[1], &ws), "empty pipe: read set cleared, write set kept");

    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    tv = (struct timeval){ 0, 150000 };
    t = mono_ms();
    r = select(p[0] + 1, &rs, NULL, NULL, &tv);
    t = mono_ms() - t;
    check(r == 0 && !FD_ISSET(p[0], &rs), "select timeout returns 0 and clears the set");
    check(t >= 140 && t < 600, "select waits for the timeout");

    write(p[1], "x", 1);
    FD_ZERO(&rs);
    FD_ZERO(&ws);
    FD_SET(p[0], &rs);
    FD_SET(p[1], &ws);
    r = select(p[1] + 1, &rs, &ws, NULL, NULL);
    check(r == 2 && FD_ISSET(p[0], &rs) && FD_ISSET(p[1], &ws), "select counts ready descriptors in both sets");

    FD_ZERO(&rs);
    FD_ZERO(&es);
    FD_SET(p[0], &rs);
    FD_SET(p[0], &es);
    tv = (struct timeval){ 0, 0 };
    r = select(p[0] + 1, &rs, NULL, &es, &tv);
    check(r == 1 && FD_ISSET(p[0], &rs) && !FD_ISSET(p[0], &es), "except set never reports anything");

    r = select(p[0] + 1, NULL, NULL, NULL, &(struct timeval){ 0, 0 });
    check(r == 0, "select without sets and a zero timeout returns 0");

    read(p[0], drain, 1);
    int high = dup2(p[0], 63);
    check(high == 63, "dup2 to the highest descriptor");
    if (high == 63) {
        write(p[1], "h", 1);
        FD_ZERO(&rs);
        FD_SET(63, &rs);
        tv = (struct timeval){ 0, 0 };
        r = select(64, &rs, NULL, NULL, &tv);
        check(r == 1 && FD_ISSET(63, &rs), "select handles the last bit of the first word");
        read(p[0], drain, 1);
        close(63);
    }

    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    FD_SET(50, &rs);
    errno = 0;
    r = select(51, &rs, NULL, NULL, &(struct timeval){ 0, 0 });
    check(r == -1 && errno == EBADF, "select with a closed descriptor fails with EBADF");

    errno = 0;
    r = (int)syscall(SYS_pselect6, -1, NULL, NULL, NULL, NULL, NULL);
    check(r == -1 && errno == EINVAL, "pselect6 rejects a negative nfds");
    errno = 0;
    r = (int)syscall(SYS_pselect6, 2000, NULL, NULL, NULL, NULL, NULL);
    check(r == -1 && errno == EINVAL, "pselect6 rejects nfds above 1024");
    errno = 0;
    r = (int)syscall(SYS_pselect6, 4, (void*)1, NULL, NULL, NULL, NULL);
    check(r == -1 && errno == EFAULT, "pselect6 with a bad fd_set pointer fails with EFAULT");
    errno = 0;
    r = (int)syscall(SYS_pselect6, 4, NULL, NULL, NULL, (void*)1, NULL);
    check(r == -1 && errno == EFAULT, "pselect6 with a bad timeout pointer fails with EFAULT");
    errno = 0;
    r = select(0, NULL, NULL, NULL, &(struct timeval){ 0, -1 });
    check(r == -1 && errno == EINVAL, "select rejects a negative tv_usec");

    t = mono_ms();
    r = select(0, NULL, NULL, NULL, &(struct timeval){ 0, 100000 });
    t = mono_ms() - t;
    check(r == 0 && t >= 90 && t < 500, "select with nfds 0 sleeps for the timeout");

    pid_t child = fork();
    if (child == 0) {
        sleep_ms(150);
        write(p[1], "w", 1);
        _exit(0);
    }
    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    t = mono_ms();
    r = select(p[0] + 1, &rs, NULL, NULL, NULL);
    t = mono_ms() - t;
    check(r == 1 && FD_ISSET(p[0], &rs) && t >= 100 && t < 1000, "blocked select wakes when another process writes");
    waitpid(child, NULL, 0);
    read(p[0], drain, 1);

    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_tty_sig;
    sigaction(SIGUSR1, &sa, &old);

    g_tty_sig = 0;
    kill_parent_after(150, SIGUSR1);
    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    errno = 0;
    r = select(p[0] + 1, &rs, NULL, NULL, NULL);
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "a signal interrupts a blocked select with EINTR");
    wait(NULL);

    sigset_t block, none, cur;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigemptyset(&none);

    g_tty_sig = 0;
    kill_parent_after(100, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, NULL);
    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    errno = 0;
    r = pselect(p[0] + 1, &rs, NULL, NULL, &(struct timespec){ 0, 400 * 1000000L }, &none);
    check(r == -1 && errno == EINTR && g_tty_sig == SIGUSR1, "pselect mask unblocks a signal while waiting");
    wait(NULL);
    sigprocmask(SIG_SETMASK, &none, NULL);

    g_tty_sig = 0;
    kill_parent_after(100, SIGUSR1);
    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    t = mono_ms();
    r = pselect(p[0] + 1, &rs, NULL, NULL, &(struct timespec){ 0, 400 * 1000000L }, &block);
    t = mono_ms() - t;
    check(r == 0 && t >= 380, "pselect mask keeps a blocked signal from interrupting the wait");
    sigprocmask(SIG_SETMASK, &none, &cur);
    check(sigismember(&cur, SIGUSR1) == 0, "pselect restores the caller's signal mask");
    wait(NULL);
    sigaction(SIGUSR1, &old, NULL);

    close(p[0]);
    close(p[1]);

    struct termios saved;
    char c;
    int fd = tty_open(&saved);
    check(fd >= 0, "open /dev/tty");
    if (fd < 0) return;

    tty_raw(fd, &saved, 1, 0);
    FD_ZERO(&rs);
    FD_SET(fd, &rs);
    tv = (struct timeval){ 0, 0 };
    check(select(fd + 1, &rs, NULL, NULL, &tv) == 0, "raw tty without input is not selectable");
    tty_inject(fd, "q");
    FD_ZERO(&rs);
    FD_SET(fd, &rs);
    tv = (struct timeval){ 0, 0 };
    check(select(fd + 1, &rs, NULL, NULL, &tv) == 1 && FD_ISSET(fd, &rs), "raw tty with input is selectable");
    check(read(fd, &c, 1) == 1 && c == 'q', "select does not consume tty input");

    FD_ZERO(&ws);
    FD_SET(fd, &ws);
    tv = (struct timeval){ 0, 0 };
    check(select(fd + 1, NULL, &ws, NULL, &tv) == 1 && FD_ISSET(fd, &ws), "tty is writable");

    tty_close(fd, &saved);
}

/* ------------------------------------------------------------------ */
/*  115. fsync / fdatasync / fchown / fchownat / getgroups             */
/* ------------------------------------------------------------------ */

static void test_fsync_chown(void) {
    section("115. fsync, fdatasync, fchown, fchownat, getgroups");

    int fd = open("/sync_file", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(fd >= 0, "create a file");
    if (fd < 0) return;

    check(write(fd, "durable", 7) == 7, "write to the file");
    check(fsync(fd) == 0, "fsync on a regular file succeeds");
    check(fdatasync(fd) == 0, "fdatasync on a regular file succeeds");

    char buf[16];
    check(pread(fd, buf, 7, 0) == 7 && memcmp(buf, "durable", 7) == 0, "data is intact after fsync");

    errno = 0;
    check(fsync(999) == -1 && errno == EBADF, "fsync on a bad fd fails with EBADF");
    errno = 0;
    check(fdatasync(999) == -1 && errno == EBADF, "fdatasync on a bad fd fails with EBADF");
    errno = 0;
    check(fsync(-1) == -1 && errno == EBADF, "fsync on fd -1 fails with EBADF");

    check(fchown(fd, 0, 0) == 0, "fchown succeeds");
    check(fchown(fd, (uid_t)-1, (gid_t)-1) == 0, "fchown with -1 leaves ownership alone");
    errno = 0;
    check(fchown(999, 0, 0) == -1 && errno == EBADF, "fchown on a bad fd fails with EBADF");

    struct stat st;
    check(fstat(fd, &st) == 0 && st.st_uid == 0 && st.st_gid == 0 && st.st_size == 7, "file is still owned by root and intact");
    close(fd);

    check(chown("/sync_file", 0, 0) == 0, "chown on an existing path succeeds");
    check(lchown("/sync_file", 0, 0) == 0, "lchown on an existing path succeeds");
    check(fchownat(AT_FDCWD, "/sync_file", 0, 0, 0) == 0, "fchownat with AT_FDCWD succeeds");
    errno = 0;
    check(chown("/no_such_file", 0, 0) == -1 && errno == ENOENT, "chown on a missing path fails with ENOENT");
    errno = 0;
    check(chown("", 0, 0) == -1 && errno == ENOENT, "chown on an empty path fails with ENOENT");
    errno = 0;
    check(syscall(SYS_fchownat, AT_FDCWD, (void*)1, 0, 0, 0) == -1 && errno == EFAULT, "fchownat with a bad path pointer fails with EFAULT");
    errno = 0;
    check(syscall(SYS_fchownat, AT_FDCWD, NULL, 0, 0, 0) == -1 && errno == EFAULT, "fchownat with a NULL path fails with EFAULT");
    unlink("/sync_file");

    gid_t groups[8];
    check(getgroups(0, NULL) == 0, "getgroups(0) reports no supplementary groups");
    check(getgroups(8, groups) == 0, "getgroups with a buffer reports no supplementary groups");
}

int main(int argc, char** argv) {
    /* unbuffered stdout: output order matches the old raw-write printf,
       and nothing buffered gets duplicated across fork() */
    setvbuf(stdout, NULL, _IONBF, 0);

    /* re-executed by the execve tests */
    if (argc > 1 && strcmp(argv[1], REEXEC_ARG) == 0) {
        printf("Re-execed init (pid=%d), exiting 0\n", (int)getpid());
        return 0;
    }

    printf("\n*** KERNEL STRESS TEST SUITE ***\n");
    printf("    pid=%d\n", getpid());

    test_identity();
    test_set_tid_address();
    test_uname();
    test_clock_gettime();
    test_write_read_basic();
    test_writev_readv();
    test_open_close();
    test_lseek();
    test_fstat();
    test_fs_dirs();
    test_file_rw();
    test_creat_fstat();
    test_fd_limit();
    test_brk();
    test_mmap();
    test_mmap_file();
    test_fork_basic();
    test_fork_memory();
    test_fork_fd_inherit();
    test_fork_chain();
    test_wait_no_children();
    test_exit_codes();
    test_execve();
    test_fork_bomb();
    test_fork_mmap_shared();
    test_fork_tree();
    test_memory_stress();
    test_mmap_stress();
    test_mmap_large();
    test_mmap_fork_isolation();
    test_unlink();
    test_readv_writev_stress();
    test_deep_path();
    test_many_files();
    test_large_file();
    test_flags_enforcement();
    test_malloc();
    test_string_ops();
    test_bad_pointers();
    test_concurrent_file_access();
    test_futex_basic();
    test_futex_multi_wake();
    test_futex_eagain_race();
    test_clone_basic();
    test_clone_shared_memory();
    test_clone_shared_fds();
    test_mutex_basic();
    test_mutex_stress();
    test_semaphore_producer_consumer();
    test_semaphore_multi();
    test_clone_thread_local();
    test_clone_futex_barrier();
    test_nanosleep();
    test_clock_getres();
    test_getppid();
    test_gettimeofday();
    test_getrusage();
    test_umask();
    test_fcntl();
    test_dup_dup2();
    test_pread_pwrite();
    test_ftruncate();
    test_readlink();
    test_newfstatat();
    test_getdents64();
    test_signal_basic();
    test_signal_ign();
    test_sigaction_oldact();
    test_sigaction_unblockable();
    test_sigprocmask();
    test_sigprocmask_setmask();
    test_sigpending();
    test_signal_multiple();
    test_sigterm_default();
    test_sigkill_uncatchable();
    test_sa_mask();
    test_sigreturn_context();
    test_signal_fork_inherit();
    test_signal_exec_reset();
    test_kill_invalid();
    test_sigaction_query();
    test_sigchld();
    test_signal_stress();
    test_madvise();
    test_prlimit();
    test_getrandom();
    test_statx();
    test_membarrier();
    test_ioctl();
    test_pipe();
    test_wait_wnohang();
    test_sigstop_sigcont();
    test_symlink();
    test_access();
    test_devfs();
    test_procfs();
    test_tty_termios();
    test_tty_canonical();
    test_tty_input_flags();
    test_tty_vmin_vtime();
    test_tty_nonblock_flow();
    test_tty_signal_chars();
    test_tty_winsize();
    test_tty_background();
    test_tty_session();
    test_tty_interrupted_read();
    test_mremap_basic();
    test_mremap_fixed();
    test_mremap_interactions();
    test_chmod();
    test_flush_icache();
    test_wall_clock();
    test_poll();
    test_select();
    test_fsync_chown();

    print_summary();
    return 0;
}