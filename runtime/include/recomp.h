/* Interface between recompiled code (build/gen) and the runtime. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CPU {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t fs_base;        /* guest address of this thread's TEB */
    int32_t fpu_top;
    uint16_t fpu_cw;
    uint16_t pad_;
    double st[8];
    uint64_t mm[8];          /* MMX registers */
    uint32_t last_error;     /* GetLastError */
    uint32_t thread_id;
    void* host;              /* per-thread runtime data */
} CPU;

typedef void (*RecompFn)(CPU* c);
typedef RecompFn HleFn;

typedef struct { uint32_t addr; RecompFn fn; } RecompFunc;
typedef struct { const char* dll; const char* name; int ordinal; } HleImport;
typedef struct {
    const char* name; const char* path;
    uint32_t base, size, entry;
    const char* sha1;
} RecompModule;

/* generated tables */
extern const RecompFunc g_recomp_funcs[];
extern const uint32_t g_recomp_nfuncs;
extern const HleImport g_hle_imports[];
extern const uint32_t g_hle_nimports;
extern HleFn g_hle_fn[];
extern const RecompModule g_recomp_modules[];
extern const uint32_t g_recomp_nmodules;

/* guest address space: 4 GiB reservation, guest address a lives at g_mem + a */
extern uint8_t* g_mem;

/* runtime services used by generated code */
void rt_icall(CPU* c, uint32_t target);
void rt_ijmp(CPU* c, uint32_t target);
void rt_ijmp_from(CPU* c, uint32_t target, uint32_t from);
void rt_bad_code(CPU* c, uint32_t addr);
void rt_unimpl(CPU* c, uint32_t addr, const char* what);
void rt_noreturn(CPU* c, uint32_t addr);
void rt_trap(CPU* c, uint32_t addr);
void rt_div_error(CPU* c);
void rt_cpuid(uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx);
void rt_rdtsc(uint32_t* eax, uint32_t* edx);
double rt_f80_load(const uint8_t* p);
void rt_f80_store(uint8_t* p, double v);
void rt_fnstenv(CPU* c, uint32_t ea, int top, uint32_t sw);
void rt_fldenv(CPU* c, uint32_t ea);
void rt_fnsave(CPU* c, uint32_t ea, int top, uint32_t sw);
void rt_frstor(CPU* c, uint32_t ea);

#define HLE(idx) g_hle_fn[idx](c)

