/* k0.c - the K0 compiler. K0 source -> C99.
 * Pipeline: lex -> index type names -> parse (LL(1)) -> one walk that type-checks and emits C.
 * All diagnostics are single-line JSON on stderr. */
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE 1
#define _DEFAULT_SOURCE 1
#include <ctype.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "k0_rt_embed.h"

/* ================= utilities ================= */
static void *xmalloc(size_t n) {
  void *p = calloc(1, n ? n : 1);
  if (!p) { fprintf(stderr, "{\"code\":\"E000\",\"msg\":\"out_of_memory\"}\n"); exit(2); }
  return p;
}
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const char *s, size_t n) {
  if (b->n + n + 1 > b->cap) {
    b->cap = (b->n + n + 1) * 2;
    b->p = realloc(b->p, b->cap);
    if (!b->p) exit(2);
  }
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}
static void bputs(Buf *b, const char *s) { bput(b, s, strlen(s)); }
static void bprintf(Buf *b, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  char *t = xmalloc((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(t, (size_t)n + 1, fmt, ap);
  va_end(ap);
  bput(b, t, (size_t)n);
  free(t);
}
static const char *bstr(Buf *b) { return b->p ? b->p : ""; }
static char *sfmt(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  char *t = xmalloc((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(t, (size_t)n + 1, fmt, ap);
  va_end(ap);
  return t;
}
static char *sdupn(const char *s, size_t n) { char *t = xmalloc(n + 1); memcpy(t, s, n); return t; }

/* ================= diagnostics ================= */
#define MAXDIAG 20
static int ndiag, nerr;
static Buf dj;
static void jstr(Buf *b, const char *s) {
  bputs(b, "\"");
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') bprintf(b, "\\%c", c);
    else if (c == '\n') bputs(b, "\\n");
    else if (c < 0x20) bprintf(b, "\\u%04x", c);
    else bput(b, s, 1);
  }
  bputs(b, "\"");
}
static void dstart(const char *code, int line, int col, const char *msg) {
  dj.n = 0;
  bprintf(&dj, "{\"code\":\"%s\",\"line\":%d,\"col\":%d,\"msg\":\"%s\"", code, line, col, msg);
}
static void dkv(const char *k, const char *v) { bprintf(&dj, ",\"%s\":", k); jstr(&dj, v); }
static void dend(void) {
  bputs(&dj, "}");
  nerr++;
  if (ndiag++ < MAXDIAG) fprintf(stderr, "%s\n", dj.p);
}
static void err0(const char *code, int line, int col, const char *msg) { dstart(code, line, col, msg); dend(); }
static void err1(const char *code, int line, int col, const char *msg, const char *k, const char *v) {
  dstart(code, line, col, msg); dkv(k, v); dend();
}
static void err2(const char *code, int line, int col, const char *msg, const char *k, const char *v, const char *k2, const char *v2) {
  dstart(code, line, col, msg); dkv(k, v); dkv(k2, v2); dend();
}

/* nearest-name suggestions */
static int lev(const char *a, const char *b) {
  int la = (int)strlen(a), lb = (int)strlen(b);
  if (la > 40 || lb > 40) return 99;
  int d[41][41];
  for (int i = 0; i <= la; i++) d[i][0] = i;
  for (int j = 0; j <= lb; j++) d[0][j] = j;
  for (int i = 1; i <= la; i++)
    for (int j = 1; j <= lb; j++) {
      int c = d[i - 1][j - 1] + (a[i - 1] != b[j - 1]);
      if (d[i - 1][j] + 1 < c) c = d[i - 1][j] + 1;
      if (d[i][j - 1] + 1 < c) c = d[i][j - 1] + 1;
      d[i][j] = c;
    }
  return d[la][lb];
}
static const char *sug_best;
static int sug_d;
static void sug_reset(void) { sug_best = NULL; sug_d = 99; }
static void sug_add(const char *cand, const char *name) {
  int d = lev(cand, name), lim = (int)strlen(name) / 3;
  if (lim < 1) lim = 1;
  if (d <= lim && d < sug_d) { sug_d = d; sug_best = cand; }
}

/* ================= types ================= */
typedef struct Type Type;
typedef struct Decl Decl;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct Block Block;
enum { TY_ERR, TY_VOID, TY_BOOL, TY_I8, TY_I16, TY_I32, TY_I64, TY_U8, TY_U16, TY_U32, TY_U64, TY_F32, TY_F64, TY_STR,
       TY_SLICE, TY_OPT, TY_RES, TY_MAP, TY_STRUCT, TY_ENUM };
struct Type {
  int kind;
  Type *elem, *key;
  Decl *decl;
  const char *name, *mname, *cname;
  int state, fwd; /* emission state: 0 none, 1 in progress, 2 done */
  int checking_ptrful, checking_wps; /* recursion guards for pointer analysis */
  Type *next;
};
static Type *types, *types_tail;
static Type *T_err, *T_void, *T_bool, *T_i8, *T_i32, *T_i64, *T_u8, *T_f32, *T_f64, *T_str;

static Type *ty_new(int kind, const char *name, const char *mname, const char *cname) {
  Type *t = xmalloc(sizeof *t);
  t->kind = kind; t->name = name; t->mname = mname; t->cname = cname;
  if (types_tail) types_tail->next = t; else types = t;
  types_tail = t;
  return t;
}
static Type *ty_find(const char *name) {
  for (Type *t = types; t; t = t->next) if (!strcmp(t->name, name)) return t;
  return NULL;
}
static Type *ty_wrap(int kind, Type *e, const char *pre, const char *mpre, const char *cpre) {
  if (e->kind == TY_ERR) return T_err;
  char *name = sfmt("%s%s", pre, e->name);
  Type *t = ty_find(name);
  if (t) return t;
  t = ty_new(kind, name, sfmt("%s%s", mpre, e->mname), sfmt("%s%s", cpre, e->mname));
  t->elem = e;
  return t;
}
static Type *ty_slice(Type *e) { return ty_wrap(TY_SLICE, e, "[]", "Slice_", "K0_Slice_"); }
static Type *ty_opt(Type *e) { return ty_wrap(TY_OPT, e, "?", "Opt_", "K0_Opt_"); }
static Type *ty_res(Type *e) { return ty_wrap(TY_RES, e, "!", "Res_", "K0_Res_"); }
static Type *ty_map(Type *k, Type *v) {
  if (k->kind == TY_ERR || v->kind == TY_ERR) return T_err;
  char *name = sfmt("map<%s,%s>", k->name, v->name);
  Type *t = ty_find(name);
  if (t) return t;
  t = ty_new(TY_MAP, name, sfmt("Map_%zu_%s_%s", strlen(k->mname), k->mname, v->mname), "K0_Map*");
  t->key = k; t->elem = v;
  return t;
}
static int is_int(Type *t) { return t->kind >= TY_I8 && t->kind <= TY_U64; }
static int is_signed(Type *t) { return t->kind >= TY_I8 && t->kind <= TY_I64; }
static int is_float(Type *t) { return t->kind == TY_F32 || t->kind == TY_F64; }
static int is_num(Type *t) { return is_int(t) || is_float(t); }
static int tbits(Type *t) { return 8 << ((t->kind - TY_I8) % 4); }
static int is_primname(const char *n) {
  Type *t = ty_find(n);
  return t && t->kind >= TY_I8 && t->kind <= TY_STR;
}
static void types_init(void) {
  static const struct { int k; const char *n, *c; } P[] = {
    {TY_ERR, "?", "int"}, {TY_VOID, "v", "void"}, {TY_BOOL, "b", "bool"},
    {TY_I8, "i8", "int8_t"}, {TY_I16, "i16", "int16_t"}, {TY_I32, "i32", "int32_t"}, {TY_I64, "i64", "int64_t"},
    {TY_U8, "u8", "uint8_t"}, {TY_U16, "u16", "uint16_t"}, {TY_U32, "u32", "uint32_t"}, {TY_U64, "u64", "uint64_t"},
    {TY_F32, "f32", "float"}, {TY_F64, "f64", "double"}, {TY_STR, "str", "K0_Str"}};
  for (size_t i = 0; i < sizeof P / sizeof P[0]; i++) {
    Type *t = ty_new(P[i].k, P[i].n, P[i].n, P[i].c);
    t->state = 2;
  }
  T_err = ty_find("?"); T_void = ty_find("v"); T_bool = ty_find("b"); T_i8 = ty_find("i8"); T_i32 = ty_find("i32");
  T_i64 = ty_find("i64"); T_u8 = ty_find("u8"); T_f32 = ty_find("f32"); T_f64 = ty_find("f64"); T_str = ty_find("str");
  /* instances that k0_rt.h declares */
  for (Type *t = types, *end = types_tail; ; t = t->next) {
    if (t->kind >= TY_I8 && t->kind <= TY_STR) ty_slice(t)->state = 2;
    if (t == end) break;
  }
  ty_opt(T_str)->state = 2;
  ty_res(T_i64)->state = 2; ty_res(T_f64)->state = 2; ty_res(T_str)->state = 2; ty_res(T_void)->state = 2;
}
/* ================= declarations ================= */
enum { D_FN, D_ST, D_EN };
struct Decl {
  int kind, line, col;
  const char *name, *cname;
  Type *type;                       /* struct / enum */
  const char **fnames; Type **ftypes; int nf; /* struct fields, enum variants, fn params */
  int *pmut;
  Type *ret;
  Block *body;
  int ok;
  Decl *next;
};
static Decl *decls, *decls_tail;
static Decl *find_decl(const char *name, int kind) {
  for (Decl *d = decls; d; d = d->next)
    if (d->kind == kind && !strcmp(d->name, name)) return d;
  return NULL;
}
static Decl *find_any_decl(const char *name) {
  for (Decl *d = decls; d; d = d->next) if (!strcmp(d->name, name)) return d;
  return NULL;
}
static const char *enum_constant(Decl *d, const char *variant) {
  return sfmt("k0_variant_%zu_%s_%s", strlen(d->name), d->name, variant);
}
static int ptrful(Type *t) {
  switch (t->kind) {
    case TY_STR: case TY_SLICE: case TY_MAP: return 1;
    case TY_OPT: case TY_RES: return ptrful(t->elem);
    case TY_STRUCT: {
      if (t->checking_ptrful) return 0;
      t->checking_ptrful = 1;
      int found = 0;
      for (int i = 0; i < t->decl->nf && !found; i++) found = ptrful(t->decl->ftypes[i]);
      t->checking_ptrful = 0;
      return found;
    }
    default: return 0;
  }
}
/* writable pointerful slot: memory that a callee can change to point at new arena data */
static int wps(Type *t) {
  switch (t->kind) {
    case TY_MAP: return 1;
    case TY_SLICE: return ptrful(t->elem);
    case TY_OPT: case TY_RES: return wps(t->elem);
    case TY_STRUCT: {
      if (t->checking_wps) return 0;
      t->checking_wps = 1;
      int found = 0;
      for (int i = 0; i < t->decl->nf && !found; i++) found = wps(t->decl->ftypes[i]);
      t->checking_wps = 0;
      return found;
    }
    default: return 0;
  }
}

static const char *field_name(const char *name) { return sfmt("k0_field_%s", name); }

/* ================= lexer ================= */
enum { T_EOF, T_NL, T_ID, T_INT, T_FLOAT, T_STR, T_CHAR, T_HOLE,
       T_LP, T_RP, T_LB, T_RB, T_LC, T_RC, T_COMMA, T_COLON, T_DOT, T_DOTDOT, T_ASSIGN, T_OPASSIGN, T_QUEST, T_AT, T_SEMI,
       T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PCT, T_AMP, T_PIPE, T_CARET, T_TILDE, T_SHL, T_SHR, T_ANDAND, T_OROR, T_NOT,
       T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE,
       K_FN, K_ST, K_EN, K_LET, K_MUT, K_IF, K_EL, K_LP, K_RT, K_BK, K_CT, K_IN, K_TRUE, K_FALSE, K_NONE, K_MAP };
typedef struct {
  int k, len, line, col, lit, slen;
  const char *s;
  unsigned long long ival;
  char *str;
} Tok;
static const char *src, *srcname;
static Tok *tk;
static int ntk, captk;

static Tok *addtok(int k, const char *s, int len, int line, int col) {
  if (ntk == captk) { captk = captk ? captk * 2 : 1024; tk = realloc(tk, sizeof(Tok) * (size_t)captk); if (!tk) exit(2); }
  Tok *t = &tk[ntk++];
  memset(t, 0, sizeof *t);
  t->k = k; t->s = s; t->len = len; t->line = line; t->col = col;
  return t;
}
static const struct { const char *s; int k; } KW[] = {
  {"fn", K_FN}, {"st", K_ST}, {"en", K_EN}, {"let", K_LET}, {"mut", K_MUT}, {"if", K_IF}, {"el", K_EL}, {"lp", K_LP},
  {"rt", K_RT}, {"bk", K_BK}, {"ct", K_CT}, {"in", K_IN}, {"true", K_TRUE}, {"false", K_FALSE}, {"none", K_NONE}, {"map", K_MAP}};

static int lex_escape(const char **pp, int line, int col) {
  const char *p = *pp;
  int c = -1;
  switch (*p) {
    case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case '0': c = 0; break;
    case '\\': c = '\\'; break; case '"': c = '"'; break; case '\'': c = '\''; break;
    case 'x':
      if (isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
        char h[3] = {p[1], p[2], 0};
        c = (int)strtol(h, NULL, 16);
        p += 2;
      }
      break;
  }
  if (c < 0) { err1("E001", line, col, "bad_escape", "got", sdupn(p, *p ? 1 : 0)); c = '?'; }
  if (*p && *p != '\n') p++;
  *pp = p;
  return c;
}
static void lex(void) {
  const char *p = src, *ls = src;
  int line = 1;
  for (;;) {
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; continue; }
    int col = (int)(p - ls) + 1;
    if (!*p) { addtok(T_NL, p, 0, line, col); addtok(T_EOF, p, 0, line, col); return; }
    if (*p == '\n') { addtok(T_NL, p, 1, line, col); p++; line++; ls = p; continue; }
    const char *s = p;
    if (isalpha((unsigned char)*p) || *p == '_') {
      while (isalnum((unsigned char)*p) || *p == '_') p++;
      int k = T_ID;
      for (size_t i = 0; i < sizeof KW / sizeof KW[0]; i++)
        if (strlen(KW[i].s) == (size_t)(p - s) && !strncmp(KW[i].s, s, (size_t)(p - s))) k = KW[i].k;
      Tok *t = addtok(k, s, (int)(p - s), line, col);
      t->str = sdupn(s, (size_t)(p - s));
      continue;
    }
    if (isdigit((unsigned char)*p)) {
      Buf nb = {0};
      int isf = 0, ovf = 0;
      unsigned long long v = 0;
      if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && isxdigit((unsigned char)p[2])) {
        p += 2;
        while (isxdigit((unsigned char)*p) || *p == '_') {
          if (*p != '_') {
            int dgt = isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10);
            if (v >> 60) ovf = 1;
            v = v * 16 + (unsigned)dgt;
          }
          p++;
        }
      } else {
        while (isdigit((unsigned char)*p) || *p == '_') {
          if (*p != '_') {
            bput(&nb, p, 1);
            unsigned dgt = (unsigned)(*p - '0');
            if (v > (~0ULL - dgt) / 10) ovf = 1;
            v = v * 10 + dgt;
          }
          p++;
        }
        if (p[0] == '.' && isdigit((unsigned char)p[1])) {
          isf = 1;
          bput(&nb, p++, 1);
          while (isdigit((unsigned char)*p)) bput(&nb, p++, 1);
        }
        if ((*p == 'e' || *p == 'E') && (isdigit((unsigned char)p[1]) || ((p[1] == '+' || p[1] == '-') && isdigit((unsigned char)p[2])))) {
          if (!isf) bputs(&nb, ".0");
          isf = 1;
          bput(&nb, p++, 1);
          if (*p == '+' || *p == '-') bput(&nb, p++, 1);
          while (isdigit((unsigned char)*p)) bput(&nb, p++, 1);
        }
      }
      Tok *t = addtok(isf ? T_FLOAT : T_INT, s, (int)(p - s), line, col);
      t->ival = v;
      t->str = nb.p;
      if (ovf && !isf) err0("E035", line, col, "literal_range");
      continue;
    }
    if (*p == '"') {
      Buf sb = {0};
      p++;
      while (*p && *p != '"' && *p != '\n') {
        char c;
        if (*p == '\\') { p++; c = (char)lex_escape(&p, line, (int)(p - ls)); }
        else c = *p++;
        bput(&sb, &c, 1);
      }
      if (*p != '"') err0("E002", line, col, "unterminated_string"); else p++;
      Tok *t = addtok(T_STR, s, (int)(p - s), line, col);
      t->str = sb.p ? sb.p : sdupn("", 0);
      t->slen = (int)sb.n;
      continue;
    }
    if (*p == '\'') {
      int c = 0;
      p++;
      if (*p == '\\') { p++; c = lex_escape(&p, line, col); }
      else if (*p && *p != '\n') c = (unsigned char)*p++;
      if (*p != '\'') err0("E002", line, col, "unterminated_char"); else p++;
      Tok *t = addtok(T_CHAR, s, (int)(p - s), line, col);
      t->ival = (unsigned long long)c;
      continue;
    }
    int k = -1, n = 1;
    switch (*p) {
      case '(': k = T_LP; break; case ')': k = T_RP; break; case '[': k = T_LB; break; case ']': k = T_RB; break;
      case '{': k = T_LC; break; case '}': k = T_RC; break; case ',': k = T_COMMA; break; case ':': k = T_COLON; break;
      case '@': k = T_AT; break; case ';': k = T_SEMI; break; case '~': k = T_TILDE; break; case '^': k = T_CARET; break;
      case '.': if (p[1] == '.') { k = T_DOTDOT; n = 2; } else k = T_DOT; break;
      case '?': if (p[1] == '?') { k = T_HOLE; n = 2; } else k = T_QUEST; break;
      case '=': if (p[1] == '=') { k = T_EQ; n = 2; } else k = T_ASSIGN; break;
      case '!': if (p[1] == '=') { k = T_NE; n = 2; } else k = T_NOT; break;
      case '<': if (p[1] == '=') { k = T_LE; n = 2; } else if (p[1] == '<') { k = T_SHL; n = 2; } else k = T_LT; break;
      case '>': if (p[1] == '=') { k = T_GE; n = 2; } else if (p[1] == '>') { k = T_SHR; n = 2; } else k = T_GT; break;
      case '&': if (p[1] == '&') { k = T_ANDAND; n = 2; } else k = T_AMP; break;
      case '|': if (p[1] == '|') { k = T_OROR; n = 2; } else k = T_PIPE; break;
      case '+': case '-': case '*': case '/': case '%':
        if (p[1] == '=') { k = T_OPASSIGN; n = 2; }
        else k = *p == '+' ? T_PLUS : *p == '-' ? T_MINUS : *p == '*' ? T_STAR : *p == '/' ? T_SLASH : T_PCT;
        break;
    }
    if (k < 0) { err1("E001", line, col, "unexpected_char", "got", sdupn(p, 1)); p++; continue; }
    addtok(k, p, n, line, col);
    p += n;
  }
}

