#include "cpu.h"
#include <windows.h>

uint8_t* g_mem = NULL;
CpuCtx   g_ctx;

/* Simple block-header guest heap allocator inside [HEAP_BASE, HEAP_BASE + HEAP_SIZE) */
typedef struct HeapBlock {
    uint32_t size;      /* usable payload size */
    uint32_t next;      /* guest VA of next block or 0 */
    uint32_t is_free;
    uint32_t magic;
} HeapBlock;

#define HEAP_MAGIC 0x53474850u /* 'SGHP' */
static uint32_t g_heap_head = 0;

void cpu_init(void) {
    g_mem = (uint8_t*)VirtualAlloc(NULL, GUEST_MEM_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_mem) {
        fprintf(stderr, "FATAL: Failed to allocate 128 MB guest memory!\n");
        ExitProcess(1);
    }

    /* Load all relocated module images into flat guest RAM */
    for (uint32_t i = 0; i < g_guest_image_chunk_count; i++) {
        const GuestImageChunk* c = &g_guest_image_chunks[i];
        memcpy(g_mem + c->va, g_guest_image_blob + c->blob_off, c->len);
    }

    /* Initialize Guest TIB at TIB_BASE (fs:) */
    W_MEM32(TIB_BASE + 0x00, 0xFFFFFFFFu); /* ExceptionList */
    W_MEM32(TIB_BASE + 0x04, STACK_TOP);   /* StackBase */
    W_MEM32(TIB_BASE + 0x08, STACK_BASE);  /* StackLimit */
    W_MEM32(TIB_BASE + 0x18, TIB_BASE);    /* Self pointer */
    W_MEM32(TIB_BASE + 0x20, 0x1000u);     /* PID */
    W_MEM32(TIB_BASE + 0x24, 0x1004u);     /* TID */

    /* Initialize Guest Heap */
    g_heap_head = HEAP_BASE;
    HeapBlock* first = (HeapBlock*)(g_mem + g_heap_head);
    first->size = HEAP_SIZE - sizeof(HeapBlock);
    first->next = 0;
    first->is_free = 1;
    first->magic = HEAP_MAGIC;

    /* Initialize CPU registers & FPU */
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.esp = STACK_TOP - 0x1000u;
    g_ctx.ebp = g_ctx.esp;
    fpu_fninit(&g_ctx);
}

uint32_t guest_alloc(uint32_t size, bool zero_init) {
    return guest_alloc_aligned(size, 16u, zero_init);
}

uint32_t guest_alloc_aligned(uint32_t size, uint32_t align, bool zero_init) {
    if (size == 0) size = 16;
    if (align < 16u) align = 16u;
    size = (size + 15u) & ~15u;

    uint32_t cur_va = g_heap_head;
    while (cur_va) {
        HeapBlock* blk = (HeapBlock*)(g_mem + cur_va);
        if (blk->is_free) {
            uint32_t raw_payload = cur_va + (uint32_t)sizeof(HeapBlock);
            uint32_t aligned_payload = (raw_payload + (align - 1u)) & ~(align - 1u);
            uint32_t pad = aligned_payload - raw_payload;
            if (pad > 0 && pad < sizeof(HeapBlock) + 16u) {
                aligned_payload += align;
                pad = aligned_payload - raw_payload;
            }
            if (blk->size >= size + pad) {
                /* If alignment padding is needed, split off a leading free block */
                if (pad > 0) {
                    uint32_t mid_va = aligned_payload - (uint32_t)sizeof(HeapBlock);
                    HeapBlock* mid = (HeapBlock*)(g_mem + mid_va);
                    mid->size = blk->size - pad;
                    mid->next = blk->next;
                    mid->is_free = 1;
                    mid->magic = HEAP_MAGIC;
                    blk->size = pad - (uint32_t)sizeof(HeapBlock);
                    blk->next = mid_va;
                    cur_va = mid_va;
                    blk = mid;
                }
                /* Split trailing space if leftover is big enough */
                if (blk->size >= size + sizeof(HeapBlock) + 32u) {
                    uint32_t new_va = cur_va + (uint32_t)sizeof(HeapBlock) + size;
                    HeapBlock* nb = (HeapBlock*)(g_mem + new_va);
                    nb->size = blk->size - size - (uint32_t)sizeof(HeapBlock);
                    nb->next = blk->next;
                    nb->is_free = 1;
                    nb->magic = HEAP_MAGIC;
                    blk->size = size;
                    blk->next = new_va;
                }
                blk->is_free = 0;
                uint32_t payload = cur_va + (uint32_t)sizeof(HeapBlock);
                if (zero_init) {
                    memset(g_mem + payload, 0, blk->size);
                }
                return payload;
            }
        }
        cur_va = blk->next;
    }
    fprintf(stderr, "ERROR: guest_alloc_aligned(%u, %u) out of guest heap!\n", size, align);
    return 0;
}

