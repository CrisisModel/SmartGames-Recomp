#include "cpu16.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t* g_mem = NULL;
uint32_t g_seg_base[LDT_MAX_SLOTS];
uint32_t g_seg_limit[LDT_MAX_SLOTS];
static uint16_t g_seg_span[LDT_MAX_SLOTS]; /* number of consecutive LDT selectors allocated at head */
static uint8_t  g_seg_used[LDT_MAX_SLOTS];

Cpu16Ctx g_ctx16;

/* Simple flat-memory allocator with free-list reuse inside g_mem[0x00400000..GUEST16_MEM_SIZE] */
#define HEAP16_BASE  0x00400000u
#define MAX_FREE_BLKS 2048

typedef struct FreeBlk {
    uint32_t base;
    uint32_t size;
} FreeBlk;

static uint32_t g_heap_top = HEAP16_BASE;
static FreeBlk  g_free_blks[MAX_FREE_BLKS];
static int      g_free_count = 0;

static uint32_t raw_alloc(uint32_t size, bool zero_init) {
    if (size == 0) size = 16;
    /* Align to 64 KB chunks so every selector starts cleanly and huge-pointer contiguous runs fit neatly */
    uint32_t alloc_sz = (size + 0xFFFFu) & ~0xFFFFu;

    /* First-fit from free list */
    int best = -1;
    for (int i = 0; i < g_free_count; i++) {
        if (g_free_blks[i].size >= alloc_sz) {
            if (best < 0 || g_free_blks[i].size < g_free_blks[best].size) {
                best = i;
            }
        }
    }
    uint32_t addr = 0;
    if (best >= 0) {
        addr = g_free_blks[best].base;
        if (g_free_blks[best].size > alloc_sz) {
            g_free_blks[best].base += alloc_sz;
            g_free_blks[best].size -= alloc_sz;
        } else {
            g_free_blks[best] = g_free_blks[--g_free_count];
        }
    } else {
        if (g_heap_top + alloc_sz > GUEST16_MEM_SIZE) {
            fprintf(stderr, "[CPU16] Out of guest memory requesting %u bytes (top=0x%X)\n", alloc_sz, g_heap_top);
            return 0;
        }
        addr = g_heap_top;
        g_heap_top += alloc_sz;
    }
    if (zero_init) {
        memset(g_mem + addr, 0, alloc_sz);
    }
    return addr;
}

static void raw_free(uint32_t base, uint32_t alloc_sz) {
    if (!base || !alloc_sz) return;
    /* Try to coalesce with an adjacent free block */
    for (int i = 0; i < g_free_count; i++) {
        if (g_free_blks[i].base + g_free_blks[i].size == base) {
            g_free_blks[i].size += alloc_sz;
            return;
        }
        if (base + alloc_sz == g_free_blks[i].base) {
            g_free_blks[i].base = base;
            g_free_blks[i].size += alloc_sz;
            return;
        }
    }
    if (g_free_count < MAX_FREE_BLKS) {
        g_free_blks[g_free_count].base = base;
        g_free_blks[g_free_count].size = alloc_sz;
        g_free_count++;
    }
}

uint16_t ldt_alloc_mem(uint32_t size, bool zero_init) {
    uint32_t n_sel = (size == 0) ? 1u : ((size + 65535u) / 65536u);
    if (n_sel == 0 || n_sel > 2048u) return 0;

    /* Find n_sel consecutive free LDT slots starting at slot 64 (0x0200) */
    uint32_t start = 0;
    uint32_t run = 0;
    for (uint32_t i = 64; i < LDT_MAX_SLOTS - 64; i++) {
        if (!g_seg_used[i]) {
            if (run == 0) start = i;
            run++;
            if (run == n_sel) break;
        } else {
            run = 0;
        }
    }
    if (run < n_sel) {
        fprintf(stderr, "[CPU16] Out of LDT selectors requesting %u selectors (%u bytes)\n", n_sel, size);
        return 0;
    }

    uint32_t base = raw_alloc(n_sel * 65536u, zero_init);
    if (!base) return 0;

    for (uint32_t k = 0; k < n_sel; k++) {
        g_seg_used[start + k]  = 1;
        g_seg_base[start + k]  = base + k * 65536u;
        g_seg_limit[start + k] = (size > k * 65536u) ? (size - k * 65536u) : 0u;
        g_seg_span[start + k]  = (k == 0) ? (uint16_t)n_sel : 0u;
    }
    return (uint16_t)(start << 3);
}