/* index struct and enum names, then drop newlines inside (), [] and struct literals */
static Decl *add_decl(int kind, const char *name, int line, int col) {
  Decl *d = xmalloc(sizeof *d);
  d->kind = kind; d->name = name; d->cname = sfmt("k0_user_%s", name); d->line = line; d->col = col;
  if (decls_tail) decls_tail->next = d; else decls = d;
  decls_tail = d;
  return d;
}
static void index_types(void) {
  for (int i = 0; i + 1 < ntk; i++) {
    if ((tk[i].k != K_ST && tk[i].k != K_EN) || tk[i + 1].k != T_ID) continue;
    const char *name = tk[i + 1].str;
    if (find_any_decl(name) || ty_find(name)) { err1("E006", tk[i + 1].line, tk[i + 1].col, "redefined", "name", name); continue; }
    Decl *d = add_decl(tk[i].k == K_ST ? D_ST : D_EN, name, tk[i + 1].line, tk[i + 1].col);
    d->type = ty_new(tk[i].k == K_ST ? TY_STRUCT : TY_ENUM, name, sfmt("User_%s", name), d->cname);
    d->type->decl = d;
    if (d->kind == D_EN) d->type->state = 2;
  }
}
static void filter_newlines(void) {
  char *stack = xmalloc((size_t)ntk);
  int sp = 0, hdr = 0, out = 0;
  for (int i = 0; i < ntk; i++) {
    Tok t = tk[i];
    switch (t.k) {
      case K_FN: case K_ST: case K_EN: hdr = 1; break;
      case T_LP: case T_LB: stack[sp++] = 1; break;
      case T_LC: {
        int lit = 0;
        if (hdr) hdr = 0;
        else if (out > 0 && tk[out - 1].k == T_ID && (out < 2 || tk[out - 2].k != T_DOT) &&
                 find_decl(tk[out - 1].str, D_ST)) lit = 1;
        t.lit = lit;
        stack[sp++] = (char)lit;
        break;
      }
      case T_RP: case T_RB: case T_RC: if (sp > 0) sp--; break;
      case T_NL:
        if ((sp > 0 && stack[sp - 1]) || out == 0 || tk[out - 1].k == T_NL) continue;
        break;
    }
    tk[out++] = t;
  }
  free(stack);
  ntk = out;
}

/* ================= AST ================= */
enum { EX_INT, EX_FLOAT, EX_STR, EX_CHAR, EX_BOOL, EX_NONE, EX_HOLE, EX_IDENT, EX_BIN, EX_UN, EX_CALL, EX_CAST, EX_NEW,
       EX_INDEX, EX_SLICE, EX_FIELD, EX_SLIT, EX_ALIT, EX_TRY };
struct Expr {
  int kind, op, line, col, paren, chain, fl, nargs, slen;
  const char *s, *e;       /* source span */
  Expr *a, *b, *c;
  Expr **args;
  const char **fnames;
  const char *name, *str;
  Type *type; /* cast or allocation type, or the checked receiver type of a field */
  unsigned long long ival;
};
enum { ST_LET, ST_ASSIGN, ST_EXPR, ST_IF, ST_LOOP, ST_RT, ST_BK, ST_CT, ST_ARENA };
enum { LK_INF, LK_WHILE, LK_RANGE, LK_EACH };
struct Block { Stmt **st; int n, close_line; };
struct Stmt {
  int kind, line, col, mut, lk, els_line;
  const char *name, *name2;
  Type *type;
  Expr *e, *e2;
  Block *body, *elsb;
  Stmt *els;
};

/* ================= parser ================= */
static int p;
static jmp_buf pjmp;
static Tok *peek(void) { return &tk[p]; }
static Tok *advance(void) { Tok *t = &tk[p]; if (t->k != T_EOF) p++; return t; }
static int accept(int k) { if (tk[p].k == k) { p++; return 1; } return 0; }
static const char *tokdesc(Tok *t) {
  if (t->k == T_EOF) return "end of file";
  if (t->k == T_NL) return "newline";
  return sdupn(t->s, (size_t)t->len);
}
static const struct { const char *from, *to; } ALIAS[] = {
  {"else", "el"}, {"elif", "el if"}, {"return", "rt"}, {"while", "lp"}, {"for", "lp"}, {"loop", "lp"}, {"break", "bk"},
  {"continue", "ct"}, {"var", "mut"}, {"const", "let"}, {"func", "fn"}, {"def", "fn"}, {"function", "fn"},
  {"struct", "st"}, {"enum", "en"}};
static const char *alias_of(Tok *t) {
  if (t->k != T_ID) return NULL;
  for (size_t i = 0; i < sizeof ALIAS / sizeof ALIAS[0]; i++) if (!strcmp(ALIAS[i].from, t->str)) return ALIAS[i].to;
  return NULL;
}
static void synerr(const char *expected) {
  Tok *t = peek();
  const char *al = alias_of(t);
  if (al) err2("E028", t->line, t->col, "foreign_keyword", "got", t->str, "fix", al);
  else if (t->k == T_SEMI) err2("E032", t->line, t->col, "semicolon", "got", ";", "fix", "");
  else err2("E003", t->line, t->col, "syntax", "expected", expected, "got", tokdesc(t));
  longjmp(pjmp, 1);
}
static Tok *expect(int k, const char *what) { if (tk[p].k != k) synerr(what); return advance(); }
static const char *prev_end(void) { return tk[p - 1].s + tk[p - 1].len; }

static Type *slice_type(Tok *t, Type *elem) {
  if (elem->kind == TY_VOID) {
    err1("E013", t->line, t->col, "bad_type", "got", "[]v");
    return T_err;
  }
  return ty_slice(elem);
}
static Type *parse_type(void) {
  Tok *t = peek();
  if (accept(T_LB)) {
    expect(T_RB, "]");
    return slice_type(t, parse_type());
  }
  if (accept(T_QUEST)) {
    Type *e = parse_type();
    if (e->kind == TY_VOID) { err1("E013", t->line, t->col, "bad_type", "got", "?v"); return T_err; }
    return ty_opt(e);
  }
  if (accept(T_NOT)) return ty_res(parse_type());
  if (accept(K_MAP)) {
    expect(T_LT, "<");
    Type *k = parse_type();
    expect(T_COMMA, ",");
    Type *v = parse_type();
    if (peek()->k == T_SHR) { peek()->k = T_GT; peek()->s++; peek()->len = 1; peek()->col++; }
    else expect(T_GT, ">");
    if (k->kind == TY_ERR || v->kind == TY_ERR) return T_err;
    if (!(is_int(k) || k->kind == TY_BOOL || k->kind == TY_STR || k->kind == TY_ENUM) || v->kind == TY_VOID) {
      err1("E013", t->line, t->col, "bad_map_type", "got", sfmt("map<%s,%s>", k->name, v->name));
      return T_err;
    }
    return ty_map(k, v);
  }
  if (t->k == T_ID) {
    advance();
    Type *ty = ty_find(t->str);
    if (ty && ty->kind != TY_ERR && ty->kind < TY_SLICE) return ty;
    if (ty && (ty->kind == TY_STRUCT || ty->kind == TY_ENUM)) return ty;
    dstart("E013", t->line, t->col, "unknown_type");
    dkv("got", t->str);
    sug_reset();
    for (Type *c = types; c; c = c->next) if (c->kind != TY_ERR && (c->kind < TY_SLICE || c->kind >= TY_STRUCT)) sug_add(c->name, t->str);
    if (sug_best) dkv("fix", sug_best);
    dend();
    return T_err;
  }
  synerr("type");
  return T_err;
}
static int type_start(Tok *t) { return t->k == T_LB || t->k == T_QUEST || t->k == T_NOT || t->k == K_MAP || t->k == T_ID; }

