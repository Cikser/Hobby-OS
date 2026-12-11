#include "process.h"
#include "../scheduler.h"
#include "garbage.h"
#include "../../fs/path_utils.h"
#include "../../hw/riscv.h"
#include "../thread/thread.h"
#include "../../fs/vfs.h"
#include "../../io/console/console.h"
#include "../../mm/mem.h"
#include "../../mm/vm/vm.h"
#include "../elf/elf.h"
#include "../../io/terminal/tty_inode.h"
#include "../sync/futex.h"
#include "../../trap/trap.h"

KMemCache<Process>* Process::s_cache = nullptr;
Process* Process::s_init = nullptr;
Lock Process::s_allLock = Lock();
Process* Process::s_allHead = nullptr;

Process::Process(PMT* pmt, uint64_t entry, Process* parent, FdTable* fdTable) :
    PCB(entry, pmt),
    m_threads(nullptr),
    m_parent(parent),
    m_nextSibling(nullptr),
    m_firstChild(nullptr),
    m_exitCode(0),
    m_termSignal(0),
    m_selfSem(Semaphore(0)),
    m_spaceLock(Lock()),
    m_mmap(nullptr),
    m_fdTable(nullptr),
    m_pgid(0),
    m_sid(0),
    m_umask(022),
    m_allNext(nullptr)
{
    m_tgid = m_pid;
    m_startTime = TrapHandler::getTicks();
    if (parent) {
        MemoryAllocator::kfreePages(m_ustack, USER_STACK_SIZE / MemoryLayout::PAGE_SIZE);
        m_ustack = nullptr;
        copyExecInfo(parent);
        m_fdTable = fdTable ? fdTable : parent->m_fdTable->clone();
        m_cwdInode = parent->m_cwdInode;
        m_cwdPath  = kstrdup(parent->m_cwdPath, PATH_MAX);
        m_pgid = parent->m_pgid;
        m_sid = parent->m_sid;
        m_umask = parent->m_umask;
    }
    else {
        m_pmt->mapPage(
            USER_TRAMPOLINE_ADDR,
            MemoryLayout::v2p((uint64_t)signal_trampoline),
            PMT::PAGE_X | PMT::PAGE_R | PMT::PAGE_U | PMT::PAGE_V
        );
        uint64_t ustackPa = MemoryLayout::v2p((uint64_t)m_ustack);
        m_pmt->mapPages(
            USER_STACK_TOP - USER_STACK_SIZE,
            ustackPa,
            USER_STACK_SIZE / MemoryLayout::PAGE_SIZE,
            PMT::PAGE_USER
        );
        m_segTable = new SegmentTable();
        m_segTable->setStack(SegmentDesc::SEG_R | SegmentDesc::SEG_W,
            USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP);
        m_cwdInode = 2;
        m_cwdPath  = kstrdup("/", PATH_MAX);
        m_pgid = m_pid;
        m_sid  = m_pid;

        m_fdTable = new FdTable();
        TTYInode* terminal = TTYInode::instance();
        terminal->attach(m_sid, m_pgid);
        m_fdTable->alloc(new File(terminal, nullptr, File::O_RDWR));
        m_fdTable->alloc(new File(terminal, nullptr, File::O_RDWR));
        m_fdTable->alloc(new File(terminal, nullptr, File::O_RDWR));

        m_mmap = new Mmap(m_pmt, m_segTable);
        m_signalHandler = new SignalHandler();
        m_sigMask = 0;
    }

    registerProcess(this);
}

Process::~Process() {
    if (m_pmt) {
        VM::destroyPMT(m_pmt);
        m_pmt = nullptr;
    }
}

void Process::clear() {
    unregisterProcess(this);

    Thread* t = m_threads;
    while (t) {
        Thread* next = t->m_nextThread;
        t->exit(0);
        t = next;
    }
    if (m_fdTable) {
        m_fdTable->release();
        m_fdTable = nullptr;
    }
    delete m_mmap;
    delete m_segTable;
    if (m_cwdPath) {
        MemoryAllocator::kfree(m_cwdPath);
        m_cwdPath = nullptr;
    }
    freeExecInfo();
    if (m_signalHandler) {
        if (m_signalHandler->release()) delete m_signalHandler;
        m_signalHandler = nullptr;
    }
}

