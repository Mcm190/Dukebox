/* The contract between translated game code (C, compiled on the player's PC) and the runtime.
 *
 * Every guest function becomes  void f_XXXXXXXX(DukeCtx* c).  Guest registers live in locals inside a function and in
 * the context between functions. The guest's stack stays in guest memory: calls push a return address, returns pop it.
 * Guest addresses are 32-bit offsets into one 4 GB host reservation (c->mem). */
#ifndef DUKE_GUEST_H
#define DUKE_GUEST_H
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DUKE_ABI 6

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

enum { DUKE_EAX, DUKE_ECX, DUKE_EDX, DUKE_EBX, DUKE_ESP, DUKE_EBP, DUKE_ESI, DUKE_EDI };

typedef struct DukeCtx {
    u32 r[8];
    u8* mem;
    u32 fs;          /* guest address of the processor control block */
    u32 df;          /* direction flag: 0 or 1 */
    u32 fptop;       /* x87 stack top, 0..7 */
    u32 fpcw, fpsw;  /* control word; status word without its TOP field */
    u32 iflag;       /* interrupts enabled */
    u32 mxcsr;
    double st[8];
    u64 mm[8];
    __m128 x[8];
    void* host;      /* the runtime's own */
} DukeCtx;

typedef void (*DukeFn)(DukeCtx*);

typedef struct DukeHost {
    u32 abi;
    /* Calls whatever lies at a guest address: translated code, a kernel export, a host hook. */
    void (*call)(DukeCtx* c, u32 target);
    /* The interrupt poll fired (see DUKE_POLL). */
    void (*poll)(DukeCtx* c);
    /* Runs before the instruction at `addr`, where the configuration asked for a probe. */
    void (*probe)(DukeCtx* c, u32 addr);
    /* An instruction or jump the translator could not handle. */
    void (*trap)(DukeCtx* c, u32 addr, const char* what);
    /* Hardware registers. size: 1, 2 or 4 bytes. */
    u32 (*io_read)(DukeCtx* c, u32 addr, int size);
    void (*io_write)(DukeCtx* c, u32 addr, u32 value, int size);
    u64 (*rdtsc)(void);
    /* The in and out instructions. */
    u32 (*port_in)(DukeCtx* c, u32 port, int size);
    void (*port_out)(DukeCtx* c, u32 port, u32 value, int size);
} DukeHost;

typedef struct DukeFunc { u32 addr; DukeFn fn; } DukeFunc;

typedef struct DukeSymbol { const char* name; u32 addr; } DukeSymbol;

typedef struct DukeGame {
    u32 abi;
    const char* id;
    u64 code_hash;
    const DukeFunc* funcs;
    u32 func_count;
    const u32* hooks;         /* functions that are always called through host->call, so a hook sees every call */
    u32 hook_count;
    const DukeHost** host;      /* the runtime stores its own table here before running anything */
    volatile u32* poll;       /* set to nonzero to have the running code call host->poll soon */
    const DukeSymbol* symbols;  /* Microsoft's library functions and variables in this game, sorted by name */
    u32 symbol_count;
    u32 d3d_build;              /* version of its Direct3D library */
} DukeGame;

/* The one symbol a compiled game library exports. */
typedef const DukeGame* (*DukeGameEntry)(void);

#ifdef DUKE_GUEST_CODE
/* ---- For translated code only from here on ---- */
extern const DukeHost* duke_host;
extern volatile u32 duke_poll;

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define INL static inline __attribute__((always_inline, unused))

/* Memory. Accesses may be misaligned; memcpy compiles to a plain load or store. */
#define MEMOP(T, n) \
    INL T ld##n(const u8* m, u32 a) { T v; memcpy(&v, m + a, sizeof v); return v; } \
    INL void sd##n(u8* m, u32 a, T v) { memcpy(m + a, &v, sizeof v); }
MEMOP(u8, 8) MEMOP(u16, 16) MEMOP(u32, 32) MEMOP(u64, 64) MEMOP(float, f32) MEMOP(double, f64) MEMOP(__m128, v128)
#undef MEMOP
/* The same for code that drives hardware: 0xFD000000-0xFEFFFFFF is registers, everything else plain memory, read
 * and written exactly as often as the original did. */
#define IS_IO(a) UNLIKELY((a) - 0xFD000000u < 0x02000000u)
#define IOOP(T, n, k) \
    INL T io_ld##n(DukeCtx* c, u32 a) { return IS_IO(a) ? (T)duke_host->io_read(c, a, k) : *(volatile T*)(c->mem + a); } \
    INL void io_sd##n(DukeCtx* c, u32 a, T v) { if (IS_IO(a)) duke_host->io_write(c, a, v, k); else *(volatile T*)(c->mem + a) = v; }
IOOP(u8, 8, 1) IOOP(u16, 16, 2) IOOP(u32, 32, 4)
#undef IOOP

INL u32 parity(u32 v) { return !(__builtin_popcount(v & 0xFF) & 1); }

