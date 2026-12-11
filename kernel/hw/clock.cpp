#include "clock.h"

uint64_t Clock::s_realtimeOffsetNs = 0;

uint64_t Clock::readRtcNs() {
    auto* rtc = (volatile uint32_t*)MemoryLayout::RTC_BASE;
    uint64_t low = rtc[0];
    uint64_t high = rtc[1];
    return (high << 32) | low;
}

void Clock::init() {
    uint64_t rtc = readRtcNs();
    s_realtimeOffsetNs = rtc ? rtc - monotonicNs() : 0;
}

uint64_t Clock::monotonicNs() {
    return *(volatile uint64_t*)MemoryLayout::CLINT_MTIME * NS_PER_TICK;
}

uint64_t Clock::realtimeNs() {
    return monotonicNs() + s_realtimeOffsetNs;
}

uint64_t Clock::bootRealtimeSec() {
    return s_realtimeOffsetNs / 1000000000ULL;
}