static Expr *mk(int kind, Tok *t) {
  Expr *e = xmalloc(sizeof *e);
  e->kind = kind; e->line = t->line; e->col = t->col; e->s = t->s; e->e = t->s + t->len;
  return e;
}
static Expr *parse_expr(void);
static void parse_args(Expr *e, int close, const char *what) {
  int cap = 4;
  e->args = xmalloc(sizeof(Expr *) * (size_t)cap);
  while (peek()->k != close) {
    if (e->nargs == cap) { cap *= 2; e->args = realloc(e->args, sizeof(Expr *) * (size_t)cap); }
    e->args[e->nargs++] = parse_expr();
    if (!accept(T_COMMA)) break;
  }
  expect(close, what);
}
static Expr *parse_primary(void) {
  Tok *t = advance();
  Expr *e;
  switch (t->k) {
    case T_INT: e = mk(EX_INT, t); e->ival = t->ival; return e;
    case T_CHAR: e = mk(EX_CHAR, t); e->ival = t->ival; return e;
    case T_FLOAT: e = mk(EX_FLOAT, t); e->str = t->str; return e;
    case T_STR: e = mk(EX_STR, t); e->str = t->str; e->slen = t->slen; return e;
    case K_TRUE: case K_FALSE: e = mk(EX_BOOL, t); e->ival = t->k == K_TRUE; return e;
    case K_NONE: return mk(EX_NONE, t);
    case T_HOLE: return mk(EX_HOLE, t);
    case T_LP:
      e = parse_expr();
      expect(T_RP, ")");
      e->paren = 1; e->s = t->s; e->e = prev_end();
      return e;
    case T_LB:
      if (accept(T_RB)) {
        if (type_start(peek())) {
          e = mk(EX_NEW, t);
          e->type = slice_type(t, parse_type());
          expect(T_LP, "(");
          if (peek()->k != T_RP) e->a = parse_expr();
          expect(T_RP, ")");
        } else e = mk(EX_ALIT, t);
      } else {
        e = mk(EX_ALIT, t);
        parse_args(e, T_RB, "]");
      }
      e->e = prev_end();
      return e;
    case K_MAP:
      p--;
      e = mk(EX_NEW, t);
      e->type = parse_type();
      expect(T_LP, "(");
      expect(T_RP, ")");
      e->e = prev_end();
      return e;
    case T_ID:
      if (peek()->k == T_LP && is_primname(t->str)) {
        advance();
        e = mk(EX_CAST, t);
        e->type = ty_find(t->str);
        e->a = parse_expr();
        expect(T_RP, ")");
      } else if (accept(T_LP)) {
        e = mk(EX_CALL, t);
        e->name = t->str;
        parse_args(e, T_RP, ")");
      } else if (peek()->k == T_LC && peek()->lit) {
        advance();
        e = mk(EX_SLIT, t);
        e->name = t->str;
        int cap = 8;
        e->args = xmalloc(sizeof(Expr *) * (size_t)cap);
        e->fnames = xmalloc(sizeof(char *) * (size_t)cap);
        while (peek()->k != T_RC) {
          if (e->nargs == cap) {
            cap *= 2;
            e->args = realloc(e->args, sizeof(Expr *) * (size_t)cap);
            e->fnames = realloc(e->fnames, sizeof(char *) * (size_t)cap);
          }
          e->fnames[e->nargs] = expect(T_ID, "field name")->str;
          expect(T_COLON, ":");
          e->args[e->nargs++] = parse_expr();
          if (!accept(T_COMMA)) break;
        }
        expect(T_RC, "}");
      } else {
        e = mk(EX_IDENT, t);
        e->name = t->str;
      }
      e->e = prev_end();
      return e;
    default:
      p--;
      synerr("expression");
  }
  return NULL;
}
static Expr *parse_postfix(void) {
  Expr *e = parse_primary();
  for (;;) {
    Tok *t = peek();
    Expr *n;
    if (accept(T_LB)) {
      Expr *lo = NULL;
      if (peek()->k != T_DOTDOT) lo = parse_expr();
      if (accept(T_DOTDOT)) {
        n = mk(EX_SLICE, t);
        n->b = lo;
        if (peek()->k != T_RB) n->c = parse_expr();
      } else {
        n = mk(EX_INDEX, t);
        n->b = lo;
      }
      expect(T_RB, "]");
    } else if (accept(T_DOT)) {
      n = mk(EX_FIELD, t);
      n->name = expect(T_ID, "field name")->str;
    } else if (accept(T_QUEST)) {
      n = mk(EX_TRY, t);
    } else return e;
    n->a = e; n->s = e->s; n->e = prev_end(); n->line = e->line; n->col = e->col;
    e = n;
  }
}
static Expr *parse_unary(void) {
  Tok *t = peek();
  if (t->k == T_MINUS || t->k == T_NOT || t->k == T_TILDE) {
    advance();
    Expr *e = mk(EX_UN, t);
    e->op = t->k;
    e->a = parse_unary();
    e->e = prev_end();
    return e;
  }
  return parse_postfix();
}
static int prec(int k) {
  switch (k) {
    case T_OROR: return 1; case T_ANDAND: return 2;
    case T_EQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE: return 3;
    case T_PIPE: return 4; case T_CARET: return 5; case T_AMP: return 6;
    case T_SHL: case T_SHR: return 7; case T_PLUS: case T_MINUS: return 8;
    case T_STAR: case T_SLASH: case T_PCT: return 9;
  }
  return 0;
}
static const char *opstr(int k) {
  switch (k) {
    case T_OROR: return "||"; case T_ANDAND: return "&&"; case T_EQ: return "=="; case T_NE: return "!=";
    case T_LT: return "<"; case T_LE: return "<="; case T_GT: return ">"; case T_GE: return ">=";
    case T_PIPE: return "|"; case T_CARET: return "^"; case T_AMP: return "&"; case T_SHL: return "<<";
    case T_SHR: return ">>"; case T_PLUS: return "+"; case T_MINUS: return "-"; case T_STAR: return "*";
    case T_SLASH: return "/"; case T_PCT: return "%"; case T_NOT: return "!"; case T_TILDE: return "~";
  }
  return "?";
}
static Expr *parse_bin(int minp) {
  Expr *l = parse_unary();
  for (;;) {
    Tok *t = peek();
    int pr = prec(t->k);
    if (!pr || pr < minp) return l;
    advance();
    Expr *r = parse_bin(pr + 1);
    Expr *n = mk(EX_BIN, t);
    n->op = t->k; n->a = l; n->b = r; n->s = l->s; n->e = r->e; n->line = l->line; n->col = l->col;
    l = n;
  }
}
/* operator tiers: logical < comparison < arithmetic. Different operators of one tier must not mix. */
static int tier(int op) { int pr = prec(op); return pr <= 2 ? 1 : pr == 3 ? 2 : 3; }
static int mixbad(Expr *n, Expr *c) {
  return c->kind == EX_BIN && !c->paren && tier(c->op) == tier(n->op) && (c->op != n->op || tier(n->op) == 2);
}
static int has_mix(Expr *e) {
  if (e->kind != EX_BIN || e->paren) return 0;
  return mixbad(e, e->a) || mixbad(e, e->b) || has_mix(e->a) || has_mix(e->b);
}
static void fixtext(Expr *e, Buf *o) {
  if (e->kind != EX_BIN || e->paren) { bput(o, e->s, (size_t)(e->e - e->s)); return; }
  Expr *k[2] = {e->a, e->b};
  for (int i = 0; i < 2; i++) {
    int w = mixbad(e, k[i]);
    if (w) bputs(o, "(");
    fixtext(k[i], o);
    if (w) bputs(o, ")");
    if (i == 0) bprintf(o, " %s ", opstr(e->op));
  }
}
static Expr *parse_expr(void) {
  Expr *e = parse_bin(1);
  if (has_mix(e)) {
    Buf f = {0};
    fixtext(e, &f);
    err2("E014", e->line, e->col, "mixed_ops", "got", sdupn(e->s, (size_t)(e->e - e->s)), "fix", bstr(&f));
  }
  return e;
}

static Stmt *parse_stmt(void);
static Block *parse_block(void) {
  Block *b = xmalloc(sizeof *b);
  int cap = 8;
  b->st = xmalloc(sizeof(Stmt *) * (size_t)cap);
  expect(T_LC, "{");
  for (;;) {
    while (accept(T_NL)) {}
    if (peek()->k == T_RC) break;
    if (b->n == cap) { cap *= 2; b->st = realloc(b->st, sizeof(Stmt *) * (size_t)cap); }
    b->st[b->n++] = parse_stmt();
    if (peek()->k != T_NL && peek()->k != T_RC) synerr("newline");
  }
  b->close_line = advance()->line;
  return b;
}
static Stmt *parse_stmt(void) {
  Tok *t = peek();
  Stmt *s = xmalloc(sizeof *s);
  s->line = t->line; s->col = t->col;
  switch (t->k) {
    case K_LET: case K_MUT: {
      advance();
      s->kind = ST_LET; s->mut = t->k == K_MUT;
      Tok *n = expect(T_ID, "name");
      s->name = n->str; s->col = n->col;
      if (peek()->k != T_ASSIGN) {
        if (peek()->k == T_NL || peek()->k == T_RC) {
          err1("E024", n->line, n->col, "uninitialized", "name", n->str);
          longjmp(pjmp, 1);
        }
        s->type = parse_type();
      }
      if (peek()->k != T_ASSIGN) {
        err1("E024", n->line, n->col, "uninitialized", "name", n->str);
        longjmp(pjmp, 1);
      }
      advance();
      s->e = parse_expr();
      return s;
    }
    case K_IF:
      advance();
      s->kind = ST_IF;
      s->e = parse_expr();
      s->body = parse_block();
      if (peek()->k == T_NL && tk[p + 1].k == K_EL) p++;
      if (peek()->k == K_EL) {
        s->els_line = advance()->line;
        if (peek()->k == K_IF) s->els = parse_stmt();
        else s->elsb = parse_block();
      }
      return s;
    case K_LP:
      advance();
      s->kind = ST_LOOP;
      if (peek()->k == T_LC) s->lk = LK_INF;
      else if (peek()->k == T_ID && (tk[p + 1].k == K_IN || (tk[p + 1].k == T_COMMA && tk[p + 2].k == T_ID && tk[p + 3].k == K_IN))) {
        s->name = advance()->str;
        if (accept(T_COMMA)) s->name2 = advance()->str;
        advance();
        s->lk = LK_EACH;
        s->e = parse_expr();
        if (accept(T_DOTDOT)) { s->lk = LK_RANGE; s->e2 = parse_expr(); }
      } else { s->lk = LK_WHILE; s->e = parse_expr(); }
      s->body = parse_block();
      return s;
    case K_RT:
      advance();
      s->kind = ST_RT;
      if (peek()->k != T_NL && peek()->k != T_RC) s->e = parse_expr();
      return s;
    case K_BK: advance(); s->kind = ST_BK; return s;
    case K_CT: advance(); s->kind = ST_CT; return s;
    case T_AT: {
      advance();
      Tok *n = expect(T_ID, "arena");
      if (strcmp(n->str, "arena")) { p--; synerr("arena"); }
      s->kind = ST_ARENA;
      s->body = parse_block();
      return s;
    }
    default: {
      if (alias_of(t) && tk[p + 1].k != T_ASSIGN && tk[p + 1].k != T_LP && tk[p + 1].k != T_DOT && tk[p + 1].k != T_LB &&
          tk[p + 1].k != T_OPASSIGN)
        synerr("statement");
      s->e = parse_expr();
      if (accept(T_ASSIGN)) {
        s->kind = ST_ASSIGN;
        s->e2 = parse_expr();
      } else if (peek()->k == T_OPASSIGN) {
        Tok *o = advance();
        Expr *r = parse_expr();
        char *lv = sdupn(s->e->s, (size_t)(s->e->e - s->e->s));
        int par = r->kind == EX_BIN && !r->paren;
        err2("E027", o->line, o->col, "compound_assign", "got", sdupn(s->e->s, (size_t)(r->e - s->e->s)), "fix",
             sfmt(par ? "%s = %s %c (%.*s)" : "%s = %s %c %.*s", lv, lv, o->s[0], (int)(r->e - r->s), r->s));
        s->kind = ST_ASSIGN;
        s->e2 = r;
      } else s->kind = ST_EXPR;
      return s;
    }
  }
}
static int is_builtin(const char *n);
static void parse_decl(void) {
  Tok *t = advance();
  if (t->k == K_ST || t->k == K_EN) {
    Tok *n = expect(T_ID, "name");
    Decl *d = find_decl(n->str, t->k == K_ST ? D_ST : D_EN);
    int cap = 8, mine = d && d->line == n->line && d->col == n->col;
    const char **names = xmalloc(sizeof(char *) * (size_t)cap);
    Type **ftypes = xmalloc(sizeof(Type *) * (size_t)cap);
    int nf = 0;
    expect(T_LC, "{");
    for (;;) {
      while (accept(T_NL) || accept(T_COMMA)) {}
      if (peek()->k == T_RC) break;
      if (nf == cap) { cap *= 2; names = realloc(names, sizeof(char *) * (size_t)cap); ftypes = realloc(ftypes, sizeof(Type *) * (size_t)cap); }
      Tok *f = expect(T_ID, t->k == K_ST ? "field name" : "variant name");
      for (int i = 0; i < nf; i++) if (!strcmp(names[i], f->str)) err1("E006", f->line, f->col, "redefined", "name", f->str);
      names[nf] = f->str;
      ftypes[nf] = t->k == K_ST ? parse_type() : NULL;
      if (ftypes[nf] && ftypes[nf]->kind == TY_VOID) err1("E013", f->line, f->col, "bad_type", "got", "v");
      nf++;
    }
    advance();
    if (nf == 0) err1("E023", n->line, n->col, "empty_decl", "name", n->str);
    if (mine) { d->fnames = names; d->ftypes = ftypes; d->nf = nf; d->ok = 1; }
    return;
  }
  if (t->k != K_FN) { p--; synerr("fn, st or en"); }
  Tok *n = expect(T_ID, "function name");
  int dup = find_any_decl(n->str) != NULL || is_builtin(n->str) || is_primname(n->str);
  if (dup) err1("E006", n->line, n->col, "redefined", "name", n->str);
  int cap = 8, np = 0;
  const char **names = xmalloc(sizeof(char *) * (size_t)cap);
  Type **ptypes = xmalloc(sizeof(Type *) * (size_t)cap);
  int *pmut = xmalloc(sizeof(int) * (size_t)cap);
  expect(T_LP, "(");
  while (peek()->k != T_RP) {
    if (np == cap) {
      cap *= 2;
      names = realloc(names, sizeof(char *) * (size_t)cap);
      ptypes = realloc(ptypes, sizeof(Type *) * (size_t)cap);
      pmut = realloc(pmut, sizeof(int) * (size_t)cap);
    }
    pmut[np] = accept(K_MUT);
    Tok *pn = expect(T_ID, "parameter name");
    names[np] = pn->str;
    ptypes[np] = parse_type();
    if (ptypes[np]->kind == TY_VOID) err1("E013", pn->line, pn->col, "bad_type", "got", "v");
    np++;
    if (!accept(T_COMMA)) break;
  }
  expect(T_RP, ")");
  Type *ret = T_void;
  if (peek()->k != T_LC) ret = parse_type();
  Decl *d = dup ? xmalloc(sizeof *d) : add_decl(D_FN, n->str, n->line, n->col);
  d->kind = D_FN; d->name = n->str; d->line = t->line; d->col = n->col;
  d->fnames = names; d->ftypes = ptypes; d->pmut = pmut; d->nf = np; d->ret = ret;
  d->body = parse_block();
  d->ok = !dup;
}
static void parse_program(void) {
  p = 0;
  for (;;) {
    while (accept(T_NL)) {}
    if (peek()->k == T_EOF) break;
    int start = p;
    if (setjmp(pjmp) == 0) {
      parse_decl();
      if (peek()->k != T_NL && peek()->k != T_EOF) synerr("newline");
    } else {
      if (p == start) p++;
      while (peek()->k != T_EOF && !((peek()->k == K_FN || peek()->k == K_ST || peek()->k == K_EN || peek()->k == T_ID) && peek()->col == 1)) p++;
    }
  }
}

