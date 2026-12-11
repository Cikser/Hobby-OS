#include "pcb.h"
#include "scheduler.h"
#include "../hw/riscv.h"
#include "../io/console/console.h"
#include "../mm/mem.h"

pid_t PCB::s_pid = 0;
PCB* PCB::s_running = nullptr;
time_t PCB::s_timeSliceCounter = 0;
Lock PCB::s_pidLock = Lock();

PCB::PCB(uint64_t entry, PMT* pmt, bool usermode) :
    m_state(ProcState::READY),
    m_pmt(pmt),
    m_next(nullptr),
    m_nextSleep(nullptr),
    m_semNext(nullptr),
    m_futexNext(nullptr),
    m_waitingOn(nullptr),
    m_waitingOnFutexKey(0),
    m_relativeSleepTime(0),
    m_timeSlice(DEFAULT_TIME_SLICE),
    m_usermode(usermode),
    m_entry(entry),
    m_args(nullptr),
    m_waitSem(Semaphore(0)),
    m_tidAddress(0),
    m_sigMask(0),
    m_restoreSigMask(0),
    m_hasRestoreSigMask(false),
    m_signalHandler(nullptr),
    m_lock(Lock())
{
    m_kstack = nullptr;
    memset(&m_fp, 0, sizeof(m_fp));
    s_pidLock.acquire();
    m_pid = s_pid++;
    s_pidLock.release();
    if (entry) {
        m_kstack = (uint8_t*)MemoryAllocator::kallocPages(KERNEL_STACK_SIZE / MemoryLayout::PAGE_SIZE);
        m_trapFrame = (TrapFrame*)(m_kstack + KERNEL_STACK_SIZE - sizeof(TrapFrame));
        m_ustack = usermode ? (uint8_t*)MemoryAllocator::kallocPages(USER_STACK_SIZE / MemoryLayout::PAGE_SIZE) : nullptr;
        memset(&m_context, 0, sizeof(m_context));
        m_context.ra = (uint64_t)pcbEntry;
        m_context.sp = (uint64_t)m_trapFrame;
        Scheduler::put(this);
    }
    else {
        s_running = this;
        memset(&m_context, 0, sizeof(m_context));
        m_state = ProcState::RUNNING;
    }
}

PCB::~PCB() {
    if (m_kstack) {
        MemoryAllocator::kfreePages(m_kstack, KERNEL_STACK_SIZE / MemoryLayout::PAGE_SIZE);
        m_kstack = nullptr;
    }
}

extern "C" void _trap_restore_user();
extern "C" void _trap_user_entry();
extern "C" void _trap_kernel_entry();

void PCB::pcbEntry() {
    RiscV::mc_sstatus(RiscV::SSTATUS_SIE);
    PCB* current = s_running;

    if (current->m_usermode) {
        current->m_trapFrame->kstack = (uint64_t)current->m_kstack + KERNEL_STACK_SIZE;
        RiscV::w_sscratch(current->m_trapFrame->kstack);
        RiscV::w_stvec((uint64_t)&_trap_user_entry);
        RiscV::ms_sstatus(RiscV::SSTATUS_SPIE);
        RiscV::mc_sstatus(RiscV::SSTATUS_SPP);
        uint64_t sstatus = RiscV::r_sstatus();
        if (!(sstatus & RiscV::SSTATUS_SPIE)) {
            Console::panic("PCB::pcbEntry(): SPIE must be set before user return");
        }
        if (sstatus & RiscV::SSTATUS_SPP) {
            Console::panic("PCB::pcbEntry(): SPP must be clear for user return");
        }
        if (current->m_entry != current->m_trapFrame->sepc) {
            current->m_trapFrame->sp = USER_STACK_TOP;
            current->m_trapFrame->sepc = current->m_entry;
        }
        __asm__ volatile(
            "mv sp, %0\n"
            "j  _trap_restore_user\n"
            :: "r"(current->m_trapFrame)
            : "memory"
        );
    } else {
        RiscV::ms_sstatus(RiscV::SSTATUS_SIE);
        if (!(RiscV::r_sstatus() & RiscV::SSTATUS_SIE)) {
            Console::panic("PCB::pcbEntry(): interrupts must be enabled in kernel threads");
        }
        ((void(*)(void*))current->m_entry)(current->m_args);
        current->exit();
    }
}

void PCB::dispatch() {
    if (Scheduler::empty() && s_running->m_state == ProcState::RUNNING) return;
    RiscV::mc_sstatus(RiscV::SSTATUS_SIE);
    s_timeSliceCounter = 0;
    PCB* current = s_running;
    if (current->m_state == ProcState::RUNNING) {
        current->m_state = ProcState::READY;
        Scheduler::put(current);
    }
    PCB* next = Scheduler::get();
    while (next && next->m_state != ProcState::READY)
        next = Scheduler::get();
    if (!next) {
        Console::panic("PCB::dispatch(): No ready processes");
        return;
    }

    s_running = next;
    next->m_state = ProcState::RUNNING;
    if (next->m_pmt)
        next->m_pmt->activate();
    if (next->m_usermode) {
        RiscV::w_sscratch((uint64_t)next->m_kstack + KERNEL_STACK_SIZE);
        next->m_trapFrame->kstack = (uint64_t)next->m_kstack + KERNEL_STACK_SIZE;
    }

    if (next != current)
        switchFp(current, next);
    switchContext(&current->m_context, &next->m_context);
}

void PCB::switchFp(PCB* from, PCB* to) {
    if (from->m_usermode && RiscV::fpDirty()) {
        fp_save(&from->m_fp);
        RiscV::fpMarkClean();
    }
    if (to->m_usermode) {
        fp_load(&to->m_fp);
        RiscV::fpMarkClean();
    }
}

void PCB::syncFp() {
    if (!RiscV::fpDirty()) return;
    fp_save(&m_fp);
    RiscV::fpMarkClean();
}

void PCB::loadFp() {
    fp_load(&m_fp);
    RiscV::fpMarkClean();
}

void PCB::resetFp() {
    memset(&m_fp, 0, sizeof(m_fp));
    loadFp();
}

void PCB::sleep(time_t sleepTime) {
    s_running->setState(ProcState::SLEEPING);
    Scheduler::putSleep(s_running, sleepTime);
    yield();
}

void PCB::yield() {
    uint64_t sstatus = RiscV::r_sstatus();
    uint64_t sepc = RiscV::r_sepc();
    dispatch();
    RiscV::w_sepc(sepc);
    RiscV::w_sstatus(sstatus);
}
