#include "procfs.h"
#include "../../mm/mem.h"
#include "../../mm/kalloc/kalloc.h"
#include "../../proc/process/process.h"
#include "../../trap/trap.h"
#include "../../hw/clock.h"

static constexpr uint32_t S_IFDIR = 0040000;
static constexpr uint32_t S_IFREG = 0100000;
static constexpr uint32_t S_IFLNK = 0120000;

static constexpr uint8_t FT_REG     = 1;
static constexpr uint8_t FT_DIR     = 2;
static constexpr uint8_t FT_SYMLINK = 7;

static constexpr uint64_t TICKS_PER_CLK = 10;

static constexpr uint64_t GEN_BUF_SIZE = 4096;

struct NamedNode {
    const char* name;
    uint32_t num;
    uint8_t type;
};

static const NamedNode s_rootNodes[] = {
    { "self",    ProcFs::SELF_INO,    FT_SYMLINK },
    { "stat",    ProcFs::STAT_INO,    FT_REG },
    { "meminfo", ProcFs::MEMINFO_INO, FT_REG },
    { "uptime",  ProcFs::UPTIME_INO,  FT_REG },
    { "loadavg", ProcFs::LOADAVG_INO, FT_REG },
};
static constexpr uint32_t ROOT_NODE_COUNT = sizeof(s_rootNodes) / sizeof(s_rootNodes[0]);

static const NamedNode s_pidNodes[] = {
    { "stat",    ProcFs::PID_STAT,    FT_REG },
    { "status",  ProcFs::PID_STATUS,  FT_REG },
    { "cmdline", ProcFs::PID_CMDLINE, FT_REG },
    { "comm",    ProcFs::PID_COMM,    FT_REG },
    { "exe",     ProcFs::PID_EXE,     FT_SYMLINK },
};
static constexpr uint32_t PID_NODE_COUNT = sizeof(s_pidNodes) / sizeof(s_pidNodes[0]);

class TextBuf {
public:
    TextBuf(char* buf, uint64_t cap) : m_buf(buf), m_cap(cap), m_len(0) {}

    TextBuf& str(const char* s) {
        while (*s) chr(*s++);
        return *this;
    }
    TextBuf& chr(char c) {
        if (m_len < m_cap) m_buf[m_len++] = c;
        return *this;
    }
    TextBuf& u64(uint64_t v) {
        char tmp[20];
        int n = 0;
        do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (n) chr(tmp[--n]);
        return *this;
    }
    TextBuf& i64(int64_t v) {
        if (v < 0) { chr('-'); return u64((uint64_t)(-v)); }
        return u64((uint64_t)v);
    }
    // Prints v / div with two decimals, e.g. seconds from ticks.
    TextBuf& fixed2(uint64_t v, uint64_t div) {
        u64(v / div);
        chr('.');
        uint64_t frac = (v % div) * 100 / div;
        chr((char)('0' + frac / 10));
        chr((char)('0' + frac % 10));
        return *this;
    }
    // "Key:\t<value> kB\n" as in /proc/meminfo
    TextBuf& kb(const char* key, uint64_t kib) {
        str(key).str(":").pad(15 - (int64_t)strlen(key)).u64(kib).str(" kB\n");
        return *this;
    }
    TextBuf& pad(int64_t n) {
        while (n-- > 0) chr(' ');
        return *this;
    }

    uint64_t len() const { return m_len; }

private:
    char* m_buf;
    uint64_t m_cap;
    uint64_t m_len;
};

static const char* stateLong(char s) {
    switch (s) {
    case 'R': return "running";
    case 'S': return "sleeping";
    case 'T': return "stopped";
    case 'Z': return "zombie";
    default:  return "unknown";
    }
}

VfsInode* ProcFs::getInode(uint32_t num) {
    if (num < 256) {
        if (num < ROOT_INO || num > LOADAVG_INO) return nullptr;
        return new ProcInode(this, num);
    }

    uint32_t kind = inoKind(num);
    if (kind < PID_DIR || kind > PID_EXE) return nullptr;
    if (!Process::exists(inoPid(num))) return nullptr;
    return new ProcInode(this, num);
}

VfsMount* ProcInode::mount() const {
    return m_fs;
}

