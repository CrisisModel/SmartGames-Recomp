#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <setjmp.h>

#define GUEST16_MEM_SIZE  (128u * 1024u * 1024u) /* 128 MB flat address space */
#define LDT_MAX_SLOTS     8192u                  /* 13-bit selector index (sel >> 3) */

extern uint8_t* g_mem;
extern uint32_t g_seg_base[LDT_MAX_SLOTS];
extern uint32_t g_seg_limit[LDT_MAX_SLOTS];

typedef struct Cpu16Ctx {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint16_t ip;
    uint16_t cs, ds, ss, es, fs, gs;
    uint8_t  cf, pf, af, zf, sf, of, df;
} Cpu16Ctx;

extern Cpu16Ctx g_ctx16;

typedef void (*Recomp16Func)(Cpu16Ctx* ctx);

typedef struct Recomp16FuncEntry {
    uint32_t     key; /* ((uint32_t)cs_sel << 16) | ip */
    Recomp16Func fn;
} Recomp16FuncEntry;

typedef struct Win16ThunkEntry {
    uint32_t    id;
    const char* module;
    uint16_t    ordinal;
    const char* name;
} Win16ThunkEntry;

typedef struct NESegmentInfo {
    uint16_t seg_num;
    uint16_t selector;
    uint16_t is_data;
    uint32_t file_len;
    uint32_t min_alloc;
    uint32_t blob_offset;
} NESegmentInfo;

typedef struct EmbeddedRes16 {
    uint16_t    type_id; /* low 15 bits: 5 = RT_DIALOG, 0x7F01 = BIN */
    uint16_t    res_id;
    const char* name;
    uint32_t    offset;
    uint32_t    length;
} EmbeddedRes16;

/* Generated tables in src/generated/sg1/recomp16_tables.c */
extern const Recomp16FuncEntry g_recomp16_funcs[];
extern const uint32_t          g_recomp16_func_count;
extern const Win16ThunkEntry   g_win16_thunks[];
extern const uint32_t          g_win16_thunk_count;
extern const uint8_t           g_ne_blob[];
extern const NESegmentInfo     g_ne_segments[];
extern const uint32_t          g_ne_segment_count;
extern const uint16_t          g_ne_entry_cs;
extern const uint16_t          g_ne_entry_ip;
extern const uint16_t          g_ne_auto_ds;
extern const uint8_t           g_sg1_res_blob[];
extern const EmbeddedRes16     g_sg1_res[];
extern const uint32_t          g_sg1_res_count;
extern const char*             g_sg16_game_id;
extern const char*             g_sg16_ini_name;
extern const char*             g_sg16_user_dir_name;
extern const char*             g_sg16_default_data_rel;

/* Register sub-accessors */
#define R16(r)      ((uint16_t)((r) & 0xFFFFu))
#define W16(r, v)   ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))
#define RL8(r)      ((uint8_t)((r) & 0xFFu))
#define RH8(r)      ((uint8_t)(((r) >> 8) & 0xFFu))
#define WL8(r, v)   ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
#define WH8(r, v)   ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))

/* Segmented -> linear address translation (RPL/TI low 3 bits stripped; off is 32-bit for 386 67-prefix addressing) */
static inline uint32_t SEG_ADDR(uint16_t sel, uint32_t off) {
    uint32_t idx = (uint32_t)(sel >> 3);
    return g_seg_base[idx] + off;
}

/* Flat linear memory accessors (clamped safely within GUEST16_MEM_SIZE) */
static inline uint8_t MEM8(uint32_t addr) {
    return (addr < GUEST16_MEM_SIZE) ? g_mem[addr] : 0;
}
static inline uint16_t MEM16(uint32_t addr) {
    if (addr + 1u >= GUEST16_MEM_SIZE) return 0;
    uint16_t v;
    __builtin_memcpy(&v, g_mem + addr, 2);
    return v;
}
static inline uint32_t MEM32(uint32_t addr) {
    if (addr + 3u >= GUEST16_MEM_SIZE) return 0;
    uint32_t v;
    __builtin_memcpy(&v, g_mem + addr, 4);
    return v;
}
static inline void W_MEM8(uint32_t addr, uint32_t v) {
    if (addr < GUEST16_MEM_SIZE) g_mem[addr] = (uint8_t)v;
}
static inline void W_MEM16(uint32_t addr, uint32_t v) {
    if (addr + 1u < GUEST16_MEM_SIZE) {
        uint16_t t = (uint16_t)v;
        __builtin_memcpy(g_mem + addr, &t, 2);
    }
}
static inline void W_MEM32(uint32_t addr, uint32_t v) {
    if (addr + 3u < GUEST16_MEM_SIZE) {
        __builtin_memcpy(g_mem + addr, &v, 4);
    }
}

