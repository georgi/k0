/* k0_rt.h - K0 runtime. Every lowered K0 program includes this file once.
 * Compile the emitted C with -fwrapv on GCC/Clang (signed overflow wraps). */
#ifndef K0_RT_H
#define K0_RT_H
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef K0_MAX_DEPTH
#define K0_MAX_DEPTH 10000
#endif
#define K0_TRAP_EXIT 3

/* ---- strings (fat pointer) ---- */
typedef struct { const char* ptr; int64_t len; } K0_Str;
#define K0_STR(lit) ((K0_Str){ (lit), (int64_t)sizeof(lit) - 1 })

/* ---- shadow call stack and traps ---- */
typedef struct { const char* fn; int line; } K0_Frame;
static K0_Frame k0_stack[K0_MAX_DEPTH];

static void k0_json_str(FILE* f, const char* s, int64_t n) {
  for (int64_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
    else if (c < 0x20) fprintf(f, "\\u%04x", c);
    else fputc(c, f);
  }
}

static void k0_trap(const char* kind, int d, int line, const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  fflush(stdout);
  if (d >= K0_MAX_DEPTH) d = K0_MAX_DEPTH - 1;
  if (d >= 0) k0_stack[d].line = line;
  fprintf(stderr, "{\"trap\":\"%s\",\"line\":%d,\"msg\":\"", kind, line);
  k0_json_str(stderr, msg, (int64_t)strlen(msg));
  fprintf(stderr, "\",\"stack\":[");
  int shown = 0;
  for (int i = d; i >= 0 && shown < 16; i--, shown++)
    fprintf(stderr, "%s{\"fn\":\"%s\",\"line\":%d}", shown ? "," : "", k0_stack[i].fn, k0_stack[i].line);
  fprintf(stderr, "]");
  if (d + 1 > shown) fprintf(stderr, ",\"truncated\":%d", d + 1 - shown);
  fprintf(stderr, "}\n");
  exit(K0_TRAP_EXIT);
}

static inline void k0_enter(const char* fn, int d) {
  if (d >= K0_MAX_DEPTH)
    k0_trap("stack_overflow", K0_MAX_DEPTH - 1, k0_stack[K0_MAX_DEPTH - 1].line, "call depth is more than %d", K0_MAX_DEPTH);
  k0_stack[d].fn = fn;
  k0_stack[d].line = 0;
}
#define K0_ENTER(name) k0_enter((name), _d)
#define K0_CALL(c) (k0_stack[_d].line = __LINE__, c)
#define K0_ASSERT(c) ((c) ? (void)0 : k0_trap("assert", _d, __LINE__, "assertion failed"))
#define K0_PANIC(s) k0_panic((s), _d, __LINE__)
static void k0_panic(K0_Str s, int d, int line) { k0_trap("panic", d, line, "%.*s", (int)s.len, s.ptr ? s.ptr : ""); }

/* ---- arena (bump allocator) ---- */
typedef struct K0_Chunk { struct K0_Chunk* next; size_t cap; size_t used; size_t pad_; } K0_Chunk;
typedef struct K0_Arena { K0_Chunk* head; size_t next_cap; } K0_Arena;

static K0_Arena* k0_arena_new(void) {
  K0_Arena* a = (K0_Arena*)calloc(1, sizeof *a);
  if (!a) k0_trap("oom", -1, 0, "out of memory");
  a->next_cap = (size_t)1 << 16;
  return a;
}
static void* k0_alloc(K0_Arena* a, int64_t n) {
  if (n < 0 || n > ((int64_t)1 << 46)) k0_trap("oom", -1, 0, "bad allocation size %lld", (long long)n);
  size_t sz = ((size_t)n + 15) & ~(size_t)15;
  K0_Chunk* c = a->head;
  if (!c || c->cap - c->used < sz) {
    size_t cap = a->next_cap;
    if (cap < sz) cap = sz;
    else if (a->next_cap < ((size_t)1 << 26)) a->next_cap *= 2;
    c = (K0_Chunk*)malloc(sizeof(K0_Chunk) + cap);
    if (!c) k0_trap("oom", -1, 0, "out of memory");
    c->next = a->head; c->cap = cap; c->used = 0;
    a->head = c;
  }
  void* p = (char*)(c + 1) + c->used;
  c->used += sz;
  memset(p, 0, sz);
  return p;
}
static void k0_arena_free(K0_Arena* a) {
  K0_Chunk* c = a->head;
  while (c) { K0_Chunk* n = c->next; free(c); c = n; }
  free(a);
}