uint64_t Process::setupInitialStack(const char* path, const ElfLoadInfo& elfInfo, uint8_t* randomBytes16,
                                    char* argv[], char* envp[]) const {
    uint8_t* stackTop = m_ustack + USER_STACK_SIZE;
    uint8_t* p = stackTop;

    auto push8 = [&](uint64_t val) {
        p -= 8;
        *(uint64_t*)p = val;
    };

    auto getVirtAddr = [&](uint8_t* ptr) -> uint64_t {
        return USER_STACK_TOP - (stackTop - ptr);
    };

    int32_t argc = 0;
    if (argv) {
        while (argv[argc]) argc++;
    }

    int32_t envc = 0;
    if (envp) {
        while (envp[envc]) envc++;
    }

    uint64_t argv_addrs[argc > 0 ? argc : 1];
    uint64_t envp_addrs[envc > 0 ? envc : 1];

    if (argc == 0) {
        size_t len = strlen(path) + 1;
        p -= len;
        memcpy(p, path, len);
        argv_addrs[0] = getVirtAddr(p);
        argc = 1;
    }
    else {
        for (int32_t i = envc - 1; i >= 0; i--) {
            size_t len = strlen(envp[i]) + 1;
            p -= len;
            memcpy(p, envp[i], len);
            envp_addrs[i] = getVirtAddr(p);
        }

        for (int i = argc - 1; i >= 0; i--) {
            size_t len = strlen(argv[i]) + 1;
            p -= len;
            memcpy(p, argv[i], len);
            argv_addrs[i] = getVirtAddr(p);
        }
    }

    p = (uint8_t*)((uint64_t)p & ~0xFULL);

    p -= 16;
    memcpy(p, randomBytes16, 16);
    uint64_t at_random_addr = getVirtAddr(p);
    
    size_t wordsCount = (15 * 2) + (envc + 1) + (argc + 1) + 1;

    uint64_t targetSp = (uint64_t)p - (wordsCount * 8);
    if (targetSp % 16 != 0) {
        p -= 8;
    }

    push8(0); push8(0);
    push8(0); push8(23);
    push8(0); push8(14);
    push8(0); push8(13);
    push8(0); push8(12);
    push8(0); push8(11);
    push8(elfInfo.entry); push8(9);
    push8(elfInfo.interpBase); push8(7);
    push8(at_random_addr); push8(25);
    push8(0); push8(16);
    push8(4096); push8(6);
    push8(elfInfo.phnum); push8(5);
    push8(elfInfo.phent); push8(4);
    push8(elfInfo.phdr_va); push8(3);

    push8(0);
    for (int i = envc - 1; i >= 0; i--) {
        push8(envp_addrs[i]);
    }

    push8(0);
    for (int i = argc - 1; i >= 0; i--) {
        push8(argv_addrs[i]);
    }

    push8(argc);

    uint64_t sp_offset = stackTop - p;
    return USER_STACK_TOP - sp_offset;
}

Process* Process::findProcess(pid_t pid) {
    return findByPid(pid);
}

Process* Process::createInit(const char* path) {
    PMT* pmt = VM::createPMT();
    auto proc = new Process(pmt, -1, nullptr);

    ElfLoadInfo* info = ElfLoader::load(path, pmt, proc->m_segTable, proc->m_mmap);
    if (!info || !info->entry)
        Console::panic("Process::createInit(): failed to load ELF");

    uint8_t randomBytes[16] = {0};

    char* default_envp[] = {
        (char*)"PATH=/bin:/usr/bin",
        (char*)"TERM=xterm-256color",
        (char*)"HOME=/",
        (char*)"PWD=/",
        nullptr
    };

    char* default_argv[] = {
        (char*)path,
        nullptr
    };

    uint64_t initialSp = proc->setupInitialStack(path, *info, randomBytes, default_argv, default_envp);
    proc->setExecInfo(path, default_argv);

    proc->m_trapFrame->sepc = info->startPc;
    proc->m_trapFrame->sp = initialSp;
    proc->m_entry = info->startPc;
    uint64_t heapStart = info->end > HEAP_START ? info->end : HEAP_START;
    proc->m_segTable->setHeap(SegmentDesc::SEG_R | SegmentDesc::SEG_W, heapStart, heapStart);
    s_init = proc;
    MemoryAllocator::kfree(info);
    return proc;
}

Thread* Process::createThread(void (*entry)(void*), void* args) {
    auto t = new Thread(this, (uint64_t)entry, args);

    m_lock.acquire();
    t->m_nextThread = m_threads;
    m_threads = t;
    m_lock.release();

    return t;
}