/* 16-bit Stack helpers (SS:SP) */
static inline void PUSH16_16(Cpu16Ctx* ctx, uint16_t v) {
    uint16_t sp = (uint16_t)(R16(ctx->esp) - 2u);
    W16(ctx->esp, sp);
    W_MEM16(SEG_ADDR(ctx->ss, sp), v);
}
static inline uint16_t POP16_16(Cpu16Ctx* ctx) {
    uint16_t sp = R16(ctx->esp);
    uint16_t v = MEM16(SEG_ADDR(ctx->ss, sp));
    W16(ctx->esp, (uint16_t)(sp + 2u));
    return v;
}
static inline void PUSH32_16(Cpu16Ctx* ctx, uint32_t v) {
    uint16_t sp = (uint16_t)(R16(ctx->esp) - 4u);
    W16(ctx->esp, sp);
    W_MEM32(SEG_ADDR(ctx->ss, sp), v);
}
static inline uint32_t POP32_16(Cpu16Ctx* ctx) {
    uint16_t sp = R16(ctx->esp);
    uint32_t v = MEM32(SEG_ADDR(ctx->ss, sp));
    W16(ctx->esp, (uint16_t)(sp + 4u));
    return v;
}

static inline uint16_t get_eflags16(const Cpu16Ctx* ctx) {
    return (uint16_t)(
        (ctx->cf ? 0x0001u : 0u) | 0x0002u |
        (ctx->pf ? 0x0004u : 0u) |
        (ctx->af ? 0x0010u : 0u) |
        (ctx->zf ? 0x0040u : 0u) |
        (ctx->sf ? 0x0080u : 0u) |
        (ctx->df ? 0x0400u : 0u) |
        (ctx->of ? 0x0800u : 0u)
    );
}

static inline void set_eflags16(Cpu16Ctx* ctx, uint16_t f) {
    ctx->cf = (f & 0x0001u) ? 1 : 0;
    ctx->pf = (f & 0x0004u) ? 1 : 0;
    ctx->af = (f & 0x0010u) ? 1 : 0;
    ctx->zf = (f & 0x0040u) ? 1 : 0;
    ctx->sf = (f & 0x0080u) ? 1 : 0;
    ctx->df = (f & 0x0400u) ? 1 : 0;
    ctx->of = (f & 0x0800u) ? 1 : 0;
}

/* ---------------- ALU & Flag Helpers (55 op16_* ops) ---------------- */

static inline uint8_t op16_add8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint16_t r = (uint16_t)a + (uint16_t)b;
    uint8_t r8 = (uint8_t)r;
    ctx->cf = (r > 0xFFu);
    ctx->af = (((a ^ b ^ r8) & 0x10u) != 0);
    ctx->zf = (r8 == 0);
    ctx->sf = (r8 >> 7) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r8)) >> 7) & 1u);
    return r8;
}
static inline uint16_t op16_add16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint32_t r = (uint32_t)a + (uint32_t)b;
    uint16_t r16 = (uint16_t)r;
    ctx->cf = (r > 0xFFFFu);
    ctx->zf = (r16 == 0);
    ctx->sf = (r16 >> 15) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r16)) >> 15) & 1u);
    return r16;
}
static inline uint32_t op16_add32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a + (uint64_t)b;
    uint32_t r32 = (uint32_t)r;
    ctx->cf = (r > 0xFFFFFFFFull);
    ctx->zf = (r32 == 0);
    ctx->sf = (r32 >> 31) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r32)) >> 31) & 1u);
    return r32;
}