/* ---- maps: insertion-ordered hash map, keys and values are raw bytes ---- */
typedef struct K0_Map {
  int64_t len, used, ecap, icap;
  int32_t* index;   /* -1 empty, -2 deleted, else entry number */
  uint8_t* ents;    /* entry: hash(8) live(8) key value */
  int32_t ksz, vsz, voff, esz;
  bool skey;
} K0_Map;

static uint64_t k0_hash(const void* p, int64_t n) {
  const uint8_t* b = (const uint8_t*)p;
  uint64_t h = 1469598103934665603ULL;
  for (int64_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
  return h;
}
static inline bool k0_str_eq(K0_Str a, K0_Str b) {
  return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, (size_t)a.len) == 0);
}
static inline uint8_t* k0_ent(const K0_Map* m, int64_t i) { return m->ents + i * m->esz; }
static K0_Map* k0_map_new(K0_Arena* a, int ksz, int vsz, bool skey) {
  K0_Map* m = (K0_Map*)k0_alloc(a, sizeof(K0_Map));
  m->ksz = ksz; m->vsz = vsz; m->skey = skey;
  m->voff = 16 + ((ksz + 7) & ~7);
  m->esz = m->voff + ((vsz + 7) & ~7);
  return m;
}
static uint64_t k0_key_hash(const K0_Map* m, const void* key) {
  if (m->skey) { const K0_Str* s = (const K0_Str*)key; return k0_hash(s->ptr, s->len); }
  return k0_hash(key, m->ksz);
}
static bool k0_key_eq(const K0_Map* m, const uint8_t* e, const void* key) {
  if (m->skey) { K0_Str x; memcpy(&x, e + 16, sizeof x); return k0_str_eq(x, *(const K0_Str*)key); }
  return memcmp(e + 16, key, (size_t)m->ksz) == 0;
}
static int64_t k0_map_slot(const K0_Map* m, const void* key, uint64_t h) {
  if (!m || !m->icap) return -1;
  uint64_t mask = (uint64_t)m->icap - 1;
  for (uint64_t i = h & mask;; i = (i + 1) & mask) {
    int32_t ix = m->index[i];
    if (ix == -1) return -1;
    if (ix >= 0) {
      const uint8_t* e = k0_ent(m, ix);
      uint64_t eh; memcpy(&eh, e, 8);
      if (eh == h && k0_key_eq(m, e, key)) return (int64_t)i;
    }
  }
}
static void* k0_map_find(const K0_Map* m, const void* key) {
  if (!m || !m->icap) return NULL;
  int64_t s = k0_map_slot(m, key, k0_key_hash(m, key));
  return s < 0 ? NULL : k0_ent(m, m->index[s]) + m->voff;
}
static void k0_map_index_add(K0_Map* m, uint64_t h, int32_t ent) {
  uint64_t mask = (uint64_t)m->icap - 1;
  uint64_t i = h & mask;
  while (m->index[i] >= 0) i = (i + 1) & mask;
  m->index[i] = ent;
}
static void k0_map_grow(K0_Arena* a, K0_Map* m) {
  int64_t ecap = m->len * 2 < 8 ? 8 : m->len * 2;
  int64_t icap = 16;
  while (icap < ecap * 2) icap *= 2;
  uint8_t* ents = (uint8_t*)k0_alloc(a, ecap * m->esz);
  int32_t* index = (int32_t*)k0_alloc(a, icap * 4);
  memset(index, 0xff, (size_t)icap * 4);
  int64_t n = 0;
  for (int64_t i = 0; i < m->used; i++) {
    uint8_t* e = k0_ent(m, i);
    if (e[8]) memcpy(ents + (n++) * m->esz, e, (size_t)m->esz);
  }
  m->ents = ents; m->index = index; m->ecap = ecap; m->icap = icap; m->used = n;
  for (int64_t i = 0; i < n; i++) { uint64_t h; memcpy(&h, k0_ent(m, i), 8); k0_map_index_add(m, h, (int32_t)i); }
}
static inline void k0_map_check_write(const K0_Map* m, int d, int line) {
  if (!m) k0_trap("nil_map", d, line, "write to a map that was not created");
}
static void* k0_map_put(K0_Arena* a, K0_Map* m, const void* key, int d, int line) {
  k0_map_check_write(m, d, line);
  uint64_t h = k0_key_hash(m, key);
  int64_t s = k0_map_slot(m, key, h);
  if (s >= 0) return k0_ent(m, m->index[s]) + m->voff;
  if (m->used == m->ecap) k0_map_grow(a, m);
  uint8_t* e = k0_ent(m, m->used);
  memset(e, 0, (size_t)m->esz);
  memcpy(e, &h, 8);
  e[8] = 1;
  memcpy(e + 16, key, (size_t)m->ksz);
  k0_map_index_add(m, h, (int32_t)m->used);
  m->used++; m->len++;
  return e + m->voff;
}
static void* k0_map_at(const K0_Map* m, const void* key, int d, int line) {
  void* p = k0_map_find(m, key);
  if (!p) k0_trap("key_missing", d, line, "key is not in the map");
  return p;
}
static void k0_map_del(K0_Map* m, const void* key) {
  if (!m || !m->icap) return;
  int64_t s = k0_map_slot(m, key, k0_key_hash(m, key));
  if (s < 0) return;
  k0_ent(m, m->index[s])[8] = 0;
  m->index[s] = -2;
  m->len--;
}
static inline int64_t k0_map_len(const K0_Map* m) { return m ? m->len : 0; }
static inline int64_t k0_map_used(const K0_Map* m) { return m ? m->used : 0; }
static inline bool k0_map_live(const K0_Map* m, int64_t i) { return k0_ent(m, i)[8] != 0; }
static inline void* k0_map_key(const K0_Map* m, int64_t i) { return k0_ent(m, i) + 16; }
static inline void* k0_map_val(const K0_Map* m, int64_t i) { return k0_ent(m, i) + m->voff; }
#define K0_MAP_AT(V, K, m, k) (*(V*)k0_map_at((m), (K[]){ (k) }, _d, __LINE__))
#define K0_MAP_PUT(V, K, a, m, k) (*(V*)k0_map_put((a), (m), (K[]){ (k) }, _d, __LINE__))
#define K0_MAP_HAS(K, m, k) (k0_map_find((m), (K[]){ (k) }) != NULL)
#define K0_MAP_GET(om, K, m, k) k0_optp_##om(k0_map_find((m), (K[]){ (k) }))
#define K0_MAP_DEL(K, m, k) k0_map_del((m), (K[]){ (k) })