void ldt_free_mem(uint16_t sel) {
    uint32_t idx = (uint32_t)(sel >> 3);
    if (idx < 64 || idx >= LDT_MAX_SLOTS || !g_seg_used[idx] || g_seg_span[idx] == 0) return;
    uint32_t n_sel = g_seg_span[idx];
    uint32_t base = g_seg_base[idx];
    for (uint32_t k = 0; k < n_sel && (idx + k) < LDT_MAX_SLOTS; k++) {
        g_seg_used[idx + k]  = 0;
        g_seg_base[idx + k]  = 0;
        g_seg_limit[idx + k] = 0;
        g_seg_span[idx + k]  = 0;
    }
    raw_free(base, n_sel * 65536u);
}

uint16_t ldt_realloc_mem(uint16_t sel, uint32_t new_size, bool zero_init) {
    if (!sel) return ldt_alloc_mem(new_size, zero_init);
    uint32_t idx = (uint32_t)(sel >> 3);
    if (idx < 64 || idx >= LDT_MAX_SLOTS || !g_seg_used[idx] || g_seg_span[idx] == 0) {
        return ldt_alloc_mem(new_size, zero_init);
    }
    uint32_t old_size = g_seg_limit[idx];
    uint32_t old_n = g_seg_span[idx];
    uint32_t new_n = (new_size == 0) ? 1u : ((new_size + 65535u) / 65536u);
    if (new_n <= old_n) {
        if (zero_init && new_size > old_size) {
            memset(g_mem + g_seg_base[idx] + old_size, 0, new_size - old_size);
        }
        for (uint32_t k = 0; k < old_n; k++) {
            g_seg_limit[idx + k] = (new_size > k * 65536u) ? (new_size - k * 65536u) : 0u;
        }
        return sel;
    }
    uint16_t nsel = ldt_alloc_mem(new_size, zero_init);
    if (!nsel) return 0;
    uint32_t copy_sz = old_size < new_size ? old_size : new_size;
    memcpy(g_mem + g_seg_base[nsel >> 3], g_mem + g_seg_base[idx], copy_sz);
    ldt_free_mem(sel);
    return nsel;
}

uint32_t ldt_size(uint16_t sel) {
    uint32_t idx = (uint32_t)(sel >> 3);
    if (idx >= LDT_MAX_SLOTS || !g_seg_used[idx]) return 0;
    return g_seg_limit[idx];
}

uint32_t ldt_seg_base(uint16_t sel) {
    uint32_t idx = (uint32_t)(sel >> 3);
    if (idx >= LDT_MAX_SLOTS) return 0;
    return g_seg_base[idx];
}

void cpu16_init(void) {
    g_mem = (uint8_t*)VirtualAlloc(NULL, GUEST16_MEM_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_mem) {
        fprintf(stderr, "[CPU16] Failed to allocate %u MB guest memory!\n", GUEST16_MEM_SIZE / (1024u * 1024u));
        ExitProcess(1);
    }
    memset(g_seg_base, 0, sizeof(g_seg_base));
    memset(g_seg_limit, 0, sizeof(g_seg_limit));
    memset(g_seg_span, 0, sizeof(g_seg_span));
    memset(g_seg_used, 0, sizeof(g_seg_used));
    memset(&g_ctx16, 0, sizeof(g_ctx16));
    g_heap_top = HEAP16_BASE;
    g_free_count = 0;

    /* Slot 0 is reserved NULL safe zero page at g_mem[0..0xFFFF] */
    g_seg_base[0] = 0;
    g_seg_limit[0] = 0x10000u;
    g_seg_used[0] = 1;

    /* Load all 27 NE segments into fixed 64 KB slots at 0x00010000 + seg_num*0x10000 */
    for (uint32_t i = 0; i < g_ne_segment_count; i++) {
        const NESegmentInfo* s = &g_ne_segments[i];
        uint32_t idx = (uint32_t)(s->selector >> 3);
        uint32_t base = (uint32_t)s->seg_num * 0x10000u;
        g_seg_base[idx]  = base;
        g_seg_limit[idx] = s->min_alloc ? s->min_alloc : 0x10000u;
        g_seg_used[idx]  = 1;
        if (s->file_len > 0) {
            memcpy(g_mem + base, g_ne_blob + s->blob_offset, s->file_len);
        }
    }

    /* Set up initial registers matching Win16 InitTask / Borland startup */
    g_ctx16.ds = g_ne_auto_ds;
    g_ctx16.ss = g_ne_auto_ds;
    g_ctx16.es = g_ne_auto_ds;
    g_ctx16.cs = g_ne_entry_cs;
    g_ctx16.ip = g_ne_entry_ip;
    /* Stack sits at top of auto-DS (DATA is 0x5A9C bytes, leaving ~40 KB for local heap + stack) */
    W16(g_ctx16.esp, 0xFF00u);
    W16(g_ctx16.ebp, 0x0000u);
}