bool ProcInode::isDir() {
    return m_num == ProcFs::ROOT_INO || (m_num >= 256 && ProcFs::inoKind(m_num) == ProcFs::PID_DIR);
}

bool ProcInode::isSymlink() {
    return m_num == ProcFs::SELF_INO || (m_num >= 256 && ProcFs::inoKind(m_num) == ProcFs::PID_EXE);
}

static void fillEntry(DirEntry* dir, const char* name, uint32_t num, uint8_t type) {
    strncpy(dir->name, name, sizeof(dir->name) - 1);
    dir->name[sizeof(dir->name) - 1] = '\0';
    dir->inodeNum = num;
    dir->fileType = type;
}

int ProcInode::readdir(uint32_t index, DirEntry* dir) {
    if (!dir || !isDir()) return -1;

    if (index == 0 || index == 1) {
        fillEntry(dir, index == 0 ? "." : "..", m_num, FT_DIR);
        return 0;
    }
    uint32_t i = index - 2;

    if (m_num == ProcFs::ROOT_INO) {
        if (i < ROOT_NODE_COUNT) {
            fillEntry(dir, s_rootNodes[i].name, s_rootNodes[i].num, s_rootNodes[i].type);
            return 0;
        }
        pid_t pid = Process::pidAt(i - ROOT_NODE_COUNT);
        if (pid <= 0) return -1;

        char name[12];
        TextBuf tb(name, sizeof(name) - 1);
        tb.u64((uint64_t)pid);
        name[tb.len()] = '\0';
        fillEntry(dir, name, ProcFs::pidIno(pid, ProcFs::PID_DIR), FT_DIR);
        return 0;
    }

    if (i >= PID_NODE_COUNT) return -1;
    pid_t pid = ProcFs::inoPid(m_num);
    fillEntry(dir, s_pidNodes[i].name, ProcFs::pidIno(pid, s_pidNodes[i].num), s_pidNodes[i].type);
    return 0;
}

int ProcInode::stat(InodeStat* out) {
    if (!out) return -1;

    memset(out, 0, sizeof(InodeStat));
    out->st_dev = m_fs->id();
    out->st_ino = m_num;
    if (isDir()) {
        out->st_mode = S_IFDIR | 0555;
        out->st_nlink = 2;
    }
    else if (isSymlink()) {
        out->st_mode = S_IFLNK | 0777;
        out->st_nlink = 1;
    }
    else {
        out->st_mode = S_IFREG | 0444;
        out->st_nlink = 1;
    }
    out->st_blksize = 4096;
    return 0;
}

int ProcInode::readlink(char* buf, uint64_t bufsize) {
    if (!buf || !isSymlink()) return -1;

    if (m_num == ProcFs::SELF_INO) {
        Process* proc = PCB::runningProcess();
        if (!proc) return -1;
        TextBuf tb(buf, bufsize);
        tb.u64((uint64_t)proc->pid());
        return (int)tb.len();
    }

    return Process::copyExePath(ProcFs::inoPid(m_num), buf, bufsize);
}

int ProcInode::read(uint64_t offset, void* buf, uint64_t len) {
    if (isDir() || isSymlink()) return -1;
    if (len == 0) return 0;

    char* text = (char*)MemoryAllocator::kmalloc(GEN_BUF_SIZE);
    if (!text) return -1;

    int n = generate(text, GEN_BUF_SIZE);
    if (n < 0) {
        MemoryAllocator::kfree(text);
        return -1;
    }

    int copied = 0;
    if (offset < (uint64_t)n) {
        uint64_t avail = (uint64_t)n - offset;
        copied = (int)(len < avail ? len : avail);
        memcpy(buf, text + offset, copied);
    }

    MemoryAllocator::kfree(text);
    return copied;
}