/* ---- slices ---- */
static inline int64_t k0_chk(int64_t i, int64_t len, int d, int line) {
  if ((uint64_t)i >= (uint64_t)len) k0_trap("index_oob", d, line, "index %lld, len %lld", (long long)i, (long long)len);
  return i;
}
#define K0_IDX(s, i) ((s).ptr[k0_chk((int64_t)(i), (s).len, _d, __LINE__)])
#define K0_AT(m, s, i) (*k0_at_##m((s), (int64_t)(i), _d, __LINE__))
#define K0_NEW(m, a, n) k0_new_##m((a), (int64_t)(n), _d, __LINE__)
#define K0_PUSH(m, a, s, v) k0_push_##m((a), &(s), (v))
#define K0_POP(m, s) k0_pop_##m(&(s), _d, __LINE__)
#define K0_SUB(m, s, lo, hi, open) k0_sub_##m((s), (int64_t)(lo), (int64_t)(hi), (open), _d, __LINE__)
#define K0_LIT(m, a, n, arr) k0_lit_##m((a), (arr), (n))
#define K0_SLICE_FWD(m) typedef struct K0_Slice_##m K0_Slice_##m;
#define K0_SLICE_DEF(T, m) struct K0_Slice_##m { T* ptr; int64_t len; int64_t cap; };
#define K0_SLICE_FNS(T, m) \
  static inline T* k0_at_##m(K0_Slice_##m s, int64_t i, int d, int line) { return &s.ptr[k0_chk(i, s.len, d, line)]; } \
  static inline K0_Slice_##m k0_new_##m(K0_Arena* a, int64_t n, int d, int line) { \
    if (n < 0 || n > ((int64_t)1 << 40)) k0_trap("bad_len", d, line, "bad slice length %lld", (long long)n); \
    K0_Slice_##m s; s.ptr = (T*)k0_alloc(a, n * (int64_t)sizeof(T)); s.len = n; s.cap = n; return s; } \
  static inline void k0_push_##m(K0_Arena* a, K0_Slice_##m* s, T v) { \
    if (s->len == s->cap) { \
      int64_t nc = s->cap < 4 ? 4 : s->cap * 2; \
      T* p = (T*)k0_alloc(a, nc * (int64_t)sizeof(T)); \
      if (s->len) memcpy(p, s->ptr, (size_t)s->len * sizeof(T)); \
      s->ptr = p; s->cap = nc; } \
    s->ptr[s->len++] = v; } \
  static inline T k0_pop_##m(K0_Slice_##m* s, int d, int line) { \
    if (s->len == 0) k0_trap("pop_empty", d, line, "pop from an empty slice"); \
    return s->ptr[--s->len]; } \
  static inline K0_Slice_##m k0_sub_##m(K0_Slice_##m s, int64_t lo, int64_t hi, bool open, int d, int line) { \
    if (open) hi = s.len; \
    if (lo < 0 || hi > s.len || lo > hi) k0_trap("slice_oob", d, line, "slice %lld..%lld, len %lld", (long long)lo, (long long)hi, (long long)s.len); \
    K0_Slice_##m r; r.ptr = s.ptr ? s.ptr + lo : s.ptr; r.len = hi - lo; r.cap = hi - lo; return r; } \
  static inline K0_Slice_##m k0_lit_##m(K0_Arena* a, T const* src, int64_t n) { \
    K0_Slice_##m s; s.ptr = (T*)k0_alloc(a, n * (int64_t)sizeof(T)); s.len = n; s.cap = n; \
    if (n) memcpy(s.ptr, src, (size_t)n * sizeof(T)); return s; } \
  static inline K0_Slice_##m k0_keys_##m(K0_Arena* a, const K0_Map* mp) { \
    int64_t n = k0_map_len(mp), j = 0; \
    K0_Slice_##m s; s.ptr = (T*)k0_alloc(a, n * (int64_t)sizeof(T)); s.len = n; s.cap = n; \
    for (int64_t i = 0; i < k0_map_used(mp); i++) if (k0_map_live(mp, i)) memcpy(&s.ptr[j++], k0_map_key(mp, i), sizeof(T)); \
    return s; }