/* ---------------- Binary-Search Indirect Far Call Dispatch ---------------- */

static Recomp16Func lookup_func16(uint32_t key) {
    uint32_t lo = 0, hi = g_recomp16_func_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t k = g_recomp16_funcs[mid].key;
        if (k == key) return g_recomp16_funcs[mid].fn;
        if (k < key) lo = mid + 1u;
        else hi = mid;
    }
    return NULL;
}

void recomp16_call(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip) {
    /* Strip RPL bits from CS selector for table lookup */
    uint16_t norm_cs = (uint16_t)(cs_sel & 0xFFF8u);
    /* Check synthetic host far thunks (WinG, MakeProcInstance, etc.) */
    if (norm_cs >= 0x7F00u) {
        if (win16_dispatch_synthetic_far(ctx, norm_cs, ip)) return;
    }
    uint32_t key = ((uint32_t)norm_cs << 16) | (uint32_t)ip;
    Recomp16Func fn = lookup_func16(key);
    if (fn) {
        ctx->cs = norm_cs;
        fn(ctx);
        return;
    }
    uint16_t sp = R16(ctx->esp);
    uint16_t ret_ip = MEM16(SEG_ADDR(ctx->ss, sp));
    uint16_t ret_cs = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + 2u)));
    fprintf(stderr, "[CPU16] ERROR: Unresolved indirect far call %04X:%04X (from %04X:%04X SP=%04X BP=%04X)\n  stack:",
            cs_sel, ip, ret_cs, ret_ip, sp, R16(ctx->ebp));
    for (int k = 0; k < 16; k++) {
        fprintf(stderr, " %04X", MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + k * 2))));
    }
    fprintf(stderr, "\n");
    fflush(stderr);
    /* Pop far return address so caller doesn't corrupt stack */
    ctx->ip = POP16_16(ctx);
    ctx->cs = POP16_16(ctx);
}

/* ---------------- Native setjmp / longjmp Bridge ---------------- */
typedef struct Setjmp16Slot {
    bool     used;
    uint32_t buf_linear;
    jmp_buf  hjb;
    uint16_t saved_sp;
    uint16_t saved_bp;
    uint16_t saved_si;
    uint16_t saved_di;
    uint16_t saved_ds;
    uint16_t saved_es;
    uint16_t saved_ss;
    uint16_t saved_cs;
    uint16_t saved_ip;
    uint16_t saved_ss14;
} Setjmp16Slot;

#define MAX_SETJMP16 16
static Setjmp16Slot g_sj16[MAX_SETJMP16];

jmp_buf* host16_setjmp_prepare(Cpu16Ctx* ctx, uint16_t jseg, uint16_t joff, uint16_t ret_cs, uint16_t ret_ip) {
    uint32_t lin = SEG_ADDR(jseg, joff);
    int slot = -1;
    for (int i = 0; i < MAX_SETJMP16; i++) {
        if (g_sj16[i].used && g_sj16[i].buf_linear == lin) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_SETJMP16; i++) {
            if (!g_sj16[i].used) { slot = i; break; }
        }
    }
    if (slot < 0) slot = 0;
    Setjmp16Slot* s = &g_sj16[slot];
    s->used       = true;
    s->buf_linear = lin;
    s->saved_sp   = R16(ctx->esp);
    s->saved_bp   = R16(ctx->ebp);
    s->saved_si   = R16(ctx->esi);
    s->saved_di   = R16(ctx->edi);
    s->saved_ds   = ctx->ds;
    s->saved_es   = ctx->es;
    s->saved_ss   = ctx->ss;
    s->saved_cs   = ret_cs;
    s->saved_ip   = ret_ip;
    s->saved_ss14 = MEM16(SEG_ADDR(ctx->ss, 0x0014u));
    /* Also populate guest jmp_buf marker */
    W_MEM16(lin + 0x14u, s->saved_ss14);
    W_MEM16(lin + 0x16u, 0u);
    return &s->hjb;
}

