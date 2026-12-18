/* The Internet module's sockets and the Resolver, in place of RISC OS's (whose stack drives network interfaces this
 * machine has not): Socket_* and Resolver_* onto the process's own sockets, which OSSys's Net module carries (and
 * which only a process the network is granted to has).
 *
 * A socket is a small number, as RISC OS gives it (the lowest free, up to Socket_Gettsize), each standing for a socket
 * of the process. Addresses given back are BSD 4.3's (a 16-bit family) from the Internet 4 SWIs, and 4.4's (a length
 * byte, then the family byte) from the "_1" SWIs Internet 5 added, as RISC OS's module gives them; either is taken in. Errors are the Internet module's: &20E00 plus the BSD error
 * number, with a message. Flags, socket options and ioctls are BSD's and are translated. IPv4 only, as RISC OS's.
 *
 * A name is looked up at once (getaddrinfo, through the Net module): Resolver_GetHost answers found or not found, never
 * "in progress". A host that is not found is an error, as the Resolver gives one.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define NSOCK 256                     /* Socket_Gettsize, and FD_SETSIZE's bits for Socket_Select */
static int host_fd[NSOCK];            /* each socket's descriptor, or -1 (0 before the first use: see table) */
static uint8_t is_async[NSOCK];       /* FIOASYNC asked for (kept; no events are raised) */
static int ready;

static void table(void) { if (!ready) { for (int i = 0; i < NSOCK; i++) host_fd[i] = -1; ready = 1; } }

/* ------------------------------------------------------------------------------------------------ errors */

static const struct { int host, bsd; } errnos[] = {
  { EPERM, 1 }, { ENOENT, 2 }, { EINTR, 4 }, { EIO, 5 }, { EBADF, 9 }, { ENOMEM, 12 }, { EACCES, 13 }, { EFAULT, 14 },
  { EBUSY, 16 }, { EEXIST, 17 }, { EINVAL, 22 }, { ENFILE, 23 }, { EMFILE, 24 }, { ENOTTY, 25 }, { ENOSPC, 28 },
  { EPIPE, 32 }, { EAGAIN, 35 }, { EINPROGRESS, 36 }, { EALREADY, 37 }, { ENOTSOCK, 38 }, { EDESTADDRREQ, 39 },
  { EMSGSIZE, 40 }, { EPROTOTYPE, 41 }, { ENOPROTOOPT, 42 }, { EPROTONOSUPPORT, 43 }, { ESOCKTNOSUPPORT, 44 },
  { EOPNOTSUPP, 45 }, { EPFNOSUPPORT, 46 }, { EAFNOSUPPORT, 47 }, { EADDRINUSE, 48 }, { EADDRNOTAVAIL, 49 },
  { ENETDOWN, 50 }, { ENETUNREACH, 51 }, { ENETRESET, 52 }, { ECONNABORTED, 53 }, { ECONNRESET, 54 },
  { ENOBUFS, 55 }, { EISCONN, 56 }, { ENOTCONN, 57 }, { ESHUTDOWN, 58 }, { ETIMEDOUT, 60 }, { ECONNREFUSED, 61 },
  { ELOOP, 62 }, { ENAMETOOLONG, 63 }, { EHOSTDOWN, 64 }, { EHOSTUNREACH, 65 },
};
static int bsd_errno(int e) {
  if (e == EWOULDBLOCK) return 35;
  for (size_t i = 0; i < sizeof errnos / sizeof *errnos; i++) if (errnos[i].host == e) return errnos[i].bsd;
  return 5;                                                       /* EIO */
}
static err_t sockerr(int e) { return mkerr(0x20E00u + (uint32_t)bsd_errno(e), "%s", strerror(e)); }
static err_t bad(void) { return mkerr(0x20E00u + 9, "%s", strerror(EBADF)); }

static int fd_of(uint32_t s) { table(); return s < NSOCK ? host_fd[s] : -1; }

/* ------------------------------------------------------------------------------------------------ addresses */