static inline uint8_t op16_adc8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint16_t c = ctx->cf ? 1u : 0u;
    uint16_t r = (uint16_t)a + (uint16_t)b + c;
    uint8_t r8 = (uint8_t)r;
    ctx->cf = (r > 0xFFu);
    ctx->af = (((a ^ b ^ r8) & 0x10u) != 0);
    ctx->zf = (r8 == 0);
    ctx->sf = (r8 >> 7) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r8)) >> 7) & 1u);
    return r8;
}
static inline uint16_t op16_adc16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf ? 1u : 0u;
    uint32_t r = (uint32_t)a + (uint32_t)b + c;
    uint16_t r16 = (uint16_t)r;
    ctx->cf = (r > 0xFFFFu);
    ctx->zf = (r16 == 0);
    ctx->sf = (r16 >> 15) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r16)) >> 15) & 1u);
    return r16;
}
static inline uint32_t op16_adc32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint64_t c = ctx->cf ? 1ull : 0ull;
    uint64_t r = (uint64_t)a + (uint64_t)b + c;
    uint32_t r32 = (uint32_t)r;
    ctx->cf = (r > 0xFFFFFFFFull);
    ctx->zf = (r32 == 0);
    ctx->sf = (r32 >> 31) & 1u;
    ctx->of = (((~(a ^ b) & (a ^ r32)) >> 31) & 1u);
    return r32;
}

static inline uint8_t op16_sub8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint8_t r8 = (uint8_t)(a - b);
    ctx->cf = (a < b);
    ctx->af = (((a ^ b ^ r8) & 0x10u) != 0);
    ctx->zf = (r8 == 0);
    ctx->sf = (r8 >> 7) & 1u;
    ctx->of = ((((a ^ b) & (a ^ r8)) >> 7) & 1u);
    return r8;
}
static inline uint16_t op16_sub16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint16_t r16 = (uint16_t)(a - b);
    ctx->cf = (a < b);
    ctx->zf = (r16 == 0);
    ctx->sf = (r16 >> 15) & 1u;
    ctx->of = ((((a ^ b) & (a ^ r16)) >> 15) & 1u);
    return r16;
}
static inline uint32_t op16_sub32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint32_t r32 = a - b;
    ctx->cf = (a < b);
    ctx->zf = (r32 == 0);
    ctx->sf = (r32 >> 31) & 1u;
    ctx->of = ((((a ^ b) & (a ^ r32)) >> 31) & 1u);
    return r32;
}

static inline uint16_t op16_sbb16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint32_t c = ctx->cf ? 1u : 0u;
    uint32_t sub = (uint32_t)b + c;
    uint16_t r16 = (uint16_t)((uint32_t)a - sub);
    ctx->cf = ((uint32_t)a < sub);
    ctx->zf = (r16 == 0);
    ctx->sf = (r16 >> 15) & 1u;
    ctx->of = ((((a ^ b) & (a ^ r16)) >> 15) & 1u);
    return r16;
}

static inline uint8_t op16_inc8(Cpu16Ctx* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a + 1u);
    ctx->zf = (r == 0);
    ctx->sf = (r >> 7) & 1u;
    ctx->of = (a == 0x7Fu);
    return r;
}
static inline uint16_t op16_inc16(Cpu16Ctx* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a + 1u);
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1u;
    ctx->of = (a == 0x7FFFu);
    return r;
}
static inline uint32_t op16_inc32(Cpu16Ctx* ctx, uint32_t a) {
    uint32_t r = a + 1u;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1u;
    ctx->of = (a == 0x7FFFFFFFu);
    return r;
}

static inline uint8_t op16_dec8(Cpu16Ctx* ctx, uint8_t a) {
    uint8_t r = (uint8_t)(a - 1u);
    ctx->zf = (r == 0);
    ctx->sf = (r >> 7) & 1u;
    ctx->of = (a == 0x80u);
    return r;
}
static inline uint16_t op16_dec16(Cpu16Ctx* ctx, uint16_t a) {
    uint16_t r = (uint16_t)(a - 1u);
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1u;
    ctx->of = (a == 0x8000u);
    return r;
}
static inline uint32_t op16_dec32(Cpu16Ctx* ctx, uint32_t a) {
    uint32_t r = a - 1u;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1u;
    ctx->of = (a == 0x80000000u);
    return r;
}

