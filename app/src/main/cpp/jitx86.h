/* 0.4.722 native x86_64 backend of the block cache (included by arm64.c; needs JBlk/JOp/JitSt/A64).
 * A block is compiled to a function  int fn(A64 *c):
 *    0 = completed, c->pc = successor      1 = stopped (exception / irq / code write), c->pc already correct
 *    2 = bail: the instruction at c->pc must be interpreted (soft-TLB miss, MMIO, code page ...)   -1 = fatal
 * Guest registers stay in the A64 structure (rbx = c); ALU work is done in scratch registers (rax rcx rdx rsi rdi r8-r11).
 * Everything that is not a hot, simple instruction is executed by calling exec() through jn_gen(), so semantics are those of the interpreter. */
#if defined(__x86_64__) && defined(__linux__) && !defined(JIT_NO_X86)
#define JIT_X86 1
#include <sys/mman.h>
#include <stddef.h>

typedef struct { uint8_t *p, *end, *base; int err; } JXA;
enum { RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_O = 0, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };

static inline void xb(JXA *a, uint8_t v) { if (a->p < a->end) *a->p++ = v; else a->err = 1; }
static inline void xd(JXA *a, uint32_t v) { for (int i = 0; i < 4; i++) xb(a, (uint8_t)(v >> (8 * i))); }
static inline void xq(JXA *a, uint64_t v) { for (int i = 0; i < 8; i++) xb(a, (uint8_t)(v >> (8 * i))); }
static void xrex(JXA *a, int w, int reg, int idx, int base, int force) {
    uint8_t r = (uint8_t)(0x40 | (w ? 8 : 0) | (((reg >> 3) & 1) << 2) | ((idx >= 0 ? ((idx >> 3) & 1) : 0) << 1) | ((base >> 3) & 1));
    if (r != 0x40 || force) xb(a, r);
}
/* op with a [base + idx*2^sc + disp32] operand */
static void op_m(JXA *a, int p66, int w, int twob, uint8_t op, int reg, int base, int idx, int sc, int32_t disp) {
    if (p66) xb(a, 0x66);
    xrex(a, w, reg, idx, base, 0);
    if (twob) xb(a, 0x0F);
    xb(a, op);
    int rm = (idx >= 0 || (base & 7) == 4) ? 4 : (base & 7);
    xb(a, (uint8_t)(0x80 | ((reg & 7) << 3) | rm));
    if (rm == 4) xb(a, (uint8_t)((sc << 6) | (((idx >= 0 ? idx : 4) & 7) << 3) | (base & 7)));
    xd(a, (uint32_t)disp);
}
/* reg, reg form: modrm.reg = reg, modrm.rm = rm */
static void op_r(JXA *a, int w, int twob, uint8_t op, int reg, int rm) {
    xrex(a, w, reg, -1, rm, 0);
    if (twob) xb(a, 0x0F);
    xb(a, op);
    xb(a, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}
static void x_mov_rm(JXA *a, int w, int r, int base, int32_t d) { op_m(a, 0, w, 0, 0x8B, r, base, -1, 0, d); }
static void x_mov_mr(JXA *a, int w, int base, int32_t d, int r) { op_m(a, 0, w, 0, 0x89, r, base, -1, 0, d); }
static void x_mov_rr(JXA *a, int w, int dst, int src) { op_r(a, w, 0, 0x89, src, dst); }
static void x_alu_rr(JXA *a, int w, uint8_t op, int dst, int src) { op_r(a, w, 0, op, src, dst); }   /* op = 01 add, 09 or, 21 and, 29 sub, 31 xor, 39 cmp, 85 test */
static void x_alu_ri(JXA *a, int w, int ext, int dst, int32_t imm) { op_r(a, w, 0, 0x81, ext, dst); xd(a, (uint32_t)imm); }   /* ext: 0 add 1 or 4 and 5 sub 6 xor 7 cmp */
static void x_sh_ri(JXA *a, int w, int ext, int r, int n) { op_r(a, w, 0, 0xC1, ext, r); xb(a, (uint8_t)n); }   /* 0 rol 1 ror 4 shl 5 shr 7 sar */
static void x_not(JXA *a, int w, int r) { op_r(a, w, 0, 0xF7, 2, r); }
static void x_neg(JXA *a, int w, int r) { op_r(a, w, 0, 0xF7, 3, r); }
static void x_bt_i(JXA *a, int w, int ext, int r, int n) { op_r(a, w, 1, 0xBA, ext, r); xb(a, (uint8_t)n); }   /* 4 bt, 5 bts */
static void x_cmov(JXA *a, int w, int cc, int dst, int src) { op_r(a, w, 1, (uint8_t)(0x40 | cc), dst, src); }
static void x_mov_ri(JXA *a, int r, uint64_t v) {
    if (v >> 32) { xrex(a, 1, 0, -1, r, 0); xb(a, (uint8_t)(0xB8 | (r & 7))); xq(a, v); }
    else { xrex(a, 0, 0, -1, r, 0); xb(a, (uint8_t)(0xB8 | (r & 7))); xd(a, (uint32_t)v); }
}
/* jumps: return the position of the rel32/rel8 field, patched later */
static int x_jcc32(JXA *a, int cc) { xb(a, 0x0F); xb(a, (uint8_t)(0x80 | cc)); int at = (int)(a->p - a->base); xd(a, 0); return at; }
static int x_jmp32(JXA *a) { xb(a, 0xE9); int at = (int)(a->p - a->base); xd(a, 0); return at; }
static int x_jcc8(JXA *a, int cc) { xb(a, (uint8_t)(0x70 | cc)); int at = (int)(a->p - a->base); xb(a, 0); return at; }
static void x_patch32(JXA *a, int at, int target) { int32_t rel = target - (at + 4); for (int i = 0; i < 4; i++) if (a->base + at + i < a->end) a->base[at + i] = (uint8_t)((uint32_t)rel >> (8 * i)); }
static void x_patch8_here(JXA *a, int at) { int rel = (int)(a->p - a->base) - (at + 1); if (rel > 127) a->err = 1; if (a->base + at < a->end) a->base[at] = (uint8_t)rel; }
static inline int x_here(JXA *a) { return (int)(a->p - a->base); }

#define OFF_X(r) ((int32_t)(offsetof(A64, x) + 8u * (unsigned)(r)))
#define OFF_SP ((int32_t)offsetof(A64, sp))
#define OFF_PC ((int32_t)offsetof(A64, pc))
#define OFF_STEPS ((int32_t)offsetof(A64, steps))
#define OFF_N ((int32_t)offsetof(A64, n))
#define OFF_Z ((int32_t)offsetof(A64, z))
#define OFF_C ((int32_t)offsetof(A64, c))
#define OFF_V ((int32_t)offsetof(A64, v))
#define OFF_VER ((int32_t)offsetof(A64, jit_ver))
#define OFF_VERH ((int32_t)offsetof(A64, jit_verh))
#define OFF_LIM ((int32_t)offsetof(A64, jit_lim))
#define OFF_DN ((int32_t)offsetof(A64, jit_dn))
#define OFF_CUR ((int32_t)offsetof(A64, jit_cur))
#define OFF_HIST ((int32_t)offsetof(A64, pc_hist))
#define OFF_HISTI ((int32_t)offsetof(A64, pc_hist_i))

typedef struct { int at, ret; unsigned pend; uint32_t w; uint64_t ppc; } JMiss;
typedef struct { JXA a; const A64 *c; uint64_t pb; int mmu; unsigned pend; uint64_t cur_ppc; uint32_t cur_w; int hk; uint64_t wpc[4]; JMiss miss[640]; int nmiss; int nw; uint64_t wlo[5], whi[5]; uint64_t tp[2]; int nl; int lk[2]; int ex[8]; int nex; int body; uint64_t *vc; } JX;

/* a guest register as an x86 register; 32-bit when !w */
static void g_ld(JX *x, int w, int T, int r, int spok) {
    if (r == 31 && !spok) x_alu_rr(&x->a, 0, 0x31, T, T);
    else x_mov_rm(&x->a, w, T, RBX, r == 31 ? OFF_SP : OFF_X(r));
}
static void g_st(JX *x, int r, int T, int spok) { if (r == 31 && !spok) return; x_mov_mr(&x->a, 1, RBX, r == 31 ? OFF_SP : OFF_X(r), T); }
static void x_setcc(JX *x, int cc, int32_t off) { op_m(&x->a, 0, 0, 1, (uint8_t)(0x90 | cc), 0, RBX, -1, 0, off); }
static void x_movb_i(JX *x, int32_t off, int v) { op_m(&x->a, 0, 0, 0, 0xC6, 0, RBX, -1, 0, off); xb(&x->a, (uint8_t)v); }
static void x_miss(JX *x, int cc) {   /* cc < 0: unconditional */
    if (x->nmiss >= 640) { x->a.err = 1; return; }
    x->miss[x->nmiss].at = cc < 0 ? x_jmp32(&x->a) : x_jcc32(&x->a, cc);
    x->miss[x->nmiss].pend = x->pend; x->miss[x->nmiss].ppc = x->cur_ppc; x->miss[x->nmiss].w = x->cur_w; x->miss[x->nmiss].ret = 0; x->nmiss++;
}
static void x_flush_steps(JX *x, unsigned extra) {
    unsigned n = x->pend + extra;
    if (n) { op_m(&x->a, 0, 1, 0, 0x81, 0, RBX, -1, 0, OFF_STEPS); xd(&x->a, n); }
}
static void x_ret(JX *x, int code) { if (code == 0) x_alu_rr(&x->a, 0, 0x31, RAX, RAX); else x_mov_ri(&x->a, RAX, (uint64_t)(uint32_t)code); xb(&x->a, 0x5B); xb(&x->a, 0xC3); }
/* leave the block with pc = target; `extra` more steps (the terminating instruction) */
static void x_end_pc(JX *x, uint64_t target, unsigned extra) {
    x_mov_ri(&x->a, RAX, target); x_mov_mr(&x->a, 1, RBX, OFF_PC, RAX);
    x_flush_steps(x, extra);
    /* the same successor slot the chain loop resolves: 0 = branch target, 1 = fall-through. A direct link is a JMP rel32 that is patched to the successor's body. */
    const int slot = ((x->nl & 1) && target == x->tp[0]) ? 0 : (((x->nl & 2) && target == x->tp[1]) ? 1 : -1);
    if (slot >= 0 && x->lk[slot] < 0 && x->nex < 6) { x->lk[slot] = x_jmp32(&x->a); x->ex[x->nex++] = x->lk[slot]; }
    else x_ret(x, 0);
}
/* flags after an ADDS/SUBS/ANDS-style operation (x86 flags are live) */
static void x_flags_arith(JX *x, int sub) {
    x_setcc(x, CC_S, OFF_N); x_setcc(x, CC_E, OFF_Z); x_setcc(x, sub ? CC_AE : CC_B, OFF_C); x_setcc(x, CC_O, OFF_V);
}
static void x_flags_logic(JX *x) { x_setcc(x, CC_S, OFF_N); x_setcc(x, CC_E, OFF_Z); x_movb_i(x, OFF_C, 0); x_movb_i(x, OFF_V, 0); }
/* edx = condition cc (0/1) from the stored NZCV bytes; clobbers r8 */
static void x_cond(JX *x, int cc) {
    JXA *a = &x->a;
    int base = cc >> 1, inv = (cc & 1) && cc != 15;
    #define LDB(R, O) op_m(a, 0, 0, 1, 0xB6, (R), RBX, -1, 0, (O))
    switch (base) {
    case 0: LDB(RDX, OFF_Z); break;
    case 1: LDB(RDX, OFF_C); break;
    case 2: LDB(RDX, OFF_N); break;
    case 3: LDB(RDX, OFF_V); break;
    case 4: LDB(RDX, OFF_C); LDB(R8, OFF_Z); x_alu_ri(a, 0, 6, R8, 1); x_alu_rr(a, 0, 0x21, RDX, R8); break;
    case 5: LDB(RDX, OFF_N); LDB(R8, OFF_V); x_alu_rr(a, 0, 0x31, RDX, R8); x_alu_ri(a, 0, 6, RDX, 1); break;
    case 6: LDB(RDX, OFF_N); LDB(R8, OFF_V); x_alu_rr(a, 0, 0x31, RDX, R8); x_alu_ri(a, 0, 6, RDX, 1); LDB(R8, OFF_Z); x_alu_ri(a, 0, 6, R8, 1); x_alu_rr(a, 0, 0x21, RDX, R8); break;
    default: x_mov_ri(a, RDX, 1); break;
    }
    #undef LDB
    if (inv) x_alu_ri(a, 0, 6, RDX, 1);
}
/* rax = guest virtual address (or physical when the MMU is off); result r8 = host pointer. Any problem jumps to the bail stub.
 * Clobbers rcx rdx r9 r10. Mirrors jmem() (soft-TLB hit, RAM, no page crossing, RO page for stores, watch ranges, code page) */
static void x_tlb(JX *x, unsigned n, int wr) {
    JXA *a = &x->a;
    if (x->mmu && !x->nw && !x->c->nofast) {   /* 0.4.760 fast path: tag compare + one add (the deltas are filled by xlate for plain RAM pages; a compiled code page, a read-only page or a watch leaves them 0) */
        x_mov_rr(a, 1, RDX, RAX); x_sh_ri(a, 1, 5, RDX, 12);
        x_mov_rr(a, 0, RCX, RDX); x_alu_ri(a, 0, 4, RCX, 255);
        x_bt_i(a, 1, 5, RDX, 63);                                                                   /* bts rdx,63: tag = (va>>12) | 1<<63 (equal tags imply a canonical, untagged address) */
        op_m(a, 0, 1, 0, 0x3B, RDX, RBX, RCX, 3, (int32_t)offsetof(A64, tlb_tag)); x_miss(x, CC_NE);   /* cmp rdx,[tag+rcx*8] */
        op_m(a, 0, 1, 0, 0x8B, R8, RBX, RCX, 3, wr ? (int32_t)offsetof(A64, tlb_hw) : (int32_t)offsetof(A64, tlb_hd));   /* mov r8,[delta+rcx*8] */
        x_alu_rr(a, 1, 0x85, R8, R8); x_miss(x, CC_E);                                              /* test r8,r8: 0 = slow path */
        if (n > 1) { x_mov_rr(a, 0, R10, RAX); x_alu_ri(a, 0, 4, R10, 0xFFF); x_alu_ri(a, 0, 7, R10, (int32_t)(0x1000 - n)); x_miss(x, CC_A); }   /* page crossing */
        x_alu_rr(a, 1, 0x01, R8, RAX);                                                              /* add r8,rax */
        return;
    }
    if (x->mmu) {
        x_mov_rr(a, 1, RDX, RAX); x_sh_ri(a, 1, 7, RDX, 55); x_alu_ri(a, 1, 0, RDX, 1); x_alu_ri(a, 1, 7, RDX, 1); x_miss(x, CC_A);   /* top byte not the sign extension of bit 55 (TBI tag or non-canonical): interpreter */
        x_mov_rr(a, 1, RDX, RAX); x_sh_ri(a, 1, 5, RDX, 12);
        x_mov_rr(a, 0, RCX, RDX); x_alu_ri(a, 0, 4, RCX, 255);
        x_mov_rr(a, 1, R9, RDX); x_bt_i(a, 1, 5, R9, 63);
        op_m(a, 0, 1, 0, 0x3B, R9, RBX, RCX, 3, (int32_t)offsetof(A64, tlb_tag)); x_miss(x, CC_NE);   /* cmp r9,[tag+rcx*8] */
        x_mov_rr(a, 0, R10, RAX); x_alu_ri(a, 0, 4, R10, 0xFFF);
        if (n > 1) { x_alu_ri(a, 0, 7, R10, (int32_t)(0x1000 - n)); x_miss(x, CC_A); }
        if (wr) {
            op_m(a, 0, 0, 0, 0xF6, 0, RBX, RCX, 0, (int32_t)offsetof(A64, tlb_ro)); xb(a, 1);   /* test byte [ro+rcx],1 */
            int j1 = x_jcc8(a, CC_E);
            x_bt_i(a, 1, 4, RAX, 55); int j2 = x_jcc8(a, CC_B);
            x_miss(x, -1);
            x_patch8_here(a, j1); x_patch8_here(a, j2);
        }
        op_m(a, 0, 1, 0, 0x8B, R8, RBX, RCX, 3, (int32_t)offsetof(A64, tlb_pa));                  /* mov r8,[pa+rcx*8] */
        x_alu_rr(a, 1, 0x09, R8, R10);                                                            /* or r8,r10 */
    } else x_mov_rr(a, 1, R8, RAX);
    op_m(a, 0, 1, 0, 0x2B, R8, RBX, -1, 0, (int32_t)offsetof(A64, base)); x_miss(x, CC_B);       /* sub r8,[base]; jb */
    x_mov_rm(a, 1, R9, RBX, (int32_t)offsetof(A64, size)); x_alu_ri(a, 1, 5, R9, (int32_t)n); x_miss(x, CC_B);
    x_alu_rr(a, 1, 0x39, R8, R9); x_miss(x, CC_A);                                                 /* o > size-n */
    if (x->nw) {
        op_m(a, 0, 1, 0, 0x8B, R9, RBX, -1, 0, (int32_t)offsetof(A64, base)); x_alu_rr(a, 1, 0x01, R9, R8);   /* r9 = physical address */
        for (int k = 0; k < x->nw; k++) {
            x_mov_ri(a, R10, x->whi[k]); x_alu_rr(a, 1, 0x39, R9, R10); int sk = x_jcc8(a, CC_AE);   /* pa >= hi: no hit */
            op_m(a, 0, 1, 0, 0x8D, R10, R9, -1, 0, (int32_t)n);                                         /* lea r10,[r9+n] */
            x_mov_ri(a, RDX, x->wlo[k]); x_alu_rr(a, 1, 0x39, R10, RDX); x_miss(x, CC_A);             /* end > lo: hit */
            x_patch8_here(a, sk);
        }
    }
    op_m(a, 0, 1, 0, 0x03, R8, RBX, -1, 0, (int32_t)offsetof(A64, mem));                          /* add r8,[mem] */
    if (wr) {   /* a page that holds compiled blocks: let the interpreter do the store (it bumps the page version) */
        x_mov_rr(a, 1, R9, R8); op_m(a, 0, 1, 0, 0x2B, R9, RBX, -1, 0, (int32_t)offsetof(A64, mem)); x_sh_ri(a, 1, 5, R9, 12);
        x_mov_rm(a, 1, R10, RBX, (int32_t)offsetof(A64, jit_cp));
        op_m(a, 1, 0, 0, 0x83, 7, R10, R9, 1, 0); xb(a, 0); x_miss(x, CC_NE);                     /* cmp word [r10+r9*2],0 */
        if (n > 1) {   /* without the MMU there is no page-cross test: the last byte may sit on a code page even when the first does not (the interpreter checks both pages) */
            x_mov_rr(a, 1, R9, R8); x_alu_ri(a, 1, 0, R9, (int32_t)(n - 1)); op_m(a, 0, 1, 0, 0x2B, R9, RBX, -1, 0, (int32_t)offsetof(A64, mem)); x_sh_ri(a, 1, 5, R9, 12);
            op_m(a, 1, 0, 0, 0x83, 7, R10, R9, 1, 0); xb(a, 0); x_miss(x, CC_NE);
        }
    }
}
static int jn_gen(A64 *c, uint32_t w, uint64_t ppc);
static int jx_emit(JX *x, const JBlk *b, unsigned n, int term_native) {
    JXA *a = &x->a;
    (void)term_native;
    xb(a, 0x53); x_mov_rr(a, 1, RBX, RDI);   /* push rbx; mov rbx,rdi */
    x->body = x_here(a);
    /* body = where direct links land: the checks the chain loop makes between blocks, done here. A failed check leaves with pc already = this block's pc. */
    x_mov_ri(a, RAX, (uint64_t)(uintptr_t)x->vc); x_mov_rm(a, 1, RAX, RAX, 0); op_m(a, 0, 1, 0, 0x3B, RAX, RBX, -1, 0, (b->pc >> 63) ? OFF_VERH : OFF_VER);   /* cmp rax,[rbx+jit_ver / jit_verh by the half of the block's pc] */
    x->ex[x->nex++] = x_jcc32(a, CC_NE);
    x_mov_rm(a, 1, RAX, RBX, OFF_STEPS); x_alu_ri(a, 1, 0, RAX, (int32_t)n); op_m(a, 0, 1, 0, 0x3B, RAX, RBX, -1, 0, OFF_LIM);          /* steps + n <= jit_lim */
    x->ex[x->nex++] = x_jcc32(a, CC_A);
    if (!x->c->nohist) {   /* 0.4.762: nohist (default; XN_PCHIST=1 turns it off) drops the per-block diagnostics (block counter + pc history ring) */
    op_m(a, 0, 1, 0, 0xFF, 0, RBX, -1, 0, OFF_DN);                                                                                  /* inc qword [rbx+jit_dn] */
    x_mov_rm(a, 0, RAX, RBX, OFF_HISTI); x_mov_rr(a, 0, RCX, RAX); x_alu_ri(a, 0, 0, RAX, 1); x_mov_mr(a, 0, RBX, OFF_HISTI, RAX); x_alu_ri(a, 0, 4, RCX, 4095);
    x_mov_ri(a, RDX, b->pc); op_m(a, 0, 1, 0, 0x89, RDX, RBX, RCX, 3, OFF_HIST);                                                    /* pc_hist[i++ & 4095] = pc */
    }
    x_mov_ri(a, RAX, (uint64_t)(uintptr_t)b); x_mov_mr(a, 1, RBX, OFF_CUR, RAX);                                                    /* jit_cur = this block */
    for (unsigned k = 0; k < n; k++) {
        const JOp *o = &b->op[k];
        const int sf = o->sf;
        x->cur_ppc = x->pb + b->po[k]; x->cur_w = b->w[k];
        const int m0 = x->nmiss;
        switch (o->k) {
        case K_NOP: break;
        case K_ADR: x_mov_ri(a, RAX, o->imm); g_st(x, o->rd, RAX, 0); break;
        case K_ADDI: {
            g_ld(x, sf, RAX, o->rn, 1); x_alu_ri(a, sf, o->a1 ? 5 : 0, RAX, (int32_t)o->imm);
            if (o->a2) x_flags_arith(x, o->a1);
            g_st(x, o->rd, RAX, !o->a2); break;
        }
        case K_ADDR: {
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, sf, RCX, o->rm, 0);
            if (o->imm) x_sh_ri(a, sf, o->a3 == 0 ? 4 : o->a3 == 1 ? 5 : 7, RCX, (int)o->imm);
            x_alu_rr(a, sf, o->a1 ? 0x29 : 0x01, RAX, RCX);
            if (o->a2) x_flags_arith(x, o->a1);
            g_st(x, o->rd, RAX, 0); break;
        }
        case K_LOGI: {
            g_ld(x, sf, RAX, o->rn, 0); x_mov_ri(a, RCX, sf ? o->imm : (o->imm & 0xFFFFFFFFull));
            x_alu_rr(a, sf, o->a1 == 1 ? 0x09 : o->a1 == 2 ? 0x31 : 0x21, RAX, RCX);
            if (o->a1 == 3) x_flags_logic(x);
            g_st(x, o->rd, RAX, o->a1 != 3); break;
        }
        case K_LOGR: {
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, sf, RCX, o->rm, 0);
            if (o->imm) x_sh_ri(a, sf, o->a3 == 0 ? 4 : o->a3 == 1 ? 5 : o->a3 == 2 ? 7 : 1, RCX, (int)o->imm);
            if (o->a2) x_not(a, sf, RCX);
            x_alu_rr(a, sf, o->a1 == 1 ? 0x09 : o->a1 == 2 ? 0x31 : 0x21, RAX, RCX);
            if (o->a1 == 3) x_flags_logic(x);
            g_st(x, o->rd, RAX, 0); break;
        }
        case K_MOVW: {
            if (o->a1 == 3) {
                g_ld(x, sf, RAX, o->rd, 0);
                x_mov_ri(a, RCX, sf ? o->imm2 : (o->imm2 & 0xFFFFFFFFull)); x_alu_rr(a, sf, 0x21, RAX, RCX);
                x_mov_ri(a, RCX, o->imm); x_alu_rr(a, sf, 0x09, RAX, RCX);
            } else x_mov_ri(a, RAX, o->imm);
            g_st(x, o->rd, RAX, 0); break;
        }
        case K_BF: {
            const uint64_t ones = sf ? ~0ull : 0xFFFFFFFFull;
            g_ld(x, sf, RAX, o->rn, 0);
            if (o->a1 == 0) x_mov_rr(a, sf, RDX, RAX);
            if (o->a2) x_sh_ri(a, sf, 1, RAX, o->a2);
            x_mov_ri(a, RCX, o->imm & o->imm2 & ones); x_alu_rr(a, sf, 0x21, RAX, RCX);
            if (o->a1 == 0) {
                x_sh_ri(a, sf, 5, RDX, o->a3); x_alu_ri(a, 0, 4, RDX, 1); x_neg(a, sf, RDX);
                x_mov_ri(a, RCX, (~o->imm2) & ones); x_alu_rr(a, sf, 0x21, RDX, RCX); x_alu_rr(a, sf, 0x09, RAX, RDX);
            }
            g_st(x, o->rd, RAX, 0); break;
        }
        case K_CSEL: {
            x_cond(x, o->a1);
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, sf, RCX, o->rm, 0);
            if (o->a2) x_not(a, sf, RCX);
            if (o->a3) x_alu_ri(a, sf, 0, RCX, 1);
            x_alu_rr(a, 0, 0x85, RDX, RDX); x_cmov(a, sf, CC_E, RAX, RCX);
            g_st(x, o->rd, RAX, 0); break;
        }
        case K_VLDST: case K_LDST: {
            const int vec = o->k == K_VLDST;
            const unsigned sz = o->a1, n = 1u << sz; const int store = o->a2 == 0;
            g_ld(x, 1, R11, o->rn, 1);
            switch (o->a3) {
            case 0: case 2: x_mov_rr(a, 1, RAX, R11); x_alu_ri(a, 1, 0, RAX, (int32_t)(int64_t)o->imm); break;
            case 1: x_mov_rr(a, 1, RAX, R11); break;
            default: {
                const int opt = (int)o->imm2, sh = (int)o->imm;
                if (opt == 2) g_ld(x, 0, RCX, o->rm, 0);
                else if (opt == 6) { if (o->rm == 31) x_alu_rr(a, 0, 0x31, RCX, RCX); else op_m(a, 0, 1, 0, 0x63, RCX, RBX, -1, 0, OFF_X(o->rm)); }
                else g_ld(x, 1, RCX, o->rm, 0);
                if (sh) x_sh_ri(a, 1, 4, RCX, sh);
                x_mov_rr(a, 1, RAX, R11); x_alu_rr(a, 1, 0x01, RAX, RCX); break;
            }
            }
            x_tlb(x, n, store);
            if (vec && sz == 4) {   /* 128-bit: movdqu through xmm0 */
                const int32_t vo = (int32_t)(offsetof(A64, vr) + 16u * o->rd);
                xb(a, 0xF3); if (store) { op_m(a, 0, 0, 1, 0x6F, 0, RBX, -1, 0, vo); xb(a, 0xF3); op_m(a, 0, 0, 1, 0x7F, 0, R8, -1, 0, 0); }
                else { op_m(a, 0, 0, 1, 0x6F, 0, R8, -1, 0, 0); xb(a, 0xF3); op_m(a, 0, 0, 1, 0x7F, 0, RBX, -1, 0, vo); }
            } else if (store) {
                if (vec) x_mov_rm(a, 1, RDX, RBX, (int32_t)(offsetof(A64, vr) + 16u * o->rd)); else g_ld(x, 1, RDX, o->rd, 0);
                if (sz == 0) op_m(a, 0, 0, 0, 0x88, RDX, R8, -1, 0, 0);
                else if (sz == 1) op_m(a, 1, 0, 0, 0x89, RDX, R8, -1, 0, 0);
                else op_m(a, 0, sz == 3, 0, 0x89, RDX, R8, -1, 0, 0);
            } else {
                if (o->a2 == 1) {
                    if (sz == 0) op_m(a, 0, 0, 1, 0xB6, RDX, R8, -1, 0, 0);
                    else if (sz == 1) op_m(a, 0, 0, 1, 0xB7, RDX, R8, -1, 0, 0);
                    else op_m(a, 0, sz == 3, 0, 0x8B, RDX, R8, -1, 0, 0);
                } else if (o->a2 == 2) {
                    if (sz == 0) op_m(a, 0, 1, 1, 0xBE, RDX, R8, -1, 0, 0);
                    else if (sz == 1) op_m(a, 0, 1, 1, 0xBF, RDX, R8, -1, 0, 0);
                    else op_m(a, 0, 1, 0, 0x63, RDX, R8, -1, 0, 0);
                } else {
                    if (sz == 0) op_m(a, 0, 0, 1, 0xBE, RDX, R8, -1, 0, 0);
                    else op_m(a, 0, 0, 1, 0xBF, RDX, R8, -1, 0, 0);
                }
                if (vec) { const int32_t vo = (int32_t)(offsetof(A64, vr) + 16u * o->rd); x_mov_mr(a, 1, RBX, vo, RDX); op_m(a, 0, 1, 0, 0xC7, 0, RBX, -1, 0, vo + 8); xd(a, 0); }
                else g_st(x, o->rd, RDX, 0);
            }
            if (o->a3 == 1 || o->a3 == 2) { x_alu_ri(a, 1, 0, R11, (int32_t)(int64_t)o->imm); g_st(x, o->rn, R11, 1); }
            break;
        }
        case K_LDP: {
            const unsigned sz = o->a1 == 2 ? 3 : 2, esz = 1u << sz; const int load = o->a2;
            g_ld(x, 1, R11, o->rn, 1);
            x_mov_rr(a, 1, RAX, R11); if (o->a3 != 1) x_alu_ri(a, 1, 0, RAX, (int32_t)(int64_t)o->imm);
            x_tlb(x, esz, !load); x_mov_rr(a, 1, RSI, R8);
            x_mov_rr(a, 1, RAX, R11); if (o->a3 != 1) x_alu_ri(a, 1, 0, RAX, (int32_t)(int64_t)o->imm);
            x_alu_ri(a, 1, 0, RAX, (int32_t)esz);
            x_tlb(x, esz, !load);
            if (load) {
                if (o->a1 == 1) { op_m(a, 0, 1, 0, 0x63, RDX, RSI, -1, 0, 0); op_m(a, 0, 1, 0, 0x63, RDI, R8, -1, 0, 0); }
                else { op_m(a, 0, sz == 3, 0, 0x8B, RDX, RSI, -1, 0, 0); op_m(a, 0, sz == 3, 0, 0x8B, RDI, R8, -1, 0, 0); }
                g_st(x, o->rd, RDX, 0); g_st(x, (int)o->imm2, RDI, 0);
            } else {
                g_ld(x, 1, RDX, o->rd, 0); g_ld(x, 1, RDI, (int)o->imm2, 0);
                op_m(a, 0, sz == 3, 0, 0x89, RDX, RSI, -1, 0, 0); op_m(a, 0, sz == 3, 0, 0x89, RDI, R8, -1, 0, 0);
            }
            if (o->a3 == 1 || o->a3 == 3) { x_alu_ri(a, 1, 0, R11, (int32_t)(int64_t)o->imm); g_st(x, o->rn, R11, 1); }
            break;
        }
        case K_B: if (!o->a1) { x_end_pc(x, o->imm, x->pend + 1 - x->pend); return a->err ? -1 : 0; } break;
        case K_BL:
            x_mov_ri(a, RAX, x->cur_ppc + 4); x_mov_mr(a, 1, RBX, OFF_X(30), RAX);
            if (!o->a1) { x_end_pc(x, o->imm, 1); return a->err ? -1 : 0; }
            break;
        case K_BCOND: {
            x_cond(x, o->a1); x_alu_rr(a, 0, 0x85, RDX, RDX); int jn = x_jcc8(a, CC_E);
            x_end_pc(x, o->imm, 1); x_patch8_here(a, jn); x_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_CBZ: {
            g_ld(x, sf, RAX, o->rd, 0); x_alu_rr(a, sf, 0x85, RAX, RAX);
            int jn = x_jcc8(a, o->a1 ? CC_E : CC_NE);   /* CBZ: taken when zero -> skip taken part when non-zero */
            x_end_pc(x, o->imm, 1); x_patch8_here(a, jn); x_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_TBZ: {
            g_ld(x, 1, RAX, o->rd, 0); x_bt_i(a, 1, 4, RAX, o->a2);
            int jn = x_jcc8(a, o->a1 ? CC_AE : CC_B);   /* TBZ: taken when bit clear -> skip when CF=1 */
            x_end_pc(x, o->imm, 1); x_patch8_here(a, jn); x_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_BR:
            if (x->cur_ppc == x->wpc[0] || x->cur_ppc == x->wpc[1] || x->cur_ppc == x->wpc[2] || x->cur_ppc == x->wpc[3]) goto gen_op;
            g_ld(x, 1, RAX, o->rn, 0);
            if (o->a1 == 2 && x->hk) {   /* diagnostic ring of RETs: ret_pc[ret_i & 511] = pc, ret_x0[..] = x0, ret_i++ */
                x_mov_rm(a, 0, RCX, RBX, (int32_t)offsetof(A64, ret_i)); x_alu_ri(a, 0, 4, RCX, 511);
                x_mov_ri(a, RDX, x->cur_ppc); op_m(a, 0, 1, 0, 0x89, RDX, RBX, RCX, 3, (int32_t)offsetof(A64, ret_pc));
                x_mov_rm(a, 1, RDX, RBX, OFF_X(0)); op_m(a, 0, 1, 0, 0x89, RDX, RBX, RCX, 3, (int32_t)offsetof(A64, ret_x0));
                op_m(a, 0, 0, 0, 0x83, 0, RBX, -1, 0, (int32_t)offsetof(A64, ret_i)); xb(a, 1);
            }
            if (o->a1 == 1) { x_mov_ri(a, RCX, x->cur_ppc + 4); x_mov_mr(a, 1, RBX, OFF_X(30), RCX); }
            x_mov_mr(a, 1, RBX, OFF_PC, RAX); x_flush_steps(x, 1);
            /* 0.4.759 inline cache: a hit lands in the successor's body (it checks the version and the step budget, like a direct link); a miss leaves to the dispatcher */
            x_mov_rr(a, 1, RCX, RAX); x_sh_ri(a, 1, 5, RCX, 2); x_alu_ri(a, 0, 4, RCX, 1023); x_sh_ri(a, 1, 4, RCX, 4);
            op_m(a, 0, 1, 0, 0x3B, RAX, RBX, RCX, 0, (int32_t)offsetof(A64, icb));
            { int jm = x_jcc8(a, CC_NE); op_m(a, 0, 1, 0, 0x8B, RCX, RBX, RCX, 0, (int32_t)offsetof(A64, icb) + 8); x_alu_rr(a, 1, 0x85, RCX, RCX); int jz = x_jcc8(a, CC_E); op_r(a, 0, 0, 0xFF, 4, RCX); x_patch8_here(a, jm); x_patch8_here(a, jz); }   /* an empty entry (body 0) is a miss */
            x_ret(x, 0); return a->err ? -1 : 0;
        case K_ADDX: {
            g_ld(x, 1, RCX, o->rm, 0);
            switch (o->a3) {
            case 0: op_r(a, 0, 1, 0xB6, RCX, RCX); break;
            case 1: op_r(a, 0, 1, 0xB7, RCX, RCX); break;
            case 2: x_mov_rr(a, 0, RCX, RCX); break;
            case 4: op_r(a, 1, 1, 0xBE, RCX, RCX); break;
            case 5: op_r(a, 1, 1, 0xBF, RCX, RCX); break;
            case 6: op_r(a, 1, 0, 0x63, RCX, RCX); break;
            default: break;
            }
            if (o->imm) x_sh_ri(a, 1, 4, RCX, (int)o->imm);
            g_ld(x, sf, RAX, o->rn, 1);
            x_alu_rr(a, sf, o->a1 ? 0x29 : 0x01, RAX, RCX);
            if (o->a2) x_flags_arith(x, o->a1);
            g_st(x, o->rd, RAX, !o->a2); break;
        }
        case K_CCMP: {
            x_cond(x, o->a3); x_alu_rr(a, 0, 0x85, RDX, RDX); int jz = x_jcc8(a, CC_E);
            g_ld(x, sf, RAX, o->rn, 0);
            if (o->imm) x_mov_ri(a, RCX, o->rm); else g_ld(x, sf, RCX, o->rm, 0);
            x_alu_rr(a, sf, o->a1 ? 0x39 : 0x01, RAX, RCX);
            x_flags_arith(x, o->a1);
            int je = x_jmp32(a); x_patch8_here(a, jz);
            x_movb_i(x, OFF_N, (o->a2 >> 3) & 1); x_movb_i(x, OFF_Z, (o->a2 >> 2) & 1); x_movb_i(x, OFF_C, (o->a2 >> 1) & 1); x_movb_i(x, OFF_V, o->a2 & 1);
            x_patch32(a, je, x_here(a)); break;
        }
        case K_SHV:
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, 0, RCX, o->rm, 0);
            op_r(a, sf, 0, 0xD3, o->a1 == 0 ? 4 : o->a1 == 1 ? 5 : o->a1 == 2 ? 7 : 1, RAX);   /* shl/shr/sar/ror rax,cl: the CPU masks cl to the operand size, as ARM does */
            g_st(x, o->rd, RAX, 0); break;
        case K_UN1:
            g_ld(x, sf, RAX, o->rn, 0);
            if (o->a1 == 4) {
                op_r(a, sf, 1, 0xBD, RCX, RAX); x_mov_ri(a, RDX, sf ? ~0ull : 0xFFFFFFFFull); x_cmov(a, sf, CC_E, RCX, RDX);
                x_mov_ri(a, RAX, sf ? 63 : 31); x_alu_rr(a, sf, 0x29, RAX, RCX);
            } else { xrex(a, sf, 0, -1, RAX, 0); xb(a, 0x0F); xb(a, 0xC8); }   /* bswap */
            g_st(x, o->rd, RAX, 0); break;
        case K_XPAC:   /* canonical pointer: bit 55 copied into bits 63..56 */
            g_ld(x, 1, RAX, o->rd, 0); x_sh_ri(a, 1, 4, RAX, 8); x_sh_ri(a, 1, 7, RAX, 8); g_st(x, o->rd, RAX, 0); break;
        case K_VLOG: {   /* AND BIC ORR ORN EOR on 128 (Q=1) or 64 bits (Q=0, upper half zeroed) */
            const int32_t ro = (int32_t)(offsetof(A64, vr) + 16u * o->rn), mo = (int32_t)(offsetof(A64, vr) + 16u * o->rm), dO = (int32_t)(offsetof(A64, vr) + 16u * o->rd);
            xb(a, 0xF3); op_m(a, 0, 0, 1, o->a2 ? 0x6F : 0x7E, 0, RBX, -1, 0, ro);      /* movdqu / movq xmm0,[rn] */
            xb(a, 0xF3); op_m(a, 0, 0, 1, o->a2 ? 0x6F : 0x7E, 1, RBX, -1, 0, mo);      /* xmm1,[rm] */
            if (o->a1 == 3) { xb(a, 0x66); op_r(a, 0, 1, 0x76, 2, 2); xb(a, 0x66); op_r(a, 0, 1, 0xEF, 1, 2); }   /* ORN: pcmpeqd xmm2,xmm2; pxor xmm1,xmm2 */
            if (o->a1 == 1) { xb(a, 0x66); op_r(a, 0, 1, 0xDF, 1, 0); xb(a, 0x66); op_r(a, 0, 1, 0x6F, 0, 1); }     /* BIC: pandn xmm1,xmm0 (= ~xmm1 & xmm0); movdqa xmm0,xmm1 */
            else { xb(a, 0x66); op_r(a, 0, 1, o->a1 == 0 ? 0xDB : o->a1 == 4 ? 0xEF : 0xEB, 0, 1); }                 /* pand / pxor / por xmm0,xmm1 */
            if (!o->a2) { xb(a, 0xF3); op_r(a, 0, 1, 0x7E, 0, 0); }                         /* Q=0: movq xmm0,xmm0 clears the upper half */
            xb(a, 0xF3); op_m(a, 0, 0, 1, 0x7F, 0, RBX, -1, 0, dO);                       /* movdqu [rd],xmm0 */
            break;
        }
        case K_FMOVG: {
            const int32_t vo = (int32_t)(offsetof(A64, vr) + 16u * (o->a1 ? o->rd : o->rn));
            if (!o->a1) { x_mov_rm(a, sf, RAX, RBX, vo); g_st(x, o->rd, RAX, 0); }      /* to general register */
            else { g_ld(x, sf, RAX, o->rn, 0); x_mov_mr(a, 1, RBX, vo, RAX); op_m(a, 0, 1, 0, 0xC7, 0, RBX, -1, 0, vo + 8); xd(a, 0); }
            break;
        }
        case K_MUL:
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, sf, RCX, o->rm, 0); op_r(a, sf, 1, 0xAF, RAX, RCX);
            g_ld(x, sf, RDX, o->a2, 0);
            if (o->a1) { x_alu_rr(a, sf, 0x29, RDX, RAX); x_mov_rr(a, sf, RAX, RDX); } else x_alu_rr(a, sf, 0x01, RAX, RDX);
            g_st(x, o->rd, RAX, 0); break;
        case K_MULH:
            g_ld(x, 1, RAX, o->rn, 0); g_ld(x, 1, RCX, o->rm, 0); op_r(a, 1, 0, 0xF7, o->a1 ? 4 : 5, RCX);
            g_st(x, o->rd, RDX, 0); break;
        case K_ADC:
            g_ld(x, sf, RAX, o->rn, 0); g_ld(x, sf, RCX, o->rm, 0);
            if (o->a1) x_not(a, sf, RCX);
            op_m(a, 0, 0, 1, 0xB6, RDX, RBX, -1, 0, OFF_C); xb(a, 0x80); xb(a, 0xC2); xb(a, 0xFF);   /* movzx edx,[c]; add dl,-1: CF = ARM C */
            x_alu_rr(a, sf, 0x11, RAX, RCX);
            if (o->a2) x_flags_arith(x, 0);
            g_st(x, o->rd, RAX, 0); break;
        default: gen_op: {   /* everything else: the interpreter's exec() */
            x_flush_steps(x, 0); x->pend = 0;
            x_mov_rr(a, 1, RDI, RBX); x_mov_ri(a, RSI, b->w[k]); x_mov_ri(a, RDX, x->cur_ppc);
            x_mov_ri(a, RAX, (uint64_t)(uintptr_t)&jn_gen); xb(a, 0xFF); xb(a, 0xD0);   /* call rax */
            x_alu_rr(a, 0, 0x85, RAX, RAX);
            if (k + 1 < n) { int jz = x_jcc8(a, CC_E); xb(a, 0x5B); xb(a, 0xC3); x_patch8_here(a, jz); }
            else { xb(a, 0x5B); xb(a, 0xC3); }   /* last op: eax = 0 completed / 1 stop / -1 fatal */
            continue;                              /* the helper already counted its step */
        }
        }
        for (int m = m0; m < x->nmiss; m++) x->miss[m].ret = x_here(a);   /* slow-path stubs rejoin here */
        x->pend++;
    }
    x_end_pc(x, b->fpc, 0);
    return a->err ? -1 : 0;
}
#endif