/* A sockaddr in guest memory to the host's: IPv4 only; 4.4's length and family bytes, or 4.3's 16-bit family. */
static int addr_in(uint32_t a, uint32_t len, struct sockaddr_in *out) {
  uint8_t b[16] = { 0 };
  if (!a || len < 8) return -1;
  mem_read(b, a, len < 16 ? len : 16);
  int family = b[1] ? b[1] : b[0];
  if (family != AF_INET) return -1;
  memset(out, 0, sizeof *out);
  out->sin_family = AF_INET;
  memcpy(&out->sin_port, b + 2, 2);
  memcpy(&out->sin_addr, b + 4, 4);
  return 0;
}

/* The host's address to guest memory at a, with the length word at lenp (in: room; out: the length), 4.4's or 4.3's. */
static void addr_out(const struct sockaddr_in *in, uint32_t a, uint32_t lenp, int old) {
  if (!a || !lenp) return;
  uint8_t b[16] = { 0 };
  if (old) { b[0] = AF_INET; b[1] = 0; } else { b[0] = 16; b[1] = AF_INET; }
  memcpy(b + 2, &in->sin_port, 2);
  memcpy(b + 4, &in->sin_addr, 4);
  uint32_t room = mem_rd32(lenp);
  mem_write(a, b, room < 16 ? room : 16);
  mem_wr32(lenp, 16);
}

/* ------------------------------------------------------------------------------------------------ flags, options */

static int msg_flags(uint32_t f) {
  int h = 0;
  if (f & 1) h |= MSG_OOB;
  if (f & 2) h |= MSG_PEEK;
  if (f & 4) h |= MSG_DONTROUTE;
  if (f & 0x40) h |= MSG_WAITALL;
  if (f & 0x80) h |= MSG_DONTWAIT;
  return h | MSG_NOSIGNAL;
}

/* SOL_SOCKET's options, BSD's numbers to the host's; 0 for one not known. */
static int sockopt(uint32_t name) {
  switch (name) {
    case 0x1: return SO_DEBUG;      case 0x4: return SO_REUSEADDR; case 0x8: return SO_KEEPALIVE;
    case 0x10: return SO_DONTROUTE; case 0x20: return SO_BROADCAST; case 0x80: return SO_LINGER;
    case 0x100: return SO_OOBINLINE; case 0x1001: return SO_SNDBUF; case 0x1002: return SO_RCVBUF;
    case 0x1003: return SO_SNDLOWAT; case 0x1004: return SO_RCVLOWAT; case 0x1005: return SO_SNDTIMEO;
    case 0x1006: return SO_RCVTIMEO; case 0x1007: return SO_ERROR; case 0x1008: return SO_TYPE;
  }
  return 0;
}

static err_t set_opt(int fd, uint32_t level, uint32_t name, uint32_t val, uint32_t len) {
  if (level == 0xFFFF) {
    int o = sockopt(name);
    if (!o) return 0;                                             /* one the host has not: taken as set */
    if (o == SO_SNDTIMEO || o == SO_RCVTIMEO) {
      struct timeval tv = { (time_t)(int32_t)mem_rd32(val), (suseconds_t)(int32_t)mem_rd32(val + 4) };
      return setsockopt(fd, SOL_SOCKET, o, &tv, sizeof tv) ? sockerr(errno) : 0;
    }
    if (o == SO_LINGER) {
      struct linger l = { (int)mem_rd32(val), (int)mem_rd32(val + 4) };
      return setsockopt(fd, SOL_SOCKET, o, &l, sizeof l) ? sockerr(errno) : 0;
    }
    int v = len >= 4 ? (int)mem_rd32(val) : len ? mem_rd8(val) : 0;
    if (setsockopt(fd, SOL_SOCKET, o, &v, sizeof v) && o != SO_SNDLOWAT && o != SO_RCVLOWAT) return sockerr(errno);
    return 0;
  }
  if (level == IPPROTO_TCP && name == 1) {                        /* TCP_NODELAY */
    int v = (int)mem_rd32(val);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof v);
    return 0;
  }
  return 0;                                                       /* IP's options and the rest: taken as set */
}

