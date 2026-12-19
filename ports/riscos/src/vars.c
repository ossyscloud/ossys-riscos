/* System variables, GSTrans, OS_SubstituteArgs and OS_EvaluateExpression. The task's own: never exported to
 * OSSys's environment.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

enum { VT_STRING = 0, VT_NUMBER = 1, VT_MACRO = 2, VT_EXPANDED = 3, VT_LITERAL = 4, VT_CODE = 16 };

typedef struct Var { char *name; uint32_t gname; int type; char *value; int len; struct Var *next; } Var;
static Var *vars;

/* What the applications' own !Boot files set, kept when the image was built (vars_lazy): as RISC OS has them once the
 * Filer has seen every application, without holding them all in the list every lookup walks. The file is read at the
 * first variable not found, and each variable is taken into the list when it is first asked for (by its name, by a
 * wildcard or by *Show); one unset or set before that is the program's, and the file's is never taken. */
typedef struct { char *name; int type; char *value; char used; } Lazy;
static Lazy *lazy; static int nlazy; static char *lazy_path; static int lazy_read;
/* Which names the file may hold: two bits of 4096 for each, made when the image is built (vars_lazy_filter) and given
 * in !Boot/Variables, read at every start anyway, so a name not among them never reads the file. */
static uint8_t lazy_filter[512]; static int have_filter;
static uint32_t name_hash(const char *s) { uint32_t h = 2166136261u; for (; *s; s++) h = (h ^ (uint8_t)tolower((unsigned char)*s)) * 16777619u; return h; }
static int may_hold(const char *name) {
  uint32_t h = name_hash(name), a = h & 4095, b = (h >> 12) & 4095;
  return (lazy_filter[a >> 3] >> (a & 7) & 1) && (lazy_filter[b >> 3] >> (b & 7) & 1);
}
int vars_lazy_filter(const char *path, FILE *out) {
  FILE *f = fopen(path, "r"); if (!f) return -1;
  uint8_t bits[512]; memset(bits, 0, sizeof bits);
  char line[1400];
  while (fgets(line, sizeof line, f)) {
    char *n = strchr(line, ' '); if (!n) continue;
    n++; n[strcspn(n, " \n")] = 0;
    uint32_t h = name_hash(n), a = h & 4095, b = (h >> 12) & 4095;
    bits[a >> 3] |= (uint8_t)(1 << (a & 7)); bits[b >> 3] |= (uint8_t)(1 << (b & 7));
  }
  fclose(f);
  fprintf(out, "#lazy ");
  for (int i = 0; i < 512; i++) fprintf(out, "%02x", bits[i]);
  fprintf(out, "\n");
  return 0;
}
static void set_raw(const char *name, int type, const char *value, int len);
static int lazy_cmp(const void *a, const void *b) { return strcasecmp(((const Lazy *)a)->name, ((const Lazy *)b)->name); }
void vars_lazy(const char *path) { free(lazy_path); lazy_path = path && *path ? strdup(path) : 0; lazy_read = 0; }
static Lazy *lazy_find(const char *name) {
  if (!lazy_path) return 0;
  if (!lazy_read && have_filter && *name && !may_hold(name)) return 0;
  if (!lazy_read) {
    lazy_read = 1;
    FILE *f = fopen(lazy_path, "r");
    char line[1400];
    while (f && fgets(line, sizeof line, f)) {
      line[strcspn(line, "\n")] = 0;
      char *n = strchr(line, ' '); if (!n) continue;
      *n++ = 0;
      char *v = strchr(n, ' '); if (!v) continue;
      *v++ = 0;
      lazy = realloc(lazy, sizeof *lazy * (size_t)(nlazy + 1));
      lazy[nlazy++] = (Lazy){ strdup(n), atoi(line), strdup(v), 0 };
    }
    if (f) fclose(f);
    qsort(lazy, (size_t)nlazy, sizeof *lazy, lazy_cmp);
  }
  Lazy key = { (char *)name, 0, 0, 0 };
  return nlazy ? bsearch(&key, lazy, (size_t)nlazy, sizeof *lazy, lazy_cmp) : 0;
}
static int quiet;                /* (a variable taken from a file of the image's: no change of the session's) */
static void lazy_take_one(Lazy *l) {
  l->used = 1; quiet++;
  if (l->type == 1) { int32_t n = (int32_t)strtol(l->value, 0, 10); set_raw(l->name, 1, (char *)&n, 4); }
  else set_raw(l->name, l->type == 2 ? 2 : 0, l->value, (int)strlen(l->value));
  quiet--;
}

static Var *find(const char *name) {
  for (Var *v = vars; v; v = v->next) if (!strcasecmp(v->name, name)) return v;
  Lazy *l = lazy_find(name);
  if (l && !l->used) { lazy_take_one(l); for (Var *v = vars; v; v = v->next) if (!strcasecmp(v->name, name)) return v; }
  return 0;
}