void guest_free(uint32_t addr) {
    if (addr < HEAP_BASE + sizeof(HeapBlock) || addr >= HEAP_BASE + HEAP_SIZE) return;
    uint32_t blk_va = addr - (uint32_t)sizeof(HeapBlock);
    HeapBlock* blk = (HeapBlock*)(g_mem + blk_va);
    if (blk->magic != HEAP_MAGIC) return;
    blk->is_free = 1;

    /* Coalesce adjacent free blocks */
    uint32_t cur_va = g_heap_head;
    while (cur_va) {
        HeapBlock* b = (HeapBlock*)(g_mem + cur_va);
        if (b->is_free && b->next) {
            HeapBlock* nx = (HeapBlock*)(g_mem + b->next);
            if (nx->is_free && b->next == cur_va + (uint32_t)sizeof(HeapBlock) + b->size) {
                b->size += (uint32_t)sizeof(HeapBlock) + nx->size;
                b->next = nx->next;
                continue;
            }
        }
        cur_va = b->next;
    }
}

uint32_t guest_size(uint32_t addr) {
    if (addr < HEAP_BASE + sizeof(HeapBlock) || addr >= HEAP_BASE + HEAP_SIZE) return 0;
    uint32_t blk_va = addr - (uint32_t)sizeof(HeapBlock);
    HeapBlock* blk = (HeapBlock*)(g_mem + blk_va);
    if (blk->magic != HEAP_MAGIC) return 0;
    return blk->size;
}

uint32_t guest_realloc(uint32_t addr, uint32_t new_size, bool zero_init) {
    if (!addr) return guest_alloc(new_size, zero_init);
    uint32_t old_sz = guest_size(addr);
    if (old_sz >= new_size) return addr;
    uint32_t np = guest_alloc(new_size, zero_init);
    if (!np) return 0;
    if (old_sz > 0) memcpy(g_mem + np, g_mem + addr, old_sz);
    guest_free(addr);
    return np;
}

uint32_t guest_strdup(const char* s) {
    size_t len = strlen(s) + 1;
    uint32_t p = guest_alloc((uint32_t)len, false);
    if (p) memcpy(g_mem + p, s, len);
    return p;
}

void recomp_call(CpuCtx* ctx, uint32_t target) {
    if (target >= THUNK_BASE) {
        win32_thunk(ctx, target);
        return;
    }
    /* Binary search g_recomp_funcs */
    uint32_t lo = 0, hi = g_recomp_func_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t v = g_recomp_funcs[mid].va;
        if (v == target) {
            g_recomp_funcs[mid].fn(ctx);
            return;
        }
        if (v < target) lo = mid + 1;
        else hi = mid;
    }
    fprintf(stderr, "FATAL: recomp_call to unknown target 0x%08X (ESP=0x%08X, ret=0x%08X)\n",
            target, ctx->esp, MEM32(ctx->esp));
    fflush(stderr);
    ExitProcess(2);
}

void recomp_trap(CpuCtx* ctx, uint32_t va) {
    fprintf(stderr, "FATAL: guest trap at 0x%08X (EAX=0x%08X ESP=0x%08X)\n", va, ctx->eax, ctx->esp);
    fflush(stderr);
    ExitProcess(3);
}

uint32_t call_guest_stdcall(CpuCtx* ctx, uint32_t func_va, int nargs, const uint32_t* args) {
    /* Save volatile/callee state in case of re-entrant Windows callback (e.g. MainWndProc!) */
    uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx;
    uint32_t saved_ebx = ctx->ebx, saved_esi = ctx->esi, saved_edi = ctx->edi;
    uint32_t saved_ebp = ctx->ebp;
    uint32_t saved_eip = ctx->eip;
    uint8_t  saved_cf = ctx->cf, saved_pf = ctx->pf, saved_af = ctx->af;
    uint8_t  saved_zf = ctx->zf, saved_sf = ctx->sf, saved_of = ctx->of, saved_df = ctx->df;
    double   saved_fpu[8];
    memcpy(saved_fpu, ctx->fpu_st, sizeof(saved_fpu));
    int      saved_top = ctx->fpu_top;
    uint16_t saved_sw = ctx->fpu_sw, saved_cw = ctx->fpu_cw;

    /* Push arguments right-to-left */
    for (int i = nargs - 1; i >= 0; i--) {
        PUSH32(ctx, args[i]);
    }
    /* Synthetic return address */
    PUSH32(ctx, 0xDEADBEEFu);

    recomp_call(ctx, func_va);
    uint32_t ret_val = ctx->eax;

    ctx->eax = saved_eax; ctx->ecx = saved_ecx; ctx->edx = saved_edx;
    ctx->ebx = saved_ebx; ctx->esi = saved_esi; ctx->edi = saved_edi;
    ctx->ebp = saved_ebp; ctx->eip = saved_eip;
    ctx->cf = saved_cf; ctx->pf = saved_pf; ctx->af = saved_af;
    ctx->zf = saved_zf; ctx->sf = saved_sf; ctx->of = saved_of; ctx->df = saved_df;
    memcpy(ctx->fpu_st, saved_fpu, sizeof(saved_fpu));
    ctx->fpu_top = saved_top; ctx->fpu_sw = saved_sw; ctx->fpu_cw = saved_cw;
    return ret_val;
}