Process* Process::fork() {
    m_spaceLock.acquire();

    PMT* pmt = VM::createPMT();
    if (!pmt) {
        m_spaceLock.release();
        return nullptr;
    }

    if (!VM::copyPMT(pmt, m_pmt, m_mmap)) {
        delete pmt;
        m_spaceLock.release();
        return nullptr;
    }

    FdTable* childFds = m_fdTable->clone();
    auto child = new Process(pmt, -1, this, childFds);
    child->m_signalHandler = m_signalHandler->clone();
    child->m_sigMask = m_sigMask;

    memcpy(child->m_trapFrame, m_trapFrame, sizeof(TrapFrame));
    PCB::running()->syncFp();
    child->m_fp = PCB::running()->m_fp;
    child->m_entry = m_trapFrame->sepc;
    child->m_trapFrame->a0 = 0;
    child->m_trapFrame->kstack = (uint64_t)child->m_kstack + KERNEL_STACK_SIZE;

    child->m_segTable = SegmentTable::copy(m_segTable);
    child->m_cwdInode = m_cwdInode;
    strcpy(child->m_cwdPath, m_cwdPath);
    delete child->m_mmap;
    child->m_mmap = m_mmap
        ? m_mmap->clone(child->m_pmt, child->m_segTable)
        : new Mmap(child->m_pmt, child->m_segTable);
    m_spaceLock.release();
    m_lock.acquire();
    child->m_nextSibling = m_firstChild;
    m_firstChild = child;
    m_lock.release();
    return child;
}

File* Process::getFile(int fd) const {
    return m_fdTable ? m_fdTable->get(fd) : nullptr;
}

int Process::exec(const char* elfPath, char* argv[], char* envp[]) {
    m_spaceLock.acquire();
    File* elf = VFS::open(elfPath, File::O_RDONLY);
    if (!elf) {
        m_spaceLock.release();
        return -1;
    }
    elf->close();
    delete elf;

    uint8_t* newUstack = (uint8_t*)MemoryAllocator::kallocUserPages(USER_STACK_SIZE / MemoryLayout::PAGE_SIZE);
    if (!newUstack) {
        m_spaceLock.release();
        return -1;
    }

    VM::clearUserPages(m_pmt);
    m_segTable->clear();
    if (m_mmap) m_mmap->clear();

    ElfLoadInfo* info = ElfLoader::load(elfPath, m_pmt, m_segTable, m_mmap);
    if (!info) {
        MemoryAllocator::kfreePages(newUstack, USER_STACK_SIZE / MemoryLayout::PAGE_SIZE);
        m_spaceLock.release();
        return -1;
    }

    if (m_signalHandler) m_signalHandler->resetForExec();
    setExecInfo(elfPath, argv);

    m_ustack = newUstack;
    uint64_t ustackPa = MemoryLayout::v2p((uint64_t)m_ustack);
    m_pmt->mapPages(
            USER_STACK_TOP - USER_STACK_SIZE,
            ustackPa,
            USER_STACK_SIZE / MemoryLayout::PAGE_SIZE,
            PMT::PAGE_USER
        );
    m_pmt->mapPage(
        USER_TRAMPOLINE_ADDR,
        MemoryLayout::v2p((uint64_t)signal_trampoline),
        PMT::PAGE_X | PMT::PAGE_R | PMT::PAGE_U | PMT::PAGE_V
    );

    uint8_t randomBytes[16] = {0};
    uint64_t initialSp = setupInitialStack(elfPath, *info, randomBytes, argv, envp);

    uint64_t oldKstack = m_trapFrame->kstack;
    memset(m_trapFrame, 0, sizeof(TrapFrame));
    m_trapFrame->kstack = oldKstack;
    m_trapFrame->sepc = info->startPc;
    m_trapFrame->sp = initialSp;
    PCB::running()->resetFp();

    m_entry = info->startPc;
    uint64_t heapStart = info->end > HEAP_START ? info->end : HEAP_START;
    MemoryAllocator::kfree(info);

    m_segTable->setHeap(SegmentDesc::SEG_R | SegmentDesc::SEG_W, heapStart, heapStart);
    m_segTable->setStack(SegmentDesc::SEG_R | SegmentDesc::SEG_W,
        USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP);

    RiscV::flushTLB();
    m_spaceLock.release();
    return 0;
}