/* ================= C type emission ================= */
static Buf o_fwd, o_slices, o_defs, o_tfns, o_protos, o_body;
static int ensure(Type *t, int complete) {
  switch (t->kind) {
    case TY_SLICE:
      if (t->state) return 1;
      t->state = 2;
      ensure(t->elem, 0);
      bprintf(&o_fwd, "K0_SLICE_FWD(%s)\n", t->elem->mname);
      bprintf(&o_slices, "K0_SLICE_DEF(%s, %s)\n", t->elem->cname, t->elem->mname);
      bprintf(&o_tfns, "K0_SLICE_FNS(%s, %s)\n", t->elem->cname, t->elem->mname);
      return 1;
    case TY_OPT: case TY_RES: {
      const char *w = t->kind == TY_OPT ? "OPT" : "RES";
      if (t->state == 2) return 1;
      if (t->state == 1) return 0;
      t->state = 1;
      if (!t->fwd) { t->fwd = 1; bprintf(&o_fwd, "K0_%s_FWD(%s)\n", w, t->elem->mname); }
      if (!ensure(t->elem, 1)) { t->state = 0; return !complete; }
      bprintf(&o_defs, "K0_%s_DEF(%s, %s)\n", w, t->elem->cname, t->elem->mname);
      bprintf(&o_tfns, "K0_%s_FNS(%s, %s)\n", w, t->elem->cname, t->elem->mname);
      t->state = 2;
      return 1;
    }
    case TY_MAP:
      ensure(t->key, 0);
      ensure(t->elem, 0);
      return 1;
    case TY_STRUCT: {
      if (t->state == 2) return 1;
      if (t->state == 1) return !complete;
      t->state = 1;
      int ok = 1;
      Decl *d = t->decl;
      for (int i = 0; i < d->nf; i++) if (!ensure(d->ftypes[i], 1)) ok = 0;
      bprintf(&o_defs, "struct %s {", d->cname);
      for (int i = 0; i < d->nf; i++) bprintf(&o_defs, " %s %s;", d->ftypes[i]->cname, field_name(d->fnames[i]));
      if (d->nf == 0) bputs(&o_defs, " char empty_;");
      bputs(&o_defs, " };\n");
      t->state = 2;
      return ok;
    }
    default: return 1;
  }
}
static const char *cn(Type *t) { ensure(t, 0); return t->cname; }

/* ================= checker + emitter ================= */
typedef struct { const char *name, *cname; Type *type; int mut, adepth; } Var;
static Var vars[4096];
static int nvars;
static Decl *curfn;
static int adepth, nloops, tmpn, hoist;
static int loop_adepth[256];
static Buf *pre;
static int o_line = -1000, o_indent;

static Var *find_var(const char *n) {
  for (int i = nvars - 1; i >= 0; i--) if (!strcmp(vars[i].name, n)) return &vars[i];
  return NULL;
}
static Var *declare(const char *name, Type *t, int mut, int line, int col) {
  Var *v = find_var(name);
  if (v || find_any_decl(name) || is_primname(name)) {
    err1("E006", line, col, "redefined", "name", name);
    if (v) return v;
  }
  if (nvars == 4096) { err0("E000", line, col, "too_many_locals"); exit(1); }
  v = &vars[nvars++];
  v->name = name; v->cname = sfmt("k0_local_%s", name); v->type = t; v->mut = mut; v->adepth = adepth;
  return v;
}
static const char *aname(int d) { return d == 0 ? "_a" : sfmt("_a%d", d); }
static const char *frees(int down_to) {
  Buf b = {0};
  for (int d = adepth; d > down_to; d--) bprintf(&b, "k0_arena_free(%s); ", aname(d));
  return bstr(&b);
}
static void cstring(Buf *o, const char *s, int n);
static void sync_line(int line) {
  if (line == o_line) { bputs(&o_body, " "); return; }
  if (line > o_line && line - o_line <= 3) {
    while (o_line < line) { bputs(&o_body, "\n"); o_line++; }
  } else {
    bprintf(&o_body, "\n#line %d ", line);
    cstring(&o_body, srcname, (int)strlen(srcname));
    bputs(&o_body, "\n");
    o_line = line;
  }
  for (int i = 0; i < o_indent; i++) bputs(&o_body, "  ");
}
static void emit(const char *s) { bputs(&o_body, s); }

static int is_lit(Expr *e);
static char *srctext(Expr *e) { return sdupn(e->s, (size_t)(e->e - e->s)); }
static void mismatch(Expr *e, Type *want, Type *got) {
  dstart("E005", e->line, e->col, "type_mismatch");
  dkv("expected", want->name);
  dkv("got", got->name);
  char *s = srctext(e);
  if (is_num(want) && is_num(got)) dkv("fix", sfmt("%s(%s)", want->name, s));
  else if ((want->kind == TY_OPT || want->kind == TY_RES) && (want->elem == got || (is_lit(e) && is_num(want->elem))))
    dkv("fix", sfmt(want->kind == TY_OPT ? "some(%s)" : "ok(%s)", s));
  else if (want->kind == TY_STR && (is_num(got) || got->kind == TY_BOOL)) dkv("fix", sfmt("str(%s)", s));
  else if ((got->kind == TY_OPT || got->kind == TY_RES) && got->elem == want)
    dkv("fix", sfmt(curfn && curfn->ret->kind == got->kind ? "%s?" : "%s.val", s));
  dend();
}
static void badop(Expr *e, const char *op, Type *t) { err2("E012", e->line, e->col, "bad_operand", "op", op, "type", t->name); }
static void hole(Expr *e, Type *want) {
  nerr++;
  if (ndiag++ >= MAXDIAG) return;
  Buf b = {0};
  bprintf(&b, "{\"code\":\"H001\",\"line\":%d,\"col\":%d,\"expected\":", e->line, e->col);
  jstr(&b, want ? want->name : "unknown");
  bputs(&b, ",\"in_scope\":[");
  for (int i = 0; i < nvars; i++) {
    if (i) bputs(&b, ",");
    jstr(&b, sfmt("%s:%s", vars[i].name, vars[i].type->name));
  }
  bputs(&b, "]}");
  fprintf(stderr, "%s\n", b.p);
}

/* evaluation-order analysis. C does not fix the order of operands and arguments. K0 does: left to right.
 * A statement is hoisted into temporaries when the order can be seen. */
enum { F_READ = 1, F_CALL = 2, F_TRAP = 4 };
static int needs_order(int a, int b) {
  return ((a & F_CALL) && b) || ((b & F_CALL) && a) || ((a & F_TRAP) && (b & F_TRAP));
}
static int scan(Expr *e, int *ordered) {
  if (!e) return 0;
  int children = 0;
  Expr *k[3] = {e->a, e->b, e->c};
  int lazy = e->kind == EX_BIN && (e->op == T_ANDAND || e->op == T_OROR);
  for (int i = 0; i < 3 + e->nargs; i++) {
    int f = scan(i < 3 ? k[i] : e->args[i - 3], ordered);
    if (!lazy && needs_order(children, f)) *ordered = 1;
    children |= f;
  }
  switch (e->kind) {
    case EX_IDENT: e->fl = F_READ; break;
    case EX_FIELD: e->fl = !strcmp(e->name, "val") ? F_TRAP : F_READ; break;
    case EX_CALL: e->fl = F_CALL; break;
    case EX_INDEX: case EX_SLICE: case EX_CAST: case EX_NEW: case EX_ALIT: e->fl = F_TRAP; break;
    case EX_BIN:
      /* Addition can allocate a string. The other checked operators can trap. */
      if (e->op == T_PLUS || e->op == T_SLASH || e->op == T_PCT || e->op == T_SHL || e->op == T_SHR) e->fl = F_TRAP;
      break;
    case EX_TRY: *ordered = 1; return children | F_TRAP;
  }
  return children | e->fl;
}
static int scan2(Expr *a, Expr *b) {
  int ordered = 0;
  int left = scan(a, &ordered);
  int right = scan(b, &ordered);
  return ordered || needs_order(left, right);
}
static Var *root_var(Expr *e) {
  while (e->kind == EX_FIELD || e->kind == EX_INDEX || e->kind == EX_SLICE || e->kind == EX_TRY) e = e->a;
  return e->kind == EX_IDENT ? find_var(e->name) : NULL;
}
static int is_lit(Expr *e) {
  if (e->kind == EX_UN && e->op == T_MINUS) return is_lit(e->a);
  return e->kind == EX_INT || e->kind == EX_FLOAT || e->kind == EX_CHAR;
}

static Type *gx(Expr *e, Type *want, Buf *o);
static Type *gx1(Expr *e, Type *want, Buf *o);
static Type *gxw(Expr *e, Type *want, Buf *o) {
  Type *t = gx(e, want, o);
  if (t != want && t->kind != TY_ERR && want->kind != TY_ERR) { mismatch(e, want, t); return T_err; }
  return t;
}
static const char *par(Expr *x, Buf *t) {
  return (x->kind == EX_BIN || x->kind == EX_UN) ? sfmt("(%s)", bstr(t)) : bstr(t);
}
static void gpair(Expr *a, Expr *b, Type *w, Buf *A, Buf *B, Type **ta, Type **tb) {
  if (is_lit(a) && !is_lit(b)) {
    *tb = gx(b, w, B);
    *ta = gx(a, (*tb)->kind != TY_ERR ? *tb : w, A);
  } else {
    *ta = gx(a, w, A);
    *tb = gx(b, (*ta)->kind != TY_ERR ? *ta : w, B);
  }
}
static Type *glit_int(Expr *e, Type *want, Buf *o, int neg) {
  Type *t = (want && is_num(want)) ? want : (e->kind == EX_CHAR ? T_u8 : T_i64);
  unsigned long long v = e->ival;
  if (is_float(t)) { bprintf(o, "%s%llu.0%s", neg ? "-" : "", v, t == T_f32 ? "f" : ""); return t; }
  int bits = tbits(t), sg = is_signed(t);
  unsigned long long max = sg ? (1ULL << (bits - 1)) - 1 : (bits == 64 ? ~0ULL : (1ULL << bits) - 1);
  if (neg ? (sg ? v > max + 1 : v != 0) : v > max) err1("E035", e->line, e->col, "literal_range", "type", t->name);
  if (neg && v == 9223372036854775808ULL) bputs(o, "(-9223372036854775807LL - 1)");
  else if (t == T_i32 && neg && v == 2147483648ULL) bputs(o, "(-2147483647 - 1)");
  else {
    const char *suffix = bits == 64 ? (sg ? "LL" : "ULL") : bits == 32 && !sg ? "U" : "";
    bprintf(o, "%s%llu%s", neg ? "-" : "", v, suffix);
  }
  return t;
}
static void cstring(Buf *o, const char *s, int n) {
  bputs(o, "\"");
  for (int i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\' && c != '?') bput(o, (const char *)&s[i], 1);
    else bprintf(o, "\\%03o", c);
  }
  bputs(o, "\"");
}
static void undefined(Expr *e) {
  dstart("E004", e->line, e->col, "undefined");
  dkv("name", e->name);
  sug_reset();
  for (int i = 0; i < nvars; i++) sug_add(vars[i].name, e->name);
  for (Decl *d = decls; d; d = d->next) if (d->kind != D_FN) sug_add(d->name, e->name);
  if (sug_best) dkv("fix", sug_best);
  dend();
}
static void arena_escape(Expr *e, const char *name) { err1("E020", e->line, e->col, "arena_escape", "name", name); }
static Type *glv(Expr *e, Buf *o, Var **root, int *put);
static Type *gcall(Expr *e, Type *want, Buf *o);

static const char *save_value(Type *t, const char *value) {
  const char *name = sfmt("_t%d", ++tmpn);
  bprintf(pre, "%s %s = %s; ", cn(t), name, value);
  return name;
}

