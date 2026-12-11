#include "tty_inode.h"
#include "../console/console.h"
#include "../../mm/mem.h"
#include "../../mm/kalloc/kalloc.h"
#include "../../proc/process/process.h"
#include "../../proc/signal/signal.h"
#include "../../trap/trap.h"

static constexpr int LINUX_EPERM = 1;
static constexpr int LINUX_EINTR = 4;
static constexpr int LINUX_EIO = 5;
static constexpr int LINUX_EINVAL = 22;
static constexpr int LINUX_ENOTTY = 25;

static constexpr time_t VTIME_TICKS = 100;

static bool isControl(uint8_t c) {
    return c < 0x20 || c == 0x7f;
}

static bool isWordChar(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool interrupted() {
    Process* proc = PCB::runningProcess();
    return proc && proc->hasPendingSignal();
}

static void wake(Semaphore& sem) {
    if (sem.waiting() || !sem.value()) {
        sem.signal();
    }
}

TTYInode::TTYInode()
    : m_ring((uint16_t*)MemoryAllocator::kmalloc(BUFFER_SIZE * sizeof(uint16_t))),
      m_readSem(0), m_writeSem(0)
{
    memset(&m_termios, 0, sizeof(m_termios));
    m_termios.c_iflag = ICRNL | IXON;
    m_termios.c_oflag = OPOST | ONLCR;
    m_termios.c_cflag = B38400 | CS8 | CREAD | HUPCL;
    m_termios.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;

    m_termios.c_cc[VINTR] = 3;
    m_termios.c_cc[VQUIT] = 28;
    m_termios.c_cc[VERASE] = 127;
    m_termios.c_cc[VKILL] = 21;
    m_termios.c_cc[VEOF] = 4;
    m_termios.c_cc[VTIME] = 0;
    m_termios.c_cc[VMIN] = 1;
    m_termios.c_cc[VSTART] = 17;
    m_termios.c_cc[VSTOP] = 19;
    m_termios.c_cc[VSUSP] = 26;
    m_termios.c_cc[VREPRINT] = 18;
    m_termios.c_cc[VDISCARD] = 15;
    m_termios.c_cc[VWERASE] = 23;
    m_termios.c_cc[VLNEXT] = 22;

    m_termios.c_ispeed = 38400;
    m_termios.c_ospeed = 38400;

    m_winsize.ws_row = 24;
    m_winsize.ws_col = 80;
    m_winsize.ws_xpixel = 0;
    m_winsize.ws_ypixel = 0;
}

TTYInode::~TTYInode() {
    MemoryAllocator::kfree(m_ring);
}

void TTYInode::attach(pid_t sid, pid_t pgid) {
    m_lock.acquire();
    m_sid = sid;
    m_fgPgid = pgid;
    m_lock.release();
}

bool TTYInode::isControlling() const {
    Process* proc = PCB::runningProcess();
    return proc && m_sid != 0 && proc->sid() == m_sid;
}

bool TTYInode::isSpecial(uint8_t c, uint32_t index) const {
    uint8_t special = m_termios.c_cc[index];
    return special != 0 && special == c;
}

void TTYInode::signalForeground(int sig) {
    if (m_fgPgid > 0) {
        Process::signalProcessGroup(m_fgPgid, sig);
        wake(m_readSem);
        wake(m_writeSem);
    }
}

void TTYInode::flushInput() {
    m_tail = m_head;
    m_canonHead = m_head;
    m_literalNext = false;
}

void TTYInode::startOutput() {
    m_stopped = false;
    wake(m_writeSem);
}

void TTYInode::storeChar(uint8_t c, uint16_t mark) {
    if (m_head - m_tail >= BUFFER_SIZE) return;
    m_ring[m_head & BUFFER_MASK] = c | mark;
    m_head++;
}

void TTYInode::commitLine() {
    m_canonHead = m_head;
    wake(m_readSem);
}

void TTYInode::outputChar(uint8_t c) {
    uint32_t oflag = m_termios.c_oflag;

    if (oflag & OPOST) {
        if (c == '\n') {
            if (oflag & ONLCR) Console::kputc('\r');
            Console::kputc('\n');
            if (oflag & (ONLCR | ONLRET)) m_column = 0;
            return;
        }
        if (c == '\r') {
            if ((oflag & ONOCR) && m_column == 0) return;
            if (oflag & OCRNL) {
                Console::kputc('\n');
                if (oflag & ONLRET) m_column = 0;
                return;
            }
        }
    }

    Console::kputc((char)c);

    if (c == '\t') m_column = (m_column | 7) + 1;
    else if (c == '\b') { if (m_column > 0) m_column--; }
    else if (c == '\r') m_column = 0;
    else if (!isControl(c)) m_column++;
}

void TTYInode::echoChar(uint8_t c) {
    if ((m_termios.c_lflag & ECHOCTL) && isControl(c) && c != '\t') {
        outputChar('^');
        outputChar(c ^ 0100);
        return;
    }
    outputChar(c);
}

void TTYInode::echoErase(uint8_t c) {
    uint32_t lflag = m_termios.c_lflag;

    if (c == '\t') {
        uint32_t column = m_canonColumn;
        for (uint64_t i = m_canonHead; i != m_head; i++) {
            uint8_t ch = (uint8_t)m_ring[i & BUFFER_MASK];
            if (ch == '\t') column = (column | 7) + 1;
            else if (!isControl(ch)) column++;
            else if (lflag & ECHOCTL) column += 2;
        }
        while (m_column > column) {
            outputChar('\b');
        }
        return;
    }

    bool control = isControl(c);
    if (control && (lflag & ECHOCTL)) {
        outputChar('\b');
        outputChar(' ');
        outputChar('\b');
    }
    if (!control || (lflag & ECHOCTL)) {
        outputChar('\b');
        outputChar(' ');
        outputChar('\b');
    }
}

void TTYInode::eraseChar() {
    if (m_head == m_canonHead) return;

    uint8_t c = (uint8_t)m_ring[(m_head - 1) & BUFFER_MASK];
    m_head--;

    uint32_t lflag = m_termios.c_lflag;
    if (!(lflag & ECHO)) return;

    if (lflag & ECHOE) echoErase(c);
    else echoChar(m_termios.c_cc[VERASE]);
}

void TTYInode::eraseWord() {
    bool seenWord = false;

    while (m_head != m_canonHead) {
        uint8_t c = (uint8_t)m_ring[(m_head - 1) & BUFFER_MASK];
        if (isWordChar(c)) seenWord = true;
        else if (seenWord) break;

        m_head--;
        if (m_termios.c_lflag & ECHO) echoErase(c);
    }
}

void TTYInode::killLine() {
    if (m_head == m_canonHead) return;

    uint32_t lflag = m_termios.c_lflag;

    if (!(lflag & ECHO)) {
        m_head = m_canonHead;
        return;
    }

    if (!(lflag & ECHOK) || !(lflag & ECHOKE) || !(lflag & ECHOE)) {
        m_head = m_canonHead;
        echoChar(m_termios.c_cc[VKILL]);
        if (lflag & ECHOK) outputChar('\n');
        return;
    }

    while (m_head != m_canonHead) {
        uint8_t c = (uint8_t)m_ring[(m_head - 1) & BUFFER_MASK];
        m_head--;
        echoErase(c);
    }
}

void TTYInode::reprintLine() {
    if (!(m_termios.c_lflag & ECHO)) return;

    echoChar(m_termios.c_cc[VREPRINT]);
    outputChar('\n');
    m_canonColumn = m_column;

    for (uint64_t i = m_canonHead; i != m_head; i++) {
        echoChar((uint8_t)m_ring[i & BUFFER_MASK]);
    }
}

void TTYInode::processInput(uint8_t c) {
    uint32_t iflag = m_termios.c_iflag;
    uint32_t lflag = m_termios.c_lflag;

    if (iflag & ISTRIP) c &= 0x7f;

    bool literal = m_literalNext;
    m_literalNext = false;

    if (!literal) {
        if (iflag & IXON) {
            if (isSpecial(c, VSTART)) {
                startOutput();
                return;
            }
            if (isSpecial(c, VSTOP)) {
                m_stopped = true;
                return;
            }
        }

        if (lflag & ISIG) {
            int sig = 0;
            if (isSpecial(c, VINTR)) sig = SIGINT;
            else if (isSpecial(c, VQUIT)) sig = SIGQUIT;
            else if (isSpecial(c, VSUSP)) sig = SIGTSTP;

            if (sig) {
                if (lflag & ECHO) echoChar(c);
                if (!(lflag & NOFLSH)) flushInput();
                signalForeground(sig);
                return;
            }
        }

        if (c == '\r') {
            if (iflag & IGNCR) return;
            if (iflag & ICRNL) c = '\n';
        }
        else if (c == '\n' && (iflag & INLCR)) {
            c = '\r';
        }

        if (lflag & ICANON) {
            if (isSpecial(c, VERASE)) {
                eraseChar();
                return;
            }
            if (isSpecial(c, VKILL)) {
                killLine();
                return;
            }

            if (lflag & IEXTEN) {
                if (isSpecial(c, VWERASE)) {
                    eraseWord();
                    return;
                }
                if (isSpecial(c, VREPRINT)) {
                    reprintLine();
                    return;
                }
                if (isSpecial(c, VLNEXT)) {
                    m_literalNext = true;
                    if ((lflag & ECHO) && (lflag & ECHOCTL)) {
                        outputChar('^');
                        outputChar('\b');
                    }
                    return;
                }
            }

            if (c == '\n') {
                if (lflag & (ECHO | ECHONL)) outputChar('\n');
                storeChar(c, MARK_EOL);
                commitLine();
                return;
            }

            if (isSpecial(c, VEOF)) {
                storeChar(c, MARK_EOF);
                commitLine();
                return;
            }

            if (isSpecial(c, VEOL) || ((lflag & IEXTEN) && isSpecial(c, VEOL2))) {
                if (lflag & ECHO) {
                    if (m_head == m_canonHead) m_canonColumn = m_column;
                    echoChar(c);
                }
                storeChar(c, MARK_EOL);
                commitLine();
                return;
            }
        }
    }

    if (m_head - m_tail >= BUFFER_SIZE - 1) return;

    if (lflag & ECHO) {
        if (m_head == m_canonHead) m_canonColumn = m_column;
        if (c == '\n' && !literal) outputChar('\n');
        else echoChar(c);
    }

    storeChar(c, 0);
    if (!(lflag & ICANON)) commitLine();
}

void TTYInode::receive(char c) {
    m_lock.acquire();
    processInput((uint8_t)c);
    m_lock.release();
}

int TTYInode::checkJobControl(int sig) {
    Process* proc = PCB::runningProcess();
    if (!proc || !isControlling() || proc->pgid() == m_fgPgid) return 0;

    if (proc->signalIgnored(sig)) {
        return sig == SIGTTIN ? -LINUX_EIO : 0;
    }

    if (Process::orphanedPgrp(proc->pgid())) return -LINUX_EIO;

    Process::signalProcessGroup(proc->pgid(), sig);
    return -LINUX_EINTR;
}

int TTYInode::readCanonical(char* dst, uint64_t len) {
    while (true) {
        uint64_t n = 0;
        bool done = false;

        m_lock.acquire();
        while (m_tail != m_canonHead && n < len) {
            uint16_t slot = m_ring[m_tail & BUFFER_MASK];
            m_tail++;

            if (slot & MARK_EOF) {
                done = true;
                break;
            }

            dst[n++] = (char)(slot & 0xff);
            if (slot & MARK_EOL) {
                done = true;
                break;
            }
        }
        m_lock.release();

        if (n > 0 || done) return (int)n;
        if (interrupted()) return -LINUX_EINTR;

        m_readSem.wait();
    }
}

int TTYInode::readRaw(char* dst, uint64_t len) {
    uint64_t n = 0;
    time_t last = TrapHandler::getTicks();

    while (true) {
        m_lock.acquire();
        uint8_t vmin = m_termios.c_cc[VMIN];
        uint8_t vtime = m_termios.c_cc[VTIME];

        if (m_tail != m_head && n < len) last = TrapHandler::getTicks();
        while (m_tail != m_head && n < len) {
            dst[n++] = (char)(m_ring[m_tail & BUFFER_MASK] & 0xff);
            m_tail++;
        }
        m_lock.release();

        if (n == len) return (int)n;

        if (vmin == 0) {
            if (n > 0 || vtime == 0) return (int)n;
        }
        else if (n >= vmin) {
            return (int)n;
        }

        if (interrupted()) return n > 0 ? (int)n : -LINUX_EINTR;

        if (vtime > 0 && (vmin == 0 || n > 0)) {
            if (TrapHandler::getTicks() - last >= vtime * VTIME_TICKS) return (int)n;
            PCB::sleep(1);
        }
        else {
            m_readSem.wait();
        }
    }
}

int TTYInode::read(uint64_t offset, void* buf, uint64_t len) {
    if (len == 0) return 0;

    int err = checkJobControl(SIGTTIN);
    if (err) return err;

    m_lock.acquire();
    bool canonical = (m_termios.c_lflag & ICANON) != 0;
    m_lock.release();

    if (canonical) return readCanonical((char*)buf, len);
    return readRaw((char*)buf, len);
}

int TTYInode::write(uint64_t offset, const void* buf, uint64_t len) {
    if (len == 0) return 0;

    m_lock.acquire();
    bool tostop = (m_termios.c_lflag & TOSTOP) != 0;
    m_lock.release();

    if (tostop) {
        int err = checkJobControl(SIGTTOU);
        if (err) return err;
    }

    const uint8_t* src = (const uint8_t*)buf;
    for (uint64_t i = 0; i < len; i++) {
        uint8_t c = src[i];

        while (true) {
            m_lock.acquire();
            if (!m_stopped) {
                outputChar(c);
                m_lock.release();
                break;
            }
            m_lock.release();

            if (interrupted()) return i > 0 ? (int)i : -LINUX_EINTR;
            m_writeSem.wait();
        }
    }
    return (int)len;
}

bool TTYInode::canRead() {
    m_lock.acquire();
    bool ready;
    if (m_termios.c_lflag & ICANON) {
        ready = m_canonHead != m_tail;
    }
    else {
        uint8_t vmin = m_termios.c_cc[VMIN];
        uint8_t vtime = m_termios.c_cc[VTIME];
        uint64_t need = (vtime == 0 && vmin > 0) ? vmin : 1;
        ready = m_head - m_tail >= need;
    }
    m_lock.release();
    return ready;
}

bool TTYInode::canWrite() {
    return !m_stopped;
}

int TTYInode::stat(InodeStat* out) {
    if (!out) return -1;

    memset(out, 0, sizeof(InodeStat));

    constexpr uint32_t S_IFCHR = 0020000;
    out->st_mode = S_IFCHR | 0666;
    out->st_nlink = 1;
    out->st_rdev = (4 << 8) | 0;
    out->st_blksize = 4096;

    return 0;
}

int TTYInode::setTermios(const ktermios* next, bool flush) {
    m_lock.acquire();
    uint32_t changed = m_termios.c_lflag ^ next->c_lflag;
    m_termios = *next;

    if (flush) {
        flushInput();
    }
    else if (changed & ICANON) {
        m_canonHead = m_head;
        if (m_head != m_tail) wake(m_readSem);
    }

    if (!(m_termios.c_iflag & IXON) && m_stopped) startOutput();
    m_lock.release();
    return 0;
}

int TTYInode::ioctl(uint64_t req, void* argp) {
    Process* proc = PCB::runningProcess();

    switch (req) {
    case TCGETS:
        m_lock.acquire();
        *(ktermios*)argp = m_termios;
        m_lock.release();
        return 0;

    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        int err = checkJobControl(SIGTTOU);
        if (err) return err;
        return setTermios((ktermios*)argp, req == TCSETSF);
    }

    case TCSBRK:
        return 0;

    case TCXONC: {
        int how = *(int*)argp;
        if (how < (int)TCOOFF || how > (int)TCION) return -LINUX_EINVAL;

        m_lock.acquire();
        if (how == (int)TCOOFF) m_stopped = true;
        else if (how == (int)TCOON) startOutput();
        m_lock.release();
        return 0;
    }

    case TCFLSH: {
        int how = *(int*)argp;
        if (how != (int)TCIFLUSH && how != (int)TCOFLUSH && how != (int)TCIOFLUSH) return -LINUX_EINVAL;
        if (how != (int)TCOFLUSH) {
            m_lock.acquire();
            flushInput();
            m_lock.release();
        }
        return 0;
    }

    case TIOCSCTTY:
        if (!proc || proc->sid() != proc->pid()) return -LINUX_EPERM;
        if (m_sid == proc->sid()) return 0;
        if (m_sid != 0 && *(int*)argp != 1) return -LINUX_EPERM;
        attach(proc->sid(), proc->pgid());
        return 0;

    case TIOCNOTTY: {
        if (!isControlling()) return -LINUX_ENOTTY;
        if (proc->sid() != proc->pid()) return 0;

        m_lock.acquire();
        pid_t fg = m_fgPgid;
        m_sid = 0;
        m_fgPgid = 0;
        m_lock.release();

        Process::signalProcessGroup(fg, SIGHUP);
        Process::signalProcessGroup(fg, SIGCONT);
        return 0;
    }

    case TIOCGPGRP:
        if (!isControlling()) return -LINUX_ENOTTY;
        *(int*)argp = (int)m_fgPgid;
        return 0;

    case TIOCSPGRP: {
        if (!isControlling()) return -LINUX_ENOTTY;

        int pgrp = *(int*)argp;
        if (pgrp <= 0) return -LINUX_EINVAL;

        int err = checkJobControl(SIGTTOU);
        if (err) return err;

        if (!Process::pgrpInSession((pid_t)pgrp, proc->sid())) return -LINUX_EPERM;

        m_lock.acquire();
        m_fgPgid = (pid_t)pgrp;
        m_lock.release();
        return 0;
    }

    case TIOCGSID:
        if (!isControlling()) return -LINUX_ENOTTY;
        *(int*)argp = (int)m_sid;
        return 0;

    case TIOCGWINSZ:
        m_lock.acquire();
        *(kwinsize*)argp = m_winsize;
        m_lock.release();
        return 0;

    case TIOCSWINSZ: {
        const kwinsize* ws = (const kwinsize*)argp;

        m_lock.acquire();
        bool changed = memcmp(&m_winsize, ws, sizeof(kwinsize)) != 0;
        m_winsize = *ws;
        m_lock.release();

        if (changed) signalForeground(SIGWINCH);
        return 0;
    }

    case FIONREAD: {
        int count = 0;

        m_lock.acquire();
        if (m_termios.c_lflag & ICANON) {
            for (uint64_t i = m_tail; i != m_canonHead; i++) {
                if (!(m_ring[i & BUFFER_MASK] & MARK_EOF)) count++;
            }
        }
        else {
            count = (int)(m_head - m_tail);
        }
        m_lock.release();

        *(int*)argp = count;
        return 0;
    }

    case TIOCOUTQ:
        *(int*)argp = 0;
        return 0;

    case TIOCSTI:
        if (!isControlling()) return -LINUX_EPERM;
        receive(*(char*)argp);
        return 0;

    default:
        return -LINUX_ENOTTY;
    }
}