/* 80-bit floats in memory. */
INL double ld80(const u8* m, u32 a) {
    u64 man; u16 se;
    memcpy(&man, m + a, 8); memcpy(&se, m + a + 8, 2);
    int e = se & 0x7FFF;
    double v;
    if (!man) v = 0;
    else if (e == 0x7FFF) v = (man << 1) ? NAN : INFINITY;
    else v = ldexp((double)man, e - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}
INL void sd80(u8* m, u32 a, double v) {
    u16 se = signbit(v) ? 0x8000 : 0;
    u64 man = 0;
    v = fabs(v);
    if (isnan(v)) { se |= 0x7FFF; man = 0xC000000000000000ull; }
    else if (isinf(v)) { se |= 0x7FFF; man = 0x8000000000000000ull; }
    else if (v != 0) { int e; double f = frexp(v, &e); man = (u64)ldexp(f, 64); se |= (u16)(e - 1 + 16383); }
    memcpy(m + a, &man, 8); memcpy(m + a + 8, &se, 2);
}

/* fcom: C0, C2, C3 as they sit in the status word. */
INL u32 fcmp(double a, double b) { return a > b ? 0u : a < b ? 0x0100u : a == b ? 0x4000u : 0x4500u; }
INL u32 fpsw_get(const DukeCtx* c) { return (c->fpsw & 0xC7FF) | c->fptop << 11; }
INL double rnd_(double v, u32 cw) {
    switch (cw >> 10 & 3) { case 0: return nearbyint(v); case 1: return floor(v); case 2: return ceil(v); default: return trunc(v); }
}
INL s16 fist16(double v, u32 cw) { v = rnd_(v, cw); return v >= -32768.0 && v <= 32767.0 ? (s16)v : (s16)0x8000; }
INL s32 fist32(double v, u32 cw) { v = rnd_(v, cw); return v >= -2147483648.0 && v <= 2147483647.0 ? (s32)v : (s32)0x80000000; }
INL s64 fist64(double v, u32 cw) { v = rnd_(v, cw); return v >= -9223372036854775808.0 && v < 9223372036854775808.0 ? (s64)v : (s64)0x8000000000000000ull; }
INL u32 fxam(double v, int empty) {
    u32 s = signbit(v) ? 0x0200 : 0;
    if (empty) return s | 0x4100;
    if (isnan(v)) return s | 0x0100;
    if (isinf(v)) return s | 0x0500;
    if (v == 0) return s | 0x4000;
    return s | (fabs(v) < 2.2250738585072014e-308 ? 0x4400 : 0x0400);
}
/* Remainder with the quotient's low bits in C0, C3, C1. */
INL double fprem_(double a, double b, u32* sw, int nearest) {
    double r = nearest ? remainder(a, b) : fmod(a, b);
    u32 q = (u32)(s64)fmod(fabs((a - r) / b), 8.0);
    *sw = (*sw & ~0x4700u) | (q & 4 ? 0x0100 : 0) | (q & 2 ? 0x4000 : 0) | (q & 1 ? 0x0200 : 0);
    return r;
}

/* String instructions. */
INL void movs_(u8* m, u32* di, u32* si, u32 n, u32 size, u32 df) {
    u32 len = n * size;
    if (!df && *di - *si >= len && *di + (u64)len <= 0x100000000ull && *si + (u64)len <= 0x100000000ull) {
        /* not the overlap that repeats a pattern */
        memmove(m + *di, m + *si, len);
        *di += len; *si += len;
        return;
    }
    const u32 step = df ? 0u - size : size;
    for (; n; n--, *di += step, *si += step) memmove(m + *di, m + *si, size);
}
INL void stos_(u8* m, u32* di, u32 n, u32 v, u32 size, u32 df) {
    if (!df && (size == 1 || v == 0)) { memset(m + *di, (int)v, (size_t)n * size); *di += n * size; return; }
    const u32 step = df ? 0u - size : size;
    for (; n; n--, *di += step) memcpy(m + *di, &v, size);
}
INL u32 ldn(const u8* m, u32 a, u32 size) { u32 v = 0; memcpy(&v, m + a, size); return v; }

/* MMX, on 64-bit values. */
#define M64(x) _mm_cvtsi64_si128((long long)(x))
#define MX(op, a, b) ((u64)_mm_cvtsi128_si64(op(M64(a), M64(b))))
#define MXI(op, a, i) ((u64)_mm_cvtsi128_si64(op(M64(a), i)))
INL u64 packssdw_(u64 a, u64 b) { return (u64)_mm_cvtsi128_si64(_mm_packs_epi32(_mm_unpacklo_epi64(M64(a), M64(b)), _mm_setzero_si128())); }
INL u64 packsswb_(u64 a, u64 b) { return (u64)_mm_cvtsi128_si64(_mm_packs_epi16(_mm_unpacklo_epi64(M64(a), M64(b)), _mm_setzero_si128())); }
INL u64 packuswb_(u64 a, u64 b) { return (u64)_mm_cvtsi128_si64(_mm_packus_epi16(_mm_unpacklo_epi64(M64(a), M64(b)), _mm_setzero_si128())); }
INL u64 shift64l(u64 a, u64 n) { return n > 63 ? 0 : a << n; }
INL u64 shift64r(u64 a, u64 n) { return n > 63 ? 0 : a >> n; }

/* SSE */
INL float xlo(__m128 v) { return _mm_cvtss_f32(v); }
INL __m128 xsetlo(__m128 v, float f) { return _mm_move_ss(v, _mm_set_ss(f)); }
INL u32 comiss_(float a, float b) { return a > b ? 0u : a < b ? 1u : a == b ? 0x40u : 0x45u; }

#define DUKE_CALLT(t) duke_host->call(c, (t))
#endif /* DUKE_GUEST_CODE */

#ifdef __cplusplus
}
#endif
#endif