static inline uint16_t op16_neg16(Cpu16Ctx* ctx, uint16_t a) {
    return op16_sub16(ctx, 0u, a);
}

static inline uint8_t op16_and8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = (uint8_t)(a & b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 7) & 1u;
    return r;
}
static inline uint16_t op16_and16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = (uint16_t)(a & b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 15) & 1u;
    return r;
}
static inline uint32_t op16_and32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a & b;
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 31) & 1u;
    return r;
}

static inline uint8_t op16_or8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = (uint8_t)(a | b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 7) & 1u;
    return r;
}
static inline uint16_t op16_or16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = (uint16_t)(a | b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 15) & 1u;
    return r;
}
static inline uint32_t op16_or32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a | b;
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 31) & 1u;
    return r;
}

static inline uint8_t op16_xor8(Cpu16Ctx* ctx, uint8_t a, uint8_t b) {
    uint8_t r = (uint8_t)(a ^ b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 7) & 1u;
    return r;
}
static inline uint16_t op16_xor16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    uint16_t r = (uint16_t)(a ^ b);
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 15) & 1u;
    return r;
}
static inline uint32_t op16_xor32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    uint32_t r = a ^ b;
    ctx->cf = 0; ctx->of = 0; ctx->zf = (r == 0); ctx->sf = (r >> 31) & 1u;
    return r;
}

static inline uint8_t op16_shl8(Cpu16Ctx* ctx, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    ctx->cf = (cnt <= 8u) ? ((v >> (8u - cnt)) & 1u) : 0u;
    uint8_t r = (cnt < 8u) ? (uint8_t)(v << cnt) : 0u;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 7) & 1u;
    ctx->of = ((r >> 7) & 1u) ^ ctx->cf;
    return r;
}
static inline uint16_t op16_shl16(Cpu16Ctx* ctx, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    ctx->cf = (cnt <= 16u) ? ((v >> (16u - cnt)) & 1u) : 0u;
    uint16_t r = (cnt < 16u) ? (uint16_t)(v << cnt) : 0u;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1u;
    ctx->of = ((r >> 15) & 1u) ^ ctx->cf;
    return r;
}
static inline uint32_t op16_shl32(Cpu16Ctx* ctx, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    ctx->cf = (v >> (32u - cnt)) & 1u;
    uint32_t r = v << cnt;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1u;
    ctx->of = ((r >> 31) & 1u) ^ ctx->cf;
    return r;
}

static inline uint16_t op16_shr16(Cpu16Ctx* ctx, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    ctx->cf = (cnt <= 16u) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint16_t r = (cnt < 16u) ? (uint16_t)(v >> cnt) : 0u;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1u;
    ctx->of = (v >> 15) & 1u;
    return r;
}
static inline uint32_t op16_shr32(Cpu16Ctx* ctx, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    ctx->cf = (v >> (cnt - 1u)) & 1u;
    uint32_t r = v >> cnt;
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1u;
    ctx->of = (v >> 31) & 1u;
    return r;
}

static inline uint16_t op16_sar16(Cpu16Ctx* ctx, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    int16_t sv = (int16_t)v;
    ctx->cf = (cnt <= 16u) ? ((uint16_t)(sv >> (cnt - 1u)) & 1u) : ((v >> 15) & 1u);
    uint16_t r = (cnt < 16u) ? (uint16_t)(sv >> cnt) : ((v & 0x8000u) ? 0xFFFFu : 0u);
    ctx->zf = (r == 0);
    ctx->sf = (r >> 15) & 1u;
    ctx->of = 0;
    return r;
}

