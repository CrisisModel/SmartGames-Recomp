#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>

#define GUEST_MEM_SIZE 0x10000000u  /* 256 MB */
#define HEAP_BASE      0x04000000u
#define HEAP_SIZE      0x0B800000u  /* 184 MB heap */
#define STACK_BASE     0x0FC00000u
#define STACK_SIZE     0x003E0000u
#define STACK_TOP      (STACK_BASE + STACK_SIZE)
#define TIB_BASE       0x0FFF0000u
#define THUNK_BASE     0x0FFF1000u

/* Extra dynamic thunks returned by GetProcAddress (e.g. CreateDIBSection) */
#define DYN_THUNK_BASE 0x0FFF8000u

typedef struct CpuCtx {
    uint32_t eax, ecx, edx, ebx;
    uint32_t esp, ebp, esi, edi;
    uint32_t eip;

    uint8_t cf, pf, af, zf, sf, of, df;

    /* x87 FPU */
    double   fpu_st[8];
    int      fpu_top;
    uint16_t fpu_sw;
    uint16_t fpu_cw;
} CpuCtx;

typedef void (*RecompFn)(CpuCtx* ctx);

typedef struct RecompFuncEntry {
    uint32_t va;
    RecompFn fn;
} RecompFuncEntry;

typedef struct Win32ThunkEntry {
    uint32_t    va;
    const char* dll;
    const char* name;
} Win32ThunkEntry;

typedef struct GuestExportEntry {
    const char* module_name;
    const char* func_name;
    uint16_t    ordinal;
    uint32_t    va;
} GuestExportEntry;

typedef struct GuestModuleInfo {
    const char* name;
    uint32_t    base;
    uint32_t    size_of_image;
    uint32_t    entry_va;
    uint32_t    rsrc_rva;
    uint32_t    rsrc_size;
} GuestModuleInfo;

typedef struct GuestImageChunk {
    uint32_t va;
    uint32_t len;
    uint32_t blob_off;
} GuestImageChunk;

extern uint8_t* g_mem;
extern CpuCtx   g_ctx;

extern const RecompFuncEntry  g_recomp_funcs[];
extern const uint32_t         g_recomp_func_count;
extern const Win32ThunkEntry  g_win32_thunks[];
extern const uint32_t         g_win32_thunk_count;
extern const GuestExportEntry g_guest_exports[];
extern const uint32_t         g_guest_export_count;
extern const GuestModuleInfo  g_guest_modules[];
extern const uint32_t         g_guest_module_count;
extern const uint8_t          g_guest_image_blob[];
extern const GuestImageChunk  g_guest_image_chunks[];
extern const uint32_t         g_guest_image_chunk_count;

/* Runtime API */
void     cpu_init(void);
void     recomp_call(CpuCtx* ctx, uint32_t target);
void     recomp_trap(CpuCtx* ctx, uint32_t va);
void     win32_thunk(CpuCtx* ctx, uint32_t thunk_va);
uint32_t call_guest_stdcall(CpuCtx* ctx, uint32_t func_va, int nargs, const uint32_t* args);
uint32_t call_guest_cdecl(CpuCtx* ctx, uint32_t func_va, int nargs, const uint32_t* args);

/* Borland setjmp/longjmp native host bridge */
jmp_buf* host_setjmp_prepare(CpuCtx* ctx, uint32_t jbuf_va, uint32_t ret_eip);
void     host_longjmp_restore(CpuCtx* ctx, uint32_t jbuf_va, int val);
void     host_longjmp_exec(CpuCtx* ctx);

/* Guest heap allocator */
uint32_t guest_alloc(uint32_t size, bool zero_init);
uint32_t guest_alloc_aligned(uint32_t size, uint32_t align, bool zero_init);
uint32_t guest_realloc(uint32_t addr, uint32_t new_size, bool zero_init);
void     guest_free(uint32_t addr);
uint32_t guest_size(uint32_t addr);
uint32_t guest_strdup(const char* s);

/* Register slice helpers */
#define R16(r)       ((uint16_t)((r) & 0xFFFFu))
#define RL8(r)       ((uint8_t)((r) & 0xFFu))
#define RH8(r)       ((uint8_t)(((r) >> 8) & 0xFFu))
#define W16(r, v)    ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(v) & 0xFFFFu))
#define WL8(r, v)    ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(v) & 0xFFu))
#define WH8(r, v)    ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(v) & 0xFFu) << 8))

/* Flat guest memory accessors (x86 little-endian, unaligned-safe) */
static inline uint8_t MEM8(uint32_t addr) {
    return g_mem[addr];
}
static inline uint16_t MEM16(uint32_t addr) {
    uint16_t v;
    memcpy(&v, g_mem + addr, 2);
    return v;
}
static inline uint32_t MEM32(uint32_t addr) {
    uint32_t v;
    memcpy(&v, g_mem + addr, 4);
    return v;
}
static inline uint64_t MEM64(uint32_t addr) {
    uint64_t v;
    memcpy(&v, g_mem + addr, 8);
    return v;
}
static inline void W_MEM8(uint32_t addr, uint32_t v) {
    g_mem[addr] = (uint8_t)v;
}
static inline void W_MEM16(uint32_t addr, uint32_t v) {
    uint16_t x = (uint16_t)v;
    memcpy(g_mem + addr, &x, 2);
}
static inline void W_MEM32(uint32_t addr, uint32_t v) {
    memcpy(g_mem + addr, &v, 4);
}
static inline void W_MEM64(uint32_t addr, uint64_t v) {
    memcpy(g_mem + addr, &v, 8);
}

/* Stack helpers */
static inline void PUSH32(CpuCtx* ctx, uint32_t v) {
    ctx->esp -= 4;
    W_MEM32(ctx->esp, v);
}
static inline uint32_t POP32(CpuCtx* ctx) {
    uint32_t v = MEM32(ctx->esp);
    ctx->esp += 4;
    return v;
}
static inline void PUSH16(CpuCtx* ctx, uint16_t v) {
    ctx->esp -= 2;
    W_MEM16(ctx->esp, v);
}
static inline uint16_t POP16(CpuCtx* ctx) {
    uint16_t v = MEM16(ctx->esp);
    ctx->esp += 2;
    return v;
}

/* Parity table */
static inline uint8_t calc_pf(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (uint8_t)((~v) & 1u);
}