/* ---- optionals and results ---- */
#define K0_OPT_FWD(m) typedef struct K0_Opt_##m K0_Opt_##m;
#define K0_OPT_DEF(T, m) struct K0_Opt_##m { bool ok; T val; };
#define K0_OPT_FNS(T, m) \
  static inline T k0_unwrap_Opt_##m(K0_Opt_##m o, int d, int line) { if (!o.ok) k0_trap("unwrap_none", d, line, "value is none"); return o.val; } \
  static inline T k0_or_Opt_##m(K0_Opt_##m o, T dflt) { return o.ok ? o.val : dflt; } \
  static inline K0_Opt_##m k0_optp_##m(const void* p) { K0_Opt_##m o; memset(&o, 0, sizeof o); if (p) { o.ok = true; memcpy(&o.val, p, sizeof(T)); } return o; }
#define K0_RES_FWD(m) typedef struct K0_Res_##m K0_Res_##m;
#define K0_RES_DEF(T, m) struct K0_Res_##m { bool ok; K0_Str err; T val; };
#define K0_RES_FNS(T, m) \
  static inline T k0_unwrap_Res_##m(K0_Res_##m r, int d, int line) { if (!r.ok) k0_trap("unwrap_err", d, line, "result is err: %.*s", (int)r.err.len, r.err.ptr ? r.err.ptr : ""); return r.val; } \
  static inline T k0_or_Res_##m(K0_Res_##m r, T dflt) { return r.ok ? r.val : dflt; }
#define K0_SOME(m, v) ((K0_Opt_##m){ .ok = true, .val = (v) })
#define K0_NONE(m) ((K0_Opt_##m){ .ok = false })
#define K0_OK(m, v) ((K0_Res_##m){ .ok = true, .val = (v) })
#define K0_OKV() ((K0_Res_v){ .ok = true })
#define K0_ERR(m, lit) ((K0_Res_##m){ .ok = false, .err = K0_STR(lit) })
#define K0_ERRS(m, s) ((K0_Res_##m){ .ok = false, .err = (s) })
#define K0_UNWRAP(tm, x) k0_unwrap_##tm((x), _d, __LINE__)
typedef struct K0_Res_v { bool ok; K0_Str err; } K0_Res_v;