static inline uint16_t op16_rcl16(Cpu16Ctx* ctx, uint16_t v, uint8_t cnt) {
    cnt = (uint8_t)((cnt & 31u) % 17u);
    uint32_t w = (uint32_t)v | ((uint32_t)(ctx->cf & 1u) << 16);
    for (uint8_t i = 0; i < cnt; i++) {
        uint32_t msb = (w >> 16) & 1u;
        w = ((w << 1) & 0x1FFFFu) | msb;
    }
    uint16_t r = (uint16_t)(w & 0xFFFFu);
    ctx->cf = (uint8_t)((w >> 16) & 1u);
    ctx->of = ((r >> 15) & 1u) ^ ctx->cf;
    return r;
}

static inline uint32_t op16_shld32(Cpu16Ctx* ctx, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return dst;
    ctx->cf = (dst >> (32u - cnt)) & 1u;
    uint32_t r = (dst << cnt) | (src >> (32u - cnt));
    ctx->zf = (r == 0);
    ctx->sf = (r >> 31) & 1u;
    ctx->of = ((r >> 31) & 1u) ^ ((dst >> 31) & 1u);
    return r;
}

static inline uint16_t op16_btr_reg16(Cpu16Ctx* ctx, uint16_t v, uint16_t bit) {
    uint16_t mask = (uint16_t)(1u << (bit & 15u));
    ctx->cf = (v & mask) ? 1u : 0u;
    return (uint16_t)(v & ~mask);
}

static inline void op16_mul16(Cpu16Ctx* ctx, uint16_t v) {
    uint32_t res = (uint32_t)R16(ctx->eax) * (uint32_t)v;
    W16(ctx->eax, (uint16_t)res);
    W16(ctx->edx, (uint16_t)(res >> 16));
    ctx->cf = ctx->of = (R16(ctx->edx) != 0);
}
static inline void op16_imul116(Cpu16Ctx* ctx, uint16_t v) {
    int32_t res = (int32_t)(int16_t)R16(ctx->eax) * (int32_t)(int16_t)v;
    W16(ctx->eax, (uint16_t)res);
    W16(ctx->edx, (uint16_t)((uint32_t)res >> 16));
    ctx->cf = ctx->of = (res != (int32_t)(int16_t)res);
}
static inline uint16_t op16_imul2_16(Cpu16Ctx* ctx, uint16_t a, uint16_t b) {
    int32_t res = (int32_t)(int16_t)a * (int32_t)(int16_t)b;
    uint16_t r = (uint16_t)res;
    ctx->cf = ctx->of = (res != (int32_t)(int16_t)r);
    return r;
}
static inline uint32_t op16_imul2_32(Cpu16Ctx* ctx, uint32_t a, uint32_t b) {
    int64_t res = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
    uint32_t r = (uint32_t)res;
    ctx->cf = ctx->of = (res != (int64_t)(int32_t)r);
    return r;
}

static inline void op16_div16(Cpu16Ctx* ctx, uint16_t v) {
    if (v == 0) return;
    uint32_t num = ((uint32_t)R16(ctx->edx) << 16) | (uint32_t)R16(ctx->eax);
    W16(ctx->eax, (uint16_t)(num / v));
    W16(ctx->edx, (uint16_t)(num % v));
}
static inline void op16_idiv16(Cpu16Ctx* ctx, uint16_t v) {
    int32_t d = (int16_t)v;
    if (d == 0) return;
    int32_t num = (int32_t)(((uint32_t)R16(ctx->edx) << 16) | (uint32_t)R16(ctx->eax));
    W16(ctx->eax, (uint16_t)(num / d));
    W16(ctx->edx, (uint16_t)(num % d));
}
static inline void op16_div32(Cpu16Ctx* ctx, uint32_t v) {
    if (v == 0) return;
    uint64_t num = ((uint64_t)ctx->edx << 32) | (uint64_t)ctx->eax;
    ctx->eax = (uint32_t)(num / v);
    ctx->edx = (uint32_t)(num % v);
}
static inline void op16_idiv32(Cpu16Ctx* ctx, uint32_t v) {
    int64_t d = (int32_t)v;
    if (d == 0) return;
    int64_t num = (int64_t)(((uint64_t)ctx->edx << 32) | (uint64_t)ctx->eax);
    ctx->eax = (uint32_t)(int32_t)(num / d);
    ctx->edx = (uint32_t)(int32_t)(num % d);
}

