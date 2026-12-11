#ifndef RISC_V_CLOCK_H
#define RISC_V_CLOCK_H

#include "../types.h"
#include "memlayout.h"

class Clock {
public:
    static constexpr uint64_t NS_PER_TICK = 100;

    static void init();
    static uint64_t monotonicNs();
    static uint64_t realtimeNs();
    static uint64_t bootRealtimeSec();

private:
    static uint64_t readRtcNs();

    static uint64_t s_realtimeOffsetNs;
};

#endif