static inline uint32_t get_eflags(const CpuCtx* ctx) {
    return 0x202u
        | ((uint32_t)(ctx->cf & 1) << 0)
        | ((uint32_t)(ctx->pf & 1) << 2)
        | ((uint32_t)(ctx->af & 1) << 4)
        | ((uint32_t)(ctx->zf & 1) << 6)
        | ((uint32_t)(ctx->sf & 1) << 7)
        | ((uint32_t)(ctx->df & 1) << 10)
        | ((uint32_t)(ctx->of & 1) << 11);
}

static inline void set_eflags(CpuCtx* ctx, uint32_t f) {
    ctx->cf = (uint8_t)((f >> 0) & 1);
    ctx->pf = (uint8_t)((f >> 2) & 1);
    ctx->af = (uint8_t)((f >> 4) & 1);
    ctx->zf = (uint8_t)((f >> 6) & 1);
    ctx->sf = (uint8_t)((f >> 7) & 1);
    ctx->df = (uint8_t)((f >> 10) & 1);
    ctx->of = (uint8_t)((f >> 11) & 1);
}

static inline uint8_t get_lahf(const CpuCtx* ctx) {
    return (uint8_t)(0x02u
        | ((ctx->cf & 1) << 0)
        | ((ctx->pf & 1) << 2)
        | ((ctx->af & 1) << 4)
        | ((ctx->zf & 1) << 6)
        | ((ctx->sf & 1) << 7));
}

static inline void set_sahf(CpuCtx* ctx, uint8_t f) {
    ctx->cf = (uint8_t)((f >> 0) & 1);
    ctx->pf = (uint8_t)((f >> 2) & 1);
    ctx->af = (uint8_t)((f >> 4) & 1);
    ctx->zf = (uint8_t)((f >> 6) & 1);
    ctx->sf = (uint8_t)((f >> 7) & 1);
}

/* ---------------- ALU Helpers ---------------- */
static inline void set_szp8(CpuCtx* ctx, uint8_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (r >> 7) & 1;
    ctx->pf = calc_pf(r);
}
static inline void set_szp16(CpuCtx* ctx, uint16_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (uint8_t)((r >> 15) & 1);
    ctx->pf = calc_pf((uint8_t)r);
}
static inline void set_szp32(CpuCtx* ctx, uint32_t r) {
    ctx->zf = (r == 0);
    ctx->sf = (uint8_t)((r >> 31) & 1);
    ctx->pf = calc_pf((uint8_t)r);
}

static inline uint8_t op_add8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint32_t r = (uint32_t)a + (uint32_t)b;
    uint8_t r8 = (uint8_t)r;
    ctx->cf = (r > 0xFFu);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r8)) >> 7) & 1;
    ctx->af = ((a ^ b ^ r8) >> 4) & 1;
    set_szp8(ctx, r8);
    return r8;
}
static inline uint16_t op_add16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint32_t r = (uint32_t)a + (uint32_t)b;
    uint16_t r16 = (uint16_t)r;
    ctx->cf = (r > 0xFFFFu);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r16)) >> 15) & 1;
    ctx->af = ((a ^ b ^ r16) >> 4) & 1;
    set_szp16(ctx, r16);
    return r16;
}
static inline uint32_t op_add32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a + (uint64_t)b;
    uint32_t r32 = (uint32_t)r;
    ctx->cf = (r > 0xFFFFFFFFull);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r32)) >> 31) & 1;
    ctx->af = ((a ^ b ^ r32) >> 4) & 1;
    set_szp32(ctx, r32);
    return r32;
}

static inline uint8_t op_adc8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t r = (uint32_t)a + (uint32_t)b + c;
    uint8_t r8 = (uint8_t)r;
    ctx->cf = (r > 0xFFu);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r8)) >> 7) & 1;
    ctx->af = ((a ^ b ^ r8) >> 4) & 1;
    set_szp8(ctx, r8);
    return r8;
}
static inline uint16_t op_adc16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t r = (uint32_t)a + (uint32_t)b + c;
    uint16_t r16 = (uint16_t)r;
    ctx->cf = (r > 0xFFFFu);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r16)) >> 15) & 1;
    ctx->af = ((a ^ b ^ r16) >> 4) & 1;
    set_szp16(ctx, r16);
    return r16;
}
static inline uint32_t op_adc32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint64_t c = ctx->cf & 1;
    uint64_t r = (uint64_t)a + (uint64_t)b + c;
    uint32_t r32 = (uint32_t)r;
    ctx->cf = (r > 0xFFFFFFFFull);
    ctx->of = (uint8_t)((~(a ^ b) & (a ^ r32)) >> 31) & 1;
    ctx->af = ((a ^ b ^ r32) >> 4) & 1;
    set_szp32(ctx, r32);
    return r32;
}

static inline uint8_t op_sub8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint8_t r8 = (uint8_t)(a - b);
    ctx->cf = (a < b);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r8)) >> 7) & 1;
    ctx->af = ((a ^ b ^ r8) >> 4) & 1;
    set_szp8(ctx, r8);
    return r8;
}
static inline uint16_t op_sub16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint16_t r16 = (uint16_t)(a - b);
    ctx->cf = (a < b);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r16)) >> 15) & 1;
    ctx->af = ((a ^ b ^ r16) >> 4) & 1;
    set_szp16(ctx, r16);
    return r16;
}
static inline uint32_t op_sub32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint32_t r32 = a - b;
    ctx->cf = (a < b);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r32)) >> 31) & 1;
    ctx->af = ((a ^ b ^ r32) >> 4) & 1;
    set_szp32(ctx, r32);
    return r32;
}

static inline uint8_t op_sbb8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t r = (uint32_t)a - (uint32_t)b - c;
    uint8_t r8 = (uint8_t)r;
    ctx->cf = ((uint32_t)a < (uint32_t)b + c);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r8)) >> 7) & 1;
    ctx->af = ((a ^ b ^ r8) >> 4) & 1;
    set_szp8(ctx, r8);
    return r8;
}
static inline uint16_t op_sbb16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf & 1;
    uint32_t r = (uint32_t)a - (uint32_t)b - c;
    uint16_t r16 = (uint16_t)r;
    ctx->cf = ((uint32_t)a < (uint32_t)b + c);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r16)) >> 15) & 1;
    ctx->af = ((a ^ b ^ r16) >> 4) & 1;
    set_szp16(ctx, r16);
    return r16;
}
static inline uint32_t op_sbb32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint64_t c = ctx->cf & 1;
    uint64_t r = (uint64_t)a - (uint64_t)b - c;
    uint32_t r32 = (uint32_t)r;
    ctx->cf = ((uint64_t)a < (uint64_t)b + c);
    ctx->of = (uint8_t)(((a ^ b) & (a ^ r32)) >> 31) & 1;
    ctx->af = ((a ^ b ^ r32) >> 4) & 1;
    set_szp32(ctx, r32);
    return r32;
}

