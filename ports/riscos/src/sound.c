/* The sound system's level 0, in place of RISC OS's SoundDMA (which drives a sound controller of the HAL's, which
 * this machine has not): its SWIs and *commands, and the "interrupt" that asks the levels above it for sound.
 *
 * What SoundDMA's interrupt did is done here at safe points of the emulated program: for each buffer, the level 2
 * scheduler (SoundScheduler) is called, the level 1 channel handler (SoundChannels, which calls the voices) fills
 * the 8-bit logarithmic buffer, one byte a channel a sample, and the 16-bit stereo sample is made from it with each
 * channel's stereo position, as RISC OS 5's SoundDMA does on 16-bit hardware; then the 16-bit linear handler
 * (Sound_LinearHandler) is given the buffer to overwrite or mix into. The result goes to OSSys's Audio module, one
 * stream a process (the module's page half mixes them).
 *
 * Safe points: the interpreter's poll (every 2^18 instructions), when the program is in its own code at the top level
 * (not inside a SWI of ours or a module called from one), with IRQs enabled and in a user or SVC mode; and the waits of
 * Wimp_Poll, OS_ReadC and INKEY, and OS_Byte 19. A 26-bit voice module is entered in the 26-bit IRQ mode (shim26.c). Each call is made as the interrupt was: in the IRQ mode with IRQs disabled, every
 * register and the flags of the interrupted program put back after, never re-entered.
 *
 * Time is kept by what has been written: the samples written less those the clock says have been played is what is
 * buffered; when that has fallen to the lead (15 ms at first), buffers are filled until 15 ms more is buffered and
 * written at once. What is buffered is what a new sound waits behind before it is heard, so it is kept short. When the
 * program could not be interrupted for longer than that, the stream runs dry (silence) and the count starts again from
 * nothing: there is no catching up and no queue building. A run dry by a little (the program's safe points too far
 * apart for the lead) lengthens the lead by 5 ms, up to 35 ms. The Audio module's own count of what it holds corrects
 * the clock twice a second.
 *
 * A program that makes no sound pays nothing: the pump is live only once a channel handler or a linear handler is
 * installed and the sound system has been used, and goes quiet again (the stream closed) after half a second of
 * silence with nothing scheduled and no beat counting; a sound SWI wakes it. A channel handler of the program's own
 * (a music player's, in place of SoundChannels) keeps it going, since its sounds start by its own SWIs.
 *
 * RISCOS_SOUND_WAV=<file> also writes what is played into a WAV file; RISCOS_SOUND_STATS reports the cost at the end.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef __wasm__
#include <ossys.h>
#include <ossys/abi.h>
#endif

#define NIL 3u                                  /* SoundSystemNIL: no handler */
#define ROM_MODULES 0xFC000000u                 /* where the ROM's modules run */
#define BUF0 (SOUND_WS + 0x2000u)               /* the two DMA buffers, 4 KiB each */
#define BUF_SIZE 0x1000u

/* RISC OS's defaults: one channel, 208 bytes a buffer, 48 microseconds a sample. */
static uint32_t log2n = 0, buflen = 208, period = 48, level1 = NIL, level2 = NIL;
static uint32_t enabled = 2, speaker = 2, linear_fn, linear_r0;
static int32_t stereo[8];
static uint32_t rate1024 = 1024000000u / 48;   /* the sample rate, 1/1024 Hz */
static int updated = 1;                        /* the configuration changed since the last fill: level 1 is told */
/* The rates Sound_SampleRate offers, Hz (1/1024 Hz in the SWI); 20833 is 48 microseconds. */
static const uint32_t rates[] = { 8000, 11025, 16000, 20833, 22050, 32000, 44100, 48000 };
#define NRATES (sizeof rates / sizeof *rates)

int sound_live;                                /* the pump runs: kernel_poll and the waits call it */
static int in_irq;
static uint32_t toggle;
static int16_t lin[128];                       /* the logarithmic magnitude to linear, as SoundDMA's table */

/* ------------------------------------------------------------------------------------------------ output */