/* ---------------------------------------------------------------- memory */
static inline uint16_t rd16_(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32_(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd64_(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline float rdf32_(const uint8_t* p) { float v; memcpy(&v, p, 4); return v; }
static inline double rdf64_(const uint8_t* p) { double v; memcpy(&v, p, 8); return v; }
static inline void wr16_(uint8_t* p, uint16_t v) { memcpy(p, &v, 2); }
static inline void wr32_(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr64_(uint8_t* p, uint64_t v) { memcpy(p, &v, 8); }
static inline void wrf32_(uint8_t* p, float v) { memcpy(p, &v, 4); }
static inline void wrf64_(uint8_t* p, double v) { memcpy(p, &v, 8); }

#define RD8(a)  ((uint32_t)M[(uint32_t)(a)])
#define RD16(a) ((uint32_t)rd16_(M + (uint32_t)(a)))
#define RD32(a) rd32_(M + (uint32_t)(a))
#define RD64(a) rd64_(M + (uint32_t)(a))
#define RDF32(a) ((double)rdf32_(M + (uint32_t)(a)))
#define RDF64(a) rdf64_(M + (uint32_t)(a))
#define WR8(a, v)  (M[(uint32_t)(a)] = (uint8_t)(v))
#define WR16(a, v) wr16_(M + (uint32_t)(a), (uint16_t)(v))
#define WR32(a, v) wr32_(M + (uint32_t)(a), (uint32_t)(v))
#define WR64(a, v) wr64_(M + (uint32_t)(a), (uint64_t)(v))
#define WRF32(a, v) wrf32_(M + (uint32_t)(a), (float)(v))
#define WRF64(a, v) wrf64_(M + (uint32_t)(a), (double)(v))

#define ATOMIC_XCHG32(a, v) __atomic_exchange_n((uint32_t*)(M + (uint32_t)(a)), (uint32_t)(v), __ATOMIC_SEQ_CST)
#define ATOMIC_XCHG16(a, v) __atomic_exchange_n((uint16_t*)(M + (uint32_t)(a)), (uint16_t)(v), __ATOMIC_SEQ_CST)
#define ATOMIC_XCHG8(a, v)  __atomic_exchange_n((uint8_t*)(M + (uint32_t)(a)), (uint8_t)(v), __ATOMIC_SEQ_CST)

#define PARITY(x) ((uint32_t)!__builtin_parity((uint32_t)(x) & 0xFFu))

/* ---------------------------------------------------------------- frame */
#define PROLOGUE() \
    uint8_t* const M = g_mem; \
    uint32_t eax = c->eax, ecx = c->ecx, edx = c->edx, ebx = c->ebx, \
             esp = c->esp, ebp = c->ebp, esi = c->esi, edi = c->edi; \
    uint32_t cf = 0, zf = 0, sf = 0, of = 0, pf = 0, af = 0, df = 0, efl_x = 0x202u; \
    uint32_t fa = 0, fb = 0, fr = 0, fc0 = 0, fc1 = 0, fc2 = 0, fc3 = 0; \
    int top = c->fpu_top; double* const ST_ = c->st; \
    (void)M; (void)cf; (void)zf; (void)sf; (void)of; (void)pf; (void)af; (void)df; (void)efl_x; \
    (void)fa; (void)fb; (void)fr; (void)fc0; (void)fc1; (void)fc2; (void)fc3; (void)ST_

#define SPILL() (c->eax = eax, c->ecx = ecx, c->edx = edx, c->ebx = ebx, c->esp = esp, \
                 c->ebp = ebp, c->esi = esi, c->edi = edi, c->fpu_top = top)
#define RELOAD() (eax = c->eax, ecx = c->ecx, edx = c->edx, ebx = c->ebx, esp = c->esp, \
                  ebp = c->ebp, esi = c->esi, edi = c->edi, top = c->fpu_top)

/* ---------------------------------------------------------------- integer helpers */
static inline void DIV32(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    if (!s) rt_div_error(c);
    uint64_t n = ((uint64_t)*edx << 32) | *eax, q = n / s;
    if (q > 0xFFFFFFFFull) rt_div_error(c);
    *eax = (uint32_t)q; *edx = (uint32_t)(n % s);
}
static inline void IDIV32(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    int64_t n = (int64_t)(((uint64_t)*edx << 32) | *eax);
    int32_t d = (int32_t)s;
    if (!d || (n == INT64_MIN && d == -1)) rt_div_error(c);
    int64_t q = n / d;
    if (q > INT32_MAX || q < INT32_MIN) rt_div_error(c);
    *eax = (uint32_t)(int32_t)q; *edx = (uint32_t)(int32_t)(n % d);
}
static inline void DIV16(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    if (!s) rt_div_error(c);
    uint32_t n = ((*edx & 0xFFFFu) << 16) | (*eax & 0xFFFFu), q = n / s;
    if (q > 0xFFFF) rt_div_error(c);
    *eax = (*eax & 0xFFFF0000u) | q; *edx = (*edx & 0xFFFF0000u) | (n % s);
}
static inline void IDIV16(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    int32_t n = (int32_t)(((*edx & 0xFFFFu) << 16) | (*eax & 0xFFFFu));
    int32_t d = (int16_t)s;
    if (!d) rt_div_error(c);
    int32_t q = n / d;
    if (q > 32767 || q < -32768) rt_div_error(c);
    *eax = (*eax & 0xFFFF0000u) | ((uint32_t)q & 0xFFFFu);
    *edx = (*edx & 0xFFFF0000u) | ((uint32_t)(n % d) & 0xFFFFu);
}
static inline void DIV8(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    (void)edx;
    if (!s) rt_div_error(c);
    uint32_t n = *eax & 0xFFFFu, q = n / s;
    if (q > 0xFF) rt_div_error(c);
    *eax = (*eax & 0xFFFF0000u) | ((n % s) << 8) | q;
}
static inline void IDIV8(CPU* c, uint32_t s, uint32_t* eax, uint32_t* edx) {
    (void)edx;
    int32_t n = (int16_t)(*eax & 0xFFFFu), d = (int8_t)s;
    if (!d) rt_div_error(c);
    int32_t q = n / d;
    if (q > 127 || q < -128) rt_div_error(c);
    *eax = (*eax & 0xFFFF0000u) | (((uint32_t)(n % d) & 0xFFu) << 8) | ((uint32_t)q & 0xFFu);
}

static inline void rt_rep_movs(uint8_t* M, uint32_t* esi, uint32_t* edi, uint32_t* ecx, uint32_t sz, uint32_t df) {
    uint32_t n = *ecx;
    if (!n) return;
    uint32_t bytes = n * sz, s = *esi, d = *edi;
    if (!df) {
        if ((uint32_t)(d - s) >= bytes) {
            memmove(M + d, M + s, bytes);
        } else { /* overlapping forward copy replicates the pattern */
            for (uint32_t i = 0; i < bytes; i += sz) memcpy(M + d + i, M + s + i, sz);
        }
        *esi = s + bytes; *edi = d + bytes;
    } else {
        for (uint32_t i = 0; i < n; i++) { memcpy(M + d, M + s, sz); s -= sz; d -= sz; }
        *esi = s; *edi = d;
    }
    *ecx = 0;
}
static inline void rt_rep_stos(uint8_t* M, uint32_t* edi, uint32_t* ecx, uint32_t sz, uint32_t df, uint32_t v) {
    uint32_t n = *ecx, d = *edi;
    if (!n) return;
    if (!df) {
        if (sz == 1 || (sz == 4 && v == (v & 0xFF) * 0x01010101u) || (sz == 2 && v == (v & 0xFF) * 0x0101u)) {
            memset(M + d, (int)(v & 0xFF), (size_t)n * sz);
        } else {
            for (uint32_t i = 0; i < n; i++) memcpy(M + d + i * sz, &v, sz);
        }
        *edi = d + n * sz;
    } else {
        for (uint32_t i = 0; i < n; i++) { memcpy(M + d, &v, sz); d -= sz; }
        *edi = d;
    }
    *ecx = 0;
}
#define REP_MOVS(sz) rt_rep_movs(M, &esi, &edi, &ecx, (sz), df)
#define REP_STOS(sz) rt_rep_stos(M, &edi, &ecx, (sz), df, (sz) == 1 ? (eax & 0xFFu) : (sz) == 2 ? (eax & 0xFFFFu) : eax)

/* ---------------------------------------------------------------- x87 */
#define ST(i) ST_[(top + (i)) & 7]
#define FPUSH(v) do { double v__ = (v); top = (top - 1) & 7; ST_[top] = v__; } while (0)
#define FPOP() (top = (top + 1) & 7)
#define FCOM(x, y) do { double x__ = (x), y__ = (y); \
    fc0 = !(x__ >= y__); fc3 = !(x__ < y__) && !(x__ > y__); fc2 = (x__ != x__) || (y__ != y__); fc1 = 0; } while (0)
#define FCOMI(x, y) do { double x__ = (x), y__ = (y); \
    cf = !(x__ >= y__); zf = !(x__ < y__) && !(x__ > y__); pf = (x__ != x__) || (y__ != y__); of = sf = af = 0; } while (0)
