#ifndef RISC_V_TRAP_H
#define RISC_V_TRAP_H

#include "trapframe.h"

struct CpuTicks {
    uint64_t user;
    uint64_t system;
    uint64_t idle;
};

class TrapHandler {
public:
    static void init();
    static void trap();
    static void timerTrap();

    static time_t getTicks() { return s_ticks; };
    static CpuTicks cpuTicks() { return s_cpuTicks; }

private:
    static void handleTrap(TrapFrame* trapFrame);

    static time_t s_ticks;
    static CpuTicks s_cpuTicks;

    static void accountTick(bool fromUser);

    static void userFault(TrapFrame* tf, uint64_t scause, uint64_t sepc, uint64_t stval);

    static constexpr uint64_t MISALIGNED_INSTRUCTION = 0x0;
    static constexpr uint64_t ILLEGAL_INSTRUCTION = 0x2;
    static constexpr uint64_t MISALIGNED_LOAD = 0x4;
    static constexpr uint64_t MISALIGNED_STORE = 0x6;
    static constexpr uint64_t SYSCALL = 0x8;
    static constexpr uint64_t PF_INSTRUCTION = 0xC;
    static constexpr uint64_t PF_LOAD = 0xD;
    static constexpr uint64_t PF_STORE = 0xF;
    static constexpr uint64_t TIMER_INTERRUPT = 0x8000000000000001;
    static constexpr uint64_t EXTERNAL_INTERRUPT = 0x8000000000000009;
};

#endif