uint64_t Process::brk(uint64_t newHeapEnd) const {
    m_spaceLock.acquire();

    uint64_t heapStart = m_segTable->heap()->start;
    uint64_t heapEnd = m_segTable->heap()->end;

    if (newHeapEnd == 0 || newHeapEnd < heapStart || newHeapEnd == heapEnd) {
        m_spaceLock.release();
        return heapEnd;
    }

    if (newHeapEnd > heapEnd &&
        newHeapEnd - heapEnd > MemoryAllocator::userFreePages() * MemoryLayout::PAGE_SIZE) {
        m_spaceLock.release();
        return -1;
    }

    if (newHeapEnd > heapEnd) {
        uint64_t alignedNew = MemoryLayout::pageRoundUp(newHeapEnd);
        uint64_t alignedOld = MemoryLayout::pageRoundUp(heapEnd);
        uint32_t pageNum = (alignedNew - alignedOld) / MemoryLayout::PAGE_SIZE;

        for (uint32_t i = 0; i < pageNum; i++) {
            auto page = (uint64_t)MemoryAllocator::kallocUserPage();
            bool ok = page != 0;
            if (ok) {
                memset((void*)page, 0, MemoryLayout::PAGE_SIZE);
                ok = m_pmt->mapPage(alignedOld + i * MemoryLayout::PAGE_SIZE,
                                    MemoryLayout::v2p(page), PMT::PAGE_USER);
                if (!ok) MemoryAllocator::kfreePage((void*)page);
            }
            if (!ok) {
                for (uint32_t j = 0; j < i; j++) {
                    uint64_t va = alignedOld + j * MemoryLayout::PAGE_SIZE;
                    uint64_t pa = m_pmt->unmapPage(va);
                    if (pa) MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
                }
                m_pmt->clean();
                RiscV::flushTLB();
                m_spaceLock.release();
                return -1;
            }
        }
        if (pageNum) heapEnd = alignedNew;
    }
    else {
        uint64_t alignedNew = MemoryLayout::pageRoundUp(newHeapEnd);
        uint64_t alignedOld = MemoryLayout::pageRoundUp(heapEnd);
        uint32_t pageNum = (alignedOld - alignedNew) / MemoryLayout::PAGE_SIZE;

        for (uint32_t i = 0; i < pageNum; i++) {
            uint64_t va = alignedOld - (i + 1) * MemoryLayout::PAGE_SIZE;
            uint64_t pagePa = m_pmt->translate(va);
            if (m_pmt->unmapPage(va)) {
                MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pagePa));
                heapEnd = va;
            }
            else {
                m_spaceLock.release();
                return -1;
            }
        }
        m_pmt->clean();
        RiscV::flushTLB();
    }
    m_segTable->heap()->end = heapEnd;

    m_spaceLock.release();
    return heapEnd;
}

bool Process::growStack(uint64_t addr) const {
    if (addr >= USER_STACK_TOP || addr < USER_STACK_TOP - USER_STACK_MAX) return false;
    if (!m_segTable || !m_pmt) return false;

    m_spaceLock.acquire();

    SegmentDesc* stack = m_segTable->stack();
    uint64_t target = MemoryLayout::pageRoundDown(addr);

    if (!stack) {
        m_spaceLock.release();
        return false;
    }

    if (addr >= stack->start) {
        bool mapped = addr < stack->end && m_pmt->translate(target) != 0;
        m_spaceLock.release();
        return mapped;
    }

    uint64_t va = stack->start;
    while (va > target) {
        va -= MemoryLayout::PAGE_SIZE;

        void* page = m_pmt->translate(va) ? nullptr : MemoryAllocator::kallocUserPage();
        bool ok = page != nullptr;
        if (ok) {
            memset(page, 0, MemoryLayout::PAGE_SIZE);
            ok = m_pmt->mapPage(va, MemoryLayout::v2p((uint64_t)page), PMT::PAGE_USER);
            if (!ok) MemoryAllocator::kfreePage(page);
        }

        if (!ok) {
            for (uint64_t undo = va + MemoryLayout::PAGE_SIZE; undo < stack->start;
                 undo += MemoryLayout::PAGE_SIZE) {
                uint64_t pa = m_pmt->unmapPage(undo);
                if (pa) MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
            }
            m_spaceLock.release();
            return false;
        }
    }

    stack->start = target;
    RiscV::flushTLB();

    m_spaceLock.release();
    return true;
}

uint64_t Process::openFile(const char* path, uint64_t flags, uint32_t mode) const {
    File* file = VFS::open(path, flags, mode & ~m_umask & 07777);
    if (!file) return -1;

    int fd = m_fdTable->alloc(file);
    if (fd < 0) {
        file->close();
        delete file;
        return -1;
    }
    return fd;
}

int Process::closeFile(int fd) const {
    return m_fdTable ? m_fdTable->close(fd) : -1;
}

void Process::exit(int exitCode) {
    m_exitCode = exitCode;
    m_lock.acquire();
    Process* child = m_firstChild;
    while (child) {
        Process* next = child->m_nextSibling;
        child->m_parent = s_init;

        if (s_init != this) {
            s_init->m_lock.acquire();
        }
        child->m_nextSibling = s_init->m_firstChild;
        s_init->m_firstChild = child;
        if (child->m_state == ProcState::ZOMBIE)
            s_init->m_selfSem.signal();
        if (s_init != this) {
            s_init->m_lock.release();
        }

        child = next;
    }
    m_firstChild = nullptr;
    if (m_tidAddress) {
        RiscV::ms_sstatus(RiscV::SSTATUS_SUM);
        *(int*)m_tidAddress = 0;
        RiscV::mc_sstatus(RiscV::SSTATUS_SUM);
    }
    while (m_waitSem.waiting()) {
        m_waitSem.signal();
    }

    m_state = ProcState::ZOMBIE;
    if (m_parent) {
        m_parent->m_selfSem.signal();
        m_parent->kill(SIGCHLD);
    }
    clear();
    PCBGarbage::put(this);
    m_lock.release();
    yield();
}