static uint64_t now_us(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static uint32_t out_hz;                        /* the stream's rate; 0 when closed */
static uint64_t t0, written, next_due, resync_at;
static uint32_t silent_bufs;
#define LEAD_MIN 15000u                        /* microseconds buffered when a fill is due: at first, and at most */
#define LEAD_MAX 35000u
#define STEP_US 15000u                         /* and how much a fill adds */
static uint32_t lead_us = LEAD_MIN;
static struct { uint64_t fills, fill_us, writes, restarts, start; } st;

static FILE *wav;
static uint32_t wav_frames;
static void wav_header(uint32_t hz) {
  uint8_t h[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0 };
  uint32_t data = wav_frames * 4;
  h[4] = (uint8_t)(36 + data); h[5] = (uint8_t)((36 + data) >> 8); h[6] = (uint8_t)((36 + data) >> 16); h[7] = (uint8_t)((36 + data) >> 24);
  for (int i = 0; i < 4; i++) { h[24 + i] = (uint8_t)(hz >> (8 * i)); h[28 + i] = (uint8_t)((hz * 4) >> (8 * i)); h[40 + i] = (uint8_t)(data >> (8 * i)); }
  h[32] = 4; h[34] = 16; memcpy(h + 36, "data", 4);
  fseek(wav, 0, SEEK_SET); fwrite(h, 1, 44, wav); fseek(wav, 0, SEEK_END);
}

#ifdef __wasm__
static ossys_handle audio, stream;
static int sink_open(uint32_t hz) {
  if (!audio && ossys_lookup(OSSYS_AUDIO_OUTPUT, &audio) != 0) { audio = 0; return -1; }
  ossys_audio_error_t e;
  if (ossys_audio_output_open_output(audio, hz, 2, OSSYS_AUDIO_SAMPLE_FORMAT_S16LE, &stream, &e) != 0) { stream = 0; return -1; }
  return 0;
}
static void sink_close(int drain) {
  if (!stream) return;
  if (drain) { ossys_audio_error_t e; ossys_audio_stream_drain(stream, &e); }
  ossys_drop(stream); stream = 0;
}
/* Frames the stream holds, or -1 when unknown. */
static int64_t sink_buffered(void) {
  ossys_audio_latency_t l;
  return stream && ossys_audio_stream_latency(stream, &l) == 0 ? (int64_t)l.buffered_frames : -1;
}
/* Writes without waiting; the frames it took. */
static uint32_t sink_write(const int16_t *s, uint32_t frames) {
  if (!stream) return frames;
  uint32_t took = 0; ossys_audio_error_t e;
  ossys_bytes b = { (const uint8_t *)s, frames * 4 };
  if (ossys_audio_stream_write(stream, b, true, &took, &e) != 0) return 0;
  st.writes++;
  return took / 4;
}
static int sink_real(void) { return stream != 0; }
#else
/* Natively there is nowhere to play: the clock alone paces the sound (and the WAV file keeps it). */
static int sink_open(uint32_t hz) { (void)hz; return 0; }
static void sink_close(int drain) { (void)drain; }
static int64_t sink_buffered(void) { return -1; }
static uint32_t sink_write(const int16_t *s, uint32_t frames) { (void)s; st.writes++; return frames; }
static int sink_real(void) { return 0; }
#endif

static void out_open(void) {
  out_hz = (rate1024 + 512) / 1024;
  if (out_hz < 8000) out_hz = 8000;
  if (out_hz > 96000) out_hz = 96000;
  sink_open(out_hz);
  const char *w = getenv("RISCOS_SOUND_WAV");
  if (w && *w && !wav && (wav = fopen(w, "wb"))) { wav_frames = 0; wav_header(out_hz); }
  t0 = now_us(); written = 0; next_due = 0; resync_at = t0 + 500000;
}

static void out_close(int drain) {
  sink_close(drain);
  out_hz = 0;
}

/* ------------------------------------------------------------------------------------------------ the interrupt */

static uint32_t valid(uint32_t p) { return p && !(p & 3) ? p : 0; }

/* One buffer: level 2, level 1, the 16-bit conversion and the linear handler, as SoundDMA's interrupt; out gets
 * buflen stereo frames. The caller has saved the program's registers. Returns whether any sample is not 0. */
static int fill_one(int16_t *out) {
  uint32_t n = 1u << log2n, len = buflen, start = BUF0 + (toggle ^= 1) * BUF_SIZE;
  uint8_t *b = mem_ptr(start);
  if (valid(level2) && valid(mem_rd32(level2))) {
    cpu.r[12] = level2; cpu.r[0] = mem_rd32(level2);
    call_arm(cpu.r[0], MODE_IRQ);
  }
  memset(b, 0, len * n);
  uint32_t have = 0;
  if (valid(level1) && valid(mem_rd32(level1))) {
    cpu.r[6] = len | period << 16 | log2n << 24 | (updated ? 0x80000000u : 0);
    cpu.r[8] = period; cpu.r[9] = level1; cpu.r[10] = start + len * n; cpu.r[11] = n; cpu.r[12] = start;
    updated = 0;
    call_arm(mem_rd32(level1), MODE_IRQ);
    have = 1;
  }
  /* The stereo weights of each channel's position, in sixths (SoundDMA's seven positions), and the scale: times 11,
   * shifted down by 3 more for each doubling of the channels. */
  int wl[8], wr[8], any = 0;
  for (uint32_t c = 0; c < n; c++) {
    int32_t v = stereo[c] + 0x80;
    if (v < 0xE0) v += 0x10;
    v >>= 5; if (!v) v = 1;
    wl[c] = 7 - v; wr[c] = v - 1;
  }
  int shift = 3 + (int)log2n;
  for (uint32_t i = 0; i < len; i++) {
    int32_t l = 0, r = 0;
    const uint8_t *p = b + i * n;
    for (uint32_t c = 0; c < n; c++) {
      uint8_t x = p[c];
      if (!x) continue;
      int32_t v = x & 1 ? -lin[x >> 1] : lin[x >> 1];
      l += wl[c] * v; r += wr[c] * v;
    }
    l = l * 11 >> shift; r = r * 11 >> shift;
    if (l > 32767) l = 32767;
    if (l < -32768) l = -32768;
    if (r > 32767) r = 32767;
    if (r < -32768) r = -32768;
    out[2 * i] = (int16_t)l; out[2 * i + 1] = (int16_t)r;
    any |= l | r;
  }
  if (valid(linear_fn)) {
    /* The 16-bit buffer in place of the 8-bit one: each word the left sample in its top half, the right below. */
    for (uint32_t i = 0; i < len; i++) mem_wr32(start + 4 * i, (uint32_t)(uint16_t)out[2 * i] << 16 | (uint16_t)out[2 * i + 1]);
    cpu.r[0] = linear_r0; cpu.r[1] = start; cpu.r[2] = start + 4 * len; cpu.r[3] = !have ? 0 : any ? 1 : 2; cpu.r[4] = rate1024;
    call_arm(linear_fn, MODE_IRQ);
    any = 0;
    for (uint32_t i = 0; i < len; i++) {
      uint32_t w = mem_rd32(start + 4 * i);
      out[2 * i] = (int16_t)(w >> 16); out[2 * i + 1] = (int16_t)w;
      any |= (int)w;
    }
  }
  if (speaker != 2) { memset(out, 0, len * 4); any = 0; }
  return any != 0;
}

/* Whether the scheduler has nothing waiting and no beat counting (so the sound system may sleep). */
static int scheduler_idle(int beats_too) {
  static int32_t most = -1;
  if (!valid(level2)) return 1;
  cpu.r[0] = 0;
  if (swi_call(0x601C3u)) return 1;                         /* XSound_QFree: the guaranteed slots left */
  int32_t free = (int32_t)cpu.r[0];
  if (free > most) most = free;
  cpu.r[0] = (uint32_t)-1;
  if (swi_call(0x601C6u)) return free == most;              /* XSound_QBeat -1: the bar length, 0 when not counting */
  return free == most && (!beats_too || cpu.r[0] == 0);
}

static int16_t frames[2 * 1024 * 8];
static int finishing;                          /* the program has ended: beat counting, or a linear handler (SharedSound)
                                                  making silence, keeps nothing going */

/* The sound interrupt: fills buffers until about 60 ms is buffered, and writes them to the stream. */
void sound_pump(int at_wait) {
  if (!sound_live || in_irq) return;
  uint64_t now = now_us();
  if (now < next_due) return;
  uint32_t mode = cpu.cpsr & 0x1F;
  if (cpu.cpsr & PSR_I) return;                              /* IRQs disabled: at the next safe point */
  if (mode != MODE_USR && mode != MODE_SVC && mode != MODE_SYS && mode != MODE_USR26 && mode != MODE_SVC26) return;
  if (!at_wait && arm_depth) return;                         /* inside a SWI of ours: when it is done */
  if (enabled != 2 || (!valid(level1) && !valid(linear_fn))) { sound_live = 0; out_close(0); return; }
  if (!out_hz) out_open();

  double per_us = out_hz / 1e6;
  int64_t played = (int64_t)((double)(now - t0) * per_us);
  if (sink_real() && now >= resync_at) {
    int64_t held = sink_buffered();
    if (held >= 0) { t0 = now; written = (uint64_t)held; played = 0; }
    resync_at = now + 500000;
  }
  int64_t held = (int64_t)written - played;
  if (held < 0) {                                            /* ran dry: start again from silence */
    if (written) {
      st.restarts++;
      /* By less than 30 ms: the safe points came too far apart for the lead, so it is made longer. (A long SWI, a
       * file loaded, is not helped by any lead, and leaves it.) */
      if (-held < (int64_t)(30000 * per_us) && lead_us < LEAD_MAX) lead_us += 5000;
    }
    t0 = now; written = 0; held = 0;
  }
  /* Topped up by 15 ms (at least a buffer; at least two and a half buffers held) once it has fallen to the lead: a
   * write to the Audio module, a call into its worker, some 50 times a second at RISC OS's default buffer. */
  int64_t len = buflen, step = (int64_t)(STEP_US * per_us), high = (int64_t)((lead_us + STEP_US) * per_us);
  if (step < len) step = len;
  if (high < len * 5 / 2) high = len * 5 / 2;
  if (high < step) high = step;
  if (held > high - step) { next_due = now + (uint64_t)((double)(held - high + step) / per_us); return; }
  int64_t room = (high - held + len - 1) / len;
  if (room > 8) room = 8;

  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  uint32_t psr = cpu.cpsr;
  in_irq = 1;
  uint64_t f0 = now_us();
  int loud = 0;
  for (int64_t k = 0; k < room; k++) {
    cpu.cpsr |= PSR_I;
    if (fill_one(frames + 2 * buflen * k)) loud = 1;
  }
  uint32_t total = (uint32_t)room * buflen;
  st.fills += (uint64_t)room; st.fill_us += now_us() - f0;
  if (loud) silent_bufs = 0; else silent_bufs += (uint32_t)room;
  /* A channel handler of the program's own (a player module's, not the ROM's SoundChannels) may start to sound at any
   * moment, from its own SWIs, as RISC OS's interrupt never stops: it keeps the pump going while it is installed. */
  int own = valid(level1) && mem_rd32(level1) < ROM_MODULES;
  int quiet = !loud && (uint64_t)silent_bufs * buflen >= out_hz / 2 && (finishing || (!valid(linear_fn) && !own)) && scheduler_idle(!finishing);
  memcpy(cpu.r, regs, sizeof regs);
  cpu.cpsr = psr;
  in_irq = 0;

  uint32_t took = sink_write(frames, total);
  if (wav) { fwrite(frames, 4, total, wav); wav_frames += total; }
  written += took;
  if (took < total) { int64_t h = sink_buffered(); if (h >= 0) { t0 = now_us(); written = (uint64_t)h; } }
  /* (The next fill is due when what was written has played down to the lead again: the waits wake for it.) */
  uint64_t n2 = now_us();
  int64_t over = (int64_t)written - (int64_t)((double)(n2 - t0) * per_us) - (high - step);
  next_due = over > 0 ? n2 + (uint64_t)((double)over / per_us) : n2;
  if (quiet) { sound_live = 0; silent_bufs = 0; out_close(0); }
}

/* How long a wait of ours may sleep before the next fill is due: 1 to 20 ms. */
int sound_wait_ms(void) {
  uint64_t now = now_us();
  if (!sound_live || next_due <= now) return 1;
  uint64_t ms = (next_due - now + 999) / 1000;
  return ms > 20 ? 20 : (int)ms;
}

/* A sound SWI or a handler installed: the pump runs again. */
void sound_touch(void) {
  if (sound_live || enabled != 2 || (!valid(level1) && !valid(linear_fn))) return;
  sound_live = 1; silent_bufs = 0; next_due = 0;
  if (!st.start) st.start = now_us();
}

/* At the end of the program. What is written ahead plays out (the stream is drained), so a last beep is not cut off. A
 * sound still sounding is let go on for 180 ms at most, then the stream is closed (the drain takes some 75 ms more, the
 * stream's own latency): on RISC OS the note would carry on after the task, but here the stream is the process's own.
 * With no stream (a WAV file kept for a test) the sound plays out, up to ten seconds. */
void sound_finish(void) {
  uint64_t begin = now_us();
  if (sound_live && !out_hz) out_open();
  int real = sink_real();
  int drain = sound_live && (real || wav);
  uint64_t end = begin + (real ? 180000 : 10000000);
  /* (The program has ended: whatever state it left, the interrupt is taken from the user mode.) */
  if (drain) { arm_set_mode(&cpu, MODE_USR); cpu.cpsr &= ~PSR_I; }
  finishing = 1;
  while (drain && sound_live && now_us() < end) {
    sound_pump(1);
    if (real && sound_live) {
      /* A last 20 ms of silence has nothing more to say. */
      if (silent_bufs && (uint64_t)silent_bufs * buflen >= out_hz / 50) break;
    }
    uint64_t now = now_us();
    if (sound_live && next_due > now) { uint64_t d = next_due - now; struct timespec t = { 0, (long)(d > 20000 ? 20000 : d) * 1000 }; nanosleep(&t, 0); }
  }
  uint64_t d0 = now_us();
  out_close(drain);
  if (getenv("RISCOS_SOUND_STATS")) fprintf(stderr, "[riscos] sound exit: drain %d, played out for %llu us, stream drained in %llu us\n", drain, (unsigned long long)(d0 - begin), (unsigned long long)(now_us() - d0));
  if (wav) { wav_header(out_hz ? out_hz : (rate1024 + 512) / 1024); fclose(wav); wav = 0; }
  if (getenv("RISCOS_SOUND_STATS") && st.start) {
    double wall = (double)(now_us() - st.start) / 1e6;
    fprintf(stderr, "[riscos] sound: %llu buffers filled in %.1f ms over %.2f s (%.2f%% of a processor), %llu writes, %llu restarts\n",
            (unsigned long long)st.fills, (double)st.fill_us / 1000, wall, wall > 0 ? (double)st.fill_us / 1e4 / wall : 0.0,
            (unsigned long long)st.writes, (unsigned long long)st.restarts);
  }
}

/* ------------------------------------------------------------------------------------------------ the SWIs */

static uint32_t onoff(uint32_t *state, uint32_t r0) {
  uint32_t old = *state;
  if (r0 == 1 || r0 == 2) *state = r0;
  return old;
}

/* Service_Sound, as RISC OS 5's SoundDMA sends it (Sound_ReadSysInfo says so): 8 the rate or the buffer size changed
 * (R2 the rate, R3 the buffer), which SoundChannels and SoundScheduler tune and time by; 9 and 10 enabled, disabled. */
static void sound_service(uint32_t reason) {
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t flags = cpu.cpsr & 0xF0000000u;
  cpu.r[0] = reason; cpu.r[1] = 0x54; cpu.r[2] = rate1024; cpu.r[3] = buflen;
  service_call(0x54);
  memcpy(cpu.r, regs, sizeof regs); arm_set_flags(&cpu, flags);
}

/* A new rate: the stream follows at the next fill. */
static void set_rate(uint32_t r1024) {
  if (r1024 == rate1024) return;
  rate1024 = r1024; updated = 1;
  if (out_hz) out_close(0);
}

/* Sound_Stereo's rule: a position given for channel c is that of every channel c + k times the channel count. */
static void set_stereo(uint32_t ch, int32_t pos) {
  for (uint32_t c = ch; c < 8; c += 1u << log2n) stereo[c] = pos;
}

static uint32_t nearest_rate(void) {
  uint32_t best = 1, hz = (rate1024 + 512) / 1024;
  for (uint32_t i = 1; i < NRATES; i++) if (labs((long)rates[i] - (long)hz) < labs((long)rates[best - 1] - (long)hz)) best = i + 1;
  return best;
}

err_t swi_sound0(uint32_t num) {
  uint32_t *r = cpu.r;
  if (!lin[127]) for (int m = 0, v = 0; m < 128; m++) { lin[m] = (int16_t)v; v += 1 << (m >> 4); }
  switch (num - 0x40140u) {
    case 0: {                                                     /* Sound_Configure */
      /* In a ROM the channel handler (SoundChannels) is there from the start, and a voice module asks for it here
       * (R3) as it starts: so it is started first, unless it is what is asking. */
      if (!r[3]) module_ensure("SoundChannels");                 /* (nothing when it is there, or starting) */
      uint32_t old[5] = { 1u << log2n, buflen, period, level1, level2 };
      uint32_t was_rate = rate1024, was_len = buflen;
      if (r[0]) {
        uint32_t c = r[0] > 8 ? 8 : r[0], l = c > 4 ? 3 : c > 2 ? 2 : c > 1 ? 1 : 0;
        if (l != log2n) { log2n = l; updated = 1; for (uint32_t k = 0; k < (1u << l); k++) set_stereo(k, stereo[k]); }
      }
      if (r[1]) {
        uint32_t l = (r[1] + 3) & ~3u;                          /* (as SoundDMA: a whole number of words of samples) */
        if (l > BUF_SIZE >> log2n) l = BUF_SIZE >> log2n;
        if (l > BUF_SIZE / 4) l = BUF_SIZE / 4;
        if (l < 16) l = 16;
        if (l != buflen) { buflen = l; updated = 1; }
      }
      if (r[2]) {
        uint32_t p = r[2] > 255 ? 255 : r[2] < 3 ? 3 : r[2];
        if (p != period) { period = p; set_rate(1024000000u / p); }
      }
      if (r[3]) level1 = r[3];
      if (r[4]) level2 = r[4];
      memcpy(r, old, sizeof old);
      if (rate1024 != was_rate || buflen != was_len) sound_service(8);
      sound_touch();
      return 0;
    }
    case 1: {                                                     /* Sound_Enable */
      uint32_t was = enabled;
      r[0] = onoff(&enabled, r[0]);
      if (enabled != was) sound_service(enabled == 2 ? 9 : 10);
      if (enabled != 2 && sound_live) { sound_live = 0; out_close(0); }
      sound_touch();
      return 0;
    }
    case 2: {                                                     /* Sound_Stereo */
      uint32_t ch = r[0] - 1;
      if (ch >= 8) { r[1] = (uint32_t)-128; return 0; }
      int32_t old = stereo[ch], pos = (int32_t)r[1];
      if (pos != -128 && pos >= -127 && pos <= 127) set_stereo(ch, pos);
      r[1] = (uint32_t)old;
      return 0;
    }
    case 3: r[0] = onoff(&speaker, r[0]); return 0;              /* Sound_Speaker */
    case 4:                                                       /* Sound_Mode */
      if (r[0] == 0) { r[0] = 1; r[1] = 0; return 0; }           /* 16-bit sound, nothing else to say */
      return 0;
    case 5: {                                                     /* Sound_LinearHandler */
      uint32_t f = linear_fn, p = linear_r0;
      if (r[0] == 1) { linear_fn = r[1]; linear_r0 = r[2]; sound_touch(); }
      r[1] = f; r[2] = p;
      return 0;
    }
    case 6:                                                       /* Sound_SampleRate */
      switch (r[0]) {
        case 0: r[1] = NRATES; return 0;
        case 1: r[1] = nearest_rate(); r[2] = rate1024; return 0;
        case 2: if (r[1] < 1 || r[1] > NRATES) break; r[2] = rates[r[1] - 1] * 1024; return 0;
        case 3: {
          if (r[1] < 1 || r[1] > NRATES) break;
          uint32_t oi = nearest_rate(), ov = rate1024, hz = rates[r[1] - 1];
          period = (1000000u + hz / 2) / hz; if (period < 3) period = 3;
          set_rate(hz * 1024);
          r[1] = oi; r[2] = ov;
          if (rate1024 != ov) sound_service(8);
          return 0;
        }
      }
      return mkerr(0x1E6, "Bad sample rate index");
    case 7:                                                       /* Sound_ReadSysInfo */
      if (r[0] == 1) { r[0] = 0; r[1] = 1; }                     /* the features: Service_Sound 8, 9 and 10 sent */
      return 0;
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
    int audio_cmd = !strcasecmp(name, "Audio");
    onoff(audio_cmd ? &enabled : &speaker, on ? 2 : 1);
    if (audio_cmd && !on && sound_live) { sound_live = 0; out_close(0); }
    if (audio_cmd && on) sound_touch();
    return 0;
  }
  char *end; long ch = strtol(tail, &end, 10), pos = strtol(end, &end, 10);
  if (ch < 1 || ch > 8 || pos < -127 || pos > 127) return mkerr(0xDC, "Syntax: *Stereo <channel> <position>");
  set_stereo((uint32_t)ch - 1, (int32_t)pos);
  return 0;
}
