/* The sound system's level 0, in place of RISC OS's SoundDMA: its SWIs and *commands, keeping the settings the
 * channel modules above it (SoundChannels, SoundScheduler, the voice modules) give and read. RISC OS 5's SoundDMA
 * drives a sound controller of the HAL's, which this machine has not; so this one is a machine whose sound goes
 * nowhere: everything is accepted and remembered, and nothing is played (the level 1 handler is never called to fill
 * a buffer). Programs that make sounds run silently, as they would with the speaker off.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* RISC OS's defaults: one channel, 208 bytes a buffer, 48 microseconds a sample. */
static uint32_t channels = 1, buflen = 208, period = 48, level1, level2;
static uint32_t enabled = 2, speaker = 2, linear_fn, linear_r0;
static int32_t stereo[8];
/* The rates Sound_SampleRate offers, in 1/1024 Hz; the current one by its index from 1. */
static const uint32_t rates[] = { 11025u * 1024, 22050u * 1024, 44100u * 1024, 48000u * 1024 };
static uint32_t rate_index = 3;

static uint32_t onoff(uint32_t *state, uint32_t r0) {
  uint32_t old = *state;
  if (r0 == 1 || r0 == 2) *state = r0;
  return old;
}

err_t swi_sound0(uint32_t num) {
  uint32_t *r = cpu.r;
  switch (num - 0x40140u) {
    case 0: {                                                     /* Sound_Configure */
      uint32_t old[5] = { channels, buflen, period, level1, level2 };
      if (r[0]) { uint32_t c = r[0] > 8 ? 8 : r[0]; channels = c > 4 ? 8 : c > 2 ? 4 : c; }
      if (r[1]) buflen = r[1];
      if (r[2]) period = r[2];
      if (r[3]) level1 = r[3];
      if (r[4]) level2 = r[4];
      memcpy(r, old, sizeof old);
      return 0;
    }
    case 1: r[0] = onoff(&enabled, r[0]); return 0;              /* Sound_Enable */
    case 2: {                                                     /* Sound_Stereo */
      uint32_t ch = r[0] - 1;
      if (ch >= 8) return mkerr(0x1E6, "Bad channel number");
      int32_t old = stereo[ch];
      if ((int32_t)r[1] != -128) stereo[ch] = (int32_t)r[1] < -127 ? -127 : (int32_t)r[1] > 127 ? 127 : (int32_t)r[1];
      r[1] = (uint32_t)old;
      return 0;
    }
    case 3: r[0] = onoff(&speaker, r[0]); return 0;              /* Sound_Speaker */
    case 4:                                                       /* Sound_Mode */
      if (r[0] == 0) { r[0] = 1; r[1] = 0; return 0; }           /* 16-bit sound, nothing else to say */
      return 0;
    case 5: {                                                     /* Sound_LinearHandler */
      uint32_t f = linear_fn, p = linear_r0;
      if (r[0] == 1) { linear_fn = r[1]; linear_r0 = r[2]; }
      r[1] = f; r[2] = p;
      return 0;
    }
    case 6: {                                                     /* Sound_SampleRate */
      uint32_t n = sizeof rates / sizeof *rates;
      switch (r[0]) {
        case 0: r[1] = n; return 0;
        case 1: r[1] = rate_index; r[2] = rates[rate_index - 1]; return 0;
        case 2: if (r[1] < 1 || r[1] > n) break; r[2] = rates[r[1] - 1]; return 0;
        case 3: {
          if (r[1] < 1 || r[1] > n) break;
          uint32_t old = rate_index; rate_index = r[1];
          r[1] = old; r[2] = rates[old - 1];
          return 0;
        }
      }
      return mkerr(0x1E6, "Bad sample rate index");
    }
    default: return mkerr(0x1E6, "SWI &%X not known", num);
  }
}

/* *Audio, *Speaker and *Stereo, as SoundDMA has them. */
static int word_on(const char *t, int *on) {
  while (*t == ' ') t++;
  if (!strncasecmp(t, "on", 2) && (t[2] <= ' ')) { *on = 1; return 1; }
  if (!strncasecmp(t, "off", 3) && (t[3] <= ' ')) { *on = 0; return 1; }
  return 0;
}
err_t sound_command(const char *name, const char *tail) {
  int on;
  if (!strcasecmp(name, "Audio") || !strcasecmp(name, "Speaker")) {
    if (!word_on(tail, &on)) return mkerr(0xDC, "Syntax: *%s ON|OFF", name);
    onoff(!strcasecmp(name, "Audio") ? &enabled : &speaker, on ? 2 : 1);
    return 0;
  }
  char *end; long ch = strtol(tail, &end, 10), pos = strtol(end, &end, 10);
  if (ch < 1 || ch > 8 || pos < -127 || pos > 127) return mkerr(0xDC, "Syntax: *Stereo <channel> <position>");
  stereo[ch - 1] = (int32_t)pos;
  return 0;
}