void Process::exitViaSignal(int signum) {
    m_termSignal = signum;
    exit(0);
}

pid_t Process::wait(pid_t pid, int* status, int options) {
    for (;;) {
        m_lock.acquire();
        bool haveChild = false;
        Process* zombie = nullptr;
        Process* zprev = nullptr;
        Process* prev = nullptr;
        for (Process* c = m_firstChild; c; prev = c, c = c->m_nextSibling) {
            if (pid != -1 && c->m_pid != pid) continue;
            haveChild = true;
            if (c->m_state == ProcState::ZOMBIE) {
                zombie = c;
                zprev = prev;
                break;
            }
        }

        if (!haveChild) {
            m_lock.release();
            return -10; // ECHILD
        }

        if (zombie) {
            if (zprev) zprev->m_nextSibling = zombie->m_nextSibling;
            else m_firstChild = zombie->m_nextSibling;
            zombie->m_nextSibling = nullptr;
            m_lock.release();

            pid_t retPid = zombie->m_pid;
            if (status) {
                if (zombie->m_termSignal != 0)
                    *status = zombie->m_termSignal & 0x7f;
                else
                    *status = (zombie->m_exitCode & 0xff) << 8;
            }
            zombie->m_reaped = true;
            return retPid;
        }
        m_lock.release();

        if (options & WNOHANG) return 0;
        if (m_signalHandler && m_signalHandler->hasPending(PCB::running()->m_sigMask))
            return -4; // EINTR

        m_selfSem.wait();
    }
}

uint64_t Process::mmap(uint64_t addr, uint64_t length,
                       uint32_t prot, uint32_t flags,
                       int fd, uint64_t offset) const {
    if (!m_mmap) return (uint64_t)-1;
    m_spaceLock.acquire();
    uint64_t ret = m_mmap->map(addr, length, prot, flags, fd, offset);
    m_spaceLock.release();
    return ret;
}

int Process::munmap(uint64_t addr, uint64_t length) const {
    if (!m_mmap) return -1;
    m_spaceLock.acquire();
    int ret = m_mmap->unmap(addr, length);
    m_pmt->clean();
    m_spaceLock.release();
    RiscV::flushTLB();
    return ret;
}

int Process::mprotect(uint64_t addr, uint64_t length, uint32_t prot) const {
    if (!m_mmap) return -1;
    m_spaceLock.acquire();
    int ret = m_mmap->protect(addr, length, prot);
    m_spaceLock.release();
    return ret;
}

uint64_t Process::mremap(uint64_t oldAddr, uint64_t oldLength, uint64_t newLength,
                         uint32_t flags, uint64_t newAddr) const {
    if (!m_mmap) return (uint64_t)-12;
    m_spaceLock.acquire();
    uint64_t ret = m_mmap->remap(oldAddr, oldLength, newLength, flags, newAddr);
    m_pmt->clean();
    m_spaceLock.release();
    RiscV::flushTLB();
    return ret;
}

char* Process::resolveRelative(const char* path) const {
    return path_normalize(m_cwdPath ? m_cwdPath : "/", path);
}

char* Process::cwd() const {
    return kstrdup(m_cwdPath ? m_cwdPath : "/", PATH_MAX);
}

Thread* Process::cloneThread(uint64_t entry, uint64_t userStack, uint64_t tls,
    int* parentTidPtr, int* childTidPtr, int* clearTidPtr) {
    auto* t = new Thread(this, entry, userStack, tls, childTidPtr, clearTidPtr);
    if (!t) return nullptr;

    if (parentTidPtr) {
        RiscV::ms_sstatus(RiscV::SSTATUS_SUM);
        *parentTidPtr = (int)t->pid();
        RiscV::mc_sstatus(RiscV::SSTATUS_SUM);
    }

    m_fdTable->acquire();

    m_lock.acquire();
    t->m_nextThread = m_threads;
    m_threads = t;
    m_lock.release();

    return t;
}