static inline uint8_t op_inc8(CpuCtx* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a + 1);
    ctx->of = (a == 0x7Fu);
    ctx->af = ((a & 0xFu) == 0xFu);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t op_inc16(CpuCtx* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a + 1);
    ctx->of = (a == 0x7FFFu);
    ctx->af = ((a & 0xFu) == 0xFu);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t op_inc32(CpuCtx* ctx, uint32_t a) {
    uint32_t r = a + 1;
    ctx->of = (a == 0x7FFFFFFFu);
    ctx->af = ((a & 0xFu) == 0xFu);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t op_dec8(CpuCtx* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a - 1);
    ctx->of = (a == 0x80u);
    ctx->af = ((a & 0xFu) == 0u);
    set_szp8(ctx, r);
    return r;
}
static inline uint16_t op_dec16(CpuCtx* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a - 1);
    ctx->of = (a == 0x8000u);
    ctx->af = ((a & 0xFu) == 0u);
    set_szp16(ctx, r);
    return r;
}
static inline uint32_t op_dec32(CpuCtx* ctx, uint32_t a) {
    uint32_t r = a - 1;
    ctx->of = (a == 0x80000000u);
    ctx->af = ((a & 0xFu) == 0u);
    set_szp32(ctx, r);
    return r;
}

static inline uint8_t  op_neg8(CpuCtx* ctx, uint8_t a)   { return op_sub8(ctx, 0, a); }
static inline uint16_t op_neg16(CpuCtx* ctx, uint16_t a) { return op_sub16(ctx, 0, a); }
static inline uint32_t op_neg32(CpuCtx* ctx, uint32_t a) { return op_sub32(ctx, 0, a); }

static inline uint8_t op_and8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = a & b; ctx->cf = 0; ctx->of = 0; set_szp8(ctx, r); return r;
}
static inline uint16_t op_and16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = a & b; ctx->cf = 0; ctx->of = 0; set_szp16(ctx, r); return r;
}
static inline uint32_t op_and32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a & b; ctx->cf = 0; ctx->of = 0; set_szp32(ctx, r); return r;
}
static inline uint8_t op_or8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = a | b; ctx->cf = 0; ctx->of = 0; set_szp8(ctx, r); return r;
}
static inline uint16_t op_or16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = a | b; ctx->cf = 0; ctx->of = 0; set_szp16(ctx, r); return r;
}
static inline uint32_t op_or32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a | b; ctx->cf = 0; ctx->of = 0; set_szp32(ctx, r); return r;
}
static inline uint8_t op_xor8(CpuCtx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = a ^ b; ctx->cf = 0; ctx->of = 0; set_szp8(ctx, r); return r;
}
static inline uint16_t op_xor16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = a ^ b; ctx->cf = 0; ctx->of = 0; set_szp16(ctx, r); return r;
}
static inline uint32_t op_xor32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a ^ b; ctx->cf = 0; ctx->of = 0; set_szp32(ctx, r); return r;
}

/* ---------------- Shifts & Rotates ---------------- */
static inline uint8_t op_shl8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (cnt <= 8) ? (uint8_t)((a >> (8 - cnt)) & 1) : 0;
    uint8_t r = (cnt < 8) ? (uint8_t)(a << cnt) : 0;
    if (cnt == 1) ctx->of = (uint8_t)((r >> 7) ^ ctx->cf);
    set_szp8(ctx, r); return r;
}
static inline uint16_t op_shl16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (cnt <= 16) ? (uint8_t)((a >> (16 - cnt)) & 1) : 0;
    uint16_t r = (cnt < 16) ? (uint16_t)(a << cnt) : 0;
    if (cnt == 1) ctx->of = (uint8_t)((r >> 15) ^ ctx->cf);
    set_szp16(ctx, r); return r;
}
static inline uint32_t op_shl32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (uint8_t)((a >> (32 - cnt)) & 1);
    uint32_t r = a << cnt;
    if (cnt == 1) ctx->of = (uint8_t)((r >> 31) ^ ctx->cf);
    set_szp32(ctx, r); return r;
}

static inline uint8_t op_shr8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (cnt <= 8) ? (uint8_t)((a >> (cnt - 1)) & 1) : 0;
    uint8_t r = (cnt < 8) ? (uint8_t)(a >> cnt) : 0;
    if (cnt == 1) ctx->of = (uint8_t)((a >> 7) & 1);
    set_szp8(ctx, r); return r;
}
static inline uint16_t op_shr16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (cnt <= 16) ? (uint8_t)((a >> (cnt - 1)) & 1) : 0;
    uint16_t r = (cnt < 16) ? (uint16_t)(a >> cnt) : 0;
    if (cnt == 1) ctx->of = (uint8_t)((a >> 15) & 1);
    set_szp16(ctx, r); return r;
}
static inline uint32_t op_shr32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    ctx->cf = (uint8_t)((a >> (cnt - 1)) & 1);
    uint32_t r = a >> cnt;
    if (cnt == 1) ctx->of = (uint8_t)((a >> 31) & 1);
    set_szp32(ctx, r); return r;
}

static inline uint8_t op_sar8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    int8_t sa = (int8_t)a;
    ctx->cf = (cnt < 8) ? (uint8_t)((sa >> (cnt - 1)) & 1) : (uint8_t)((a >> 7) & 1);
    uint8_t r = (cnt < 8) ? (uint8_t)(sa >> cnt) : (uint8_t)(sa < 0 ? 0xFF : 0);
    if (cnt == 1) ctx->of = 0;
    set_szp8(ctx, r); return r;
}
static inline uint16_t op_sar16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    int16_t sa = (int16_t)a;
    ctx->cf = (cnt < 16) ? (uint8_t)((sa >> (cnt - 1)) & 1) : (uint8_t)((a >> 15) & 1);
    uint16_t r = (cnt < 16) ? (uint16_t)(sa >> cnt) : (uint16_t)(sa < 0 ? 0xFFFF : 0);
    if (cnt == 1) ctx->of = 0;
    set_szp16(ctx, r); return r;
}
static inline uint32_t op_sar32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    int32_t sa = (int32_t)a;
    ctx->cf = (uint8_t)((sa >> (cnt - 1)) & 1);
    uint32_t r = (uint32_t)(sa >> cnt);
    if (cnt == 1) ctx->of = 0;
    set_szp32(ctx, r); return r;
}