/* ---- predeclared instances ---- */
#define K0_PRIM(T, m) K0_SLICE_FWD(m) K0_SLICE_DEF(T, m) K0_SLICE_FNS(T, m)
K0_PRIM(int8_t, i8) K0_PRIM(int16_t, i16) K0_PRIM(int32_t, i32) K0_PRIM(int64_t, i64)
K0_PRIM(uint8_t, u8) K0_PRIM(uint16_t, u16) K0_PRIM(uint32_t, u32) K0_PRIM(uint64_t, u64)
K0_PRIM(float, f32) K0_PRIM(double, f64) K0_PRIM(K0_Str, str)
K0_OPT_FWD(str) K0_OPT_DEF(K0_Str, str) K0_OPT_FNS(K0_Str, str)
K0_RES_FWD(i64) K0_RES_DEF(int64_t, i64) K0_RES_FNS(int64_t, i64)
K0_RES_FWD(f64) K0_RES_DEF(double, f64) K0_RES_FNS(double, f64)
K0_RES_FWD(str) K0_RES_DEF(K0_Str, str) K0_RES_FNS(K0_Str, str)

/* ---- checked integer operations ---- */
#define K0_DIV(m, a, b) k0_div_##m((a), (b), _d, __LINE__)
#define K0_MOD(m, a, b) k0_mod_##m((a), (b), _d, __LINE__)
#define K0_SHL(m, a, b) k0_shl_##m((a), (int64_t)(b), _d, __LINE__)
#define K0_SHR(m, a, b) k0_shr_##m((a), (int64_t)(b), _d, __LINE__)
#define K0_F2I(m, x) k0_f2i_##m((double)(x), _d, __LINE__)
#define K0_INT_OPS(T, U, m, BITS, SGN) \
  static inline T k0_div_##m(T a, T b, int d, int line) { \
    if (b == 0) k0_trap("div_zero", d, line, "division by zero"); \
    if (SGN && b == (T)-1) return (T)(0 - (U)a); \
    return (T)(a / b); } \
  static inline T k0_mod_##m(T a, T b, int d, int line) { \
    if (b == 0) k0_trap("div_zero", d, line, "remainder by zero"); \
    if (SGN && b == (T)-1) return 0; \
    return (T)(a % b); } \
  static inline T k0_shl_##m(T a, int64_t b, int d, int line) { \
    if ((uint64_t)b >= BITS) k0_trap("shift_range", d, line, "shift count %lld, width %d", (long long)b, BITS); \
    return (T)((U)a << b); } \
  static inline T k0_shr_##m(T a, int64_t b, int d, int line) { \
    if ((uint64_t)b >= BITS) k0_trap("shift_range", d, line, "shift count %lld, width %d", (long long)b, BITS); \
    return (T)(a >> b); } \
  static inline T k0_min_##m(T a, T b) { return a < b ? a : b; } \
  static inline T k0_max_##m(T a, T b) { return a > b ? a : b; } \
  static inline T k0_abs_##m(T a) { return (SGN && a < 0) ? (T)(0 - (U)a) : a; } \
  static inline T k0_f2i_##m(double x, int d, int line) { \
    double lo = SGN ? -ldexp(1.0, BITS - 1) : 0.0, hi = ldexp(1.0, SGN ? BITS - 1 : BITS); \
    double whole = trunc(x); \
    if (!(whole >= lo && whole < hi)) k0_trap("cast_range", d, line, "float %g does not fit in " #m, x); \
    return (T)whole; } \
  static int k0_cmp_##m(const void* x, const void* y) { T a = *(const T*)x, b = *(const T*)y; return (a > b) - (a < b); } \
  static inline void k0_sort_##m(K0_Slice_##m s) { if (s.len > 1) qsort(s.ptr, (size_t)s.len, sizeof(T), k0_cmp_##m); }