int Process::chdir(const char* path) {
    if (!path || path[0] == '\0') return -1;

    char* resolved = resolveRelative(path);
    if (!resolved) return -1;

    File* f = VFS::open(resolved, File::O_RDONLY);
    if (!f) {
        MemoryAllocator::kfree(resolved);
        return -1;
    }
    f->close();
    delete f;

    VfsInode* inode = VFS::resolvePath(resolved);
    if (!inode) {
        MemoryAllocator::kfree(resolved);
        return -1;
    }

    if (!inode->isDir()) {
        VFS::putInode(inode, inode->inodeNum());
        MemoryAllocator::kfree(resolved);
        return -1;
    }

    uint32_t newInodeNum = inode->inodeNum();
    VFS::putInode(inode, newInodeNum);

    m_cwdInode = newInodeNum;
    uint64_t rlen = strlen(resolved);
    if (rlen > 1 && resolved[rlen - 1] == '/')
        resolved[rlen - 1] = '\0';

    if (m_cwdPath) MemoryAllocator::kfree(m_cwdPath);
    m_cwdPath = resolved;

    return 0;
}

int Process::mkdir(const char* path, uint32_t mode) const {
    if (!path || path[0] == '\0') return -1;

    char* resolved = resolveRelative(path);
    if (!resolved) return -1;

    int ret = VFS::mkdir(resolved, mode & ~m_umask & 07777);
    MemoryAllocator::kfree(resolved);
    return ret;
}

int Process::fstat(int fd, InodeStat* st) const {
    File* f = getFile(fd);
    if (!f) return -1;
    return f->fstat(st);
}

void Process::exitGroup(int exitCode) {
    m_lock.acquire();
    Thread* t = m_threads;
    while (t) {
        Thread* next = t->m_nextThread;
        if (t->m_state != ProcState::ZOMBIE)
            t->exit(0);
        t = next;
    }
    m_lock.release();

    exit(exitCode);
}

int Process::kill(int signum) {
    if (signum < 0 || signum >= NSIG) return -1;
    if (!m_signalHandler) return -1;

    if (signum == 0) return 0;

    m_signalHandler->send(signum);

    if (signum == SIGCONT) {
        wakeStoppedThreads();
    }

    m_lock.acquire();
    if (m_state == ProcState::SLEEPING || m_state == ProcState::BLOCKED) {
        if (m_waitingOn) {
            m_waitingOn->forceRemove(this);
            m_waitingOn = nullptr;
        }
        if (m_waitingOnFutexKey) {
            Futex::forceRemove(m_waitingOnFutexKey, this);
            m_waitingOnFutexKey = 0;
        }
        if (m_state == ProcState::SLEEPING) {
            Scheduler::wakeUp(this);
        }
        setState(ProcState::READY);
        Scheduler::put(this);
    }
    Thread* t = m_threads;
    while (t) {
        if (m_state == ProcState::SLEEPING || m_state == ProcState::BLOCKED) {
            if (m_waitingOn) {
                m_waitingOn->forceRemove(this);
                m_waitingOn = nullptr;
            }
            if (m_waitingOnFutexKey) {
                Futex::forceRemove(m_waitingOnFutexKey, this);
                m_waitingOnFutexKey = 0;
            }
            if (m_state == ProcState::SLEEPING) {
                Scheduler::wakeUp(this);
            }
            setState(ProcState::READY);
            Scheduler::put(this);
        }
        t = t->m_nextThread;
    }
    m_lock.release();
    return 0;
}

int Process::sigaction(int signum, const SignalAction* act, SignalAction* oldact) const {
    if (!m_signalHandler) return -1;
    return m_signalHandler->setAction(signum, act, oldact);
}

int Process::sigprocmask(int how, const uint64_t* set, uint64_t* oldset) {
    PCB* self = PCB::running();
    if (oldset) *oldset = self->m_sigMask;
    if (!set)   return 0;

    constexpr int SIG_BLOCK = 0;
    constexpr int SIG_UNBLOCK = 1;
    constexpr int SIG_SETMASK = 2;

    uint64_t newMask = self->m_sigMask;
    switch (how) {
    case SIG_BLOCK: newMask |= *set; break;
    case SIG_UNBLOCK: newMask &= ~(*set); break;
    case SIG_SETMASK: newMask  = *set; break;
    default: return -22; // EINVAL
    }
    newMask &= ~(sigBit(SIGKILL) | sigBit(SIGSTOP));
    self->m_sigMask = newMask;
    return 0;
}

void Process::registerProcess(Process* p) {
    s_allLock.acquire();
    p->m_allNext = s_allHead;
    s_allHead = p;
    s_allLock.release();
}

void Process::unregisterProcess(Process* p) {
    s_allLock.acquire();
    Process* cur = s_allHead, *prev = nullptr;
    while (cur) {
        if (cur == p) {
            if (prev) prev->m_allNext = cur->m_allNext;
            else s_allHead = cur->m_allNext;
            break;
        }
        prev = cur;
        cur = cur->m_allNext;
    }
    s_allLock.release();
}