static Type *gx(Expr *e, Type *want, Buf *o) {
  if (want && want->kind == TY_ERR) want = NULL;
  Type *t;
  if (hoist && e->fl) {
    Buf x = {0};
    t = gx1(e, want, &x);
    const char *value = bstr(&x);
    if (t->kind != TY_VOID && t->kind != TY_ERR) value = save_value(t, value);
    bputs(o, value);
  } else t = gx1(e, want, o);
  if (adepth > 0 && !e->chain &&
      (e->kind == EX_IDENT || e->kind == EX_FIELD || e->kind == EX_INDEX || e->kind == EX_SLICE || e->kind == EX_TRY) &&
      t->kind != TY_ERR && wps(t)) {
    Var *r = root_var(e);
    if (r && r->adepth < adepth) arena_escape(e, r->name);
  }
  return t;
}
static Type *gx1(Expr *e, Type *want, Buf *o) {
  switch (e->kind) {
    case EX_INT: case EX_CHAR: return glit_int(e, want, o, 0);
    case EX_FLOAT: {
      Type *t = (want && is_float(want)) ? want : T_f64;
      bprintf(o, "%s%s", e->str, t == T_f32 ? "f" : "");
      return t;
    }
    case EX_STR: bputs(o, "K0_STR("); cstring(o, e->str, e->slen); bputs(o, ")"); return T_str;
    case EX_BOOL: bputs(o, e->ival ? "true" : "false"); return T_bool;
    case EX_NONE:
      if (!want || want->kind != TY_OPT) { err1("E016", e->line, e->col, "no_context", "got", "none"); return T_err; }
      cn(want);
      bprintf(o, "K0_NONE(%s)", want->elem->mname);
      return want;
    case EX_HOLE: hole(e, want); bputs(o, "0"); return want ? want : T_err;
    case EX_IDENT: {
      Var *v = find_var(e->name);
      if (!v) { undefined(e); bputs(o, "0"); return T_err; }
      bputs(o, v->cname);
      return v->type;
    }
    case EX_UN: {
      Buf A = {0};
      if (e->op == T_MINUS && (e->a->kind == EX_INT || e->a->kind == EX_CHAR)) return glit_int(e->a, want, o, 1);
      if (e->op == T_NOT) { gxw(e->a, T_bool, &A); bprintf(o, "!%s", par(e->a, &A)); return T_bool; }
      Type *t = gx(e->a, want && is_num(want) ? want : NULL, &A);
      if (t->kind == TY_ERR) return t;
      if (e->op == T_MINUS ? !(is_signed(t) || is_float(t)) : !is_int(t)) { badop(e, opstr(e->op), t); return T_err; }
      if (is_int(t) && (tbits(t) < 32 || e->op == T_TILDE)) bprintf(o, "(%s)(%s%s)", t->cname, opstr(e->op), par(e->a, &A));
      else bprintf(o, "%s%s", opstr(e->op), par(e->a, &A));
      return t;
    }
    case EX_BIN: {
      int op = e->op;
      Buf A = {0}, B = {0};
      Type *ta, *tb;
      if (op == T_ANDAND || op == T_OROR) {
        if (hoist) {
          gxw(e->a, T_bool, &A);
          int n = ++tmpn;
          bprintf(pre, "bool _t%d = %s; if (%s_t%d) { ", n, bstr(&A), op == T_OROR ? "!" : "", n);
          gxw(e->b, T_bool, &B);
          bprintf(pre, "_t%d = %s; } ", n, bstr(&B));
          bprintf(o, "_t%d", n);
        } else {
          gxw(e->a, T_bool, &A);
          gxw(e->b, T_bool, &B);
          bprintf(o, "%s %s %s", par(e->a, &A), opstr(op), par(e->b, &B));
        }
        return T_bool;
      }
      int cmp = tier(op) == 2;
      Type *w = (!cmp && want && (is_num(want) || want->kind == TY_STR)) ? want : NULL;
      if (op == T_SHL || op == T_SHR) {
        ta = gx(e->a, w, &A);
        tb = gx(e->b, NULL, &B);
        if (ta->kind == TY_ERR || tb->kind == TY_ERR) return T_err;
        if (!is_int(ta)) { badop(e->a, opstr(op), ta); return T_err; }
        if (!is_int(tb)) { badop(e->b, opstr(op), tb); return T_err; }
        bprintf(o, "K0_%s(%s, %s, %s)", op == T_SHL ? "SHL" : "SHR", ta->mname, bstr(&A), bstr(&B));
        return ta;
      }
      gpair(e->a, e->b, w, &A, &B, &ta, &tb);
      if (ta->kind == TY_ERR || tb->kind == TY_ERR) return cmp ? T_bool : T_err;
      if (ta != tb) { mismatch(e->b, ta, tb); return cmp ? T_bool : T_err; }
      const char *pa = (e->a->kind == EX_BIN && e->a->op == op) ? bstr(&A) : par(e->a, &A), *pb = par(e->b, &B);
      if (cmp) {
        int eq = op == T_EQ || op == T_NE;
        if (ta->kind == TY_STR) {
          if (eq) bprintf(o, "%sk0_str_eq(%s, %s)", op == T_NE ? "!" : "", bstr(&A), bstr(&B));
          else bprintf(o, "k0_str_cmp(%s, %s) %s 0", bstr(&A), bstr(&B), opstr(op));
        } else if (is_num(ta) || (eq && (ta->kind == TY_BOOL || ta->kind == TY_ENUM))) bprintf(o, "%s %s %s", pa, opstr(op), pb);
        else badop(e, opstr(op), ta);
        return T_bool;
      }
      if (ta->kind == TY_STR && op == T_PLUS) { bprintf(o, "k0_str_cat(%s, %s, %s)", aname(adepth), bstr(&A), bstr(&B)); return T_str; }
      if (!is_num(ta)) { badop(e, opstr(op), ta); return T_err; }
      if (is_float(ta)) {
        if (prec(op) < 8 || op == T_PCT) { badop(e, opstr(op), ta); return T_err; }
        bprintf(o, "%s %s %s", pa, opstr(op), pb);
        return ta;
      }
      if (op == T_SLASH || op == T_PCT) bprintf(o, "K0_%s(%s, %s, %s)", op == T_SLASH ? "DIV" : "MOD", ta->mname, bstr(&A), bstr(&B));
      else if (tbits(ta) < 32) {
        if (prec(op) >= 8) bprintf(o, "(%s)((unsigned)(%s) %s %s)", ta->cname, bstr(&A), opstr(op), pb);
        else bprintf(o, "(%s)(%s %s %s)", ta->cname, pa, opstr(op), pb);
      } else if (is_lit(e->a) && is_lit(e->b)) bprintf(o, "(%s)%s %s %s", ta->cname, pa, opstr(op), pb);
      else bprintf(o, "%s %s %s", pa, opstr(op), pb);
      return ta;
    }
    case EX_CALL: return gcall(e, want, o);
    case EX_CAST: {
      Type *to = e->type;
      Buf A = {0};
      /* Casts from smaller integer literals may deliberately narrow or wrap. */
      int contextual = (is_lit(e->a) && is_float(to)) || (e->a->kind == EX_INT && to->kind == TY_U64);
      Type *from = gx(e->a, contextual ? to : NULL, &A);
      const char *a = bstr(&A), *ar = aname(adepth);
      if (from->kind == TY_ERR) return to;
      if (from == to) bputs(o, par(e->a, &A));
      else if (is_num(to) && is_float(from) && is_int(to)) bprintf(o, "K0_F2I(%s, %s)", to->mname, a);
      else if (is_num(to) && (is_num(from) || from->kind == TY_ENUM || from->kind == TY_BOOL)) bprintf(o, "(%s)(%s)", to->cname, a);
      else if (to == T_str && is_int(from)) bprintf(o, "k0_str_%s(%s, %s)", is_signed(from) ? "i64" : "u64", ar, a);
      else if (to == T_str && is_float(from)) bprintf(o, "k0_str_%s(%s, %s)", from->name, ar, a);
      else if (to == T_str && from->kind == TY_BOOL) bprintf(o, "k0_str_bool(%s)", a);
      else if (to == T_str && from == ty_slice(T_u8)) bprintf(o, "k0_str_from_bytes(%s, %s)", ar, a);
      else if (to == T_str && from->kind == TY_ENUM) bprintf(o, "k0_enum_name(k0_names_%s, %d, %s)", from->name, from->decl->nf, a);
      else err2("E022", e->line, e->col, "bad_cast", "from", from->name, "to", to->name);
      return to;
    }
    case EX_NEW: {
      Type *t = e->type;
      if (t->kind == TY_ERR) return t;
      cn(t);
      if (t->kind == TY_SLICE) {
        Buf A = {0};
        if (e->a) { Type *n = gx(e->a, NULL, &A); if (n->kind != TY_ERR && !is_int(n)) mismatch(e->a, T_i64, n); }
        bprintf(o, "K0_NEW(%s, %s, %s)", t->elem->mname, aname(adepth), e->a ? bstr(&A) : "0");
      } else
        bprintf(o, "k0_map_new(%s, sizeof(%s), sizeof(%s), %s)", aname(adepth), cn(t->key), cn(t->elem), t->key == T_str ? "true" : "false");
      return t;
    }
    case EX_INDEX: {
      Buf A = {0}, I = {0};
      e->a->chain = 1;
      Type *bt = gx(e->a, NULL, &A);
      if (bt->kind == TY_MAP) {
        gxw(e->b, bt->key, &I);
        bprintf(o, "K0_MAP_AT(%s, %s, %s, %s)", cn(bt->elem), cn(bt->key), bstr(&A), bstr(&I));
        return bt->elem;
      }
      Type *it = gx(e->b, NULL, &I);
      if (bt->kind == TY_ERR) return T_err;
      if (it->kind != TY_ERR && !is_int(it)) mismatch(e->b, T_i64, it);
      if (bt->kind == TY_SLICE) {
        if (e->a->kind == EX_IDENT) bprintf(o, "K0_IDX(%s, %s)", bstr(&A), bstr(&I));
        else bprintf(o, "K0_AT(%s, %s, %s)", bt->elem->mname, bstr(&A), bstr(&I));
        return bt->elem;
      }
      if (bt->kind == TY_STR) { bprintf(o, "K0_STR_AT(%s, %s)", bstr(&A), bstr(&I)); return T_u8; }
      badop(e, "[]", bt);
      return T_err;
    }
    case EX_SLICE: {
      Buf A = {0}, L = {0}, H = {0};
      e->a->chain = 1;
      Type *bt = gx(e->a, NULL, &A);
      Expr *k[2] = {e->b, e->c};
      for (int i = 0; i < 2; i++) {
        if (!k[i]) continue;
        Type *it = gx(k[i], NULL, i ? &H : &L);
        if (it->kind != TY_ERR && !is_int(it)) mismatch(k[i], T_i64, it);
      }
      if (bt->kind == TY_ERR) return T_err;
      const char *lo = e->b ? bstr(&L) : "0", *hi = e->c ? bstr(&H) : "0", *open = e->c ? "false" : "true";
      if (bt->kind == TY_SLICE) bprintf(o, "K0_SUB(%s, %s, %s, %s, %s)", bt->elem->mname, bstr(&A), lo, hi, open);
      else if (bt->kind == TY_STR) bprintf(o, "K0_STR_SUB(%s, %s, %s, %s)", bstr(&A), lo, hi, open);
      else { badop(e, "[..]", bt); return T_err; }
      return bt;
    }
    case EX_FIELD: {
      const char *f = e->name;
      if (e->a->kind == EX_IDENT && !find_var(e->a->name)) {
        Decl *d = find_decl(e->a->name, D_EN);
        if (d) {
          for (int i = 0; i < d->nf; i++)
            if (!strcmp(d->fnames[i], f)) { bputs(o, enum_constant(d, f)); return d->type; }
          dstart("E009", e->line, e->col, "unknown_field");
          dkv("name", f); dkv("type", d->name);
          sug_reset();
          for (int i = 0; i < d->nf; i++) sug_add(d->fnames[i], f);
          if (sug_best) dkv("fix", sug_best);
          dend();
          return d->type;
        }
      }
      Buf A = {0};
      e->a->chain = 1;
      Type *bt = gx(e->a, NULL, &A);
      const char *a = par(e->a, &A);
      e->type = bt;
      switch (bt->kind) {
        case TY_ERR: return T_err;
        case TY_STRUCT:
          for (int i = 0; i < bt->decl->nf; i++)
            if (!strcmp(bt->decl->fnames[i], f)) { bprintf(o, "%s.%s", a, field_name(f)); return bt->decl->ftypes[i]; }
          break;
        case TY_SLICE: case TY_STR: if (!strcmp(f, "len")) { bprintf(o, "%s.len", a); return T_i64; } break;
        case TY_MAP: if (!strcmp(f, "len")) { bprintf(o, "k0_map_len(%s)", a); return T_i64; } break;
        case TY_OPT: case TY_RES:
          if (!strcmp(f, "ok")) { bprintf(o, "%s.ok", a); return T_bool; }
          if (!strcmp(f, "err") && bt->kind == TY_RES) { bprintf(o, "%s.err", a); return T_str; }
          if (!strcmp(f, "val") && bt->elem->kind != TY_VOID) { bprintf(o, "K0_UNWRAP(%s, %s)", bt->mname, a); return bt->elem; }
          break;
      }
      dstart("E009", e->line, e->col, "unknown_field");
      dkv("name", f); dkv("type", bt->name);
      sug_reset();
      if (bt->kind == TY_STRUCT) for (int i = 0; i < bt->decl->nf; i++) sug_add(bt->decl->fnames[i], f);
      else if (bt->kind == TY_OPT || bt->kind == TY_RES) {
        sug_add("ok", f);
        if (bt->elem->kind != TY_VOID) sug_add("val", f);
        if (bt->kind == TY_RES) sug_add("err", f);
      }
      else if (bt->kind == TY_SLICE || bt->kind == TY_STR || bt->kind == TY_MAP) sug_add("len", f);
      if (sug_best) dkv("fix", sug_best);
      dend();
      return T_err;
    }
    case EX_SLIT: {
      Decl *d = find_decl(e->name, D_ST);
      int *seen = xmalloc(sizeof(int) * (size_t)(d->nf + 1));
      cn(d->type);
      bprintf(o, "((%s){ ", d->cname);
      for (int i = 0; i < e->nargs; i++) {
        int fi = -1;
        for (int j = 0; j < d->nf; j++) if (!strcmp(d->fnames[j], e->fnames[i])) fi = j;
        Buf A = {0};
        if (fi < 0) {
          dstart("E009", e->args[i]->line, e->args[i]->col, "unknown_field");
          dkv("name", e->fnames[i]); dkv("type", d->name);
          sug_reset();
          for (int j = 0; j < d->nf; j++) sug_add(d->fnames[j], e->fnames[i]);
          if (sug_best) dkv("fix", sug_best);
          dend();
          gx(e->args[i], NULL, &A);
          continue;
        }
        if (seen[fi]++) err1("E006", e->args[i]->line, e->args[i]->col, "redefined", "name", e->fnames[i]);
        gxw(e->args[i], d->ftypes[fi], &A);
        bprintf(o, "%s.%s = %s", i ? ", " : "", field_name(e->fnames[i]), bstr(&A));
      }
      for (int j = 0; j < d->nf; j++)
        if (!seen[j]) err2("E023", e->line, e->col, "missing_field", "name", d->fnames[j], "type", d->ftypes[j]->name);
      bputs(o, " })");
      return d->type;
    }
    case EX_ALIT: {
      Type *et = want && want->kind == TY_SLICE ? want->elem : NULL;
      if (e->nargs == 0) {
        if (!et) { err1("E016", e->line, e->col, "no_context", "got", "[]"); return T_err; }
        bprintf(o, "((%s){ 0, 0, 0 })", cn(want));
        return want;
      }
      Buf *x = xmalloc(sizeof(Buf) * (size_t)e->nargs);
      int pv = 0;
      if (!et) {
        while (pv < e->nargs && is_lit(e->args[pv])) pv++;
        if (pv == e->nargs) pv = 0;
        et = gx(e->args[pv], NULL, &x[pv]);
      } else pv = -1;
      for (int i = 0; i < e->nargs; i++) if (i != pv) gxw(e->args[i], et, &x[i]);
      if (et->kind == TY_ERR) return T_err;
      if (et->kind == TY_VOID) { badop(e, "[]", et); return T_err; }
      Type *t = ty_slice(et);
      cn(t);
      bprintf(o, "K0_LIT(%s, %s, %d, ((%s[]){ ", et->mname, aname(adepth), e->nargs, et->cname);
      for (int i = 0; i < e->nargs; i++) bprintf(o, "%s%s", i ? ", " : "", bstr(&x[i]));
      bputs(o, " }))");
      return t;
    }
    case EX_TRY: {
      Buf A = {0};
      e->a->chain = 1;
      Type *t = gx1(e->a, NULL, &A), *rt = curfn->ret;
      if (t->kind == TY_ERR) return T_err;
      if ((t->kind != TY_OPT && t->kind != TY_RES) || rt->kind != t->kind) {
        err2("E015", e->line, e->col, "bad_try", "got", t->name, "fn_returns", rt->name);
        return T_err;
      }
      int n = ++tmpn;
      const char *r = t->kind == TY_RES ? sfmt("K0_ERRS(%s, _t%d.err)", rt->elem->mname, n) : sfmt("K0_NONE(%s)", rt->elem->mname);
      bprintf(pre, "%s _t%d = %s; if (!_t%d.ok) ", cn(t), n, bstr(&A), n);
      if (adepth > 0) bprintf(pre, "{ %sreturn %s; } ", frees(0), r);
      else bprintf(pre, "return %s; ", r);
      if (t->elem->kind == TY_VOID) bputs(o, "(void)0");
      else bprintf(o, "_t%d.val", n);
      return t->elem;
    }
  }
  return T_err;
}