static inline uint32_t op_rol32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint32_t r = (a << cnt) | (a >> (32 - cnt));
    ctx->cf = (uint8_t)(r & 1);
    if (cnt == 1) ctx->of = (uint8_t)((r >> 31) ^ ctx->cf);
    return r;
}
static inline uint32_t op_ror32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint32_t r = (a >> cnt) | (a << (32 - cnt));
    ctx->cf = (uint8_t)((r >> 31) & 1);
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 31) ^ (r >> 30)) & 1);
    return r;
}
static inline uint8_t op_rol8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint8_t c = cnt & 7;
    uint8_t r = c ? (uint8_t)((a << c) | (a >> (8 - c))) : a;
    ctx->cf = (uint8_t)(r & 1);
    if (cnt == 1) ctx->of = (uint8_t)((r >> 7) ^ ctx->cf);
    return r;
}
static inline uint8_t op_ror8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint8_t c = cnt & 7;
    uint8_t r = c ? (uint8_t)((a >> c) | (a << (8 - c))) : a;
    ctx->cf = (uint8_t)((r >> 7) & 1);
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 7) ^ (r >> 6)) & 1);
    return r;
}
static inline uint16_t op_rol16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint8_t c = cnt & 15;
    uint16_t r = c ? (uint16_t)((a << c) | (a >> (16 - c))) : a;
    ctx->cf = (uint8_t)(r & 1);
    if (cnt == 1) ctx->of = (uint8_t)((r >> 15) ^ ctx->cf);
    return r;
}
static inline uint16_t op_ror16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt &= 31; if (!cnt) return a;
    uint8_t c = cnt & 15;
    uint16_t r = c ? (uint16_t)((a >> c) | (a << (16 - c))) : a;
    ctx->cf = (uint8_t)((r >> 15) & 1);
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 15) ^ (r >> 14)) & 1);
    return r;
}
static inline uint8_t op_rcl8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt = (cnt & 31) % 9;
    uint8_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = (r >> 7) & 1;
        r = (uint8_t)((r << 1) | (ctx->cf & 1));
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)((r >> 7) ^ ctx->cf);
    return r;
}
static inline uint16_t op_rcl16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt = (cnt & 31) % 17;
    uint16_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = (uint8_t)((r >> 15) & 1);
        r = (uint16_t)((r << 1) | (ctx->cf & 1));
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)((r >> 15) ^ ctx->cf);
    return r;
}
static inline uint32_t op_rcl32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31;
    uint32_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = (uint8_t)((r >> 31) & 1);
        r = (r << 1) | (ctx->cf & 1);
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)((r >> 31) ^ ctx->cf);
    return r;
}
static inline uint8_t op_rcr8(CpuCtx* ctx, uint8_t a, uint8_t cnt) {
    cnt = (cnt & 31) % 9;
    uint8_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = r & 1;
        r = (uint8_t)((r >> 1) | ((ctx->cf & 1) << 7));
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 7) ^ (r >> 6)) & 1);
    return r;
}
static inline uint16_t op_rcr16(CpuCtx* ctx, uint16_t a, uint8_t cnt) {
    cnt = (cnt & 31) % 17;
    uint16_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = (uint8_t)(r & 1);
        r = (uint16_t)((r >> 1) | ((ctx->cf & 1) << 15));
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 15) ^ (r >> 14)) & 1);
    return r;
}
static inline uint32_t op_rcr32(CpuCtx* ctx, uint32_t a, uint8_t cnt) {
    cnt &= 31;
    uint32_t r = a;
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t new_cf = (uint8_t)(r & 1);
        r = (r >> 1) | ((uint32_t)(ctx->cf & 1) << 31);
        ctx->cf = new_cf;
    }
    if (cnt == 1) ctx->of = (uint8_t)(((r >> 31) ^ (r >> 30)) & 1);
    return r;
}

static inline uint32_t op_shld32(CpuCtx* ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31; if (!cnt) return dst;
    ctx->cf = (uint8_t)((dst >> (32 - cnt)) & 1);
    uint32_t r = (dst << cnt) | (src >> (32 - cnt));
    set_szp32(ctx, r);
    return r;
}
static inline uint32_t op_shrd32(CpuCtx* ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31; if (!cnt) return dst;
    ctx->cf = (uint8_t)((dst >> (cnt - 1)) & 1);
    uint32_t r = (dst >> cnt) | (src << (32 - cnt));
    set_szp32(ctx, r);
    return r;
}
static inline uint16_t op_shld16(CpuCtx* ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31; if (!cnt) return dst;
    uint32_t combined = ((uint32_t)dst << 16) | src;
    ctx->cf = (cnt <= 16) ? (uint8_t)((dst >> (16 - cnt)) & 1) : 0;
    uint16_t r = (uint16_t)((combined << (cnt & 15)) >> 16);
    set_szp16(ctx, r);
    return r;
}
static inline uint16_t op_shrd16(CpuCtx* ctx, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31; if (!cnt) return dst;
    uint32_t combined = ((uint32_t)src << 16) | dst;
    ctx->cf = (cnt <= 16) ? (uint8_t)((dst >> (cnt - 1)) & 1) : 0;
    uint16_t r = (uint16_t)(combined >> (cnt & 15));
    set_szp16(ctx, r);
    return r;
}

/* ---------------- Mul / Div ---------------- */
static inline void op_mul8(CpuCtx* ctx, uint8_t s) {
    uint16_t r = (uint16_t)RL8(ctx->eax) * (uint16_t)s;
    W16(ctx->eax, r);
    ctx->cf = ctx->of = (r > 0xFFu);
}
static inline void op_mul16(CpuCtx* ctx, uint16_t s) {
    uint32_t r = (uint32_t)R16(ctx->eax) * (uint32_t)s;
    W16(ctx->eax, (uint16_t)r);
    W16(ctx->edx, (uint16_t)(r >> 16));
    ctx->cf = ctx->of = ((r >> 16) != 0);
}
static inline void op_mul32(CpuCtx* ctx, uint32_t s) {
    uint64_t r = (uint64_t)ctx->eax * (uint64_t)s;
    ctx->eax = (uint32_t)r;
    ctx->edx = (uint32_t)(r >> 32);
    ctx->cf = ctx->of = (ctx->edx != 0);
}