void host16_longjmp_restore(Cpu16Ctx* ctx, uint16_t jseg, uint16_t joff, int val) {
    uint32_t lin = SEG_ADDR(jseg, joff);
    for (int i = 0; i < MAX_SETJMP16; i++) {
        if (g_sj16[i].used && g_sj16[i].buf_linear == lin) {
            Setjmp16Slot* s = &g_sj16[i];
            W16(ctx->esp, s->saved_sp);
            W16(ctx->ebp, s->saved_bp);
            W16(ctx->esi, s->saved_si);
            W16(ctx->edi, s->saved_di);
            ctx->ds = s->saved_ds;
            ctx->es = s->saved_es;
            ctx->ss = s->saved_ss;
            ctx->cs = s->saved_cs;
            ctx->ip = s->saved_ip;
            W_MEM16(SEG_ADDR(ctx->ss, 0x0014u), s->saved_ss14);
            W16(ctx->eax, (uint16_t)(val ? val : 1));
            return;
        }
    }
    W16(ctx->eax, (uint16_t)(val ? val : 1));
}

void host16_longjmp_exec(Cpu16Ctx* ctx) {
    /* Pascal far call stack: [SP+0]=ret_ip, [SP+2]=ret_cs, [SP+4]=val, [SP+6]=joff, [SP+8]=jseg */
    uint16_t sp = R16(ctx->esp);
    uint16_t val  = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + 4u)));
    uint16_t joff = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + 6u)));
    uint16_t jseg = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + 8u)));
    uint32_t lin = SEG_ADDR(jseg, joff);
    for (int i = 0; i < MAX_SETJMP16; i++) {
        if (g_sj16[i].used && g_sj16[i].buf_linear == lin) {
            longjmp(g_sj16[i].hjb, val ? (int)(int16_t)val : 1);
        }
    }
    fprintf(stderr, "[CPU16] ERROR: longjmp to unknown jmp_buf %04X:%04X (val=%u)\n", jseg, joff, val);
    fflush(stderr);
    ctx->ip = POP16_16(ctx);
    ctx->cs = POP16_16(ctx);
    W16(ctx->esp, (uint16_t)(R16(ctx->esp) + 6u));
}

/* ---------------- Host -> Guest Pascal Callbacks ---------------- */

uint32_t call_guest16_wndproc(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip,
                              uint16_t hwnd, uint16_t msg, uint16_t wParam, uint32_t lParam) {
    Cpu16Ctx saved = *ctx;
    /* Win16 WndProc / DlgProc Pascal calling convention:
     * push hwnd (2), push msg (2), push wParam (2), push HIWORD(lParam) (2), push LOWORD(lParam) (2), far call
     * Note: Win16 exported prologs expect AX = DS (auto data segment) so MOV DS, AX works! */
    PUSH16_16(ctx, hwnd);
    PUSH16_16(ctx, msg);
    PUSH16_16(ctx, wParam);
    PUSH32_16(ctx, lParam);
    PUSH16_16(ctx, 0x0000u); /* sentinel CS */
    PUSH16_16(ctx, 0x0000u); /* sentinel IP */
    ctx->ds = g_ne_auto_ds;
    W16(ctx->eax, g_ne_auto_ds);
    recomp16_call(ctx, cs_sel, ip);
    uint32_t ret = ((uint32_t)R16(ctx->edx) << 16) | (uint32_t)R16(ctx->eax);
    /* Restore caller CPU state (preserving stack if callback popped its 10 bytes cleanly) */
    *ctx = saved;
    return ret;
}

uint16_t call_guest16_enumproc(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip,
                               uint16_t hwnd, uint32_t lParam) {
    Cpu16Ctx saved = *ctx;
    PUSH16_16(ctx, hwnd);
    PUSH32_16(ctx, lParam);
    PUSH16_16(ctx, 0x0000u);
    PUSH16_16(ctx, 0x0000u);
    ctx->ds = g_ne_auto_ds;
    W16(ctx->eax, g_ne_auto_ds);
    recomp16_call(ctx, cs_sel, ip);
    uint16_t ret = R16(ctx->eax);
    *ctx = saved;
    return ret;
}