K0_INT_OPS(int8_t, uint8_t, i8, 8, 1) K0_INT_OPS(int16_t, uint16_t, i16, 16, 1)
K0_INT_OPS(int32_t, uint32_t, i32, 32, 1) K0_INT_OPS(int64_t, uint64_t, i64, 64, 1)
K0_INT_OPS(uint8_t, uint8_t, u8, 8, 0) K0_INT_OPS(uint16_t, uint16_t, u16, 16, 0)
K0_INT_OPS(uint32_t, uint32_t, u32, 32, 0) K0_INT_OPS(uint64_t, uint64_t, u64, 64, 0)
#define K0_FLT_OPS(T, m) \
  static inline T k0_min_##m(T a, T b) { return a < b ? a : b; } \
  static inline T k0_max_##m(T a, T b) { return a > b ? a : b; } \
  static inline T k0_abs_##m(T a) { return a < 0 ? -a : a; } \
  static int k0_cmp_##m(const void* x, const void* y) { \
    T a = *(const T*)x, b = *(const T*)y; \
    if (isnan(a)) return !isnan(b); \
    if (isnan(b)) return -1; \
    return (a > b) - (a < b); } \
  static inline void k0_sort_##m(K0_Slice_##m s) { if (s.len > 1) qsort(s.ptr, (size_t)s.len, sizeof(T), k0_cmp_##m); }
K0_FLT_OPS(float, f32) K0_FLT_OPS(double, f64)