int ProcInode::generate(char* buf, uint64_t cap) {
    TextBuf tb(buf, cap);

    switch (m_num) {
    case ProcFs::STAT_INO: {
        CpuTicks t = TrapHandler::cpuTicks();
        uint64_t user = t.user / TICKS_PER_CLK;
        uint64_t sys  = t.system / TICKS_PER_CLK;
        uint64_t idle = t.idle / TICKS_PER_CLK;
        tb.str("cpu  ").u64(user).str(" 0 ").u64(sys).chr(' ').u64(idle).str(" 0 0 0 0 0 0\n");
        tb.str("cpu0 ").u64(user).str(" 0 ").u64(sys).chr(' ').u64(idle).str(" 0 0 0 0 0 0\n");
        uint32_t running = 0;
        uint32_t total = Process::count(&running);
        tb.str("btime ").u64(Clock::bootRealtimeSec()).chr('\n');
        tb.str("processes ").u64(total).chr('\n');
        tb.str("procs_running ").u64(running).chr('\n');
        tb.str("procs_blocked 0\n");
        return (int)tb.len();
    }
    case ProcFs::MEMINFO_INO: {
        uint64_t pageKb = MemoryLayout::PAGE_SIZE / 1024;
        uint64_t total = MemoryAllocator::totalPages() * pageKb;
        uint64_t free = MemoryAllocator::freePages() * pageKb;
        tb.kb("MemTotal", total);
        tb.kb("MemFree", free);
        tb.kb("MemAvailable", free);
        tb.kb("Buffers", 0);
        tb.kb("Cached", 0);
        tb.kb("SwapCached", 0);
        tb.kb("SwapTotal", 0);
        tb.kb("SwapFree", 0);
        tb.kb("Shmem", 0);
        tb.kb("SReclaimable", 0);
        return (int)tb.len();
    }
    case ProcFs::UPTIME_INO: {
        uint64_t ms = Clock::monotonicNs() / 1000000;
        CpuTicks t = TrapHandler::cpuTicks();
        tb.fixed2(ms, 1000).chr(' ').fixed2(t.idle, 1000).chr('\n');
        return (int)tb.len();
    }
    case ProcFs::LOADAVG_INO: {
        uint32_t running = 0;
        uint32_t total = Process::count(&running);
        tb.str("0.00 0.00 0.00 ").u64(running).chr('/').u64(total).chr(' ')
          .u64((uint64_t)Process::pidAt(total ? total - 1 : 0)).chr('\n');
        return (int)tb.len();
    }
    default:
        break;
    }

    pid_t pid = ProcFs::inoPid(m_num);
    uint32_t kind = ProcFs::inoKind(m_num);

    if (kind == ProcFs::PID_CMDLINE)
        return Process::copyCmdline(pid, buf, cap);

    ProcInfo pi;
    if (!Process::snapshot(pid, &pi)) return -1;

    switch (kind) {
    case ProcFs::PID_STAT:
        // Field layout of proc(5) /proc/<pid>/stat; unknown fields are 0.
        tb.i64(pi.pid).str(" (").str(pi.comm).str(") ").chr(pi.state).chr(' ')
          .i64(pi.ppid).chr(' ').i64(pi.pgid).chr(' ').i64(pi.sid).str(" 0 -1 ")   // tty_nr, tpgid
          .str("0 0 0 0 0 ")                                                       // flags .. cmajflt
          .u64(pi.utime / TICKS_PER_CLK).chr(' ').u64(pi.stime / TICKS_PER_CLK)
          .str(" 0 0 20 0 ")                                                       // cutime cstime prio nice
          .u64(pi.threads).str(" 0 ")                                              // num_threads itrealvalue
          .u64(pi.startTime / TICKS_PER_CLK).chr(' ')
          .u64(pi.vsize).str(" 0 0 ")                                              // vsize rss rsslim
          .str("0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");          // startcode .. exit_code
        return (int)tb.len();

    case ProcFs::PID_STATUS:
        tb.str("Name:\t").str(pi.comm).chr('\n');
        tb.str("State:\t").chr(pi.state).str(" (").str(stateLong(pi.state)).str(")\n");
        tb.str("Tgid:\t").i64(pi.pid).chr('\n');
        tb.str("Pid:\t").i64(pi.pid).chr('\n');
        tb.str("PPid:\t").i64(pi.ppid).chr('\n');
        tb.str("Uid:\t0\t0\t0\t0\n");
        tb.str("Gid:\t0\t0\t0\t0\n");
        tb.str("VmSize:\t").u64(pi.vsize / 1024).str(" kB\n");
        tb.str("Threads:\t").u64(pi.threads).chr('\n');
        return (int)tb.len();

    case ProcFs::PID_COMM:
        tb.str(pi.comm).chr('\n');
        return (int)tb.len();

    default:
        return -1;
    }
}