/* Wildcards: * any run, # any one character. */
static int wild(const char *pat, const char *s) {
  if (!*pat) return !*s;
  if (*pat == '*') { for (;; s++) { if (wild(pat + 1, s)) return 1; if (!*s) return 0; } }
  if (!*s) return 0;
  if (*pat != '#' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
  return wild(pat + 1, s + 1);
}

/* The file's variables a name or a pattern (none: all) asks for, taken before the list is walked. */
static void lazy_take(const char *pat) {
  if (!lazy_path) return;
  if (pat && *pat && !strpbrk(pat, "*#")) { find(pat); return; }
  lazy_find("");                                            /* (read, whatever the filter says) */
  for (int i = 0; i < nlazy; i++) if (!lazy[i].used && (!pat || !*pat || wild(pat, lazy[i].name))) lazy_take_one(&lazy[i]);
}

static void set_raw(const char *name, int type, const char *value, int len) {
  Var *v = 0;
  for (Var *w = vars; w; w = w->next) if (!strcasecmp(w->name, name)) { v = w; break; }
  if (!v) { Lazy *l = lazy_find(name); if (l) l->used = 1; }
  if (!v) {
    v = calloc(1, sizeof *v); v->name = strdup(name);
    uint32_t n = (uint32_t)strlen(name) + 1;
    v->gname = heap_alloc(SYSHEAP_BASE, n);
    if (v->gname) mem_write(v->gname, name, n);
    /* Kept sorted, as RISC OS lists them. */
    Var **p = &vars; while (*p && strcasecmp((*p)->name, name) < 0) p = &(*p)->next;
    v->next = *p; *p = v;
  }
  else if (v->type == type && v->len == len && !memcmp(v->value, value, (size_t)len)) return;   /* (no change) */
  free(v->value);
  v->type = type; v->value = malloc((size_t)len + 1); memcpy(v->value, value, (size_t)len); v->value[len] = 0; v->len = len;
  if (shared_recording && !quiet) shared_var(name, type, value, len);
}

/* A variable another task of the session set (shared.c). */
void vars_take(const char *name, int type, const char *value, int len) { set_raw(name, type, value, len); }

static void unset(const char *name) {
  Lazy *l = lazy_find(name); if (l) l->used = 1;
  for (Var **p = &vars; *p; p = &(*p)->next) if (!strcasecmp((*p)->name, name)) {
    Var *v = *p; *p = v->next;
    if (shared_recording) shared_unset(v->name);
    if (v->gname) heap_free(SYSHEAP_BASE, v->gname);
    free(v->name); free(v->value); free(v); return;
  }
}

/* A code variable's value, made when read. */
static int code_value(const Var *v, char *out, int size) {
  time_t t = time(0); struct tm tm; localtime_r(&t, &tm);
  if (!strcasecmp(v->name, "Sys$Time")) return snprintf(out, (size_t)size, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
  if (!strcasecmp(v->name, "Sys$Date")) return (int)strftime(out, (size_t)size, "%a,%d %b", &tm);
  if (!strcasecmp(v->name, "Sys$Year")) return snprintf(out, (size_t)size, "%d", tm.tm_year + 1900);
  /* The name servers: in OSSys the Net module's own, which answers DNS datagrams at 127.0.0.53 (the reach has no
   * /etc); on the machine, its resolv.conf's. */
  if (!strcasecmp(v->name, "Inet$Resolvers")) {
#ifdef __wasm__
    return snprintf(out, (size_t)size, "127.0.0.53");
#else
    int o = 0; char line[256]; FILE *f = fopen("/etc/resolv.conf", "r");
    if (f) {
      while (fgets(line, sizeof line, f) && o < size - 1) {
        char a[64]; if (sscanf(line, " nameserver %63s", a) == 1 && !strchr(a, ':')) o += snprintf(out + o, (size_t)(size - o), "%s%s", o ? " " : "", a);
      }
      fclose(f);
    }
    return o < size ? o : size - 1;
#endif
  }
  return snprintf(out, (size_t)size, "%s", v->value);
}

/* The value of a variable as text: numbers in decimal, macros translated when expand is set. */
static int value_of(const Var *v, char *out, int size, int expand) {
  if (v->type == VT_NUMBER) { int32_t n; memcpy(&n, v->value, 4); return snprintf(out, (size_t)size, "%d", n); }
  if (v->type == VT_CODE) return code_value(v, out, size);
  if (v->type == VT_MACRO && expand) { int len = 0; if (gstrans(v->value, out, size, 0, &len)) len = 0; return len; }
  int n = v->len < size - 1 ? v->len : size - 1;
  memcpy(out, v->value, (size_t)n); out[n] = 0; return n;
}

const char *vars_get(const char *name, int expand) {
  static char buf[1024];
  Var *v = find(name);
  if (!v) return 0;
  value_of(v, buf, sizeof buf, expand);
  return buf;
}

err_t vars_set(const char *name, const char *value, int type) {
  if (type == VT_NUMBER) { int32_t n = (int32_t)strtol(value, 0, 10); set_raw(name, VT_NUMBER, (char *)&n, 4); return 0; }
  if (type == VT_STRING) {
    char out[1024]; int len;
    err_t e = gstrans(value, out, sizeof out, 0, &len); if (e) return e;
    set_raw(name, VT_STRING, out, len); return 0;
  }
  set_raw(name, type == VT_LITERAL ? VT_STRING : type, value, (int)strlen(value));
  return 0;
}

/* ------------------------------------------------------------------------------------------------ GSTrans */

err_t gstrans(const char *in, char *out, int size, int flags, int *lenp) {
  int o = 0, depth = 0;
  const char *p = in;
  while (*p == ' ') p++;
  int quoted = 0;
  if (*p == '"' && !(flags & 0x80000000)) { quoted = 1; p++; }
  for (; *p; p++) {
    if (o >= size - 1) return mkerr(0x1E4, "Buffer overflow");
    char c = *p;
    if (quoted && c == '"') {
      if (p[1] == '"') { out[o++] = '"'; p++; continue; }
      break;
    }
    if ((flags & 0x20000000) && c == ' ' && !quoted) break;
    if (c == '|' && !(flags & 0x40000000)) {
      char d = *++p;
      if (!d) return mkerr(0xFD, "Bad string");
      if (d == '!') { char e = *++p; if (!e) return mkerr(0xFD, "Bad string");
        if (e == '|') { char f = *++p; e = f == '?' ? 127 : f == '|' ? '|' : (char)(f & 31); }
        out[o++] = (char)(e | 0x80); continue; }
      if (d == '?') out[o++] = 127;
      else if (d == '|' || d == '"' || d == '<') out[o++] = d;
      else if (d >= '@' && d <= '~') out[o++] = (char)(d & 31);
      else out[o++] = d;
      continue;
    }
    if (c == '<') {
      const char *end = strchr(p + 1, '>');
      if (end && end - p - 1 < 255 && end > p + 1) {
        char name[256]; memcpy(name, p + 1, (size_t)(end - p - 1)); name[end - p - 1] = 0;
        int ok = 1; for (char *q = name; *q; q++) if (*q <= ' ') ok = 0;
        if (ok) {
          if (isdigit((unsigned char)name[0]) || (name[0] == '&' && name[1])) {
            long v = name[0] == '&' ? strtol(name + 1, 0, 16) : strtol(name, 0, 10);
            out[o++] = (char)v; p = end; continue;
          }
          Var *v = find(name);
          if (v) {
            char val[1024]; int n;
            if (v->type == VT_MACRO && depth < 16) { depth++; err_t e = gstrans(v->value, val, sizeof val, 0, &n); depth--; if (e) return e; }
            else n = value_of(v, val, sizeof val, 0);
            if (o + n >= size) return mkerr(0x1E4, "Buffer overflow");
            memcpy(out + o, val, (size_t)n); o += n;
          }
          p = end; continue;
        }
      }
    }
    out[o++] = c;
  }
  out[o] = 0;
  if (lenp) *lenp = o;
  return 0;
}

/* OS_SubstituteArgs: %0-%9 and %*0-%*9 in a template from the words of args; the rest appended when the
 * template names none (unless asked not to). */
static err_t substitute(const char *args, const char *tmpl, char *out, int size, int append) {
  const char *word[10]; int wlen[10]; const char *rest[10]; int nw = 0;
  const char *p = args;
  while (nw < 10) {
    while (*p == ' ') p++;
    rest[nw] = p;
    if (!*p || (unsigned char)*p < 32) { word[nw] = p; wlen[nw] = 0; nw++; continue; }
    const char *st = p;
    if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
    else while ((unsigned char)*p > ' ') p++;
    word[nw] = st; wlen[nw] = (int)(p - st); nw++;
  }
  int o = 0, highest = -1;
  for (const char *t = tmpl; *t && (unsigned char)*t >= 32; t++) {
    /* (In an Obey file %% is a %: !Boot files write %%*0 into an alias, for its own arguments.) */
    if ((append & 2) && *t == '%' && t[1] == '%') { if (o >= size - 1) return mkerr(0x1E4, "Buffer overflow"); out[o++] = '%'; t++; continue; }
    if (*t == '%' && (isdigit((unsigned char)t[1]) || (t[1] == '*' && isdigit((unsigned char)t[2])))) {
      if (t[1] == '*') {
        int k = t[2] - '0'; const char *r = rest[k]; int n = 0; while ((unsigned char)r[n] >= 32) n++;
        if (o + n >= size) return mkerr(0x1E4, "Buffer overflow");
        memcpy(out + o, r, (size_t)n); o += n; highest = 9; t += 2; continue;
      }
      int k = t[1] - '0';
      if (o + wlen[k] >= size) return mkerr(0x1E4, "Buffer overflow");
      memcpy(out + o, word[k], (size_t)wlen[k]); o += wlen[k]; if (k > highest) highest = k; t++; continue;
    }
    if (o >= size - 1) return mkerr(0x1E4, "Buffer overflow");
    out[o++] = *t;
  }
  if ((append & 1) && highest < 9) {
    const char *r = rest[highest + 1 < 10 ? highest + 1 : 9];
    int n = 0; while ((unsigned char)r[n] >= 32) n++;
    if (n) { if (o + n + 1 >= size) return mkerr(0x1E4, "Buffer overflow"); out[o++] = ' '; memcpy(out + o, r, (size_t)n); o += n; }
  }
  out[o] = 0;
  return 0;
}
err_t substitute_args(const char *args, const char *tmpl, char *out, int size) { return substitute(args, tmpl, out, size, 1); }
err_t substitute_obey(const char *args, const char *tmpl, char *out, int size) { return substitute(args, tmpl, out, size, 2); }   /* (nothing appended: an Obey line takes what it names) */

/* ------------------------------------------------------------------------------------------------ expressions */

typedef struct { const char *p; char err[64]; } Ex;
typedef struct { int is_str; int32_t n; char s[256]; } Val;

static void skip(Ex *x) { while (*x->p == ' ') x->p++; }
static int expr(Ex *x, Val *v, int prec);

static int atom(Ex *x, Val *v) {
  skip(x);
  const char *p = x->p;
  if (*p == '(') { x->p++; if (!expr(x, v, 0)) return 0; skip(x); if (*x->p != ')') { strcpy(x->err, "Missing )"); return 0; } x->p++; return 1; }
  /* A string is GSTransed (its <variables> expanded, "" a quote; no | escapes), as RISC OS's evaluator does. */
  if (*p == '"') {
    const char *st = p++;
    while (*p && !(*p == '"' && p[1] != '"')) p += *p == '"' ? 2 : 1;
    if (*p != '"') { strcpy(x->err, "Missing \""); return 0; }
    char raw[1024]; size_t n = (size_t)(p - st) + 1; if (n > sizeof raw - 1) n = sizeof raw - 1;
    memcpy(raw, st, n); raw[n] = 0;
    int len; if (gstrans(raw, v->s, sizeof v->s, 0x40000000, &len)) { strcpy(x->err, "String too long"); return 0; }
    v->is_str = 1; x->p = p + 1; return 1;
  }
  if (*p == '-') { x->p++; if (!atom(x, v) || v->is_str) { strcpy(x->err, "Type mismatch"); return 0; } v->n = -v->n; return 1; }
  if (*p == '+') { x->p++; return atom(x, v); }
  /* NOT, LEN, STR and VAL are operators only as words of their own: a variable's name may start with one (StrED$Vsn). */
  size_t word = strcspn(p, " +-*/=<>()\"");
  if (word == 3 && !strncasecmp(p, "NOT", 3)) { x->p += 3; if (!atom(x, v) || v->is_str) { strcpy(x->err, "Type mismatch"); return 0; } v->n = ~v->n; return 1; }
  if (word == 3 && !strncasecmp(p, "LEN", 3)) { x->p += 3; if (!atom(x, v) || !v->is_str) { strcpy(x->err, "Type mismatch"); return 0; } v->n = (int32_t)strlen(v->s); v->is_str = 0; return 1; }
  if (word == 3 && !strncasecmp(p, "STR", 3)) { x->p += 3; if (!atom(x, v) || v->is_str) { strcpy(x->err, "Type mismatch"); return 0; } snprintf(v->s, sizeof v->s, "%d", v->n); v->is_str = 1; return 1; }
  if (word == 3 && !strncasecmp(p, "VAL", 3)) { x->p += 3; if (!atom(x, v) || !v->is_str) { strcpy(x->err, "Type mismatch"); return 0; } v->n = (int32_t)strtol(v->s, 0, 10); v->is_str = 0; return 1; }
  if (*p == '&' || isdigit((unsigned char)*p)) {
    char *end;
    if (*p == '&') v->n = (int32_t)strtoul(p + 1, &end, 16);
    else {
      v->n = (int32_t)strtoul(p, &end, 10);
      if (*end == '_') v->n = (int32_t)strtoul(end + 1, &end, v->n);
    }
    v->is_str = 0; x->p = end; return 1;
  }
  /* A bare word: a variable's value, or the word itself as a string. */
  int o = 0; while (*p && *p != ' ' && !strchr("+-*/=<>()", *p) && o < 255) v->s[o++] = *p++;
  v->s[o] = 0; x->p = p;
  const char *val = vars_get(v->s, 1);
  if (val) {
    char *end; long n = strtol(val, &end, 10);
    if (*val && !*end) { v->n = (int32_t)n; v->is_str = 0; } else { snprintf(v->s, sizeof v->s, "%s", val); v->is_str = 1; }
  } else v->is_str = 1;
  return 1;
}

static const struct { const char *op; int prec; } ops[] = {
  { "OR", 1 }, { "EOR", 1 }, { "AND", 2 }, { "<>", 3 }, { "<=", 3 }, { ">=", 3 }, { ">>>", 4 }, { "<<", 4 }, { ">>", 4 },
  { "=", 3 }, { "<", 3 }, { ">", 3 }, { "+", 5 }, { "-", 5 }, { "*", 6 }, { "/", 6 }, { "MOD", 6 }, { "RIGHT", 6 }, { "LEFT", 6 }, { 0, 0 },
};

static int expr(Ex *x, Val *v, int prec) {
  if (!atom(x, v)) return 0;
  for (;;) {
    skip(x);
    int k = -1;
    for (int i = 0; ops[i].op; i++) if (!strncasecmp(x->p, ops[i].op, strlen(ops[i].op))) { k = i; break; }
    if (k < 0 || ops[k].prec <= prec) return 1;
    x->p += strlen(ops[k].op);
    Val r; memset(&r, 0, sizeof r);
    if (!expr(x, &r, ops[k].prec)) return 0;
    const char *op = ops[k].op;
    if (op[0] == 'R' || op[0] == 'L') {                     /* string RIGHT n, string LEFT n: its last or first n characters */
      if (!v->is_str || r.is_str) { strcpy(x->err, "Type mismatch"); return 0; }
      size_t l = strlen(v->s), n = r.n < 0 ? 0 : (size_t)r.n < l ? (size_t)r.n : l;
      if (op[0] == 'R') memmove(v->s, v->s + l - n, n + 1); else v->s[n] = 0;
      continue;
    }
    if (v->is_str != r.is_str) {
      /* A number and a string: the string as a number, where it is one (If Var = "0", Var set by SetEval). */
      Val *s = v->is_str ? v : &r; char *end; long n = strtol(s->s, &end, 10);
      if (!*s->s || *end) { strcpy(x->err, "Type mismatch"); return 0; }
      s->n = (int32_t)n; s->is_str = 0;
    }
    if (v->is_str || r.is_str) {
      int c = strcmp(v->s, r.s);
      if (!strcmp(op, "+")) { size_t l = strlen(v->s); snprintf(v->s + l, sizeof v->s - l, "%s", r.s); continue; }
      int res = !strcmp(op, "=") ? c == 0 : !strcmp(op, "<>") ? c != 0 : !strcmp(op, "<") ? c < 0 : !strcmp(op, ">") ? c > 0 : !strcmp(op, "<=") ? c <= 0 : !strcmp(op, ">=") ? c >= 0 : -2;
      if (res == -2) { strcpy(x->err, "Type mismatch"); return 0; }
      v->is_str = 0; v->n = res ? -1 : 0; continue;
    }
    int32_t a = v->n, b = r.n;
    if (!strcmp(op, "+")) v->n = (int32_t)((uint32_t)a + (uint32_t)b);
    else if (!strcmp(op, "-")) v->n = (int32_t)((uint32_t)a - (uint32_t)b);
    else if (!strcmp(op, "*")) v->n = (int32_t)((uint32_t)a * (uint32_t)b);
    else if (!strcmp(op, "/") || !strcasecmp(op, "MOD")) { if (!b) { strcpy(x->err, "Division by zero"); return 0; } v->n = op[0] == '/' ? a / b : a % b; }
    else if (!strcmp(op, "=")) v->n = a == b ? -1 : 0;
    else if (!strcmp(op, "<>")) v->n = a != b ? -1 : 0;
    else if (!strcmp(op, "<")) v->n = a < b ? -1 : 0;
    else if (!strcmp(op, ">")) v->n = a > b ? -1 : 0;
    else if (!strcmp(op, "<=")) v->n = a <= b ? -1 : 0;
    else if (!strcmp(op, ">=")) v->n = a >= b ? -1 : 0;
    else if (!strcasecmp(op, "AND")) v->n = a & b;
    else if (!strcasecmp(op, "OR")) v->n = a | b;
    else if (!strcasecmp(op, "EOR")) v->n = a ^ b;
    else if (!strcmp(op, "<<")) v->n = (int32_t)((uint32_t)a << (b & 31));
    else if (!strcmp(op, ">>")) v->n = a >> (b & 31);
    else v->n = (int32_t)((uint32_t)a >> (b & 31));
  }
}

err_t eval_expression(const char *e, int *is_string, int32_t *value, char *str, int size) {
  /* Outside quoted strings, <variable> is replaced by its value first, as RISC OS's evaluator reads the unquoted parts
   * with OS_GSRead (no quote or | processing): SetEval Ver <Other$Ver>. A < with no name and > after it stays an
   * operator. */
  char pre[1024]; int o = 0, inq = 0;
  for (const char *p = e; *p && (unsigned char)*p >= 32; p++) {
    if (o >= (int)sizeof pre - 1) return mkerr(0x1E4, "Buffer overflow");
    if (*p == '"') inq = !inq;
    if (!inq && *p == '<') {
      const char *end = strchr(p + 1, '>');
      if (end && end > p + 1 && end - p - 1 < 255 && !memchr(p + 1, ' ', (size_t)(end - p - 1)) && !memchr(p + 1, '"', (size_t)(end - p - 1))) {
        char ref[260]; int n = (int)(end - p) + 1; memcpy(ref, p, (size_t)n); ref[n] = 0;
        char val[1024]; int len; err_t er = gstrans(ref, val, sizeof val, 0xC0000000, &len); if (er) return er;
        if (o + len >= (int)sizeof pre) return mkerr(0x1E4, "Buffer overflow");
        memcpy(pre + o, val, (size_t)len); o += len; p = end; continue;
      }
    }
    pre[o++] = *p;
  }
  pre[o] = 0;
  Ex x = { pre, "" }; Val v; memset(&v, 0, sizeof v);
  if (!expr(&x, &v, 0)) return mkerr(0x1E5, "%s", x.err[0] ? x.err : "Bad expression");
  skip(&x);
  if (*x.p && (unsigned char)*x.p >= 32) return mkerr(0x1E5, "Bad expression");
  *is_string = v.is_str; *value = v.n;
  if (v.is_str) snprintf(str, (size_t)size, "%s", v.s);
  return 0;
}

/* ------------------------------------------------------------------------------------------------ the SWIs */

static char gs_buf[1024]; static int gs_len;

err_t swi_vars(uint32_t n) {
  switch (n) {
    case 0x23: {                                             /* OS_ReadVarVal */
      char name[256]; mem_str(name, sizeof name, cpu.r[0], 0);
      uint32_t ctx = cpu.r[3];
      if (!ctx) lazy_take(name);
      Var *v = vars;
      if (ctx) { char cn[256]; mem_str(cn, sizeof cn, ctx, 1); for (; v; v = v->next) if (!strcasecmp(v->name, cn)) { v = v->next; break; } }
      for (; v; v = v->next) if (wild(name, v->name)) break;
      if (verbose > 1) fprintf(stderr, "[var]  %s%s\n", name, v ? "" : " (unset)");
      /* (R3 0 as well: the end of an enumeration, which UnixLib's environment reader waits for) */
      if (!v) { cpu.r[2] = 0; cpu.r[3] = 0; return mkerr(0x124, "System variable '%s' not found", name); }
      char val[1024]; int len;
      /* Sys$ReturnCode and Sys$RCLimit are the kernel's code variables, read as decimal text whatever is asked: the C
       * library's exit reads the limit so, and took "\0\1\0\0" for a limit of 0 ("Return code too large"). */
      int expand = cpu.r[4] == 3 || (v->type == VT_NUMBER && (!strcasecmp(v->name, "Sys$ReturnCode") || !strcasecmp(v->name, "Sys$RCLimit")));
      if (v->type == VT_NUMBER && !expand) { memcpy(val, v->value, 4); len = 4; }
      else len = value_of(v, val, sizeof val, expand);
      cpu.r[3] = v->gname;
      cpu.r[4] = v->type == VT_CODE ? VT_STRING : (expand && v->type == VT_NUMBER) ? VT_STRING : (uint32_t)v->type;
      if ((int32_t)cpu.r[2] < 0) { cpu.r[2] = (uint32_t)~len; return mkerr(0x1E4, "Buffer overflow"); }
      if ((uint32_t)len > cpu.r[2]) { cpu.r[2] = (uint32_t)~len; return mkerr(0x1E4, "Buffer overflow"); }
      mem_write(cpu.r[1], val, (uint32_t)len);
      cpu.r[2] = (uint32_t)len;
      return 0;
    }
    case 0x24: {                                             /* OS_SetVarVal */
      char name[256]; mem_str(name, sizeof name, cpu.r[0], 0);
      int32_t len = (int32_t)cpu.r[2]; uint32_t type = cpu.r[4];
      if (len < 0) {                                         /* delete (wildcards allowed) */
        lazy_take(name);
        Var *v = vars; for (; v; v = v->next) if (wild(name, v->name)) break;
        if (!v) return mkerr(0x124, "System variable '%s' not found", name);
        cpu.r[3] = v->gname; unset(v->name); return 0;
      }
      if (type == VT_CODE) { set_raw(name, VT_CODE, "", 0); return 0; }
      char val[1024];
      if (type == VT_NUMBER) { int32_t v = (int32_t)mem_rd32(cpu.r[1]); set_raw(name, VT_NUMBER, (char *)&v, 4); return 0; }
      if (type == VT_LITERAL) {
        if (len > 1023) len = 1023;
        mem_read(val, cpu.r[1], (uint32_t)len); val[len] = 0;
      } else len = mem_str(val, sizeof val, cpu.r[1], 0);   /* the others run to a control character; R2 is not read */
      if (type == VT_STRING) { char out[1024]; int l; err_t e = gstrans(val, out, sizeof out, 0, &l); if (e) return e; set_raw(name, VT_STRING, out, l); }
      else if (type == VT_EXPANDED) {
        int is_str; int32_t v; char s[256];
        err_t e = eval_expression(val, &is_str, &v, s, sizeof s); if (e) return e;
        if (is_str) set_raw(name, VT_STRING, s, (int)strlen(s)); else set_raw(name, VT_NUMBER, (char *)&v, 4);
      }
      else set_raw(name, type == VT_MACRO ? VT_MACRO : VT_STRING, val, (int)strlen(val));
      return 0;
    }
    case 0x25: {                                             /* OS_GSInit */
      char in[1024]; mem_str(in, sizeof in, cpu.r[0], 0);
      err_t e = gstrans(in, gs_buf, sizeof gs_buf, (int)(cpu.r[2] & 0xE0000000u), &gs_len); if (e) return e;
      cpu.r[2] = 0; cpu.r[1] = 0;
      return 0;
    }
    case 0x26: {                                             /* OS_GSRead */
      int i = (int)(cpu.r[2] & 0xFFFF);
      if (i >= gs_len) { cpu.r[1] = 13; cpu.cpsr |= PSR_C; return 0; }
      cpu.r[1] = (uint8_t)gs_buf[i]; cpu.r[2] = (uint32_t)(i + 1); cpu.cpsr &= ~PSR_C;
      return 0;
    }
    case 0x27: {                                             /* OS_GSTrans */
      char in[1024], out[1024]; int len;
      mem_str(in, sizeof in, cpu.r[0], 0);
      uint32_t size = cpu.r[2] & 0x1FFFFFFF;
      err_t e = gstrans(in, out, sizeof out, (int)(cpu.r[2] & 0xE0000000u), &len); if (e) return e;
      if ((uint32_t)len >= size) { cpu.cpsr |= PSR_C; len = (int)size; } else cpu.cpsr &= ~PSR_C;
      mem_write(cpu.r[1], out, (uint32_t)len);
      if ((uint32_t)len < size) mem_wr8(cpu.r[1] + (uint32_t)len, 0);
      cpu.r[2] = (uint32_t)len;
      return 0;
    }
    case 0x2D: {                                             /* OS_EvaluateExpression */
      char in[1024]; mem_str(in, sizeof in, cpu.r[0], 0);
      int is_str; int32_t v; char s[256];
      err_t e = eval_expression(in, &is_str, &v, s, sizeof s); if (e) return e;
      if (is_str) { uint32_t l = (uint32_t)strlen(s); if (l > cpu.r[2]) return mkerr(0x1E4, "Buffer overflow"); mem_write(cpu.r[1], s, l); cpu.r[1] = 1; cpu.r[2] = l; }
      else { cpu.r[1] = 0; cpu.r[2] = (uint32_t)v; }
      return 0;
    }
    case 0x43: case 0x7E: {                                  /* OS_SubstituteArgs */
      char args[1024], tmpl[1024], out[1024];
      mem_str(args, sizeof args, cpu.r[0] & 0x7FFFFFFF, 0);
      uint32_t tl = cpu.r[4] < 1023 ? cpu.r[4] : 1023; mem_read(tmpl, cpu.r[3], tl); tmpl[tl] = 0;
      int append = n == 0x43 ? !(cpu.r[0] & 0x80000000u) : !(cpu.r[5] & 0x80000000u);
      err_t e = substitute(args, tmpl, out, sizeof out, append); if (e) return e;
      uint32_t l = (uint32_t)strlen(out);
      if (l + 1 > cpu.r[2]) return mkerr(0x1E4, "Buffer overflow");
      mem_write(cpu.r[1], out, l); mem_wr8(cpu.r[1] + l, 13);
      cpu.r[2] = l + 1;
      return 0;
    }
  }
  return mkerr(0x1E6, "SWI &%X not known", n);
}

/* *Show: every variable matching, as RISC OS lists them. */
void vars_show(const char *pat, void (*out)(const char *)) {
  lazy_take(pat);
  for (Var *v = vars; v; v = v->next) {
    if (pat && *pat && !wild(pat, v->name)) continue;
    char line[1200], val[1024];
    if (v->type == VT_NUMBER) { value_of(v, val, sizeof val, 0); snprintf(line, sizeof line, "%s(Number) : %s", v->name, val); }
    else if (v->type == VT_MACRO) snprintf(line, sizeof line, "%s(Macro) : %s", v->name, v->value);
    else { value_of(v, val, sizeof val, 0); snprintf(line, sizeof line, "%s : %s", v->name, val); }
    out(line);
  }
}

void vars_unset(const char *name) { unset(name); }

void vars_init(void) {
  set_raw("Sys$Time", VT_CODE, "", 0);
  set_raw("Sys$Date", VT_CODE, "", 0);
  set_raw("Sys$Year", VT_CODE, "", 0);
  set_raw("Inet$Resolvers", VT_CODE, "", 0);                  /* (as RISC OS's Internet configuration sets it) */
  vars_set("Sys$DateFormat", "%24:%mi:%se %dy-%m3-%ce%yr", VT_LITERAL);
  vars_set("Sys$ReturnCode", "0", VT_NUMBER);
  vars_set("Sys$RCLimit", "256", VT_NUMBER);
  vars_set("Run$Path", ",%.", VT_LITERAL);
  vars_set("File$Path", "", VT_LITERAL);
  vars_set("Alias$@RunType_FFB", "BASIC -quit \"%0\" %*1", VT_LITERAL);
  vars_set("Alias$@LoadType_FFB", "BASIC -load \"%0\" %*1", VT_LITERAL);
  vars_set("Alias$@RunType_FEB", "Obey %*0", VT_LITERAL);
  vars_set("Alias$@RunType_FFA", "RMRun %*0", VT_LITERAL);
  vars_set("Alias$@RunType_FFF", "Type %*0", VT_LITERAL);
  vars_set("Alias$.", "Cat %*0", VT_LITERAL);
  vars_set("File$Type_FFF", "Text", VT_LITERAL);
  vars_set("File$Type_FFB", "BASIC", VT_LITERAL);
  vars_set("File$Type_FEB", "Obey", VT_LITERAL);
  /* What RISC OS 5's boot sequence (BootVars) sets, for run files that choose their resources by it. */
  vars_set("Boot$OSVersion", "530", VT_LITERAL);
  vars_set("File$Type_FF8", "Absolute", VT_LITERAL);
  vars_set("File$Type_FFA", "Module", VT_LITERAL);
  vars_set("File$Type_FFD", "Data", VT_LITERAL);
  vars_set("File$Type_FFC", "Utility", VT_LITERAL);
  vars_set("File$Type_A91", "Archive", VT_LITERAL);
  vars_set("File$Type_FAF", "HTML", VT_LITERAL);
  /* Choices and scrap: choices beside OSSys's own under /home/!Boot/Choices, one
   * directory a system; scrap files where every task (each its own process) finds them. Both are made on first
   * write (files.c). RISCOS_CHOICES and RISCOS_SCRAP move them (the tests do). */
  const char *ch = getenv("RISCOS_CHOICES"), *sc = getenv("RISCOS_SCRAP");
  if (!ch || !*ch) ch = "/home/!Boot/Choices/emulators/RISCOS";
  if (!sc || !*sc) sc = "/tmp/riscos-scrap";
  fs_set_areas(ch, sc);
  char v[1200];
  size_t rl = strlen(fs_root);
  if (rl && !strncmp(ch, fs_root, rl) && ch[rl] == '/') {     /* under $: a RISC OS name */
    int o = snprintf(v, sizeof v, "$");
    for (const char *q = ch + rl; *q && o < (int)sizeof v - 2; q++) v[o++] = *q == '/' ? '.' : *q == '.' ? '/' : *q;
    v[o] = 0;
  } else snprintf(v, sizeof v, "Unix:%s", ch);
  vars_set("Choices$Write", v, VT_LITERAL);
  size_t vl = strlen(v); snprintf(v + vl, sizeof v - vl, "."); vars_set("Choices$Path", v, VT_LITERAL);
  snprintf(v, sizeof v, "Unix:%s", sc); vars_set("Wimp$ScrapDir", v, VT_LITERAL);
  snprintf(v, sizeof v, "Unix:%s.ScrapFile", sc); vars_set("Wimp$Scrap", v, VT_LITERAL);
  /* Where fonts are found, as RISC OS has it from its start with the ROM's fonts alone: applications' run files
   * ask for it ("!Fonts not found" without) before anything has started the FontManager, which would set it. */
  vars_set("Font$Path", "Resources:$.Fonts.", VT_LITERAL);
}

/* RISC OS's variables are the whole machine's; here each task, a process, has its own. A task started by another
 * (Wimp_StartTask) is handed the starter's, as they are then, through a host file the new process reads and removes:
 * "<App$Dir>.Engines.!Helper" and the helper's own use of the starter's variables work as on RISC OS. Code variables
 * stay behind (their code is the starter's). */
int vars_save(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) return -1;
  for (Var *v = vars; v; v = v->next)
    if (v->type != VT_CODE) { fprintf(f, "%d %d %s\n", v->type, v->len, v->name); fwrite(v->value, 1, (size_t)v->len, f); fputc('\n', f); }
  return fclose(f);
}

void vars_load(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return;
  unlink(path);
  int type, len; char name[256];
  while (fscanf(f, "%d %d %255[^\n]", &type, &len, name) == 3 && fgetc(f) == '\n' && len >= 0 && len < (1 << 20)) {
    char *val = malloc((size_t)len + 1);
    if (!val || fread(val, 1, (size_t)len, f) != (size_t)len || fgetc(f) != '\n') { free(val); break; }
    set_raw(name, type, val, len);
    free(val);
  }
  fclose(f);
}

/* Variables as text, a line each, "<type> <name> <value>" (code variables left out, and one whose value holds a line's
 * end named alone, "#held <name>", which is not read back: the build still sees that it was set, an alias of a file
 * type whose command is several lines among them): what the build's run of the resources' boot files left (riscos
 * -vars), and those set from it at a start. */
int vars_save_text(const char *path) {
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  char val[1024];
  for (Var *v = vars; v; v = v->next) {
    if (v->type == VT_CODE) continue;
    /* (A macro naming Obey$Dir, as *FontInstall <Obey$Dir>. leaves Font$Path, is kept as its value now: Obey$Dir is
     * the Obey file's that set it, and is another's by the time the variables are read again.) */
    int now = 0;
    if (v->type == VT_MACRO) for (const char *p = v->value; *p && !now; p++) now = !strncasecmp(p, "<Obey$Dir>", 10);
    value_of(v, val, sizeof val, now);
    if (strchr(v->name, ' ')) continue;
    if (strchr(val, '\n') || strchr(val, '\r')) { fprintf(f, "#held %s\n", v->name); continue; }
    fprintf(f, "%d %s %s\n", now ? VT_STRING : v->type, v->name, val);
  }
  return fclose(f);
}

void vars_load_text(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return;
  char line[1400];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\n")] = 0;
    if (!strncmp(line, "#lazy ", 6) && strlen(line) == 6 + 1024) {
      for (int i = 0; i < 512; i++) { unsigned x; sscanf(line + 6 + 2 * i, "%2x", &x); lazy_filter[i] = (uint8_t)x; }
      have_filter = 1; continue;
    }
    char *name = strchr(line, ' '); if (!name) continue;
    *name++ = 0;
    char *val = strchr(name, ' '); if (!val) continue;
    *val++ = 0;
    int type = atoi(line);
    if (type == VT_NUMBER) vars_set(name, val, VT_NUMBER);
    else set_raw(name, type == VT_MACRO ? VT_MACRO : VT_STRING, val, (int)strlen(val));
  }
  fclose(f);
}