Process* Process::findByPid(pid_t pid) {
    s_allLock.acquire();
    Process* p = s_allHead;
    while (p) {
        if (p->m_pid == pid) {
            s_allLock.release();
            return p;
        }
        p = p->m_allNext;
    }
    s_allLock.release();
    return nullptr;
}

void Process::signalProcessGroup(pid_t pgid, int signum) {
    if (pgid <= 0) return;
    s_allLock.acquire();
    for (Process* p = s_allHead; p; p = p->m_allNext) {
        if (p->m_pgid == pgid) {
            p->kill(signum);
        }
    }
    s_allLock.release();
}

bool Process::orphanedPgrp(pid_t pgid) {
    bool orphaned = true;
    s_allLock.acquire();
    for (Process* p = s_allHead; p; p = p->m_allNext) {
        if (p->m_pgid != pgid) continue;
        Process* parent = p->m_parent;
        if (parent && parent->m_pgid != pgid && parent->m_sid == p->m_sid) {
            orphaned = false;
            break;
        }
    }
    s_allLock.release();
    return orphaned;
}

bool Process::pgrpInSession(pid_t pgid, pid_t sid) {
    bool found = false;
    s_allLock.acquire();
    for (Process* p = s_allHead; p; p = p->m_allNext) {
        if (p->m_pgid == pgid && p->m_sid == sid) {
            found = true;
            break;
        }
    }
    s_allLock.release();
    return found;
}

bool Process::hasPendingSignal() const {
    return m_signalHandler && m_signalHandler->hasPending(PCB::running()->m_sigMask);
}

bool Process::signalIgnored(int signum) const {
    if (PCB::running()->m_sigMask & sigBit(signum)) return true;

    if (!m_signalHandler) return false;

    SignalAction action;
    m_signalHandler->getAction(signum, &action);
    return action.sa_handler == SIG_IGN;
}

int Process::setpgid(pid_t targetPid, pid_t pgid) {
    Process* target = (targetPid == 0) ? this : findByPid(targetPid);
    if (!target) return -1;

    pid_t newPgid = (pgid == 0) ? target->m_pid : pgid;
    if ((int64_t)newPgid < 0) return -1;

    if (target->m_sid != m_sid) return -1;

    target->m_pgid = newPgid;
    return 0;
}

pid_t Process::getpgid(pid_t targetPid) const {
    if (targetPid == 0) return m_pgid;
    Process* target = findByPid(targetPid);
    if (!target) return (pid_t)-1;
    return target->m_pgid;
}

pid_t Process::setsid() {
    if (m_pgid == m_pid) return (pid_t)-1;
    m_sid = m_pid;
    m_pgid = m_pid;
    return m_pid;
}

void Process::notifyStopped(int signum) {
    if (m_parent) m_parent->kill(SIGCHLD);
}

void Process::wakeStoppedThreads() {
    m_lock.acquire();
    if (m_state == ProcState::STOPPED) {
        setState(ProcState::READY);
        Scheduler::put(this);
    }
    Thread* t = m_threads;
    while (t) {
        if (t->state() == ProcState::STOPPED) {
            t->setState(ProcState::READY);
            Scheduler::put(t);
        }
        t = t->m_nextThread;
    }
    m_lock.release();
}

uint32_t Process::setUmask(uint32_t mask) {
    uint32_t old = m_umask;
    m_umask = mask & 0777;
    return old;
}

static constexpr uint32_t CMDLINE_MAX = 4096;

void Process::setExecInfo(const char* path, char* argv[]) {
    char comm[sizeof(m_comm)] = {};
    const char* base = path;
    for (const char* p = path; *p; p++)
        if (*p == '/') base = p + 1;
    strncpy(comm, base, sizeof(comm) - 1);

    uint32_t len = 0;
    if (argv) {
        for (int i = 0; argv[i]; i++) {
            uint32_t n = strlen(argv[i]) + 1;
            if (len + n > CMDLINE_MAX) break;
            len += n;
        }
    }
    if (len == 0) len = strlen(path) + 1;

    char* cmdline = (char*)MemoryAllocator::kmalloc(len);
    if (cmdline) {
        if (argv && argv[0]) {
            uint32_t pos = 0;
            for (int i = 0; argv[i] && pos < len; i++) {
                uint32_t n = strlen(argv[i]) + 1;
                if (pos + n > len) break;
                memcpy(cmdline + pos, argv[i], n);
                pos += n;
            }
        }
        else {
            memcpy(cmdline, path, len);
        }
    }

    char* exe = resolveRelative(path);

    s_allLock.acquire();
    char* oldCmdline = m_cmdline;
    char* oldExe = m_exePath;
    memcpy(m_comm, comm, sizeof(m_comm));
    m_cmdline = cmdline;
    m_cmdlineLen = cmdline ? len : 0;
    m_exePath = exe;
    s_allLock.release();

    if (oldCmdline) MemoryAllocator::kfree(oldCmdline);
    if (oldExe) MemoryAllocator::kfree(oldExe);
}