static err_t get_opt(int fd, uint32_t level, uint32_t name, uint32_t val, uint32_t lenp) {
  uint32_t room = lenp ? mem_rd32(lenp) : 0;
  int v = 0;
  if (level == 0xFFFF) {
    int o = sockopt(name);
    if (!o) return sockerr(ENOPROTOOPT);
    if (o == SO_SNDTIMEO || o == SO_RCVTIMEO) {
      struct timeval tv = { 0, 0 }; socklen_t l = sizeof tv;
      if (getsockopt(fd, SOL_SOCKET, o, &tv, &l)) return sockerr(errno);
      if (room >= 8) { mem_wr32(val, (uint32_t)tv.tv_sec); mem_wr32(val + 4, (uint32_t)tv.tv_usec); mem_wr32(lenp, 8); }
      return 0;
    }
    if (o == SO_LINGER) {
      struct linger lg = { 0, 0 }; socklen_t l = sizeof lg;
      if (getsockopt(fd, SOL_SOCKET, o, &lg, &l)) return sockerr(errno);
      if (room >= 8) { mem_wr32(val, (uint32_t)lg.l_onoff); mem_wr32(val + 4, (uint32_t)lg.l_linger); mem_wr32(lenp, 8); }
      return 0;
    }
    socklen_t l = sizeof v;
    if (getsockopt(fd, SOL_SOCKET, o, &v, &l)) return sockerr(errno);
    if (o == SO_ERROR && v) v = bsd_errno(v);
  } else if (level == IPPROTO_TCP && name == 1) {
    socklen_t l = sizeof v;
    if (getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, &l)) v = 0;
  } else return sockerr(ENOPROTOOPT);
  if (room >= 4) { mem_wr32(val, (uint32_t)v); mem_wr32(lenp, 4); }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ data */

/* Moves bytes between the socket and guest memory through a host buffer: at most 256 KiB a call. */
#define MOST (256u * 1024u)
static uint8_t *buffer(uint32_t len) {
  static uint8_t *b; static uint32_t have;
  if (len > have) { uint8_t *n = realloc(b, len); if (!n) return 0; b = n; have = len; }
  return b ? b : (b = malloc(have = 4096));
}

static err_t receive(int fd, uint32_t buf, uint32_t len, int flags, uint32_t from, uint32_t fromlen, int old) {
  if (len > MOST) len = MOST;
  uint8_t *b = buffer(len ? len : 1); if (!b) return sockerr(ENOMEM);
  struct sockaddr_in sa; socklen_t sl = sizeof sa;
  ssize_t n = from ? recvfrom(fd, b, len, flags, (struct sockaddr *)&sa, &sl) : recv(fd, b, len, flags);
  if (n < 0) return sockerr(errno);
  mem_write(buf, b, (uint32_t)n);
  if (from && sl >= sizeof sa && sa.sin_family == AF_INET) addr_out(&sa, from, fromlen, old);
  else if (fromlen) mem_wr32(fromlen, 0);
  cpu.r[0] = (uint32_t)n;
  return 0;
}

static err_t transmit(int fd, uint32_t buf, uint32_t len, int flags, uint32_t to, uint32_t tolen) {
  if (len > MOST) len = MOST;
  uint8_t *b = buffer(len ? len : 1); if (!b) return sockerr(ENOMEM);
  mem_read(b, buf, len);
  ssize_t n;
  if (to) {
    struct sockaddr_in sa; if (addr_in(to, tolen, &sa)) return sockerr(EAFNOSUPPORT);
    n = sendto(fd, b, len, flags, (struct sockaddr *)&sa, sizeof sa);
  } else n = send(fd, b, len, flags);
  if (n < 0) return sockerr(errno);
  cpu.r[0] = (uint32_t)n;
  return 0;
}