/* lvalues: a chain of fields and indexes that starts at a variable */
static Type *glv(Expr *e, Buf *o, Var **root, int *put) {
  Buf A = {0}, I = {0};
  switch (e->kind) {
    case EX_IDENT: {
      Var *v = find_var(e->name);
      if (!v) { undefined(e); return T_err; }
      *root = v;
      bputs(o, v->cname);
      return v->type;
    }
    case EX_FIELD: {
      Type *bt = glv(e->a, &A, root, NULL);
      if (bt->kind == TY_ERR) return bt;
      if (bt->kind == TY_STRUCT)
        for (int i = 0; i < bt->decl->nf; i++)
          if (!strcmp(bt->decl->fnames[i], e->name)) { bprintf(o, "%s.%s", bstr(&A), field_name(e->name)); return bt->decl->ftypes[i]; }
      err2("E031", e->line, e->col, "not_assignable", "name", e->name, "type", bt->name);
      return T_err;
    }
    case EX_INDEX: {
      Type *bt = glv(e->a, &A, root, NULL);
      if (bt->kind == TY_ERR) { gx(e->b, NULL, &I); return bt; }
      const char *base = bstr(&A);
      if (hoist && (bt->kind == TY_MAP || bt->kind == TY_SLICE)) base = save_value(bt, base);
      if (bt->kind == TY_MAP) {
        gxw(e->b, bt->key, &I);
        if (put) {
          *put = 1;
          if (hoist) bprintf(pre, "k0_map_check_write(%s, _d, __LINE__); ", base);
          bprintf(o, "K0_MAP_PUT(%s, %s, %s, %s, %s)", cn(bt->elem), cn(bt->key), aname(adepth), base, bstr(&I));
        } else {
          bprintf(o, "K0_MAP_AT(%s, %s, %s, %s)", cn(bt->elem), cn(bt->key), base, bstr(&I));
          /* Check the key now. A later call can relocate the map's entries. */
          if (hoist) bprintf(pre, "(void)&(%s); ", bstr(o));
        }
        return bt->elem;
      }
      Type *it = gx(e->b, NULL, &I);
      if (it->kind != TY_ERR && !is_int(it)) mismatch(e->b, T_i64, it);
      if (bt->kind == TY_SLICE) {
        if (hoist) {
          int n = ++tmpn;
          bprintf(pre, "%s *_p%d = &K0_AT(%s, %s, %s); ", cn(bt->elem), n, bt->elem->mname, base, bstr(&I));
          bprintf(o, "(*_p%d)", n);
        } else if (e->a->kind == EX_IDENT) bprintf(o, "K0_IDX(%s, %s)", base, bstr(&I));
        else bprintf(o, "K0_AT(%s, %s, %s)", bt->elem->mname, base, bstr(&I));
        return bt->elem;
      }
      err2("E031", e->line, e->col, "not_assignable", "name", "[]", "type", bt->name);
      return T_err;
    }
  }
  err1("E031", e->line, e->col, "not_assignable", "got", srctext(e));
  return T_err;
}
static Type *glv_mut(Expr *e, Buf *o, Var **root) {
  *root = NULL;
  Type *t = glv(e, o, root, NULL);
  if (*root && !(*root)->mut)
    err2("E010", e->line, e->col, "immutable", "name", (*root)->name, "fix", sfmt("mut %s", (*root)->name));
  return t;
}

/* ---- builtins ---- */
static const struct { const char *name, *sig, *fmt; } BI[] = {
  {"atoi", "Is", "k0_atoi($1)"}, {"atof", "Fs", "k0_atof($1)"}, {"find", "iss", "k0_find($1, $2)"},
  {"split", "Sss", "k0_split($A, $1, $2)"}, {"join", "sSs", "k0_join($A, $1, $2)"}, {"trim", "ss", "k0_trim($1)"},
  {"bytes", "Bs", "k0_bytes($A, $1)"}, {"read_file", "Rs", "k0_read_file($A, $1)"},
  {"write_file", "Vss", "k0_write_file($1, $2)"}, {"readln", "O", "k0_readln($A)"}, {"args", "S", "k0_args($A)"},
  {"exit", "vc", "k0_exit($1)"}, {"panic", "vs", "K0_PANIC($1)"}, {"assert", "vb", "K0_ASSERT($1)"},
  {"sqrt", "ff", "sqrt($1)"}, {"floor", "ff", "floor($1)"}, {"ceil", "ff", "ceil($1)"}, {"round", "ff", "round($1)"},
  {"exp", "ff", "exp($1)"}, {"log", "ff", "log($1)"}, {"sin", "ff", "sin($1)"}, {"cos", "ff", "cos($1)"},
  {"tan", "ff", "tan($1)"}, {"pow", "fff", "pow($1, $2)"}, {"atan2", "fff", "atan2($1, $2)"}};
static const char *GENERIC[] = {"print", "write", "eprint", "push", "pop", "some", "ok", "err", "or", "has", "get", "del",
                                "keys", "min", "max", "abs", "sort", "len", NULL};