static inline void op16_aam(Cpu16Ctx* ctx, uint8_t base) {
    if (base == 0) return;
    uint8_t al = RL8(ctx->eax);
    uint8_t ah = (uint8_t)(al / base);
    uint8_t rem = (uint8_t)(al % base);
    WH8(ctx->eax, ah);
    WL8(ctx->eax, rem);
    ctx->zf = (rem == 0);
    ctx->sf = (rem >> 7) & 1u;
}

static inline void op16_daa(Cpu16Ctx* ctx) {
    uint8_t old_al = RL8(ctx->eax);
    uint8_t old_cf = ctx->cf;
    uint8_t al = old_al;
    ctx->cf = 0;
    if (((al & 0x0Fu) > 9u) || ctx->af) {
        uint16_t t = (uint16_t)al + 6u;
        al = (uint8_t)t;
        ctx->cf = old_cf || (t > 0xFFu);
        ctx->af = 1;
    } else {
        ctx->af = 0;
    }
    if ((old_al > 0x99u) || old_cf) {
        al = (uint8_t)(al + 0x60u);
        ctx->cf = 1;
    }
    WL8(ctx->eax, al);
    ctx->zf = (al == 0);
    ctx->sf = (al >> 7) & 1u;
}

/* ---------------- 16-bit String Operations ---------------- */

static inline void op16_lodsb(Cpu16Ctx* ctx, uint16_t sreg) {
    int16_t step = ctx->df ? -1 : 1;
    WL8(ctx->eax, MEM8(SEG_ADDR(sreg, R16(ctx->esi))));
    W16(ctx->esi, (uint16_t)(R16(ctx->esi) + step));
}
static inline void op16_lodsw(Cpu16Ctx* ctx, uint16_t sreg) {
    int16_t step = ctx->df ? -2 : 2;
    W16(ctx->eax, MEM16(SEG_ADDR(sreg, R16(ctx->esi))));
    W16(ctx->esi, (uint16_t)(R16(ctx->esi) + step));
}
static inline void op16_stosb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    int16_t step = ctx->df ? -1 : 1;
    W_MEM8(SEG_ADDR(ctx->es, R16(ctx->edi)), RL8(ctx->eax));
    W16(ctx->edi, (uint16_t)(R16(ctx->edi) + step));
}
static inline void op16_movsb(Cpu16Ctx* ctx, uint16_t sreg) {
    int16_t step = ctx->df ? -1 : 1;
    W_MEM8(SEG_ADDR(ctx->es, R16(ctx->edi)), MEM8(SEG_ADDR(sreg, R16(ctx->esi))));
    W16(ctx->esi, (uint16_t)(R16(ctx->esi) + step));
    W16(ctx->edi, (uint16_t)(R16(ctx->edi) + step));
}
static inline void op16_movsw(Cpu16Ctx* ctx, uint16_t sreg) {
    int16_t step = ctx->df ? -2 : 2;
    W_MEM16(SEG_ADDR(ctx->es, R16(ctx->edi)), MEM16(SEG_ADDR(sreg, R16(ctx->esi))));
    W16(ctx->esi, (uint16_t)(R16(ctx->esi) + step));
    W16(ctx->edi, (uint16_t)(R16(ctx->edi) + step));
}
static inline void op16_scasb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    int16_t step = ctx->df ? -1 : 1;
    op16_sub8(ctx, RL8(ctx->eax), MEM8(SEG_ADDR(ctx->es, R16(ctx->edi))));
    W16(ctx->edi, (uint16_t)(R16(ctx->edi) + step));
}
static inline void op16_rep_movsb(Cpu16Ctx* ctx, uint16_t sreg) {
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -1 : 1;
    uint16_t si = R16(ctx->esi), di = R16(ctx->edi);
    while (cnt--) {
        W_MEM8(SEG_ADDR(ctx->es, di), MEM8(SEG_ADDR(sreg, si)));
        si = (uint16_t)(si + step);
        di = (uint16_t)(di + step);
    }
    W16(ctx->ecx, 0); W16(ctx->esi, si); W16(ctx->edi, di);
}
static inline void op16_rep_movsw(Cpu16Ctx* ctx, uint16_t sreg) {
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -2 : 2;
    uint16_t si = R16(ctx->esi), di = R16(ctx->edi);
    while (cnt--) {
        W_MEM16(SEG_ADDR(ctx->es, di), MEM16(SEG_ADDR(sreg, si)));
        si = (uint16_t)(si + step);
        di = (uint16_t)(di + step);
    }
    W16(ctx->ecx, 0); W16(ctx->esi, si); W16(ctx->edi, di);
}
static inline void op16_rep_stosb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -1 : 1;
    uint16_t di = R16(ctx->edi);
    uint8_t al = RL8(ctx->eax);
    while (cnt--) {
        W_MEM8(SEG_ADDR(ctx->es, di), al);
        di = (uint16_t)(di + step);
    }
    W16(ctx->ecx, 0); W16(ctx->edi, di);
}
static inline void op16_rep_stosw(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -2 : 2;
    uint16_t di = R16(ctx->edi);
    uint16_t ax = R16(ctx->eax);
    while (cnt--) {
        W_MEM16(SEG_ADDR(ctx->es, di), ax);
        di = (uint16_t)(di + step);
    }
    W16(ctx->ecx, 0); W16(ctx->edi, di);
}
static inline void op16_rep_cmpsb(Cpu16Ctx* ctx, uint16_t sreg) {
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -1 : 1;
    uint16_t si = R16(ctx->esi), di = R16(ctx->edi);
    while (cnt) {
        uint8_t a = MEM8(SEG_ADDR(sreg, si));
        uint8_t b = MEM8(SEG_ADDR(ctx->es, di));
        op16_sub8(ctx, a, b);
        si = (uint16_t)(si + step);
        di = (uint16_t)(di + step);
        cnt--;
        if (!ctx->zf) break;
    }
    W16(ctx->ecx, cnt); W16(ctx->esi, si); W16(ctx->edi, di);
}
static inline void op16_repne_scasb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint16_t cnt = R16(ctx->ecx);
    int16_t step = ctx->df ? -1 : 1;
    uint16_t di = R16(ctx->edi);
    uint8_t al = RL8(ctx->eax);
    while (cnt) {
        uint8_t b = MEM8(SEG_ADDR(ctx->es, di));
        op16_sub8(ctx, al, b);
        di = (uint16_t)(di + step);
        cnt--;
        if (ctx->zf) break;
    }
    W16(ctx->ecx, cnt); W16(ctx->edi, di);
}