void Process::copyExecInfo(const Process* parent) {
    memcpy(m_comm, parent->m_comm, sizeof(m_comm));
    m_cmdlineLen = 0;
    m_cmdline = nullptr;
    if (parent->m_cmdline) {
        m_cmdline = (char*)MemoryAllocator::kmalloc(parent->m_cmdlineLen);
        if (m_cmdline) {
            memcpy(m_cmdline, parent->m_cmdline, parent->m_cmdlineLen);
            m_cmdlineLen = parent->m_cmdlineLen;
        }
    }
    m_exePath = parent->m_exePath ? kstrdup(parent->m_exePath, PATH_MAX) : nullptr;
}

void Process::freeExecInfo() {
    if (m_cmdline) MemoryAllocator::kfree(m_cmdline);
    if (m_exePath) MemoryAllocator::kfree(m_exePath);
    m_cmdline = nullptr;
    m_cmdlineLen = 0;
    m_exePath = nullptr;
}

Process* Process::findLocked(pid_t pid) {
    for (Process* p = s_allHead; p; p = p->m_allNext)
        if (p->m_pid == pid) return p;
    return nullptr;
}

static char stateChar(ProcState s) {
    switch (s) {
    case ProcState::READY:
    case ProcState::RUNNING:  return 'R';
    case ProcState::BLOCKED:
    case ProcState::SLEEPING: return 'S';
    case ProcState::STOPPED:  return 'T';
    case ProcState::ZOMBIE:   return 'Z';
    }
    return '?';
}

bool Process::exists(pid_t pid) {
    s_allLock.acquire();
    bool found = findLocked(pid) != nullptr;
    s_allLock.release();
    return found;
}

bool Process::snapshot(pid_t pid, ProcInfo* out) {
    s_allLock.acquire();
    Process* p = findLocked(pid);
    if (!p) {
        s_allLock.release();
        return false;
    }

    out->pid = p->m_pid;
    out->ppid = p->ppid();
    out->pgid = p->m_pgid;
    out->sid = p->m_sid;
    out->state = stateChar(p->m_state);

    out->threads = 1;
    for (Thread* t = p->m_threads; t; t = t->m_nextThread)
        if (t->m_state != ProcState::ZOMBIE) out->threads++;

    out->utime = p->m_utime;
    out->stime = p->m_stime;
    out->startTime = p->m_startTime;
    out->vsize = (p->m_segTable ? p->m_segTable->totalSize() : 0) +
                 (p->m_mmap ? p->m_mmap->totalSize() : 0);
    memcpy(out->comm, p->m_comm, sizeof(out->comm));
    out->comm[sizeof(out->comm) - 1] = '\0';

    s_allLock.release();
    return true;
}

int Process::copyCmdline(pid_t pid, char* buf, uint64_t len) {
    s_allLock.acquire();
    Process* p = findLocked(pid);
    if (!p) {
        s_allLock.release();
        return -1;
    }
    uint64_t n = p->m_cmdlineLen < len ? p->m_cmdlineLen : len;
    if (n) memcpy(buf, p->m_cmdline, n);
    s_allLock.release();
    return (int)n;
}

int Process::copyExePath(pid_t pid, char* buf, uint64_t len) {
    s_allLock.acquire();
    Process* p = findLocked(pid);
    if (!p || !p->m_exePath) {
        s_allLock.release();
        return -1;
    }
    uint64_t n = strlen(p->m_exePath);
    if (n > len) n = len;
    memcpy(buf, p->m_exePath, n);
    s_allLock.release();
    return (int)n;
}

pid_t Process::pidAt(uint32_t index) {
    s_allLock.acquire();
    pid_t result = 0;
    for (Process* p = s_allHead; p; p = p->m_allNext) {
        uint32_t rank = 0;
        for (Process* q = s_allHead; q; q = q->m_allNext)
            if (q->m_pid < p->m_pid) rank++;
        if (rank == index) {
            result = p->m_pid;
            break;
        }
    }
    s_allLock.release();
    return result;
}

uint32_t Process::count(uint32_t* running) {
    s_allLock.acquire();
    uint32_t total = 0, run = 0;
    for (Process* p = s_allHead; p; p = p->m_allNext) {
        total++;
        if (p->m_state == ProcState::READY || p->m_state == ProcState::RUNNING) run++;
    }
    s_allLock.release();
    if (running) *running = run;
    return total;
}