/* ---- string operations ---- */
static inline int k0_str_cmp(K0_Str a, K0_Str b) {
  int64_t n = a.len < b.len ? a.len : b.len;
  int c = n ? memcmp(a.ptr, b.ptr, (size_t)n) : 0;
  return c ? c : (a.len > b.len) - (a.len < b.len);
}
static int k0_cmp_str(const void* x, const void* y) { return k0_str_cmp(*(const K0_Str*)x, *(const K0_Str*)y); }
static inline void k0_sort_str(K0_Slice_str s) { if (s.len > 1) qsort(s.ptr, (size_t)s.len, sizeof(K0_Str), k0_cmp_str); }
static K0_Str k0_str_copy(K0_Arena* a, const char* p, int64_t n) {
  char* q = (char*)k0_alloc(a, n + 1);
  if (n) memcpy(q, p, (size_t)n);
  return (K0_Str){ q, n };
}
static K0_Str k0_str_cat(K0_Arena* a, K0_Str x, K0_Str y) {
  char* p = (char*)k0_alloc(a, x.len + y.len + 1);
  if (x.len) memcpy(p, x.ptr, (size_t)x.len);
  if (y.len) memcpy(p + x.len, y.ptr, (size_t)y.len);
  return (K0_Str){ p, x.len + y.len };
}
#define K0_STR_AT(s, i) k0_str_at((s), (int64_t)(i), _d, __LINE__)
#define K0_STR_SUB(s, lo, hi, open) k0_str_sub((s), (int64_t)(lo), (int64_t)(hi), (open), _d, __LINE__)
static inline uint8_t k0_str_at(K0_Str s, int64_t i, int d, int line) { return (uint8_t)s.ptr[k0_chk(i, s.len, d, line)]; }
static inline K0_Str k0_str_sub(K0_Str s, int64_t lo, int64_t hi, bool open, int d, int line) {
  if (open) hi = s.len;
  if (lo < 0 || hi > s.len || lo > hi) k0_trap("slice_oob", d, line, "slice %lld..%lld, len %lld", (long long)lo, (long long)hi, (long long)s.len);
  return (K0_Str){ s.ptr ? s.ptr + lo : s.ptr, hi - lo };
}
static K0_Str k0_str_fmt(K0_Arena* a, const char* fmt, ...) {
  char tmp[64];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  return k0_str_copy(a, tmp, n);
}
#define k0_str_i64(a, x) k0_str_fmt((a), "%lld", (long long)(x))
#define k0_str_u64(a, x) k0_str_fmt((a), "%llu", (unsigned long long)(x))
#define k0_str_f64(a, x) k0_str_fmt((a), "%.15g", (double)(x))
#define k0_str_f32(a, x) k0_str_fmt((a), "%.7g", (double)(x))
static inline K0_Str k0_str_bool(bool x) { return x ? K0_STR("true") : K0_STR("false"); }
static K0_Str k0_str_from_bytes(K0_Arena* a, K0_Slice_u8 b) { return k0_str_copy(a, (const char*)b.ptr, b.len); }
static K0_Slice_u8 k0_bytes(K0_Arena* a, K0_Str s) { return k0_lit_u8(a, (const uint8_t*)s.ptr, s.len); }
static inline K0_Str k0_enum_name(const char* const* names, int n, int32_t v) {
  if ((uint32_t)v >= (uint32_t)n) return K0_STR("?");
  return (K0_Str){ names[v], (int64_t)strlen(names[v]) };
}
static K0_Res_i64 k0_atoi(K0_Str s) {
  int64_t i = 0; bool neg = false; uint64_t v = 0;
  if (i < s.len && (s.ptr[i] == '-' || s.ptr[i] == '+')) { neg = s.ptr[i] == '-'; i++; }
  if (i == s.len) return K0_ERR(i64, "bad_int");
  for (; i < s.len; i++) {
    if (s.ptr[i] < '0' || s.ptr[i] > '9') return K0_ERR(i64, "bad_int");
    uint64_t dg = (uint64_t)(s.ptr[i] - '0');
    if (v > (9223372036854775808ULL - dg) / 10) return K0_ERR(i64, "int_range");
    v = v * 10 + dg;
  }
  if (!neg && v > 9223372036854775807ULL) return K0_ERR(i64, "int_range");
  return K0_OK(i64, neg ? (int64_t)(0 - v) : (int64_t)v);
}
static K0_Res_f64 k0_atof(K0_Str s) {
  char buf[128];
  if (s.len == 0 || s.len >= (int64_t)sizeof buf) return K0_ERR(f64, "bad_float");
  memcpy(buf, s.ptr, (size_t)s.len);
  buf[s.len] = 0;
  char* end;
  double v = strtod(buf, &end);
  if (end != buf + s.len || strchr(" \t\n\r\f\v", buf[0])) return K0_ERR(f64, "bad_float");
  return K0_OK(f64, v);
}
static int64_t k0_find(K0_Str s, K0_Str sub) {
  for (int64_t i = 0; i + sub.len <= s.len; i++)
    if (sub.len == 0 || memcmp(s.ptr + i, sub.ptr, (size_t)sub.len) == 0) return i;
  return -1;
}
static K0_Slice_str k0_split(K0_Arena* a, K0_Str s, K0_Str sep) {
  K0_Slice_str r = { 0, 0, 0 };
  if (sep.len == 0) {
    for (int64_t i = 0; i < s.len; i++) k0_push_str(a, &r, (K0_Str){ s.ptr + i, 1 });
    return r;
  }
  int64_t start = 0, i = 0;
  while (i + sep.len <= s.len) {
    if (memcmp(s.ptr + i, sep.ptr, (size_t)sep.len) == 0) {
      k0_push_str(a, &r, (K0_Str){ s.ptr + start, i - start });
      i += sep.len; start = i;
    } else i++;
  }
  k0_push_str(a, &r, (K0_Str){ s.ptr ? s.ptr + start : s.ptr, s.len - start });
  return r;
}
static K0_Str k0_join(K0_Arena* a, K0_Slice_str xs, K0_Str sep) {
  int64_t n = 0;
  for (int64_t i = 0; i < xs.len; i++) n += xs.ptr[i].len + (i ? sep.len : 0);
  char* p = (char*)k0_alloc(a, n + 1);
  int64_t o = 0;
  for (int64_t i = 0; i < xs.len; i++) {
    if (i && sep.len) { memcpy(p + o, sep.ptr, (size_t)sep.len); o += sep.len; }
    if (xs.ptr[i].len) { memcpy(p + o, xs.ptr[i].ptr, (size_t)xs.ptr[i].len); o += xs.ptr[i].len; }
  }
  return (K0_Str){ p, n };
}
static K0_Str k0_trim(K0_Str s) {
  int64_t lo = 0, hi = s.len;
  while (lo < hi && (s.ptr[lo] == ' ' || s.ptr[lo] == '\t' || s.ptr[lo] == '\n' || s.ptr[lo] == '\r')) lo++;
  while (hi > lo && (s.ptr[hi - 1] == ' ' || s.ptr[hi - 1] == '\t' || s.ptr[hi - 1] == '\n' || s.ptr[hi - 1] == '\r')) hi--;
  return (K0_Str){ s.ptr ? s.ptr + lo : s.ptr, hi - lo };
}