/* Readv and Writev, and Recvmsg and Sendmsg's data: the iovecs (address, length) one after another. */
static err_t vectored(int fd, uint32_t iov, uint32_t count, int writing, int flags) {
  uint32_t total = 0;
  for (uint32_t i = 0; i < count && i < 64; i++) {
    uint32_t a = mem_rd32(iov + 8 * i), l = mem_rd32(iov + 8 * i + 4);
    if (!l) continue;
    err_t e = writing ? transmit(fd, a, l, flags, 0, 0) : receive(fd, a, l, flags, 0, 0, 0);
    if (e) { if (total) break; return e; }
    total += cpu.r[0];
    if (cpu.r[0] < l || (!writing && !cpu.r[0])) break;
    flags |= MSG_DONTWAIT;                                        /* (only the first piece waits) */
  }
  cpu.r[0] = total;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ select */

static err_t sock_select(void) {
  uint32_t n = cpu.r[0] > NSOCK ? NSOCK : cpu.r[0], sets[3] = { cpu.r[1], cpu.r[2], cpu.r[3] }, tv = cpu.r[4];
  fd_set hs[3]; int top = -1;
  for (int k = 0; k < 3; k++) {
    FD_ZERO(&hs[k]);
    if (!sets[k]) continue;
    for (uint32_t s = 0; s < n; s++) {
      if (!(mem_rd32(sets[k] + 4 * (s / 32)) >> (s % 32) & 1)) continue;
      int fd = fd_of(s); if (fd < 0) return bad();
      FD_SET(fd, &hs[k]); if (fd > top) top = fd;
    }
  }
  struct timeval t, *tp = 0;
  if (tv) { t.tv_sec = (time_t)(int32_t)mem_rd32(tv); t.tv_usec = (suseconds_t)(int32_t)mem_rd32(tv + 4); tp = &t; }
  int r = select(top + 1, sets[0] ? &hs[0] : 0, sets[1] ? &hs[1] : 0, sets[2] ? &hs[2] : 0, tp);
  if (r < 0) return sockerr(errno);
  for (int k = 0; k < 3; k++) {
    if (!sets[k]) continue;
    for (uint32_t w = 0; w < (n + 31) / 32; w++) {
      uint32_t bits = mem_rd32(sets[k] + 4 * w), keep = 0;
      for (uint32_t b = 0; b < 32 && 32 * w + b < n; b++) {
        if (!(bits >> b & 1)) continue;
        int fd = fd_of(32 * w + b);
        if (fd >= 0 && FD_ISSET(fd, &hs[k])) keep |= 1u << b;
      }
      mem_wr32(sets[k] + 4 * w, keep);
    }
  }
  cpu.r[0] = (uint32_t)r;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ the SWIs */

err_t swi_socket(uint32_t num) {
  table();
  uint32_t k = num & 63, s = cpu.r[0];
  if (k == 0) {                                                   /* Creat */
    int i = 0; while (i < NSOCK && host_fd[i] >= 0) i++;
    if (i == NSOCK) return sockerr(EMFILE);
    if (cpu.r[0] != AF_INET) return sockerr(EAFNOSUPPORT);
    int fd = socket(AF_INET, (int)cpu.r[1], (int)cpu.r[2]);
    if (fd < 0) return sockerr(errno);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    host_fd[i] = fd; is_async[i] = 0;
    cpu.r[0] = (uint32_t)i;
    return 0;
  }
  if (k == 0x18) { cpu.r[0] = NSOCK; return 0; }                  /* Gettsize */
  if (k == 0x22) { cpu.r[0] = 567; return 0; }                    /* Version: the ROM's Internet module's */
  if (k == 0x11) return sock_select();
  if (k == 0x1A || k == 0x15 || k == 0x19 || k == 0x21) return sockerr(EOPNOTSUPP);   /* Sysctl, Stat, Sendtosm, InternalLookup */
  int fd = fd_of(s);
  if (fd < 0) return bad();
  switch (k) {
    case 0x01: { struct sockaddr_in sa; if (addr_in(cpu.r[1], cpu.r[2], &sa)) return sockerr(EAFNOSUPPORT);
      return bind(fd, (struct sockaddr *)&sa, sizeof sa) ? sockerr(errno) : 0; }
    case 0x02: return listen(fd, (int)cpu.r[1]) ? sockerr(errno) : 0;
    case 0x03: case 0x1B: {                                       /* Accept, Accept_1 */
      int i = 0; while (i < NSOCK && host_fd[i] >= 0) i++;
      if (i == NSOCK) return sockerr(EMFILE);
      struct sockaddr_in sa; socklen_t sl = sizeof sa;
      int n = accept(fd, (struct sockaddr *)&sa, &sl);
      if (n < 0) return sockerr(errno);
      fcntl(n, F_SETFD, FD_CLOEXEC);
      host_fd[i] = n; is_async[i] = 0;
      addr_out(&sa, cpu.r[1], cpu.r[2], k == 0x03);
      cpu.r[0] = (uint32_t)i;
      return 0;
    }
    case 0x04: { struct sockaddr_in sa; if (addr_in(cpu.r[1], cpu.r[2], &sa)) return sockerr(EAFNOSUPPORT);
      return connect(fd, (struct sockaddr *)&sa, sizeof sa) ? sockerr(errno) : 0; }
    case 0x05: return receive(fd, cpu.r[1], cpu.r[2], msg_flags(cpu.r[3]), 0, 0, 0);
    case 0x06: case 0x1C: return receive(fd, cpu.r[1], cpu.r[2], msg_flags(cpu.r[3]), cpu.r[4], cpu.r[5], k == 0x06);
    case 0x07: case 0x1D: case 0x0A: case 0x1E: {                 /* Recvmsg, Sendmsg: the name, the iovecs */
      uint32_t m = cpu.r[1], name = mem_rd32(m), iov = mem_rd32(m + 8), count = mem_rd32(m + 12);
      int writing = k == 0x0A || k == 0x1E;
      if (writing && name) return sockerr(EOPNOTSUPP);
      err_t e = vectored(fd, iov, count, writing, msg_flags(cpu.r[2]));
      if (!e && !writing) { mem_wr32(m + 4, 0); mem_wr32(m + 20, 0); mem_wr32(m + 24, 0); }   /* no name, no control data, no flags */
      return e;
    }
    case 0x08: return transmit(fd, cpu.r[1], cpu.r[2], msg_flags(cpu.r[3]), 0, 0);
    case 0x09: return transmit(fd, cpu.r[1], cpu.r[2], msg_flags(cpu.r[3]), cpu.r[4], cpu.r[5]);
    case 0x0B: return shutdown(fd, (int)cpu.r[1]) ? sockerr(errno) : 0;
    case 0x0C: return set_opt(fd, cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4]);
    case 0x0D: return get_opt(fd, cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4]);
    case 0x0E: case 0x0F: case 0x1F: case 0x20: {                 /* Getpeername, Getsockname, and their _1 */
      struct sockaddr_in sa; socklen_t sl = sizeof sa;
      int peer = k == 0x0E || k == 0x1F;
      if ((peer ? getpeername : getsockname)(fd, (struct sockaddr *)&sa, &sl)) return sockerr(errno);
      addr_out(&sa, cpu.r[1], cpu.r[2], k < 0x1F);
      return 0;
    }
    case 0x10: close(fd); host_fd[s] = -1; return 0;              /* Close */
    case 0x12: {                                                  /* Ioctl */
      uint32_t req = cpu.r[1], arg = cpu.r[2];
      if (req == 0x8004667Eu) {                                   /* FIONBIO */
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, mem_rd32(arg) ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
        return 0;
      }
      if (req == 0x4004667Fu) { int v = 0; if (ioctl(fd, FIONREAD, &v)) v = 0; mem_wr32(arg, (uint32_t)v); return 0; }
      if (req == 0x8004667Du) { is_async[s] = mem_rd32(arg) != 0; return 0; }   /* FIOASYNC */
      if (req == 0x80046679u) return 0;                           /* FIOSLEEPTW */
      if (req == 0x40047307u) { mem_wr32(arg, 0); return 0; }     /* SIOCATMARK */
      return sockerr(EINVAL);
    }
    case 0x13: return receive(fd, cpu.r[1], cpu.r[2], 0, 0, 0, 0);
    case 0x14: return transmit(fd, cpu.r[1], cpu.r[2], 0, 0, 0);
    case 0x16: return vectored(fd, cpu.r[1], cpu.r[2], 0, 0);
    case 0x17: return vectored(fd, cpu.r[1], cpu.r[2], 1, 0);
  }
  return mkerr(0x1E6, "SWI &%X not known", num);
}