static int is_builtin(const char *n) {
  for (size_t i = 0; i < sizeof BI / sizeof BI[0]; i++) if (!strcmp(BI[i].name, n)) return 1;
  for (int i = 0; GENERIC[i]; i++) if (!strcmp(GENERIC[i], n)) return 1;
  return 0;
}
static Type *sigtype(char c) {
  switch (c) {
    case 's': return T_str; case 'i': return T_i64; case 'f': return T_f64; case 'b': return T_bool; case 'c': return T_i32;
    case 'S': return ty_slice(T_str); case 'B': return ty_slice(T_u8); case 'I': return ty_res(T_i64);
    case 'F': return ty_res(T_f64); case 'R': return ty_res(T_str); case 'V': return ty_res(T_void); case 'O': return ty_opt(T_str);
  }
  return T_void;
}
static int argcount(Expr *e, int want) {
  if (e->nargs == want) return 1;
  err2("E007", e->line, e->col, "arg_count", "expected", sfmt("%d", want), "got", sfmt("%d", e->nargs));
  return 0;
}
static Type *gbuiltin(Expr *e, Type *want, Buf *o) {
  const char *n = e->name, *ar = aname(adepth);
  int na = e->nargs;
  Expr **a = e->args;
  Buf A = {0}, B = {0};
  Var *root;
  for (size_t i = 0; i < sizeof BI / sizeof BI[0]; i++) {
    if (strcmp(BI[i].name, n)) continue;
    const char *sig = BI[i].sig;
    if (!argcount(e, (int)strlen(sig) - 1)) return sigtype(sig[0]);
    Buf x[2] = {{0}, {0}};
    for (int j = 0; j < na; j++) gxw(a[j], sigtype(sig[j + 1]), &x[j]);
    for (const char *f = BI[i].fmt; *f; f++) {
      if (*f == '$') { f++; bputs(o, *f == 'A' ? ar : bstr(&x[*f - '1'])); }
      else bput(o, f, 1);
    }
    return sigtype(sig[0]);
  }
  if (!strcmp(n, "print") || !strcmp(n, "write") || !strcmp(n, "eprint")) {
    Buf all = {0};
    for (int i = 0; i < na; i++) {
      Buf x = {0};
      Type *t = gx(a[i], NULL, &x);
      const char *s = bstr(&x);
      if (t->kind == TY_ERR) continue;
      if (is_int(t)) bprintf(&all, ", K0_T_%s, (%s)(%s)", is_signed(t) ? "I64" : "U64", is_signed(t) ? "int64_t" : "uint64_t", s);
      else if (is_float(t)) bprintf(&all, ", K0_T_%s, (double)(%s)", t == T_f32 ? "F32" : "F64", s);
      else if (t->kind == TY_BOOL) bprintf(&all, ", K0_T_BOOL, (int)(%s)", s);
      else if (t->kind == TY_STR) bprintf(&all, ", K0_T_STR, (K0_Str[]){ %s }", s);
      else if (t->kind == TY_ENUM) bprintf(&all, ", K0_T_STR, (K0_Str[]){ k0_enum_name(k0_names_%s, %d, %s) }", t->name, t->decl->nf, s);
      else err1("E012", a[i]->line, a[i]->col, "not_printable", "type", t->name);
    }
    bprintf(o, "k0_print(%d, %d%s)", n[0] == 'w' ? 0 : n[0] == 'p' ? 1 : 2, na, bstr(&all));
    return T_void;
  }
  if (!strcmp(n, "len")) {
    dstart("E008", e->line, e->col, "unknown_fn");
    dkv("name", "len");
    if (na == 1) dkv("fix", sfmt("%s.len", srctext(a[0])));
    dend();
    return T_i64;
  }
  if (!strcmp(n, "push") || !strcmp(n, "pop") || !strcmp(n, "sort") || !strcmp(n, "del")) {
    int two = n[0] == 'p' && n[1] == 'u' ? 1 : n[0] == 'd';
    if (!argcount(e, two ? 2 : 1)) return T_void;
    Type *t = glv_mut(a[0], &A, &root);
    if (t->kind == TY_ERR) { if (two) gx(a[1], NULL, &B); return n[1] == 'o' && n[0] == 'p' ? T_err : T_void; }
    if (n[0] == 'd') {
      if (t->kind != TY_MAP) { badop(a[0], n, t); return T_void; }
      const char *map = bstr(&A);
      if (hoist) map = save_value(t, map);
      gxw(a[1], t->key, &B);
      bprintf(o, "K0_MAP_DEL(%s, %s, %s)", cn(t->key), map, bstr(&B));
      return T_void;
    }
    if (t->kind != TY_SLICE) { badop(a[0], n, t); if (two) gx(a[1], NULL, &B); return T_void; }
    if (!strcmp(n, "push")) {
      gxw(a[1], t->elem, &B);
      if (root && root->adepth < adepth) arena_escape(a[0], root->name);
      bprintf(o, "K0_PUSH(%s, %s, %s, %s)", t->elem->mname, ar, bstr(&A), bstr(&B));
      return T_void;
    }
    if (!strcmp(n, "pop")) { bprintf(o, "K0_POP(%s, %s)", t->elem->mname, bstr(&A)); return t->elem; }
    if (!(is_num(t->elem) || t->elem == T_str)) { badop(a[0], n, t); return T_void; }
    bprintf(o, "k0_sort_%s(%s)", t->elem->mname, bstr(&A));
    return T_void;
  }
  if (!strcmp(n, "some")) {
    if (!argcount(e, 1)) return T_err;
    Type *t = want && want->kind == TY_OPT ? gxw(a[0], want->elem, &A) : gx(a[0], NULL, &A);
    if (t->kind == TY_ERR) return T_err;
    if (t->kind == TY_VOID) { badop(e, n, t); return T_err; }
    cn(ty_opt(t));
    bprintf(o, "K0_SOME(%s, %s)", t->mname, bstr(&A));
    return ty_opt(t);
  }
  if (!strcmp(n, "ok") || !strcmp(n, "err")) {
    if (!want || want->kind != TY_RES) {
      err1("E016", e->line, e->col, "no_context", "got", n);
      for (int i = 0; i < na; i++) { Buf x = {0}; gx(a[i], NULL, &x); }
      return T_err;
    }
    cn(want);
    if (n[0] == 'o') {
      if (!argcount(e, want->elem->kind == TY_VOID ? 0 : 1)) return want;
      if (na == 0) { bputs(o, "K0_OKV()"); return want; }
      gxw(a[0], want->elem, &A);
      bprintf(o, "K0_OK(%s, %s)", want->elem->mname, bstr(&A));
      return want;
    }
    if (!argcount(e, 1)) return want;
    if (a[0]->kind == EX_HOLE) hole(a[0], T_str);
    else if (a[0]->kind == EX_STR) { bprintf(o, "K0_ERR(%s, ", want->elem->mname); cstring(o, a[0]->str, a[0]->slen); bputs(o, ")"); }
    else if (a[0]->kind == EX_FIELD && !strcmp(a[0]->name, "err")) {
      Type *t = gx(a[0], NULL, &A);
      if (t->kind != TY_ERR) {
        if (a[0]->type && a[0]->type->kind == TY_RES) bprintf(o, "K0_ERRS(%s, %s)", want->elem->mname, bstr(&A));
        else err1("E025", a[0]->line, a[0]->col, "err_not_literal", "got", srctext(a[0]));
      }
    } else { err1("E025", a[0]->line, a[0]->col, "err_not_literal", "got", srctext(a[0])); gx(a[0], NULL, &A); }
    return want;
  }
  if (!strcmp(n, "or")) {
    if (!argcount(e, 2)) return T_err;
    Type *t = gx(a[0], NULL, &A);
    if (t->kind == TY_ERR) { gx(a[1], want, &B); return T_err; }
    if ((t->kind != TY_OPT && t->kind != TY_RES) || t->elem->kind == TY_VOID) { badop(a[0], n, t); gx(a[1], NULL, &B); return T_err; }
    gxw(a[1], t->elem, &B);
    bprintf(o, "k0_or_%s(%s, %s)", t->mname, bstr(&A), bstr(&B));
    return t->elem;
  }
  if (!strcmp(n, "has") || !strcmp(n, "get")) {
    if (!argcount(e, 2)) return n[0] == 'h' ? T_bool : T_err;
    Type *t = gx(a[0], NULL, &A);
    if (t->kind != TY_MAP) { if (t->kind != TY_ERR) badop(a[0], n, t); gx(a[1], NULL, &B); return n[0] == 'h' ? T_bool : T_err; }
    gxw(a[1], t->key, &B);
    if (n[0] == 'h') { bprintf(o, "K0_MAP_HAS(%s, %s, %s)", cn(t->key), bstr(&A), bstr(&B)); return T_bool; }
    cn(ty_opt(t->elem));
    bprintf(o, "K0_MAP_GET(%s, %s, %s, %s)", t->elem->mname, cn(t->key), bstr(&A), bstr(&B));
    return ty_opt(t->elem);
  }
  if (!strcmp(n, "keys")) {
    if (!argcount(e, 1)) return T_err;
    Type *t = gx(a[0], NULL, &A);
    if (t->kind != TY_MAP) { if (t->kind != TY_ERR) badop(a[0], n, t); return T_err; }
    cn(ty_slice(t->key));
    bprintf(o, "k0_keys_%s(%s, %s)", t->key->mname, ar, bstr(&A));
    return ty_slice(t->key);
  }
  if (!strcmp(n, "min") || !strcmp(n, "max")) {
    if (!argcount(e, 2)) return T_err;
    Type *ta, *tb;
    gpair(a[0], a[1], want && is_num(want) ? want : NULL, &A, &B, &ta, &tb);
    if (ta->kind == TY_ERR || tb->kind == TY_ERR) return T_err;
    if (ta != tb) { mismatch(a[1], ta, tb); return T_err; }
    if (!is_num(ta)) { badop(a[0], n, ta); return T_err; }
    bprintf(o, "k0_%s_%s(%s, %s)", n, ta->mname, bstr(&A), bstr(&B));
    return ta;
  }
  if (!strcmp(n, "abs")) {
    if (!argcount(e, 1)) return T_err;
    Type *t = gx(a[0], want && is_num(want) ? want : NULL, &A);
    if (t->kind == TY_ERR) return t;
    if (!is_num(t)) { badop(a[0], n, t); return T_err; }
    bprintf(o, "k0_abs_%s(%s)", t->mname, bstr(&A));
    return t;
  }
  return T_err;
}
static Type *gcall(Expr *e, Type *want, Buf *o) {
  Decl *f = find_decl(e->name, D_FN);
  if (f) {
    bprintf(o, "K0_CALL(%s(%s, _d + 1", f->cname, aname(adepth));
    if (e->nargs != f->nf) {
      err2("E007", e->line, e->col, "arg_count", "expected", sfmt("%d", f->nf), "got", sfmt("%d", e->nargs));
      for (int i = 0; i < e->nargs; i++) { Buf x = {0}; gx(e->args[i], i < f->nf ? f->ftypes[i] : NULL, &x); }
    } else
      for (int i = 0; i < e->nargs; i++) { bputs(o, ", "); gxw(e->args[i], f->ftypes[i], o); }
    bputs(o, "))");
    cn(f->ret);
    return f->ret;
  }
  if (!is_builtin(e->name)) {
    dstart("E008", e->line, e->col, "unknown_fn");
    dkv("name", e->name);
    sug_reset();
    for (Decl *d = decls; d; d = d->next) if (d->kind == D_FN) sug_add(d->name, e->name);
    for (size_t i = 0; i < sizeof BI / sizeof BI[0]; i++) sug_add(BI[i].name, e->name);
    for (int i = 0; GENERIC[i]; i++) sug_add(GENERIC[i], e->name);
    if (sug_best) dkv("fix", sug_best);
    dend();
    for (int i = 0; i < e->nargs; i++) { Buf x = {0}; gx(e->args[i], NULL, &x); }
    return T_err;
  }
  for (int i = 0; i < e->nargs; i++) e->args[i]->chain = 1; /* builtins only read their arguments */
  Type *t = gbuiltin(e, want, o);
  if (adepth > 0 && t->kind != TY_ERR && wps(t))
    for (int i = 0; i < e->nargs; i++) {
      Var *r = root_var(e->args[i]);
      if (r && r->adepth < adepth) { arena_escape(e, r->name); break; }
    }
  return t;
}

/* ---- statements ---- */
static void gstmt(Stmt *s);
static void gblock(Block *b, const char *closing) {
  int save = nvars;
  o_indent++;
  for (int i = 0; i < b->n; i++) gstmt(b->st[i]);
  o_indent--;
  nvars = save;
  sync_line(b->close_line);
  emit(closing);
}
/* Only fallthrough and breaks can reach code after a block or its enclosing loop. */
enum { FLOW_NEXT = 1, FLOW_BREAK = 2 };
static int block_flow(Block *b);
static int stmt_flow(Stmt *s) {
  switch (s->kind) {
    case ST_BK: return FLOW_BREAK;
    case ST_RT: case ST_CT: return 0;
    case ST_EXPR:
      if (s->e->kind == EX_CALL && (!strcmp(s->e->name, "panic") || !strcmp(s->e->name, "exit"))) return 0;
      break;
    case ST_ARENA: return block_flow(s->body);
    case ST_LOOP:
      if (s->lk == LK_INF && !(block_flow(s->body) & FLOW_BREAK)) return 0;
      break;
    case ST_IF: {
      int exits = 0;
      for (; s; s = s->els) {
        exits |= block_flow(s->body);
        if (s->elsb) return exits | block_flow(s->elsb);
      }
      return exits | FLOW_NEXT;
    }
  }
  return FLOW_NEXT;
}
static int block_flow(Block *b) {
  int exits = FLOW_NEXT;
  for (int i = 0; i < b->n && (exits & FLOW_NEXT); i++)
    exits = (exits & FLOW_BREAK) | stmt_flow(b->st[i]);
  return exits;
}
static void gif(Stmt *s, int elif) {
  Buf pb = {0}, c = {0};
  pre = &pb;
  hoist = scan2(s->e, NULL);
  gxw(s->e, T_bool, &c);
  int extra = 0;
  if (elif && pb.n) { extra = 1; bprintf(&o_body, "else { %sif (%s) {", bstr(&pb), bstr(&c)); }
  else bprintf(&o_body, "%s%sif (%s) {", elif ? "else " : "", bstr(&pb), bstr(&c));
  gblock(s->body, "}");
  if (s->els) { sync_line(s->els_line); gif(s->els, 1); }
  else if (s->elsb) { sync_line(s->els_line); emit("else {"); gblock(s->elsb, "}"); }
  if (extra) emit(" }");
}
static void gstmt(Stmt *s) {
  Buf pb = {0}, x = {0}, y = {0};
  sync_line(s->line);
  pre = &pb;
  hoist = 0;
  switch (s->kind) {
    case ST_LET: {
      hoist = scan2(s->e, NULL);
      Type *t = s->type ? gxw(s->e, s->type, &x) : gx(s->e, NULL, &x);
      if (s->type) t = s->type;
      if (t->kind == TY_VOID) { err1("E012", s->e->line, s->e->col, "void_value", "name", s->name); t = T_err; }
      Var *v = declare(s->name, t, s->mut, s->line, s->col);
      bprintf(&o_body, "%s%s %s = %s;", bstr(&pb), cn(t), v->cname, bstr(&x));
      break;
    }
    case ST_ASSIGN: {
      Var *root = NULL;
      hoist = scan2(s->e, s->e2);
      int put = 0;
      Type *lt = glv(s->e, &x, &root, &put);
      if (root && !root->mut) err2("E010", s->e->line, s->e->col, "immutable", "name", root->name, "fix", sfmt("mut %s", root->name));
      Type *rt = lt->kind == TY_ERR ? gx(s->e2, NULL, &y) : gxw(s->e2, lt, &y);
      if (root && root->adepth < adepth && lt->kind != TY_ERR && (put || ptrful(lt))) arena_escape(s->e, root->name);
      if (put && rt->kind != TY_ERR) {
        int n = ++tmpn;
        bprintf(&o_body, "%s{ %s _t%d = %s; %s = _t%d; }", bstr(&pb), cn(lt), n, bstr(&y), bstr(&x), n);
      } else bprintf(&o_body, "%s%s = %s;", bstr(&pb), bstr(&x), bstr(&y));
      break;
    }
    case ST_EXPR: {
      hoist = scan2(s->e, NULL);
      Type *t = gx(s->e, NULL, &x);
      if (s->e->kind != EX_CALL && s->e->kind != EX_TRY && s->e->kind != EX_HOLE)
        err1("E033", s->e->line, s->e->col, "unused_value", "got", srctext(s->e));
      else if (t->kind == TY_RES) {
        dstart("E029", s->e->line, s->e->col, "unused_result");
        dkv("got", t->name);
        if (curfn->ret->kind == TY_RES) dkv("fix", sfmt("%s?", srctext(s->e)));
        dend();
      }
      bprintf(&o_body, "%s%s%s;", bstr(&pb), t->kind == TY_VOID ? "" : "(void)", bstr(&x));
      break;
    }
    case ST_IF: gif(s, 0); break;
    case ST_LOOP: {
      int save = nvars, n;
      if (nloops == 256) { err0("E000", s->line, s->col, "loops_too_deep"); exit(1); }
      loop_adepth[nloops++] = adepth;
      if (s->lk == LK_INF) emit("for (;;) {");
      else if (s->lk == LK_WHILE) {
        hoist = scan2(s->e, NULL);
        gxw(s->e, T_bool, &x);
        if (pb.n) bprintf(&o_body, "for (;;) { %sif (!(%s)) break;", bstr(&pb), bstr(&x));
        else bprintf(&o_body, "while (%s) {", bstr(&x));
      } else if (s->lk == LK_RANGE) {
        Type *ta, *tb;
        hoist = scan2(s->e, s->e2);
        gpair(s->e, s->e2, NULL, &x, &y, &ta, &tb);
        if (ta->kind != TY_ERR && tb->kind != TY_ERR) {
          if (ta != tb) mismatch(s->e2, ta, tb);
          else if (!is_int(ta)) { badop(s->e, "..", ta); ta = T_err; }
        }
        if (s->name2) err1("E003", s->line, s->col, "syntax", "expected", "one loop variable for a range");
        Var *v = declare(s->name, ta, 0, s->line, s->col);
        n = ++tmpn;
        bprintf(&o_body, "%sfor (%s %s = %s, _e%d = %s; %s < _e%d; %s++) {", bstr(&pb), cn(ta), v->cname, bstr(&x), n, bstr(&y),
                v->cname, n, v->cname);
      } else {
        hoist = scan2(s->e, NULL);
        s->e->chain = 1;
        Type *t = gx(s->e, NULL, &x);
        const char *it = bstr(&x);
        n = ++tmpn;
        if (t->kind != TY_ERR && t->kind != TY_SLICE && t->kind != TY_STR && t->kind != TY_MAP) { badop(s->e, "in", t); t = T_err; }
        Type *et = t->kind == TY_SLICE ? t->elem : t->kind == TY_STR ? T_u8 : t->kind == TY_MAP ? t->key : T_err;
        Type *vt = t->kind == TY_MAP ? t->elem : et;
        if (adepth > 0 && t->kind != TY_ERR && (wps(et) || (s->name2 && wps(vt)))) {
          Var *r = root_var(s->e);
          if (r && r->adepth < adepth) arena_escape(s->e, r->name);
        }
        emit(bstr(&pb));
        if (s->e->kind != EX_IDENT && t->kind != TY_ERR) {
          bprintf(&o_body, "%s _s%d = %s; ", cn(t), n, it);
          it = sfmt("_s%d", n);
        }
        if (t->kind == TY_MAP) {
          Var *k = declare(s->name, et, 0, s->line, s->col);
          bprintf(&o_body, "for (int64_t _i%d = 0; _i%d < k0_map_used(%s); _i%d++) { if (!k0_map_live(%s, _i%d)) continue; ", n, n, it, n, it, n);
          bprintf(&o_body, "%s %s = *(%s*)k0_map_key(%s, _i%d);", cn(et), k->cname, cn(et), it, n);
          if (s->name2) {
            Var *v = declare(s->name2, vt, 0, s->line, s->col);
            bprintf(&o_body, " %s %s = *(%s*)k0_map_val(%s, _i%d);", cn(vt), v->cname, cn(vt), it, n);
          }
        } else {
          const char *ix = sfmt("_i%d", n);
          if (s->name2) ix = declare(s->name, T_i64, 0, s->line, s->col)->cname;
          Var *v = declare(s->name2 ? s->name2 : s->name, et, 0, s->line, s->col);
          bprintf(&o_body, "for (int64_t %s = 0; %s < %s.len; %s++) { %s %s = %s%s.ptr[%s];", ix, ix, it, ix, cn(et), v->cname,
                  t->kind == TY_STR ? "(uint8_t)" : "", it, ix);
        }
      }
      gblock(s->body, "}");
      nloops--;
      nvars = save;
      break;
    }
    case ST_RT: {
      Type *rt = curfn->ret;
      if (!s->e) {
        if (rt->kind != TY_VOID) err1("E011", s->line, s->col, "missing_return_value", "expected", rt->name);
        if (adepth > 0) bprintf(&o_body, "{ %sreturn; }", frees(0));
        else emit("return;");
        break;
      }
      hoist = scan2(s->e, NULL);
      if (rt->kind == TY_VOID) { err1("E034", s->e->line, s->e->col, "unexpected_return_value", "got", srctext(s->e)); gx(s->e, NULL, &x); break; }
      gxw(s->e, rt, &x);
      if (adepth > 0) {
        if (ptrful(rt)) arena_escape(s->e, "rt");
        bprintf(&o_body, "%s{ %s _r = %s; %sreturn _r; }", bstr(&pb), cn(rt), bstr(&x), frees(0));
      } else bprintf(&o_body, "%sreturn %s;", bstr(&pb), bstr(&x));
      break;
    }
    case ST_BK: case ST_CT: {
      const char *w = s->kind == ST_BK ? "break" : "continue";
      if (!nloops) { err1("E017", s->line, s->col, "outside_loop", "got", s->kind == ST_BK ? "bk" : "ct"); break; }
      const char *f = frees(loop_adepth[nloops - 1]);
      if (*f) bprintf(&o_body, "{ %s%s; }", f, w);
      else bprintf(&o_body, "%s;", w);
      break;
    }
    case ST_ARENA: {
      adepth++;
      const char *a = aname(adepth);
      bprintf(&o_body, "{ K0_Arena* %s = k0_arena_new();", a);
      gblock(s->body, sfmt("k0_arena_free(%s); }", a));
      adepth--;
      break;
    }
  }
}
static void gfn(Decl *f) {
  curfn = f;
  nvars = 0; adepth = 0; nloops = 0; tmpn = 0;
  sync_line(f->line);
  bprintf(&o_body, "static %s %s(K0_Arena* _a, int _d", cn(f->ret), f->cname);
  for (int i = 0; i < f->nf; i++) {
    Var *v = declare(f->fnames[i], f->ftypes[i], f->pmut[i], f->line, f->col);
    bprintf(&o_body, ", %s %s", cn(f->ftypes[i]), v->cname);
  }
  bputs(&o_body, ") { K0_ENTER(");
  cstring(&o_body, f->name, (int)strlen(f->name));
  bputs(&o_body, ");");
  const char *closing = "}";
  if (block_flow(f->body) & FLOW_NEXT) {
    if (f->ret == ty_res(T_void)) closing = "return K0_OKV(); }";
    else if (f->ret->kind != TY_VOID) err2("E011", f->body->close_line, 1, "missing_return", "name", f->name, "expected", f->ret->name);
  }
  gblock(f->body, closing);
}