/* ---------------- 32-bit Address-Size (0x67 prefix) String Operations ---------------- */
static inline void op16_a32_lodsb(Cpu16Ctx* ctx, uint16_t sreg) {
    int32_t step = ctx->df ? -1 : 1;
    WL8(ctx->eax, MEM8(SEG_ADDR(sreg, ctx->esi)));
    ctx->esi += (uint32_t)step;
}
static inline void op16_a32_stosb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    int32_t step = ctx->df ? -1 : 1;
    W_MEM8(SEG_ADDR(ctx->es, ctx->edi), RL8(ctx->eax));
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_stosw(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    int32_t step = ctx->df ? -2 : 2;
    W_MEM16(SEG_ADDR(ctx->es, ctx->edi), R16(ctx->eax));
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_stosd(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    int32_t step = ctx->df ? -4 : 4;
    W_MEM32(SEG_ADDR(ctx->es, ctx->edi), ctx->eax);
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_movsb(Cpu16Ctx* ctx, uint16_t sreg) {
    int32_t step = ctx->df ? -1 : 1;
    W_MEM8(SEG_ADDR(ctx->es, ctx->edi), MEM8(SEG_ADDR(sreg, ctx->esi)));
    ctx->esi += (uint32_t)step;
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_movsw(Cpu16Ctx* ctx, uint16_t sreg) {
    int32_t step = ctx->df ? -2 : 2;
    W_MEM16(SEG_ADDR(ctx->es, ctx->edi), MEM16(SEG_ADDR(sreg, ctx->esi)));
    ctx->esi += (uint32_t)step;
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_movsd(Cpu16Ctx* ctx, uint16_t sreg) {
    int32_t step = ctx->df ? -4 : 4;
    W_MEM32(SEG_ADDR(ctx->es, ctx->edi), MEM32(SEG_ADDR(sreg, ctx->esi)));
    ctx->esi += (uint32_t)step;
    ctx->edi += (uint32_t)step;
}
static inline void op16_a32_rep_movsb(Cpu16Ctx* ctx, uint16_t sreg) {
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -1 : 1;
    uint32_t si = ctx->esi, di = ctx->edi;
    while (cnt--) {
        W_MEM8(SEG_ADDR(ctx->es, di), MEM8(SEG_ADDR(sreg, si)));
        si += (uint32_t)step; di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->esi = si; ctx->edi = di;
}
static inline void op16_a32_rep_movsw(Cpu16Ctx* ctx, uint16_t sreg) {
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -2 : 2;
    uint32_t si = ctx->esi, di = ctx->edi;
    while (cnt--) {
        W_MEM16(SEG_ADDR(ctx->es, di), MEM16(SEG_ADDR(sreg, si)));
        si += (uint32_t)step; di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->esi = si; ctx->edi = di;
}
static inline void op16_a32_rep_movsd(Cpu16Ctx* ctx, uint16_t sreg) {
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -4 : 4;
    uint32_t si = ctx->esi, di = ctx->edi;
    while (cnt--) {
        W_MEM32(SEG_ADDR(ctx->es, di), MEM32(SEG_ADDR(sreg, si)));
        si += (uint32_t)step; di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->esi = si; ctx->edi = di;
}
static inline void op16_a32_rep_stosb(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -1 : 1;
    uint32_t di = ctx->edi;
    uint8_t al = RL8(ctx->eax);
    while (cnt--) {
        W_MEM8(SEG_ADDR(ctx->es, di), al);
        di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->edi = di;
}
static inline void op16_a32_rep_stosw(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -2 : 2;
    uint32_t di = ctx->edi;
    uint16_t ax = R16(ctx->eax);
    while (cnt--) {
        W_MEM16(SEG_ADDR(ctx->es, di), ax);
        di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->edi = di;
}
static inline void op16_a32_rep_stosd(Cpu16Ctx* ctx, uint16_t sreg) {
    (void)sreg;
    uint32_t cnt = ctx->ecx;
    int32_t step = ctx->df ? -4 : 4;
    uint32_t di = ctx->edi;
    uint32_t eax = ctx->eax;
    while (cnt--) {
        W_MEM32(SEG_ADDR(ctx->es, di), eax);
        di += (uint32_t)step;
    }
    ctx->ecx = 0; ctx->edi = di;
}

/* ---------------- Runtime 16-bit CPU / LDT / Dispatch API ---------------- */

void     cpu16_init(void);
uint16_t ldt_alloc_mem(uint32_t size, bool zero_init);
uint16_t ldt_realloc_mem(uint16_t sel, uint32_t new_size, bool zero_init);
void     ldt_free_mem(uint16_t sel);
uint32_t ldt_size(uint16_t sel);
uint32_t ldt_seg_base(uint16_t sel);

/* Indirect far call & thunk dispatch */
void     recomp16_call(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip);
void     win16_thunk(Cpu16Ctx* ctx, uint32_t thunk_id);
void     win16_int(Cpu16Ctx* ctx, uint8_t int_num);
bool     win16_dispatch_synthetic_far(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip);

/* Native setjmp/longjmp bridge (Borland 16-bit Pascal Catch/Throw) */
jmp_buf* host16_setjmp_prepare(Cpu16Ctx* ctx, uint16_t jseg, uint16_t joff, uint16_t ret_cs, uint16_t ret_ip);
void     host16_longjmp_restore(Cpu16Ctx* ctx, uint16_t jseg, uint16_t joff, int val);
void     host16_longjmp_exec(Cpu16Ctx* ctx);

/* Host -> Guest Pascal callbacks */
uint32_t call_guest16_wndproc(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip,
                              uint16_t hwnd, uint16_t msg, uint16_t wParam, uint32_t lParam);
uint16_t call_guest16_enumproc(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip,
                               uint16_t hwnd, uint32_t lParam);
