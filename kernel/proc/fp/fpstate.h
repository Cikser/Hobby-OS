#ifndef RISC_V_FPSTATE_H
#define RISC_V_FPSTATE_H

#include "../types.h"

struct FpState {
    uint64_t f[32];
    uint64_t fcsr;
};

extern "C" void fp_save(FpState* state);
extern "C" void fp_load(const FpState* state);

#endif