/* ------------------------------------------------------------------------------------------------ the Resolver */

/* The hostent given back: the one block in the RMA, overwritten by the next lookup, as the Resolver's own is. */
static uint32_t hostent_block;
#define HOSTENT_SIZE 512u

static err_t resolve(const char *name) {
  if (!*name) return mkerr(0x818041, "Host not found");
  struct addrinfo hints, *res = 0;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_CANONNAME;
  if (getaddrinfo(name, 0, &hints, &res) || !res) return mkerr(0x818041, "Host '%s' not found", name);
  if (!hostent_block) hostent_block = heap_alloc(RMA_BASE, HOSTENT_SIZE);
  if (!hostent_block) { freeaddrinfo(res); return mkerr(0x818041, "Host not found"); }
  /* hostent: name, aliases, type, length, addresses; then the lists and the text. */
  uint32_t h = hostent_block, aliases = h + 20, list = h + 24, addrs = list + 4 * 9, text = addrs + 4 * 8;
  int n = 0;
  for (struct addrinfo *a = res; a && n < 8; a = a->ai_next) {
    if (a->ai_family != AF_INET) continue;
    const struct sockaddr_in *sa = (const struct sockaddr_in *)a->ai_addr;
    int seen = 0;
    for (int j = 0; j < n; j++) { uint8_t was[4]; mem_read(was, addrs + 4 * (uint32_t)j, 4); if (!memcmp(was, &sa->sin_addr, 4)) seen = 1; }
    if (seen) continue;
    mem_write(addrs + 4 * (uint32_t)n, &sa->sin_addr, 4);
    mem_wr32(list + 4 * (uint32_t)n, addrs + 4 * (uint32_t)n);
    n++;
  }
  mem_wr32(list + 4 * (uint32_t)n, 0);
  const char *canon = res->ai_canonname && *res->ai_canonname ? res->ai_canonname : name;
  char t[HOSTENT_SIZE - 24 - 36 - 32]; snprintf(t, sizeof t, "%s", canon);
  mem_write(text, t, (uint32_t)strlen(t) + 1);
  freeaddrinfo(res);
  if (!n) return mkerr(0x818041, "Host '%s' not found", name);
  mem_wr32(h, text); mem_wr32(h + 4, aliases); mem_wr32(h + 8, AF_INET); mem_wr32(h + 12, 4); mem_wr32(h + 16, list);
  mem_wr32(aliases, 0);
  return 0;
}

err_t swi_resolver(uint32_t num) {
  uint32_t k = num & 63;
  if (k == 0 || k == 1) {                                         /* GetHostByName (the name in R1), GetHost (in R0) */
    char name[256]; mem_str(name, sizeof name, cpu.r[k ? 0 : 1], 0);
    err_t e = resolve(name);
    if (e) { cpu.r[1] = 0; return e; }
    cpu.r[0] = 0; cpu.r[1] = hostent_block;
    return 0;
  }
  if (k == 2) { cpu.r[0] = 0; cpu.r[1] = 0; return 0; }          /* GetCache: nothing cached here */
  if (k == 3) return 0;                                           /* CacheControl */
  return mkerr(0x818040, "Unknown Resolver SWI");
}