#define FSW() (((fc3 & 1u) << 14) | ((uint32_t)(top & 7) << 11) | ((fc2 & 1u) << 10) | ((fc1 & 1u) << 9) | ((fc0 & 1u) << 8))
#define FXAM(x) do { double x__ = (x); fc1 = signbit(x__) ? 1u : 0u; \
    switch (fpclassify(x__)) { \
    case FP_NAN: fc3 = 0; fc2 = 0; fc0 = 1; break; \
    case FP_INFINITE: fc3 = 0; fc2 = 1; fc0 = 1; break; \
    case FP_ZERO: fc3 = 1; fc2 = 0; fc0 = 0; break; \
    case FP_SUBNORMAL: fc3 = 1; fc2 = 1; fc0 = 0; break; \
    default: fc3 = 0; fc2 = 1; fc0 = 0; break; } } while (0)

static inline double FROUND(CPU* c, double x) {
    switch ((c->fpu_cw >> 10) & 3) {
    case 0: return nearbyint(x);
    case 1: return floor(x);
    case 2: return ceil(x);
    default: return trunc(x);
    }
}
static inline uint32_t fist32_(double r) {
    return (r >= -2147483648.0 && r <= 2147483647.0) ? (uint32_t)(int32_t)r : 0x80000000u;
}
static inline uint32_t fist16_(double r) {
    return (r >= -32768.0 && r <= 32767.0) ? ((uint32_t)(int32_t)r & 0xFFFFu) : 0x8000u;
}
static inline uint64_t fist64_(double r) {
    return (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (uint64_t)(int64_t)r : 0x8000000000000000ull;
}
#define FIST32(c, x) fist32_(FROUND(c, x))
#define FIST16(c, x) fist16_(FROUND(c, x))
#define FIST64(c, x) fist64_(FROUND(c, x))
#define FIST32T(x) fist32_(trunc(x))
#define FIST16T(x) fist16_(trunc(x))
#define FIST64T(x) fist64_(trunc(x))


/* ---------------------------------------------------------------- MMX */
#define MMX_LANES(T, N, A, B, R, EXPR) \
    T A##_[N], B##_[N], R##_[N]; memcpy(A##_, &A, 8); memcpy(B##_, &B, 8); \
    for (int i_ = 0; i_ < N; i_++) { T A = A##_[i_], B = B##_[i_]; R##_[i_] = (T)(EXPR); } \
    uint64_t R; memcpy(&R, R##_, 8)
static inline int32_t sat_i8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : v; }
static inline int32_t sat_u8(int32_t v) { return v > 255 ? 255 : v < 0 ? 0 : v; }
static inline int32_t sat_i16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
static inline int32_t sat_u16(int32_t v) { return v > 65535 ? 65535 : v < 0 ? 0 : v; }

#define MMX_BINOP(name, T, N, EXPR) \
    static inline uint64_t name(uint64_t a, uint64_t b) { MMX_LANES(T, N, a, b, r, EXPR); return r; }
MMX_BINOP(mmx_paddb, uint8_t, 8, a + b)
MMX_BINOP(mmx_paddw, uint16_t, 4, a + b)
MMX_BINOP(mmx_paddd, uint32_t, 2, a + b)
MMX_BINOP(mmx_paddsb, int8_t, 8, sat_i8((int32_t)a + b))
MMX_BINOP(mmx_paddsw, int16_t, 4, sat_i16((int32_t)a + b))
MMX_BINOP(mmx_paddusb, uint8_t, 8, sat_u8((int32_t)a + b))
MMX_BINOP(mmx_paddusw, uint16_t, 4, sat_u16((int32_t)a + b))
MMX_BINOP(mmx_psubb, uint8_t, 8, a - b)
MMX_BINOP(mmx_psubw, uint16_t, 4, a - b)
MMX_BINOP(mmx_psubd, uint32_t, 2, a - b)
MMX_BINOP(mmx_psubsb, int8_t, 8, sat_i8((int32_t)a - b))
MMX_BINOP(mmx_psubsw, int16_t, 4, sat_i16((int32_t)a - b))
MMX_BINOP(mmx_psubusb, uint8_t, 8, sat_u8((int32_t)a - b))
MMX_BINOP(mmx_psubusw, uint16_t, 4, sat_u16((int32_t)a - b))
MMX_BINOP(mmx_pmullw, int16_t, 4, (int32_t)a * b)
MMX_BINOP(mmx_pmulhw, int16_t, 4, ((int32_t)a * b) >> 16)
MMX_BINOP(mmx_pmulhuw, uint16_t, 4, ((uint32_t)a * b) >> 16)
MMX_BINOP(mmx_pcmpeqb, uint8_t, 8, a == b ? 0xFF : 0)
MMX_BINOP(mmx_pcmpeqw, uint16_t, 4, a == b ? 0xFFFF : 0)
MMX_BINOP(mmx_pcmpeqd, uint32_t, 2, a == b ? 0xFFFFFFFFu : 0)
MMX_BINOP(mmx_pcmpgtb, int8_t, 8, a > b ? -1 : 0)
MMX_BINOP(mmx_pcmpgtw, int16_t, 4, a > b ? -1 : 0)
MMX_BINOP(mmx_pcmpgtd, int32_t, 2, a > b ? -1 : 0)
MMX_BINOP(mmx_pavgb, uint8_t, 8, ((uint32_t)a + b + 1) >> 1)
MMX_BINOP(mmx_pavgw, uint16_t, 4, ((uint32_t)a + b + 1) >> 1)
MMX_BINOP(mmx_pmaxub, uint8_t, 8, a > b ? a : b)
MMX_BINOP(mmx_pminub, uint8_t, 8, a < b ? a : b)
MMX_BINOP(mmx_pmaxsw, int16_t, 4, a > b ? a : b)
MMX_BINOP(mmx_pminsw, int16_t, 4, a < b ? a : b)
static inline uint64_t mmx_pand(uint64_t a, uint64_t b) { return a & b; }
static inline uint64_t mmx_pandn(uint64_t a, uint64_t b) { return ~a & b; }
static inline uint64_t mmx_por(uint64_t a, uint64_t b) { return a | b; }
static inline uint64_t mmx_pxor(uint64_t a, uint64_t b) { return a ^ b; }
static inline uint64_t mmx_pmaddwd(uint64_t a, uint64_t b) {
    int16_t x[4], y[4]; int32_t r[2]; memcpy(x, &a, 8); memcpy(y, &b, 8);
    r[0] = (int32_t)x[0] * y[0] + (int32_t)x[1] * y[1]; r[1] = (int32_t)x[2] * y[2] + (int32_t)x[3] * y[3];
    uint64_t o; memcpy(&o, r, 8); return o;
}
static inline uint64_t mmx_psadbw(uint64_t a, uint64_t b) {
    uint32_t s = 0;
    for (int i = 0; i < 8; i++) { int d = (int)((a >> (8 * i)) & 0xFF) - (int)((b >> (8 * i)) & 0xFF); s += (uint32_t)(d < 0 ? -d : d); }
    return s;
}
static inline uint64_t mmx_unpack(uint64_t a, uint64_t b, int size, int high) {
    uint8_t x[8], y[8], r[8]; memcpy(x, &a, 8); memcpy(y, &b, 8);
    int off = high ? 4 : 0, n = 4 / size;
    for (int i = 0; i < n; i++) {
        memcpy(r + 2 * i * size, x + off + i * size, (size_t)size);
        memcpy(r + (2 * i + 1) * size, y + off + i * size, (size_t)size);
    }
    uint64_t o; memcpy(&o, r, 8); return o;
}
#define mmx_punpcklbw(a, b) mmx_unpack(a, b, 1, 0)
#define mmx_punpcklwd(a, b) mmx_unpack(a, b, 2, 0)
#define mmx_punpckldq(a, b) mmx_unpack(a, b, 4, 0)
#define mmx_punpckhbw(a, b) mmx_unpack(a, b, 1, 1)
#define mmx_punpckhwd(a, b) mmx_unpack(a, b, 2, 1)
#define mmx_punpckhdq(a, b) mmx_unpack(a, b, 4, 1)
static inline uint64_t mmx_packuswb(uint64_t a, uint64_t b) {
    int16_t x[4], y[4]; uint8_t r[8]; memcpy(x, &a, 8); memcpy(y, &b, 8);
    for (int i = 0; i < 4; i++) { r[i] = (uint8_t)sat_u8(x[i]); r[4 + i] = (uint8_t)sat_u8(y[i]); }
    uint64_t o; memcpy(&o, r, 8); return o;
}
static inline uint64_t mmx_packsswb(uint64_t a, uint64_t b) {
    int16_t x[4], y[4]; int8_t r[8]; memcpy(x, &a, 8); memcpy(y, &b, 8);
    for (int i = 0; i < 4; i++) { r[i] = (int8_t)sat_i8(x[i]); r[4 + i] = (int8_t)sat_i8(y[i]); }
    uint64_t o; memcpy(&o, r, 8); return o;
}
static inline uint64_t mmx_packssdw(uint64_t a, uint64_t b) {
    int32_t x[2], y[2]; int16_t r[4]; memcpy(x, &a, 8); memcpy(y, &b, 8);
    r[0] = (int16_t)sat_i16(x[0]); r[1] = (int16_t)sat_i16(x[1]); r[2] = (int16_t)sat_i16(y[0]); r[3] = (int16_t)sat_i16(y[1]);
    uint64_t o; memcpy(&o, r, 8); return o;
}
static inline uint64_t mmx_shift(uint64_t a, uint64_t cnt, int size, int kind) {
    /* kind 0 = sll, 1 = srl, 2 = sra */
    int bits = size * 8;
    if (size == 8) {
        if (cnt > 63) return kind == 2 ? (uint64_t)((int64_t)a >> 63) : 0;
        return kind == 0 ? a << cnt : kind == 1 ? a >> cnt : (uint64_t)((int64_t)a >> cnt);
    }
    uint64_t r = 0;
    for (int i = 0; i < 8 / size; i++) {
        uint64_t m = bits == 32 ? 0xFFFFFFFFull : 0xFFFFull;
        uint64_t v = (a >> (i * bits)) & m;
        uint64_t o;
        if (kind == 2) {
            int64_t sv = bits == 32 ? (int64_t)(int32_t)v : (int64_t)(int16_t)v;
            o = (uint64_t)(sv >> (cnt > (uint64_t)(bits - 1) ? bits - 1 : (int)cnt)) & m;
        } else if (cnt >= (uint64_t)bits) o = 0;
        else o = (kind == 0 ? v << cnt : v >> cnt) & m;
        r |= o << (i * bits);
    }
    return r;
}
static inline uint64_t mmx_pshufw(uint64_t a, uint32_t imm) {
    uint64_t r = 0;
    for (int i = 0; i < 4; i++) r |= ((a >> (16 * ((imm >> (2 * i)) & 3))) & 0xFFFF) << (16 * i);
    return r;
}
static inline uint32_t mmx_pmovmskb(uint64_t a) {
    uint32_t r = 0;
    for (int i = 0; i < 8; i++) r |= (uint32_t)((a >> (8 * i + 7)) & 1) << i;
    return r;
}

#ifdef __cplusplus
}
#endif