/* ---- input and output ---- */
enum { K0_T_I64, K0_T_U64, K0_T_F64, K0_T_F32, K0_T_BOOL, K0_T_STR };
static void k0_print(int mode, int n, ...) {
  FILE* f = mode == 2 ? stderr : stdout;
  va_list ap;
  va_start(ap, n);
  for (int i = 0; i < n; i++) {
    if (i && mode) fputc(' ', f);
    switch (va_arg(ap, int)) {
      case K0_T_I64: fprintf(f, "%lld", (long long)va_arg(ap, int64_t)); break;
      case K0_T_U64: fprintf(f, "%llu", (unsigned long long)va_arg(ap, uint64_t)); break;
      case K0_T_F64: fprintf(f, "%.15g", va_arg(ap, double)); break;
      case K0_T_F32: fprintf(f, "%.7g", va_arg(ap, double)); break;
      case K0_T_BOOL: fputs(va_arg(ap, int) ? "true" : "false", f); break;
      default: { const K0_Str* s = va_arg(ap, const K0_Str*); if (s->len) fwrite(s->ptr, 1, (size_t)s->len, f); }
    }
  }
  va_end(ap);
  if (mode) fputc('\n', f);
}
static char* k0_cstr(K0_Str s) {
  char* p = (char*)malloc((size_t)s.len + 1);
  if (!p) k0_trap("oom", -1, 0, "out of memory");
  if (s.len) memcpy(p, s.ptr, (size_t)s.len);
  p[s.len] = 0;
  return p;
}
static K0_Res_str k0_read_file(K0_Arena* a, K0_Str path) {
  char* cp = k0_cstr(path);
  FILE* f = fopen(cp, "rb");
  free(cp);
  if (!f) return K0_ERR(str, "io_open");
  size_t cap = 4096, n = 0, got;
  char* buf = (char*)malloc(cap);
  while (buf && (got = fread(buf + n, 1, cap - n, f)) > 0) {
    n += got;
    if (n == cap) {
      char* grown = cap <= SIZE_MAX / 2 ? (char*)realloc(buf, cap * 2) : NULL;
      if (!grown) {
        free(buf);
        fclose(f);
        return K0_ERR(str, "io_read");
      }
      cap *= 2;
      buf = grown;
    }
  }
  bool bad = !buf || ferror(f);
  fclose(f);
  if (bad) { free(buf); return K0_ERR(str, "io_read"); }
  K0_Str s = k0_str_copy(a, buf, (int64_t)n);
  free(buf);
  return K0_OK(str, s);
}
static K0_Res_v k0_write_file(K0_Str path, K0_Str data) {
  char* cp = k0_cstr(path);
  FILE* f = fopen(cp, "wb");
  free(cp);
  if (!f) return K0_ERR(v, "io_open");
  bool bad = data.len && fwrite(data.ptr, 1, (size_t)data.len, f) != (size_t)data.len;
  if (fclose(f) != 0) bad = true;
  if (bad) return K0_ERR(v, "io_write");
  return K0_OKV();
}
static K0_Opt_str k0_readln(K0_Arena* a) {
  size_t cap = 128, n = 0;
  char* buf = (char*)malloc(cap);
  bool any = false;
  int c;
  fflush(stdout);
  while (buf && (c = fgetc(stdin)) != EOF) {
    any = true;
    if (c == '\n') break;
    if (n == cap) { cap *= 2; buf = (char*)realloc(buf, cap); if (!buf) break; }
    buf[n++] = (char)c;
  }
  if (!buf) k0_trap("oom", -1, 0, "out of memory");
  if (!any) { free(buf); return K0_NONE(str); }
  if (n && buf[n - 1] == '\r') n--;
  K0_Str s = k0_str_copy(a, buf, (int64_t)n);
  free(buf);
  return K0_SOME(str, s);
}
static int k0_argc;
static char** k0_argv;
static void k0_init(int argc, char** argv) { k0_argc = argc; k0_argv = argv; }
static K0_Slice_str k0_args(K0_Arena* a) {
  K0_Slice_str r = { 0, 0, 0 };
  for (int i = 1; i < k0_argc; i++) k0_push_str(a, &r, (K0_Str){ k0_argv[i], (int64_t)strlen(k0_argv[i]) });
  return r;
}
static void k0_exit(int32_t code) { fflush(stdout); exit(code); }
static void k0_main_fail(K0_Str err) {
  fflush(stdout);
  fprintf(stderr, "{\"error\":\"");
  k0_json_str(stderr, err.ptr, err.len);
  fprintf(stderr, "\"}\n");
  exit(1);
}
#endif
