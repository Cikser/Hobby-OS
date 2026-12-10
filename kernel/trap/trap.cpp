#include "trap.h"
#include "garbage.h"
#include "scheduler.h"
#include "../hw/riscv.h"
#include "../io/plic.h"
#include "../io/console/console.h"
#include "../io/disk/disk.h"
#include "../proc/pcb.h"
#include "../mm/vm/page_meta.h"
#include "../mm/mem.h"
#include "syscall/syscall.h"
#include "../proc/process/process.h"

extern "C" void _trap_kernel_entry();

time_t TrapHandler::s_ticks = 0;
CpuTicks TrapHandler::s_cpuTicks = { 0, 0, 0 };

void TrapHandler::accountTick(bool fromUser) {
    Process* proc = PCB::running() ? PCB::running()->owner() : nullptr;
    if (!proc) {
        s_cpuTicks.idle++;
        return;
    }
    proc->accountTick(fromUser);
    if (fromUser) s_cpuTicks.user++;
    else s_cpuTicks.system++;
}

void TrapHandler::init() {
    RiscV::w_stvec((uint64_t)&_trap_kernel_entry);

    PLIC::setPriority(PLIC::IRQ_VIRTIO_DISK, 1);
    PLIC::enableIrq(PLIC::IRQ_VIRTIO_DISK);
    PLIC::setPriority(PLIC::IRQ_UART, 1);
    PLIC::enableIrq(PLIC::IRQ_UART);
    PLIC::setThreshold(0);

    RiscV::ms_sie(RiscV::SIE_SEIE);
    RiscV::ms_sie(RiscV::SIE_STIE);
    RiscV::ms_sie(RiscV::SIE_SSIE);
}

// A fault taken in user mode must never take the kernel down: report it and
// deliver SIGSEGV/SIGBUS/SIGILL to the faulting process. A handler installed by the
// process runs via the normal signalDispatch() at the end of handleTrap(); if the
// signal is ignored/blocked (which would re-fault forever) the default action is forced.
void TrapHandler::userFault(TrapFrame* tf, uint64_t scause, uint64_t sepc, uint64_t stval) {
    int signum = SIGSEGV;
    switch (scause) {
        case ILLEGAL_INSTRUCTION: signum = SIGILL; break;
        case MISALIGNED_LOAD:
        case MISALIGNED_STORE:
        case MISALIGNED_INSTRUCTION: signum = SIGBUS; break;
        default: break;
    }

    PCB* running = PCB::running();
    Process* proc = running->owner();
    Console::kprintf("pid %d: fault scause=0x%lx sepc=0x%lx stval=0x%lx -> signal %d\n",
                     running->pid(), scause, sepc, stval, signum);

    SignalHandler* sh = proc ? proc->m_signalHandler : nullptr;
    SignalAction action = { SIG_DFL, 0, 0, 0 };
    if (sh) sh->getAction(signum, &action);

    bool blocked = running->m_sigMask & sigBit(signum);
    if (!sh || action.sa_handler == SIG_IGN || action.sa_handler == SIG_DFL || blocked) {
        if (proc) proc->exitViaSignal(signum);
        return;
    }
    sh->send(signum);
}

void TrapHandler::handleTrap(TrapFrame* trapFrame) {
    uint64_t stval = RiscV::r_stval();
    uint64_t scause = RiscV::r_scause();
    uint64_t sepc = RiscV::r_sepc();
    bool fromUser = !(RiscV::r_sstatus() & RiscV::SSTATUS_SPP);
    switch (scause) {
        case SYSCALL: {
            trapFrame->sepc += 4;
            SyscallHandler::handle(trapFrame);
            break;
        }
        case TIMER_INTERRUPT: {
            s_ticks++;
            accountTick(fromUser);
            RiscV::mc_sip(RiscV::SIP_SSIP);
            Scheduler::awake();
            PCBGarbage::clear();
            PCB::s_timeSliceCounter++;
            if (PCB::s_timeSliceCounter >= PCB::running()->m_timeSlice) {
                PCB::yield();
            }
            break;
        }
        case EXTERNAL_INTERRUPT: {
            uint32_t irq = PLIC::claim();
            switch (irq) {
                case PLIC::IRQ_VIRTIO_DISK: {
                    Disk::interruptHandler();
                    break;
                }
                case PLIC::IRQ_UART: {
                    Console::interruptHandler();
                    break;
                }
            }
            if (irq)
                PLIC::complete(irq);
            break;
        }
        case PF_STORE: {
            if (VM::handleCowFault(stval)) break;
            if (fromUser) {
                userFault(trapFrame, scause, sepc, stval);
                break;
            }
            Console::kprintf("store page fault: sepc=0x%lx stval=0x%lx\n", sepc, stval);
            goto kernel_panic;
        }
        case PF_LOAD:
        case PF_INSTRUCTION:
        case ILLEGAL_INSTRUCTION:
        case MISALIGNED_LOAD:
        case MISALIGNED_STORE:
        case MISALIGNED_INSTRUCTION: {
            if (fromUser) {
                userFault(trapFrame, scause, sepc, stval);
                break;
            }
            goto kernel_panic;
        }
        default: {
        kernel_panic:
            Console::kprintf("scause: 0x%lx\n", scause);
            Console::kprintf("sepc: 0x%lx\n", sepc);
            Console::kprintf("stval: 0x%lx\n", stval);
            Console::kprintf("pid: %d\n", PCB::running()->pid());
            Console::kprintf("mode: %s\n", PCB::running()->m_usermode ? "user" : "kernel");
            Console::panic("kernel trap");
        }
    }
    PCB* running = PCB::running();
    if (running && running->m_usermode) {
        SignalHandler::signalDispatch(trapFrame);
    }
}