uint32_t call_guest_cdecl(CpuCtx* ctx, uint32_t func_va, int nargs, const uint32_t* args) {
    uint32_t saved_eax = ctx->eax, saved_ecx = ctx->ecx, saved_edx = ctx->edx;
    uint32_t saved_ebx = ctx->ebx, saved_esi = ctx->esi, saved_edi = ctx->edi;
    uint32_t saved_ebp = ctx->ebp;
    uint32_t saved_eip = ctx->eip;

    for (int i = nargs - 1; i >= 0; i--) {
        PUSH32(ctx, args[i]);
    }
    PUSH32(ctx, 0xDEADBEEFu);
    recomp_call(ctx, func_va);
    uint32_t ret_val = ctx->eax;
    ctx->esp += (uint32_t)(nargs * 4);

    ctx->eax = saved_eax; ctx->ecx = saved_ecx; ctx->edx = saved_edx;
    ctx->ebx = saved_ebx; ctx->esi = saved_esi; ctx->edi = saved_edi;
    ctx->ebp = saved_ebp; ctx->eip = saved_eip;
    return ret_val;
}

/* Borland setjmp / longjmp native bridge */
#define MAX_SETJMP_SLOTS 16
typedef struct SetjmpSlot {
    bool     used;
    uint32_t jbuf_va;
    jmp_buf  env;
} SetjmpSlot;

static SetjmpSlot g_sj_slots[MAX_SETJMP_SLOTS];

jmp_buf* host_setjmp_prepare(CpuCtx* ctx, uint32_t jbuf_va, uint32_t ret_eip) {
    /* Fill Borland jmp_buf layout in guest memory */
    W_MEM32(jbuf_va + 0x00, ctx->ebp);
    W_MEM32(jbuf_va + 0x04, ctx->ebx);
    W_MEM32(jbuf_va + 0x08, ctx->edi);
    W_MEM32(jbuf_va + 0x0C, ctx->esi);
    W_MEM32(jbuf_va + 0x10, ctx->esp + 4u); /* esp after popping jbuf arg */
    W_MEM32(jbuf_va + 0x14, ret_eip);
    W_MEM32(jbuf_va + 0x18, MEM32(TIB_BASE + 0x00));
    W_MEM32(jbuf_va + 0x1C, 0);

    for (int i = 0; i < MAX_SETJMP_SLOTS; i++) {
        if (g_sj_slots[i].used && g_sj_slots[i].jbuf_va == jbuf_va) {
            return &g_sj_slots[i].env;
        }
    }
    for (int i = 0; i < MAX_SETJMP_SLOTS; i++) {
        if (!g_sj_slots[i].used) {
            g_sj_slots[i].used = true;
            g_sj_slots[i].jbuf_va = jbuf_va;
            return &g_sj_slots[i].env;
        }
    }
    fprintf(stderr, "FATAL: out of setjmp slots!\n");
    ExitProcess(6);
}

void host_longjmp_restore(CpuCtx* ctx, uint32_t jbuf_va, int val) {
    ctx->ebp = MEM32(jbuf_va + 0x00);
    ctx->ebx = MEM32(jbuf_va + 0x04);
    ctx->edi = MEM32(jbuf_va + 0x08);
    ctx->esi = MEM32(jbuf_va + 0x0C);
    ctx->esp = MEM32(jbuf_va + 0x10) - 4u; /* restore caller's pre-pop-arg ESP */
    W_MEM32(TIB_BASE + 0x00, MEM32(jbuf_va + 0x18));
    ctx->eax = (uint32_t)(val ? val : 1);
}

void host_longjmp_exec(CpuCtx* ctx) {
    /* Borland cdecl longjmp(jmp_buf buf, int val): [esp+4]=buf, [esp+8]=val */
    uint32_t jbuf_va = MEM32(ctx->esp + 4u);
    int val = (int)MEM32(ctx->esp + 8u);
    if (val == 0) val = 1;
    for (int i = 0; i < MAX_SETJMP_SLOTS; i++) {
        if (g_sj_slots[i].used && g_sj_slots[i].jbuf_va == jbuf_va) {
            longjmp(g_sj_slots[i].env, val);
        }
    }
    fprintf(stderr, "FATAL: longjmp to unregistered jmp_buf 0x%08X\n", jbuf_va);
    ExitProcess(7);
}