static inline void op_imul18(CpuCtx* ctx, uint8_t s) {
    int16_t r = (int16_t)(int8_t)RL8(ctx->eax) * (int16_t)(int8_t)s;
    W16(ctx->eax, (uint16_t)r);
    ctx->cf = ctx->of = (r != (int16_t)(int8_t)r);
}
static inline void op_imul116(CpuCtx* ctx, uint16_t s) {
    int32_t r = (int32_t)(int16_t)R16(ctx->eax) * (int32_t)(int16_t)s;
    W16(ctx->eax, (uint16_t)r);
    W16(ctx->edx, (uint16_t)((uint32_t)r >> 16));
    ctx->cf = ctx->of = (r != (int32_t)(int16_t)r);
}
static inline void op_imul132(CpuCtx* ctx, uint32_t s) {
    int64_t r = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t)s;
    ctx->eax = (uint32_t)r;
    ctx->edx = (uint32_t)((uint64_t)r >> 32);
    ctx->cf = ctx->of = (r != (int64_t)(int32_t)r);
}

static inline uint16_t op_imul2_16(CpuCtx* ctx, uint16_t a, uint16_t b) {
    int32_t r = (int32_t)(int16_t)a * (int32_t)(int16_t)b;
    ctx->cf = ctx->of = (r != (int32_t)(int16_t)r);
    return (uint16_t)r;
}
static inline uint32_t op_imul2_32(CpuCtx* ctx, uint32_t a, uint32_t b) {
    int64_t r = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
    ctx->cf = ctx->of = (r != (int64_t)(int32_t)r);
    return (uint32_t)r;
}

static inline void op_div8(CpuCtx* ctx, uint8_t s) {
    if (!s) return;
    uint16_t n = R16(ctx->eax);
    WL8(ctx->eax, (uint8_t)(n / s));
    WH8(ctx->eax, (uint8_t)(n % s));
}
static inline void op_div16(CpuCtx* ctx, uint16_t s) {
    if (!s) return;
    uint32_t n = ((uint32_t)R16(ctx->edx) << 16) | R16(ctx->eax);
    W16(ctx->eax, (uint16_t)(n / s));
    W16(ctx->edx, (uint16_t)(n % s));
}
static inline void op_div32(CpuCtx* ctx, uint32_t s) {
    if (!s) return;
    uint64_t n = ((uint64_t)ctx->edx << 32) | ctx->eax;
    ctx->eax = (uint32_t)(n / s);
    ctx->edx = (uint32_t)(n % s);
}
static inline void op_idiv8(CpuCtx* ctx, uint8_t s) {
    int8_t d = (int8_t)s; if (!d) return;
    int16_t n = (int16_t)R16(ctx->eax);
    WL8(ctx->eax, (uint8_t)(int8_t)(n / d));
    WH8(ctx->eax, (uint8_t)(int8_t)(n % d));
}
static inline void op_idiv16(CpuCtx* ctx, uint16_t s) {
    int16_t d = (int16_t)s; if (!d) return;
    int32_t n = (int32_t)(((uint32_t)R16(ctx->edx) << 16) | R16(ctx->eax));
    W16(ctx->eax, (uint16_t)(int16_t)(n / d));
    W16(ctx->edx, (uint16_t)(int16_t)(n % d));
}
static inline void op_idiv32(CpuCtx* ctx, uint32_t s) {
    int32_t d = (int32_t)s; if (!d) return;
    int64_t n = (int64_t)(((uint64_t)ctx->edx << 32) | ctx->eax);
    ctx->eax = (uint32_t)(int32_t)(n / d);
    ctx->edx = (uint32_t)(int32_t)(n % d);
}

