/* The HAL that OS_Hardware reaches: the routines of RISC OS 5's hardware abstraction layer that a module may look
 * up and call, as the IOMD HAL answers them on a machine with no device to interrupt it. Each routine is two
 * instructions in the kernel's page (a SWI of ours and MOV pc, lr), so ARM code calls it with BL or through a
 * pointer as it would the HAL's code, with the HAL's calling standard (a1-a4 in, a1 out).
 * Written for OSSys from RISC OS 5's HAL interface (Apache-2.0 sources read for the entries' meaning).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <time.h>

enum { HAL_IRQEnable = 1, HAL_IRQDisable, HAL_IRQClear, HAL_IRQSource, HAL_IRQStatus, HAL_FIQEnable, HAL_FIQDisable,
       HAL_FIQDisableAll, HAL_FIQClear, HAL_FIQSource, HAL_FIQStatus, HAL_Timers, HAL_TimerDevice, HAL_TimerGranularity,
       HAL_TimerMaxPeriod, HAL_TimerSetPeriod, HAL_TimerPeriod, HAL_TimerReadCountdown, HAL_CounterRate,
       HAL_CounterPeriod, HAL_CounterRead, HAL_CounterDelay, HAL_ENTRIES };

#define TIMERS 2
#define TIMER_HZ 2000000u
#define TIMER0_DEVICE 5            /* IOMD's timers' interrupts: devices 5 and 6 */
#define DEVICES 64

static uint32_t period[TIMERS] = { 20000, 0x10000 };   /* timer 0 ticks the centisecond, as the kernel sets it */
static uint64_t started[TIMERS];
static uint8_t enabled[DEVICES];

static uint64_t ticks_now(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * TIMER_HZ + (uint64_t)t.tv_nsec / (1000000000u / TIMER_HZ);
}

static uint32_t countdown(uint32_t t) {
  uint32_t p = period[t] ? period[t] : 0x10000;
  return p - 1 - (uint32_t)((ticks_now() - started[t]) % p);
}

void hal_init(void) {
  for (uint32_t n = 0; n < HAL_ENTRIES; n++) {
    mem_wr32(HAL_ADDR(n), 0xEF000000u | (HAL_SWI_BASE + n));
    mem_wr32(HAL_ADDR(n) + 4, 0xE1A0F00Eu);                   /* MOV pc, lr */
  }
  for (int t = 0; t < TIMERS; t++) started[t] = ticks_now();
}

/* A HAL routine, called by its SWI from its two instructions. */
void hal_call(uint32_t n) {
  uint32_t a1 = cpu.r[0], a2 = cpu.r[1];
  uint32_t r = 0;
  switch (n) {
    case HAL_IRQEnable: case HAL_IRQDisable: case HAL_FIQEnable: case HAL_FIQDisable:
      if (a1 < DEVICES) { r = enabled[a1]; enabled[a1] = n == HAL_IRQEnable || n == HAL_FIQEnable; }
      break;
    case HAL_FIQDisableAll: break;
    case HAL_IRQSource: case HAL_FIQSource: r = 0xFFFFFFFFu; break;    /* none is interrupting */
    case HAL_IRQClear: case HAL_FIQClear: case HAL_IRQStatus: case HAL_FIQStatus: r = 0; break;
    case HAL_Timers: r = TIMERS; break;
    case HAL_TimerDevice: r = a1 + TIMER0_DEVICE; break;
    case HAL_TimerGranularity: case HAL_CounterRate: r = TIMER_HZ; break;
    case HAL_TimerMaxPeriod: r = 0x10000; break;
    case HAL_TimerSetPeriod:
      if (a1 < TIMERS) { period[a1] = ((a2 - 1) & 0xFFFF) + 1; started[a1] = ticks_now(); }
      break;
    case HAL_TimerPeriod: r = a1 < TIMERS ? period[a1] : 0; break;
    case HAL_TimerReadCountdown: r = a1 < TIMERS ? countdown(a1) : 0; break;
    case HAL_CounterPeriod: r = period[0]; break;
    case HAL_CounterRead: r = countdown(0); break;
    case HAL_CounterDelay: {
      uint64_t until = ticks_now() + (uint64_t)a1 * (TIMER_HZ / 1000000u);
      while (ticks_now() < until) { }
      break;
    }
    default: break;
  }
  cpu.r[0] = r;
}

/* OS_Hardware: 0 calls a HAL routine (R9 its number, R0-R3 its arguments), 1 looks one up (R0 its address, R1 the
 * HAL's static base). Devices (2 to 5) are none. */
err_t swi_hardware(void) {
  uint32_t reason = cpu.r[8] & 0xFF, entry = cpu.r[9];
  if (reason > 5) return mkerr(0x1E6, "Unknown OS_Hardware reason code");
  if (reason <= 1) {
    if (entry == 0 || entry >= HAL_ENTRIES) return mkerr(0x1E6, "HAL entry %u not available", entry);
    if (reason == 1) { cpu.r[0] = HAL_ADDR(entry); cpu.r[1] = 0; return 0; }
    hal_call(entry);
    return 0;
  }
  if (reason == 4 || reason == 5) { cpu.r[1] = 0xFFFFFFFFu; return 0; }   /* enumerate: no devices */
  return 0;
}