/* ================= driver ================= */
static void file_error(const char *msg, const char *path) {
  Buf j = {0};
  bprintf(&j, "{\"code\":\"E000\",\"msg\":\"%s\",\"file\":", msg);
  jstr(&j, path);
  fprintf(stderr, "%s}\n", j.p);
  exit(2);
}
static char *compile(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) file_error("cannot_read", path);
  Buf sb = {0};
  char tmp[65536];
  size_t n;
  while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) bput(&sb, tmp, n);
  if (ferror(f)) file_error("cannot_read", path);
  fclose(f);
  src = sb.p ? sb.p : "";
  srcname = path;
  types_init();
  lex();
  index_types();
  filter_newlines();
  parse_program();

  for (Decl *d = decls; d; d = d->next) {
    if (d->kind == D_EN) {
      bprintf(&o_fwd, "typedef int32_t %s; enum {", d->cname);
      for (int i = 0; i < d->nf; i++) bprintf(&o_fwd, "%s %s", i ? "," : "", enum_constant(d, d->fnames[i]));
      bprintf(&o_fwd, " }; static const char* const k0_names_%s[] = {", d->name);
      for (int i = 0; i < d->nf; i++) bprintf(&o_fwd, "%s \"%s\"", i ? "," : "", d->fnames[i]);
      bputs(&o_fwd, " };\n");
    } else if (d->kind == D_ST) bprintf(&o_fwd, "typedef struct %s %s;\n", d->cname, d->cname);
  }
  for (Decl *d = decls; d; d = d->next)
    if (d->kind == D_ST && d->ok && !ensure(d->type, 1)) err1("E019", d->line, d->col, "recursive_struct", "name", d->name);

  Decl *m = find_decl("main", D_FN);
  if (!m) err1("E021", 1, 1, "no_main", "fix", "fn main() {\n}");
  else if (m->nf != 0 || !(m->ret == T_void || m->ret == T_i32 || m->ret == ty_res(T_void)))
    err1("E021", m->line, m->col, "bad_main", "expected", "fn main(), fn main() !v or fn main() i32");
  for (Decl *d = decls; d; d = d->next) {
    if (d->kind != D_FN) continue;
    bprintf(&o_protos, "static %s %s(K0_Arena* _a, int _d", cn(d->ret), d->cname);
    for (int i = 0; i < d->nf; i++) bprintf(&o_protos, ", %s", cn(d->ftypes[i]));
    bputs(&o_protos, ");\n");
  }
  for (Decl *d = decls; d; d = d->next) if (d->kind == D_FN && d->ok) gfn(d);
  for (Type *t = types; t; t = t->next) ensure(t, 1);
  if (nerr) return NULL;

  Buf out = {0};
  bputs(&out, "/* generated by k0 from ");
  for (const char *p = path; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == 0x7f || c == '?' || c == '\\' || (c == '*' && p[1] == '/')) bprintf(&out, "\\%03o", c);
    else bput(&out, p, 1);
  }
  bprintf(&out, " */\n#include \"k0_rt.h\"\n\n%s%s%s%s\n%s%s\n\n", bstr(&o_fwd), bstr(&o_slices),
          bstr(&o_defs), bstr(&o_tfns), bstr(&o_protos), bstr(&o_body));
  bputs(&out, "int main(int argc, char** argv) {\n  k0_init(argc, argv);\n  K0_Arena* _a = k0_arena_new();\n  int rc = 0;\n");
  if (m->ret == T_void) bprintf(&out, "  %s(_a, 0);\n", m->cname);
  else if (m->ret == T_i32) bprintf(&out, "  rc = (int)%s(_a, 0);\n", m->cname);
  else bprintf(&out, "  K0_Res_v r = %s(_a, 0);\n  if (!r.ok) k0_main_fail(r.err);\n", m->cname);
  bputs(&out, "  k0_arena_free(_a);\n  fflush(stdout);\n  return rc;\n}\n");
  return out.p;
}

static int in_path(const char *prog) {
  const char *path = getenv("PATH");
  if (!path) return 0;
  for (;;) {
    const char *end = strchr(path, ':');
    size_t len = end ? (size_t)(end - path) : strlen(path);
    char *candidate = len ? sfmt("%.*s/%s", (int)len, path, prog) : sfmt("./%s", prog);
    struct stat st;
    int found = stat(candidate, &st) == 0 && S_ISREG(st.st_mode) && access(candidate, X_OK) == 0;
    free(candidate);
    if (found) return 1;
    if (!end) break;
    path = end + 1;
  }
  return 0;
}
static int run_cmd(char **argv, const char *errfile) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) return 127;
  if (pid == 0) {
    if (errfile && !freopen(errfile, "w", stderr)) _exit(127);
    execvp(argv[0], argv);
    _exit(127);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  return 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}
static void write_file(const char *path, const char *data, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f || fwrite(data, 1, n, f) != n || fclose(f) != 0) {
    file_error("cannot_write", path);
  }
}
static int usage(void) {
  fprintf(stderr,
          "usage: k0 run   <file.k0> [args...]            compile and run\n"
          "       k0 build [--release] [-o out] <file.k0>  compile to a native binary\n"
          "       k0 check <file.k0>                       diagnostics only\n"
          "       k0 emit  <file.k0>                       print the lowered C99\n"
          "       k0 rt                                    print k0_rt.h\n"
          "env:   K0_CC selects the C compiler (default: tcc if present, else cc)\n");
  return 2;
}
int main(int argc, char **argv) {
  if (argc < 2) return usage();
  const char *cmd = argv[1];
  if (!strcmp(cmd, "rt")) { fwrite(k0_rt_h, 1, k0_rt_h_len, stdout); return 0; }
  int release = 0, ai = 2;
  const char *outp = NULL, *file = NULL;
  int is_run = !strcmp(cmd, "run"), is_build = !strcmp(cmd, "build");
  if (!is_run && !is_build && strcmp(cmd, "check") && strcmp(cmd, "emit")) return usage();
  if (is_build) {
    int options = 1;
    for (; ai < argc; ai++) {
      if (options && !strcmp(argv[ai], "--")) options = 0;
      else if (options && !strcmp(argv[ai], "--release")) release = 1;
      else if (options && !strcmp(argv[ai], "-o")) {
        if (ai + 1 == argc || !strcmp(argv[ai + 1], "--release") ||
            !strcmp(argv[ai + 1], "-o") || !strcmp(argv[ai + 1], "--")) return usage();
        outp = argv[++ai];
      } else if (file || (options && argv[ai][0] == '-')) return usage();
      else file = argv[ai];
    }
  } else if (ai < argc) {
    file = argv[ai++];
  }
  if (!file) return usage();
  char *c = compile(file);
  if (!c) return 1;
  if (!strcmp(cmd, "check")) return 0;
  if (!strcmp(cmd, "emit")) { fputs(c, stdout); return 0; }

  const char *tmp = getenv("TMPDIR");
  char *dir = sfmt("%s/k0-XXXXXX", tmp && *tmp ? tmp : "/tmp");
  if (!mkdtemp(dir)) { fprintf(stderr, "{\"code\":\"E000\",\"msg\":\"cannot_make_temp_dir\"}\n"); return 2; }
  char *cfile = sfmt("%s/main.c", dir), *hfile = sfmt("%s/k0_rt.h", dir), *efile = sfmt("%s/cc.err", dir), *bin = sfmt("%s/prog", dir);
  write_file(cfile, c, strlen(c));
  write_file(hfile, (const char *)k0_rt_h, k0_rt_h_len);

  const char *cc = getenv("K0_CC");
  if (!cc || !*cc) cc = release ? (in_path("clang") ? "clang" : in_path("gcc") ? "gcc" : "cc") : (in_path("tcc") ? "tcc" : "cc");
  const char *base = strrchr(cc, '/');
  int tcc = !strncmp(base ? base + 1 : cc, "tcc", 3);
  if (is_build && !outp) {
    const char *b = strrchr(file, '/');
    char *o = sdupn(b ? b + 1 : file, strlen(b ? b + 1 : file));
    char *dot = strrchr(o, '.');
    if (dot) *dot = 0;
    outp = o;
  }
  char **av = xmalloc(sizeof(char *) * (size_t)(argc + 16));
  int n = 0, rc;
  av[n++] = (char *)cc;
  av[n++] = "-w";
  if (tcc && is_run) {
    av[n++] = "-lm";
    av[n++] = "-run";
    av[n++] = cfile;
    for (; ai < argc; ai++) av[n++] = argv[ai];
    av[n] = NULL;
    rc = run_cmd(av, NULL);
  } else {
    if (!tcc) { av[n++] = "-std=c99"; av[n++] = "-fwrapv"; }
    if (release) { av[n++] = "-O3"; if (!tcc) av[n++] = "-flto"; }
    av[n++] = "-o";
    av[n++] = (char *)(is_build ? outp : bin);
    av[n++] = cfile;
    av[n++] = "-lm";
    av[n] = NULL;
    rc = run_cmd(av, efile);
    if (rc != 0) {
      Buf eb = {0}, j = {0};
      FILE *ef = fopen(efile, "rb");
      char t[4096];
      size_t got;
      if (ef) { while ((got = fread(t, 1, sizeof t, ef)) > 0 && eb.n < 2000) bput(&eb, t, got); fclose(ef); }
      bputs(&j, "{\"code\":\"E900\",\"line\":0,\"col\":0,\"msg\":\"c_backend\",\"cc\":");
      jstr(&j, cc);
      bputs(&j, ",\"detail\":");
      jstr(&j, bstr(&eb));
      fprintf(stderr, "%s}\n", j.p);
      rc = 1;
    } else if (is_run) {
      n = 0;
      av[n++] = bin;
      for (; ai < argc; ai++) av[n++] = argv[ai];
      av[n] = NULL;
      rc = run_cmd(av, NULL);
    }
  }
  unlink(cfile); unlink(hfile); unlink(efile); unlink(bin);
  rmdir(dir);
  return rc;
}