/* ---------------- String Instructions ---------------- */
static inline void op_movsb(CpuCtx* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    W_MEM8(ctx->edi, MEM8(ctx->esi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_movsw(CpuCtx* ctx) {
    int32_t step = ctx->df ? -2 : 2;
    W_MEM16(ctx->edi, MEM16(ctx->esi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_movsd(CpuCtx* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    W_MEM32(ctx->edi, MEM32(ctx->esi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_rep_movsb(CpuCtx* ctx) {
    while (ctx->ecx) { op_movsb(ctx); ctx->ecx--; }
}
static inline void op_rep_movsw(CpuCtx* ctx) {
    while (ctx->ecx) { op_movsw(ctx); ctx->ecx--; }
}
static inline void op_rep_movsd(CpuCtx* ctx) {
    while (ctx->ecx) { op_movsd(ctx); ctx->ecx--; }
}

static inline void op_stosb(CpuCtx* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    W_MEM8(ctx->edi, RL8(ctx->eax));
    ctx->edi += (uint32_t)step;
}
static inline void op_stosw(CpuCtx* ctx) {
    int32_t step = ctx->df ? -2 : 2;
    W_MEM16(ctx->edi, R16(ctx->eax));
    ctx->edi += (uint32_t)step;
}
static inline void op_stosd(CpuCtx* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    W_MEM32(ctx->edi, ctx->eax);
    ctx->edi += (uint32_t)step;
}
static inline void op_rep_stosb(CpuCtx* ctx) {
    while (ctx->ecx) { op_stosb(ctx); ctx->ecx--; }
}
static inline void op_rep_stosw(CpuCtx* ctx) {
    while (ctx->ecx) { op_stosw(ctx); ctx->ecx--; }
}
static inline void op_rep_stosd(CpuCtx* ctx) {
    while (ctx->ecx) { op_stosd(ctx); ctx->ecx--; }
}

static inline void op_lodsb(CpuCtx* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    WL8(ctx->eax, MEM8(ctx->esi));
    ctx->esi += (uint32_t)step;
}
static inline void op_lodsw(CpuCtx* ctx) {
    int32_t step = ctx->df ? -2 : 2;
    W16(ctx->eax, MEM16(ctx->esi));
    ctx->esi += (uint32_t)step;
}
static inline void op_lodsd(CpuCtx* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    ctx->eax = MEM32(ctx->esi);
    ctx->esi += (uint32_t)step;
}
static inline void op_rep_lodsb(CpuCtx* ctx) { while (ctx->ecx) { op_lodsb(ctx); ctx->ecx--; } }
static inline void op_rep_lodsw(CpuCtx* ctx) { while (ctx->ecx) { op_lodsw(ctx); ctx->ecx--; } }
static inline void op_rep_lodsd(CpuCtx* ctx) { while (ctx->ecx) { op_lodsd(ctx); ctx->ecx--; } }

static inline void op_cmpsb(CpuCtx* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    op_sub8(ctx, MEM8(ctx->esi), MEM8(ctx->edi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_cmpsw(CpuCtx* ctx) {
    int32_t step = ctx->df ? -2 : 2;
    op_sub16(ctx, MEM16(ctx->esi), MEM16(ctx->edi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_cmpsd(CpuCtx* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    op_sub32(ctx, MEM32(ctx->esi), MEM32(ctx->edi));
    ctx->esi += (uint32_t)step; ctx->edi += (uint32_t)step;
}
static inline void op_rep_cmpsb(CpuCtx* ctx) {
    while (ctx->ecx) { op_cmpsb(ctx); ctx->ecx--; if (!ctx->zf) break; }
}
static inline void op_repne_cmpsb(CpuCtx* ctx) {
    while (ctx->ecx) { op_cmpsb(ctx); ctx->ecx--; if (ctx->zf) break; }
}
static inline void op_rep_cmpsd(CpuCtx* ctx) {
    while (ctx->ecx) { op_cmpsd(ctx); ctx->ecx--; if (!ctx->zf) break; }
}
static inline void op_repne_cmpsd(CpuCtx* ctx) {
    while (ctx->ecx) { op_cmpsd(ctx); ctx->ecx--; if (ctx->zf) break; }
}

static inline void op_scasb(CpuCtx* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    op_sub8(ctx, RL8(ctx->eax), MEM8(ctx->edi));
    ctx->edi += (uint32_t)step;
}
static inline void op_scasw(CpuCtx* ctx) {
    int32_t step = ctx->df ? -2 : 2;
    op_sub16(ctx, R16(ctx->eax), MEM16(ctx->edi));
    ctx->edi += (uint32_t)step;
}
static inline void op_scasd(CpuCtx* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    op_sub32(ctx, ctx->eax, MEM32(ctx->edi));
    ctx->edi += (uint32_t)step;
}
static inline void op_rep_scasb(CpuCtx* ctx) {
    while (ctx->ecx) { op_scasb(ctx); ctx->ecx--; if (!ctx->zf) break; }
}
static inline void op_repne_scasb(CpuCtx* ctx) {
    while (ctx->ecx) { op_scasb(ctx); ctx->ecx--; if (ctx->zf) break; }
}
static inline void op_rep_scasd(CpuCtx* ctx) {
    while (ctx->ecx) { op_scasd(ctx); ctx->ecx--; if (!ctx->zf) break; }
}
static inline void op_repne_scasd(CpuCtx* ctx) {
    while (ctx->ecx) { op_scasd(ctx); ctx->ecx--; if (ctx->zf) break; }
}

/* ---------------- x87 FPU Helpers ---------------- */
#define FPU_ST(ctx, i) ((ctx)->fpu_st[((ctx)->fpu_top + (i)) & 7])

static inline void fpu_push(CpuCtx* ctx, double v) {
    ctx->fpu_top = (ctx->fpu_top - 1) & 7;
    ctx->fpu_st[ctx->fpu_top] = v;
}
static inline double fpu_pop(CpuCtx* ctx) {
    double v = ctx->fpu_st[ctx->fpu_top];
    ctx->fpu_top = (ctx->fpu_top + 1) & 7;
    return v;
}

static inline double fpu_read_f32(uint32_t addr) {
    float f; uint32_t u = MEM32(addr); memcpy(&f, &u, 4); return (double)f;
}
static inline void fpu_write_f32(uint32_t addr, double v) {
    float f = (float)v; uint32_t u; memcpy(&u, &f, 4); W_MEM32(addr, u);
}
static inline double fpu_read_f64(uint32_t addr) {
    double d; uint64_t u = MEM64(addr); memcpy(&d, &u, 8); return d;
}
static inline void fpu_write_f64(uint32_t addr, double v) {
    uint64_t u; memcpy(&u, &v, 8); W_MEM64(addr, u);
}

/* 80-bit IEEE-754 extended precision <-> 64-bit double */
static inline double fpu_read_f80(uint32_t addr) {
    uint64_t mant = MEM64(addr);
    uint16_t se = MEM16(addr + 8);
    int sign = (se >> 15) & 1;
    int exp = se & 0x7FFF;
    double res;
    if (exp == 0 && mant == 0) {
        res = 0.0;
    } else if (exp == 0x7FFF) {
        res = (mant == 0x8000000000000000ull) ? INFINITY : NAN;
    } else {
        res = ldexp((double)mant, (exp - 16383) - 63);
    }
    return sign ? -res : res;
}
static inline void fpu_write_f80(uint32_t addr, double v) {
    uint16_t se = 0;
    uint64_t mant = 0;
    if (signbit(v)) { se = 0x8000u; v = -v; }
    if (isnan(v)) {
        se |= 0x7FFFu; mant = 0xC000000000000000ull;
    } else if (isinf(v)) {
        se |= 0x7FFFu; mant = 0x8000000000000000ull;
    } else if (v != 0.0) {
        int e;
        double f = frexp(v, &e); /* 0.5 <= f < 1.0 */
        se |= (uint16_t)((e - 1 + 16383) & 0x7FFF);
        mant = (uint64_t)(ldexp(f, 64));
    }
    W_MEM64(addr, mant);
    W_MEM16(addr + 8, se);
}

static inline int64_t fpu_round_to_i64(const CpuCtx* ctx, double v) {
    int rc = (ctx->fpu_cw >> 10) & 3;
    switch (rc) {
        case 0: return (int64_t)nearbyint(v); /* round to nearest even */
        case 1: return (int64_t)floor(v);     /* round down (-inf) */
        case 2: return (int64_t)ceil(v);      /* round up (+inf) */
        case 3: return (int64_t)trunc(v);     /* truncate toward zero */
    }
    return (int64_t)trunc(v);
}

static inline void fpu_set_cc(CpuCtx* ctx, double a, double b) {
    ctx->fpu_sw &= (uint16_t)~0x4500u; /* clear C3(14), C2(10), C0(8) */
    if (isnan(a) || isnan(b)) {
        ctx->fpu_sw |= 0x4500u;
    } else if (a < b) {
        ctx->fpu_sw |= 0x0100u; /* C0 */
    } else if (a == b) {
        ctx->fpu_sw |= 0x4000u; /* C3 */
    }
}

static inline void fpu_fninit(CpuCtx* ctx) { ctx->fpu_top = 0; ctx->fpu_sw = 0; ctx->fpu_cw = 0x037Fu; }
static inline void fpu_fnclex(CpuCtx* ctx) { ctx->fpu_sw &= 0x7F00u; }
static inline void fpu_fldcw(CpuCtx* ctx, uint32_t ea) { ctx->fpu_cw = MEM16(ea); }
static inline void fpu_fnstcw(CpuCtx* ctx, uint32_t ea) { W_MEM16(ea, ctx->fpu_cw); }
static inline void fpu_fnstsw_ax(CpuCtx* ctx) {
    uint16_t sw = (uint16_t)((ctx->fpu_sw & ~0x3800u) | ((ctx->fpu_top & 7) << 11));
    W16(ctx->eax, sw);
}
static inline void fpu_fnstsw_m16(CpuCtx* ctx, uint32_t ea) {
    uint16_t sw = (uint16_t)((ctx->fpu_sw & ~0x3800u) | ((ctx->fpu_top & 7) << 11));
    W_MEM16(ea, sw);
}

static inline void fpu_fld_m32(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, fpu_read_f32(ea)); }
static inline void fpu_fld_m64(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, fpu_read_f64(ea)); }
static inline void fpu_fld_m80(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, fpu_read_f80(ea)); }
static inline void fpu_fld_sti(CpuCtx* ctx, int i) { double v = FPU_ST(ctx, i); fpu_push(ctx, v); }
static inline void fpu_fld1(CpuCtx* ctx)  { fpu_push(ctx, 1.0); }
static inline void fpu_fldz(CpuCtx* ctx)  { fpu_push(ctx, 0.0); }
static inline void fpu_fldpi(CpuCtx* ctx) { fpu_push(ctx, 3.14159265358979323846); }
static inline void fpu_fild_m16(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, (double)(int16_t)MEM16(ea)); }
static inline void fpu_fild_m32(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, (double)(int32_t)MEM32(ea)); }
static inline void fpu_fild_m64(CpuCtx* ctx, uint32_t ea) { fpu_push(ctx, (double)(int64_t)MEM64(ea)); }

static inline void fpu_fst_m32(CpuCtx* ctx, uint32_t ea)  { fpu_write_f32(ea, FPU_ST(ctx, 0)); }
static inline void fpu_fstp_m32(CpuCtx* ctx, uint32_t ea) { fpu_write_f32(ea, fpu_pop(ctx)); }
static inline void fpu_fst_m64(CpuCtx* ctx, uint32_t ea)  { fpu_write_f64(ea, FPU_ST(ctx, 0)); }
static inline void fpu_fstp_m64(CpuCtx* ctx, uint32_t ea) { fpu_write_f64(ea, fpu_pop(ctx)); }
static inline void fpu_fstp_m80(CpuCtx* ctx, uint32_t ea) { fpu_write_f80(ea, fpu_pop(ctx)); }
static inline void fpu_fst_sti(CpuCtx* ctx, int i)        { FPU_ST(ctx, i) = FPU_ST(ctx, 0); }
static inline void fpu_fstp_sti(CpuCtx* ctx, int i)       { FPU_ST(ctx, i) = FPU_ST(ctx, 0); fpu_pop(ctx); }
static inline void fpu_fist_m16(CpuCtx* ctx, uint32_t ea) { W_MEM16(ea, (uint16_t)(int16_t)fpu_round_to_i64(ctx, FPU_ST(ctx, 0))); }
static inline void fpu_fistp_m16(CpuCtx* ctx, uint32_t ea){ W_MEM16(ea, (uint16_t)(int16_t)fpu_round_to_i64(ctx, fpu_pop(ctx))); }
static inline void fpu_fist_m32(CpuCtx* ctx, uint32_t ea) { W_MEM32(ea, (uint32_t)(int32_t)fpu_round_to_i64(ctx, FPU_ST(ctx, 0))); }
static inline void fpu_fistp_m32(CpuCtx* ctx, uint32_t ea){ W_MEM32(ea, (uint32_t)(int32_t)fpu_round_to_i64(ctx, fpu_pop(ctx))); }
static inline void fpu_fistp_m64(CpuCtx* ctx, uint32_t ea){ W_MEM64(ea, (uint64_t)fpu_round_to_i64(ctx, fpu_pop(ctx))); }

static inline void fpu_fadd_m32(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) += fpu_read_f32(ea); }
static inline void fpu_fadd_m64(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) += fpu_read_f64(ea); }
static inline void fpu_fadd_st0_sti(CpuCtx* ctx, int i)   { FPU_ST(ctx, 0) += FPU_ST(ctx, i); }
static inline void fpu_fadd_sti_st0(CpuCtx* ctx, int i)   { FPU_ST(ctx, i) += FPU_ST(ctx, 0); }
static inline void fpu_faddp_sti(CpuCtx* ctx, int i)      { FPU_ST(ctx, i) += FPU_ST(ctx, 0); fpu_pop(ctx); }

static inline void fpu_fsub_m32(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) -= fpu_read_f32(ea); }
static inline void fpu_fsub_m64(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) -= fpu_read_f64(ea); }
static inline void fpu_fsub_st0_sti(CpuCtx* ctx, int i)   { FPU_ST(ctx, 0) -= FPU_ST(ctx, i); }
static inline void fpu_fsub_sti_st0(CpuCtx* ctx, int i)   { FPU_ST(ctx, i) -= FPU_ST(ctx, 0); }
static inline void fpu_fsubp_sti(CpuCtx* ctx, int i)      { FPU_ST(ctx, i) -= FPU_ST(ctx, 0); fpu_pop(ctx); }

static inline void fpu_fsubr_m32(CpuCtx* ctx, uint32_t ea){ FPU_ST(ctx, 0) = fpu_read_f32(ea) - FPU_ST(ctx, 0); }
static inline void fpu_fsubr_m64(CpuCtx* ctx, uint32_t ea){ FPU_ST(ctx, 0) = fpu_read_f64(ea) - FPU_ST(ctx, 0); }
static inline void fpu_fsubr_st0_sti(CpuCtx* ctx, int i)  { FPU_ST(ctx, 0) = FPU_ST(ctx, i) - FPU_ST(ctx, 0); }
static inline void fpu_fsubr_sti_st0(CpuCtx* ctx, int i)  { FPU_ST(ctx, i) = FPU_ST(ctx, 0) - FPU_ST(ctx, i); }
static inline void fpu_fsubrp_sti(CpuCtx* ctx, int i)     { FPU_ST(ctx, i) = FPU_ST(ctx, 0) - FPU_ST(ctx, i); fpu_pop(ctx); }

static inline void fpu_fmul_m32(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) *= fpu_read_f32(ea); }
static inline void fpu_fmul_m64(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) *= fpu_read_f64(ea); }
static inline void fpu_fmul_st0_sti(CpuCtx* ctx, int i)   { FPU_ST(ctx, 0) *= FPU_ST(ctx, i); }
static inline void fpu_fmul_sti_st0(CpuCtx* ctx, int i)   { FPU_ST(ctx, i) *= FPU_ST(ctx, 0); }
static inline void fpu_fmulp_sti(CpuCtx* ctx, int i)      { FPU_ST(ctx, i) *= FPU_ST(ctx, 0); fpu_pop(ctx); }

static inline void fpu_fdiv_m32(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) /= fpu_read_f32(ea); }
static inline void fpu_fdiv_m64(CpuCtx* ctx, uint32_t ea) { FPU_ST(ctx, 0) /= fpu_read_f64(ea); }
static inline void fpu_fdiv_st0_sti(CpuCtx* ctx, int i)   { FPU_ST(ctx, 0) /= FPU_ST(ctx, i); }
static inline void fpu_fdiv_sti_st0(CpuCtx* ctx, int i)   { FPU_ST(ctx, i) /= FPU_ST(ctx, 0); }
static inline void fpu_fdivp_sti(CpuCtx* ctx, int i)      { FPU_ST(ctx, i) /= FPU_ST(ctx, 0); fpu_pop(ctx); }

static inline void fpu_fdivr_m32(CpuCtx* ctx, uint32_t ea){ FPU_ST(ctx, 0) = fpu_read_f32(ea) / FPU_ST(ctx, 0); }
static inline void fpu_fdivr_m64(CpuCtx* ctx, uint32_t ea){ FPU_ST(ctx, 0) = fpu_read_f64(ea) / FPU_ST(ctx, 0); }
static inline void fpu_fdivr_st0_sti(CpuCtx* ctx, int i)  { FPU_ST(ctx, 0) = FPU_ST(ctx, i) / FPU_ST(ctx, 0); }
static inline void fpu_fdivr_sti_st0(CpuCtx* ctx, int i)  { FPU_ST(ctx, i) = FPU_ST(ctx, 0) / FPU_ST(ctx, i); }
static inline void fpu_fdivrp_sti(CpuCtx* ctx, int i)     { FPU_ST(ctx, i) = FPU_ST(ctx, 0) / FPU_ST(ctx, i); fpu_pop(ctx); }

static inline void fpu_fcom_m32(CpuCtx* ctx, uint32_t ea) { fpu_set_cc(ctx, FPU_ST(ctx, 0), fpu_read_f32(ea)); }
static inline void fpu_fcomp_m32(CpuCtx* ctx, uint32_t ea){ fpu_set_cc(ctx, FPU_ST(ctx, 0), fpu_read_f32(ea)); fpu_pop(ctx); }
static inline void fpu_fcom_m64(CpuCtx* ctx, uint32_t ea) { fpu_set_cc(ctx, FPU_ST(ctx, 0), fpu_read_f64(ea)); }
static inline void fpu_fcomp_m64(CpuCtx* ctx, uint32_t ea){ fpu_set_cc(ctx, FPU_ST(ctx, 0), fpu_read_f64(ea)); fpu_pop(ctx); }
static inline void fpu_fcom_sti(CpuCtx* ctx, int i)       { fpu_set_cc(ctx, FPU_ST(ctx, 0), FPU_ST(ctx, i)); }
static inline void fpu_fcomp_sti(CpuCtx* ctx, int i)      { fpu_set_cc(ctx, FPU_ST(ctx, 0), FPU_ST(ctx, i)); fpu_pop(ctx); }
static inline void fpu_fcompp(CpuCtx* ctx)                { fpu_set_cc(ctx, FPU_ST(ctx, 0), FPU_ST(ctx, 1)); fpu_pop(ctx); fpu_pop(ctx); }
static inline void fpu_ftst(CpuCtx* ctx)                  { fpu_set_cc(ctx, FPU_ST(ctx, 0), 0.0); }
static inline void fpu_fxam(CpuCtx* ctx) {
    double v = FPU_ST(ctx, 0);
    ctx->fpu_sw &= (uint16_t)~0x4700u;
    if (signbit(v)) ctx->fpu_sw |= 0x0200u; /* C1 = sign */
    if (isnan(v)) ctx->fpu_sw |= 0x0100u;
    else if (isinf(v)) ctx->fpu_sw |= 0x0500u;
    else if (v == 0.0) ctx->fpu_sw |= 0x4000u;
    else ctx->fpu_sw |= 0x0400u; /* normal */
}
static inline void fpu_fxch(CpuCtx* ctx, int i) {
    double t = FPU_ST(ctx, 0); FPU_ST(ctx, 0) = FPU_ST(ctx, i); FPU_ST(ctx, i) = t;
}
static inline void fpu_fchs(CpuCtx* ctx)  { FPU_ST(ctx, 0) = -FPU_ST(ctx, 0); }
static inline void fpu_fabs(CpuCtx* ctx)  { FPU_ST(ctx, 0) = fabs(FPU_ST(ctx, 0)); }
static inline void fpu_fsqrt(CpuCtx* ctx) { FPU_ST(ctx, 0) = sqrt(FPU_ST(ctx, 0)); }
static inline void fpu_fptan(CpuCtx* ctx) {
    FPU_ST(ctx, 0) = tan(FPU_ST(ctx, 0));
    fpu_push(ctx, 1.0);
    ctx->fpu_sw &= (uint16_t)~0x0400u; /* C2 = 0 */
}
static inline void fpu_fpatan(CpuCtx* ctx) {
    double x = fpu_pop(ctx);
    FPU_ST(ctx, 0) = atan2(FPU_ST(ctx, 0), x);
}
static inline void fpu_fprem(CpuCtx* ctx) {
    double a = FPU_ST(ctx, 0);
    double b = FPU_ST(ctx, 1);
    FPU_ST(ctx, 0) = fmod(a, b);
    ctx->fpu_sw &= (uint16_t)~0x0400u; /* C2 = 0 (complete) */
}
static inline void fpu_fsin(CpuCtx* ctx)    { FPU_ST(ctx, 0) = sin(FPU_ST(ctx, 0)); }
static inline void fpu_fcos(CpuCtx* ctx)    { FPU_ST(ctx, 0) = cos(FPU_ST(ctx, 0)); }
static inline void fpu_frndint(CpuCtx* ctx) { FPU_ST(ctx, 0) = (double)fpu_round_to_i64(ctx, FPU_ST(ctx, 0)); }
static inline void fpu_ffree(CpuCtx* ctx, int i) { (void)ctx; (void)i; }
