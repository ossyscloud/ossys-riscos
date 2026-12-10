/* The FPA floating-point instructions, done natively in place of the FPEmulator module.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_FPA_H
#define RISCOS_FPA_H
#include "arm.h"

/* Each returns 0 for an instruction it does not know (the caller raises undefined instruction). */
int fpa_transfer(Arm *s, uint32_t ins, uint32_t addr);   /* LDF, STF, LFM, SFM */
int fpa_operation(Arm *s, uint32_t ins, uint32_t addr);  /* the data operations and register transfers */

/* Memory access with faults, from arm.c. */
uint32_t arm_ld32(Arm *s, uint32_t a);
void arm_st32(Arm *s, uint32_t a, uint32_t v);

/* Exception kinds passed to kernel_exception beyond arm.c's: 4 is a floating-point exception, its cause the
 * FPSR's bit number (0 invalid operation, 1 division by zero, 2 overflow, 3 underflow, 4 inexact) in addr. */
#define FPSR_SYSID 0x01000000u

#endif
