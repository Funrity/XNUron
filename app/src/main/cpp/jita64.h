/* AArch64 native backend of the block cache (for phones and any other AArch64 host).
 *
 * Same contract as jitx86.h:  int fn(A64 *c)   returns 0 = completed (c->pc = successor), 1 = stopped, -1 = fatal.
 * The guest registers stay in the A64 structure (x19 = c). Because host and guest are the same ISA, most data-processing
 * instructions are re-encoded: the guest word is copied with Rd/Rn/Rm/Ra replaced by scratch registers that were loaded from the
 * structure (so SP/ZR rules of the guest are applied by us, never by the host), and the NZCV flags travel between the structure
 * (four byte fields n,z,c,v) and the host NZCV register with MSR/MRS. Memory accesses use an inline soft-TLB identical in
 * meaning to jitx86.h; a miss runs the single instruction through jn_gen() (the interpreter) and continues in the block. */
#if (defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))) || defined(JIT_A64_FORCE)
#define JIT_A64 1
#include <sys/mman.h>
#include <stddef.h>

typedef struct { uint32_t *p, *end, *base; int err; } JAA;

static inline void ae(JAA *a, uint32_t w) { if (a->p < a->end) *a->p++ = w; else a->err = 1; }
static inline int ahere(JAA *a) { return (int)(a->p - a->base); }

#define A_SP_OFF ((uint32_t)offsetof(A64, sp))
#define AO_X(r) ((uint32_t)(offsetof(A64, x) + 8u * (unsigned)(r)))
#define AO_PC ((uint32_t)offsetof(A64, pc))
#define AO_STEPS ((uint32_t)offsetof(A64, steps))
#define AO_N ((uint32_t)offsetof(A64, n))
#define AO_VER ((uint32_t)offsetof(A64, jit_ver))
#define AO_VERH ((uint32_t)offsetof(A64, jit_verh))
#define AO_LIM ((uint32_t)offsetof(A64, jit_lim))
#define AO_DN ((uint32_t)offsetof(A64, jit_dn))
#define AO_CUR ((uint32_t)offsetof(A64, jit_cur))
#define AO_HIST ((uint32_t)offsetof(A64, pc_hist))
#define AO_HISTI ((uint32_t)offsetof(A64, pc_hist_i))
#define AO_VR(r) ((uint32_t)(offsetof(A64, vr) + 16u * (unsigned)(r)))

/* condition codes (same numbering as the guest) */
enum { AC_EQ = 0, AC_NE, AC_CS, AC_CC, AC_MI, AC_PL, AC_VS, AC_VC, AC_HI, AC_LS, AC_GE, AC_LT, AC_GT, AC_LE, AC_AL };

/* ---- encoders -------------------------------------------------------------------------------------------------- */
static void a_movz(JAA *a, int rd, uint32_t imm, int hw) { ae(a, 0xD2800000u | (uint32_t)hw << 21 | (imm & 0xFFFF) << 5 | (uint32_t)rd); }
static void a_movk(JAA *a, int rd, uint32_t imm, int hw) { ae(a, 0xF2800000u | (uint32_t)hw << 21 | (imm & 0xFFFF) << 5 | (uint32_t)rd); }
static void a_movi(JAA *a, int rd, uint64_t v) {
    int first = 1;
    if (!v) { a_movz(a, rd, 0, 0); return; }
    for (int hw = 0; hw < 4; hw++) {
        uint32_t h = (uint32_t)(v >> (16 * hw)) & 0xFFFF;
        if (!h) continue;
        if (first) { a_movz(a, rd, h, hw); first = 0; } else a_movk(a, rd, h, hw);
    }
}
static void a_mov(JAA *a, int rd, int rm) { ae(a, 0xAA0003E0u | (uint32_t)rm << 16 | (uint32_t)rd); }
static void a_movw(JAA *a, int rd, int rm) { ae(a, 0x2A0003E0u | (uint32_t)rm << 16 | (uint32_t)rd); }
static void a_addi(JAA *a, int rd, int rn, uint32_t imm) { ae(a, 0x91000000u | (imm & 0xFFF) << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_subi(JAA *a, int rd, int rn, uint32_t imm) { ae(a, 0xD1000000u | (imm & 0xFFF) << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_subsi(JAA *a, int rd, int rn, uint32_t imm) { ae(a, 0xF1000000u | (imm & 0xFFF) << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_cmpi(JAA *a, int rn, uint32_t imm) { a_subsi(a, 31, rn, imm); }
static void a_cmpiw(JAA *a, int rn, uint32_t imm) { ae(a, 0x7100001Fu | (imm & 0xFFF) << 10 | (uint32_t)rn << 5); }
static void a_addr(JAA *a, int rd, int rn, int rm) { ae(a, 0x8B000000u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_subr(JAA *a, int rd, int rn, int rm) { ae(a, 0xCB000000u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_subsr(JAA *a, int rd, int rn, int rm) { ae(a, 0xEB000000u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_cmpr(JAA *a, int rn, int rm) { a_subsr(a, 31, rn, rm); }
static void a_orrr(JAA *a, int rd, int rn, int rm) { ae(a, 0xAA000000u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_orr_lsl(JAA *a, int rd, int rn, int rm, int sh) { ae(a, 0xAA000000u | (uint32_t)rm << 16 | (uint32_t)sh << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_ubfm(JAA *a, int rd, int rn, int immr, int imms) { ae(a, 0xD3400000u | (uint32_t)immr << 16 | (uint32_t)imms << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_sbfm(JAA *a, int rd, int rn, int immr, int imms) { ae(a, 0x93400000u | (uint32_t)immr << 16 | (uint32_t)imms << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void a_lsr(JAA *a, int rd, int rn, int n) { a_ubfm(a, rd, rn, n, 63); }
static void a_lsl(JAA *a, int rd, int rn, int n) { a_ubfm(a, rd, rn, (64 - n) & 63, 63 - n); }
static void a_asr(JAA *a, int rd, int rn, int n) { a_sbfm(a, rd, rn, n, 63); }
static void a_ubfxw(JAA *a, int rd, int rn, int lsb, int w) { ae(a, 0x53000000u | (uint32_t)lsb << 16 | (uint32_t)(lsb + w - 1) << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }   /* ubfx wd, wn */
static void a_msr_nzcv(JAA *a, int rt) { ae(a, 0xD51B4200u | (uint32_t)rt); }
static void a_mrs_nzcv(JAA *a, int rt) { ae(a, 0xD53B4200u | (uint32_t)rt); }
static void a_ret(JAA *a) { ae(a, 0xD65F03C0u); }
static void a_blr(JAA *a, int rn) { ae(a, 0xD63F0000u | (uint32_t)rn << 5); }

/* branches with a placeholder, patched later: the return value is the word index */
static int a_bcc(JAA *a, int cc) { int at = ahere(a); ae(a, 0x54000000u | (uint32_t)cc); return at; }
static int a_b(JAA *a) { int at = ahere(a); ae(a, 0x14000000u); return at; }
static int a_cbz(JAA *a, int sf, int rt, int nz) { int at = ahere(a); ae(a, (sf ? 0xB4000000u : 0x34000000u) | (nz ? 0x01000000u : 0) | (uint32_t)rt); return at; }
static int a_tbz(JAA *a, int rt, int bit, int nz) { int at = ahere(a); ae(a, 0x36000000u | (nz ? 0x01000000u : 0) | (uint32_t)(bit >> 5) << 31 | (uint32_t)(bit & 31) << 19 | (uint32_t)rt); return at; }
static void a_patch(JAA *a, int at, int target) {
    if (at < 0 || a->base + at >= a->end) return;
    uint32_t w = a->base[at]; int32_t d = target - at;
    if ((w & 0xFC000000u) == 0x14000000u || (w & 0xFC000000u) == 0x94000000u) w = (w & 0xFC000000u) | ((uint32_t)d & 0x3FFFFFFu);
    else if ((w & 0x7E000000u) == 0x34000000u) w = (w & ~(0x7FFFFu << 5)) | (((uint32_t)d & 0x7FFFFu) << 5);   /* cbz/cbnz */
    else if ((w & 0x7E000000u) == 0x36000000u) w = (w & ~(0x3FFFu << 5)) | (((uint32_t)d & 0x3FFFu) << 5);                                                           /* tbz/tbnz */
    else w = (w & ~(0x7FFFFu << 5)) | (((uint32_t)d & 0x7FFFFu) << 5);                                                                                              /* b.cond */
    a->base[at] = w;
}
static void a_patch_here(JAA *a, int at) { a_patch(a, at, ahere(a)); }

/* memory access to the structure through x19: size 0..3 = byte/half/word/dword, 4 = Q; load or store; the offset may be large */
static void a_mem(JAA *a, int size, int load, int rt, uint32_t off) {
    static const uint32_t ldu[5] = { 0x39400000u, 0x79400000u, 0xB9400000u, 0xF9400000u, 0x3DC00000u };
    static const uint32_t stu[5] = { 0x39000000u, 0x79000000u, 0xB9000000u, 0xF9000000u, 0x3D800000u };
    static const uint32_t ldr[5] = { 0x38606800u, 0x78606800u, 0xB8606800u, 0xF8606800u, 0x3CE06800u };
    static const uint32_t str[5] = { 0x38206800u, 0x78206800u, 0xB8206800u, 0xF8206800u, 0x3CA06800u };
    uint32_t sc = size == 4 ? 16u : 1u << size;
    if (off % sc == 0 && off / sc < 4096) ae(a, (load ? ldu[size] : stu[size]) | (off / sc) << 10 | 19u << 5 | (uint32_t)rt);
    else { a_movi(a, 17, off); ae(a, (load ? ldr[size] : str[size]) | 17u << 16 | 19u << 5 | (uint32_t)rt); }
}
static void a_ldrx(JAA *a, int rt, uint32_t off) { a_mem(a, 3, 1, rt, off); }
static void a_strx(JAA *a, int rt, uint32_t off) { a_mem(a, 3, 0, rt, off); }

static void a_addoff(JAA *a, int rd, uint32_t off) {   /* rd = x19 + off */
    if (off < 4096) a_addi(a, rd, 19, off); else { a_movi(a, 17, off); a_addr(a, rd, 19, 17); }
}
/* ---- block compiler state -------------------------------------------------------------------------------------- */
typedef struct { int at, ret; unsigned pend; uint32_t w; uint64_t ppc; } JAMiss;
typedef struct { int lit_at[4]; uint64_t lit_v[4]; int nlit; JAA a; const A64 *c; uint64_t pb; int mmu; unsigned pend; uint64_t cur_ppc; uint32_t cur_w; int hk; uint64_t wpc[4]; JAMiss miss[640]; int nmiss; int nw; uint64_t wlo[5], whi[5]; uint64_t tp[2]; int nl; int lk[2]; int ex[8]; int nex; int body; uint64_t *vc; } JA;

static void ga_ld(JA *x, int T, int r, int spok) {   /* guest register r into host register T */
    if (r == 31 && !spok) a_mov(&x->a, T, 31); else a_ldrx(&x->a, T, r == 31 ? A_SP_OFF : AO_X(r));
}
static void ga_st(JA *x, int r, int T, int spok) { if (r == 31 && !spok) return; a_strx(&x->a, T, r == 31 ? A_SP_OFF : AO_X(r)); }
/* the field value for a source operand in a ZR position: the zero register itself, otherwise the guest register loaded into T */
static int ga_src(JA *x, int T, int r) { if (r == 31) return 31; ga_ld(x, T, r, 0); return T; }

static void a_miss(JA *x, int kind, int a1, int a2) {   /* kind 0: b.cond a1; 1: cbnz w a1 ; unconditional b when kind 2 */
    if (x->nmiss >= 640) { x->a.err = 1; return; }
    int at = kind == 0 ? a_bcc(&x->a, a1) : kind == 1 ? a_cbz(&x->a, 0, a1, 1) : a_b(&x->a);
    (void)a2;
    x->miss[x->nmiss].at = at; x->miss[x->nmiss].pend = x->pend; x->miss[x->nmiss].ppc = x->cur_ppc; x->miss[x->nmiss].w = x->cur_w; x->miss[x->nmiss].ret = 0; x->nmiss++;
}
/* 0.4.762: a 64-bit constant (host pointer) loaded from a literal pool emitted after the block: one `ldr x,=lit` instead of up to four mov/movk */
static void a_ldlit(JA *x, int rt, uint64_t v) {
    if (x->nlit >= 4 || x->c->nolit) { a_movi(&x->a, rt, v); return; }
    x->lit_at[x->nlit] = ahere(&x->a); x->lit_v[x->nlit++] = v; ae(&x->a, 0x58000000u | (uint32_t)rt);
}
static void a_epilogue(JA *x, int code) {
    if (code == 0) a_movz(&x->a, 0, 0, 0); else a_movz(&x->a, 0, (uint32_t)code, 0);
    ae(&x->a, 0xA8C17BF3u);   /* ldp x19,x30,[sp],#16 */
    a_ret(&x->a);
}
static void a_flush_steps(JA *x, unsigned extra) {
    unsigned n = x->pend + extra;
    if (n) { a_ldrx(&x->a, 1, AO_STEPS); a_addi(&x->a, 1, 1, n); a_strx(&x->a, 1, AO_STEPS); }
}
static void a_end_pc(JA *x, uint64_t target, unsigned extra) {
    a_movi(&x->a, 0, target); a_strx(&x->a, 0, AO_PC); a_flush_steps(x, extra);
    /* the same successor slot the chain loop resolves (0 = branch target, 1 = fall-through); a direct link is a `b` patched to the successor's body */
    const int slot = ((x->nl & 1) && target == x->tp[0]) ? 0 : (((x->nl & 2) && target == x->tp[1]) ? 1 : -1);
    if (slot >= 0 && x->lk[slot] < 0 && x->nex < 6) { x->lk[slot] = a_b(&x->a); x->ex[x->nex++] = x->lk[slot]; }
    else a_epilogue(x, 0);
}
/* NZCV: structure bytes <-> host register */
static void a_load_flags(JA *x) {   /* host NZCV := guest n,z,c,v (four consecutive bytes holding 0/1) */
    JAA *a = &x->a;
    a_mem(a, 2, 1, 3, AO_N);                 /* ldr w3,[c,#n]: bytes n | z<<8 | c<<16 | v<<24 */
    a_lsl(a, 4, 3, 31); a_orr_lsl(a, 4, 4, 3, 22); a_orr_lsl(a, 4, 4, 3, 13); a_orr_lsl(a, 4, 4, 3, 4);
    ae(a, 0x92640c84u);                      /* and x4,x4,#0xf0000000 */
    a_msr_nzcv(a, 4);
}
static void a_save_flags(JA *x) {
    JAA *a = &x->a;
    a_mrs_nzcv(a, 2);
    a_ubfxw(a, 3, 2, 31, 1); a_mem(a, 0, 0, 3, AO_N);
    a_ubfxw(a, 3, 2, 30, 1); a_mem(a, 0, 0, 3, AO_N + 1);
    a_ubfxw(a, 3, 2, 29, 1); a_mem(a, 0, 0, 3, AO_N + 2);
    a_ubfxw(a, 3, 2, 28, 1); a_mem(a, 0, 0, 3, AO_N + 3);
}
/* guest word with its register fields replaced */
static uint32_t a_fields(uint32_t w, int rd, int rn, int rm) {
    if (rd >= 0) w = (w & ~0x1Fu) | (uint32_t)rd;
    if (rn >= 0) w = (w & ~(0x1Fu << 5)) | (uint32_t)rn << 5;
    if (rm >= 0) w = (w & ~(0x1Fu << 16)) | (uint32_t)rm << 16;
    return w;
}

/* rax-style input: x0 = guest virtual (or physical) address; result x8 = host pointer. Clobbers x1-x10, x16, x17. */
static void a_tlb(JA *x, unsigned n, int wr) {
    JAA *a = &x->a;
    if (x->mmu && !x->nw && !x->c->nofast) {   /* 0.4.760 fast path: tag compare + one add (see jitx86.h) */
        a_lsr(a, 1, 0, 12); a_ubfxw(a, 2, 1, 0, 8);
        a_movz(a, 3, 0x8000, 3); a_orrr(a, 3, 3, 1);                                                          /* tag = (va>>12) | 1<<63 */
        a_addoff(a, 4, (uint32_t)offsetof(A64, tlb_tag)); ae(a, 0xF8627885u);                               /* ldr x5,[x4,x2,lsl#3] */
        a_cmpr(a, 3, 5); a_miss(x, 0, AC_NE, 0);
        a_addoff(a, 4, wr ? (uint32_t)offsetof(A64, tlb_hw) : (uint32_t)offsetof(A64, tlb_hd)); ae(a, 0xF8627888u);   /* ldr x8,[x4,x2,lsl#3] */
        a_cmpi(a, 8, 0); a_miss(x, 0, AC_EQ, 0);                                                              /* 0 = slow path */
        if (n > 1) { a_ubfxw(a, 6, 0, 0, 12); a_cmpiw(a, 6, 0x1000 - n); a_miss(x, 0, AC_HI, 0); }          /* page crossing */
        a_addr(a, 8, 8, 0);
        return;
    }
    if (x->mmu) {
        a_asr(a, 1, 0, 55); a_addi(a, 1, 1, 1); a_cmpi(a, 1, 1); a_miss(x, 0, AC_HI, 0);                       /* bits 63..55 must agree */
        a_lsr(a, 1, 0, 12); a_ubfxw(a, 2, 1, 0, 8);
        a_movz(a, 3, 0x8000, 3); a_orrr(a, 3, 3, 1);                                                          /* tag = (v>>12) | 1<<63 */
        a_addoff(a, 4, (uint32_t)offsetof(A64, tlb_tag)); ae(a, 0xF8627885u);                               /* ldr x5,[x4,x2,lsl#3] */
        a_cmpr(a, 3, 5); a_miss(x, 0, AC_NE, 0);
        a_ubfxw(a, 6, 0, 0, 12);
        if (n > 1) { a_cmpiw(a, 6, 0x1000 - n); a_miss(x, 0, AC_HI, 0); }
        if (wr) {
            a_addoff(a, 7, (uint32_t)offsetof(A64, tlb_ro)); ae(a, 0x386268e7u);                            /* ldrb w7,[x7,x2] */
            int j1 = a_tbz(a, 7, 0, 0);                                                                       /* not read-only: fine */
            int j2 = a_tbz(a, 0, 55, 1);                                                                      /* user half (bit 55 set): fine */
            a_miss(x, 2, 0, 0);
            a_patch_here(a, j1); a_patch_here(a, j2);
        }
        a_addoff(a, 4, (uint32_t)offsetof(A64, tlb_pa)); ae(a, 0xF8627888u);                                /* ldr x8,[x4,x2,lsl#3] */
        a_orrr(a, 8, 8, 6);
    } else a_mov(a, 8, 0);
    a_ldrx(a, 9, (uint32_t)offsetof(A64, base)); a_subsr(a, 8, 8, 9); a_miss(x, 0, AC_CC, 0);                 /* o = pa - base, below: miss */
    a_ldrx(a, 9, (uint32_t)offsetof(A64, size)); a_subsi(a, 9, 9, n); a_miss(x, 0, AC_CC, 0);
    a_cmpr(a, 8, 9); a_miss(x, 0, AC_HI, 0);                                                                  /* o > size-n */
    if (x->nw) {
        a_ldrx(a, 9, (uint32_t)offsetof(A64, base)); a_addr(a, 9, 9, 8);
        for (int k = 0; k < x->nw; k++) {
            a_movi(a, 10, x->whi[k]); a_cmpr(a, 9, 10); int sk = a_bcc(a, AC_CS);
            a_addi(a, 1, 9, n); a_movi(a, 10, x->wlo[k]); a_cmpr(a, 1, 10); a_miss(x, 0, AC_HI, 0);
            a_patch_here(a, sk);
        }
    }
    a_ldrx(a, 9, (uint32_t)offsetof(A64, mem)); a_addr(a, 8, 8, 9);
    if (wr) {   /* a page that holds compiled blocks: the interpreter does the store (it bumps the page version) */
        a_subr(a, 10, 8, 9); a_lsr(a, 10, 10, 12);
        a_ldrx(a, 16, (uint32_t)offsetof(A64, jit_cp));
        ae(a, 0x786a7a01u);                                                                                   /* ldrh w1,[x16,x10,lsl#1] */
        a_miss(x, 1, 1, 0);
        if (n > 1) {   /* the last byte may sit on a code page even when the first does not (the interpreter checks both pages) */
            a_addi(a, 10, 8, n - 1); a_subr(a, 10, 10, 9); a_lsr(a, 10, 10, 12);
            ae(a, 0x786a7a01u); a_miss(x, 1, 1, 0);
        }
    }
}

/* host register field for a guest source: ZR stays ZR (or SP is loaded when spok), anything else is loaded into T */
static int ga_in(JA *x, int T, int r, int spok) {
    if (r == 31 && !spok) return 31;
    ga_ld(x, T, r, 1); return T;
}
static const uint32_t A_LD[3][5] = { { 0x39400000u, 0x79400000u, 0xB9400000u, 0xF9400000u, 0 }, { 0, 0, 0xB9800000u, 0, 0 }, { 0x39800000u, 0x79800000u, 0xB9800000u, 0, 0 } };
static int jn_gen(A64 *c, uint32_t w, uint64_t ppc);

/* the generic data-processing re-encode: sources into x1,x2,x3, result in x0 */
static void ga_dp(JA *x, uint32_t w, int use_rn, int rn_sp, int use_rm, int use_rd_in, int rd_sp, int store) {
    const int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    int hrn = -1, hrm = -1, hrd = (rd == 31 && !rd_sp) ? 31 : 0;
    if (use_rd_in && hrd == 0) ga_ld(x, 0, rd, 1);
    if (use_rn) hrn = ga_in(x, 1, rn, rn_sp);
    if (use_rm) hrm = ga_in(x, 2, rm, 0);
    ae(&x->a, a_fields(w, hrd, hrn, hrm));
    if (store && hrd == 0) ga_st(x, rd, 0, 1);
}
static void ga_save_if(JA *x, int cond) { if (cond) a_save_flags(x); }

static void ga_ldst_addr(JA *x, const JOp *o) {   /* x0 = effective address, x11 = base register value */
    JAA *a = &x->a;
    ga_ld(x, 11, o->rn, 1);
    switch (o->a3) {
    case 0: case 2:
        if ((int64_t)o->imm == 0) a_mov(a, 0, 11);
        else if ((int64_t)o->imm > 0 && (int64_t)o->imm < 4096) a_addi(a, 0, 11, (uint32_t)o->imm);
        else if ((int64_t)o->imm < 0 && (int64_t)o->imm > -4096) a_subi(a, 0, 11, (uint32_t)(-(int64_t)o->imm));
        else { a_movi(a, 12, o->imm); a_addr(a, 0, 11, 12); }
        break;
    case 1: a_mov(a, 0, 11); break;
    default: {
        const int opt = (int)o->imm2, sh = (int)o->imm;
        if (o->rm == 31) a_movz(a, 12, 0, 0);
        else {
            ga_ld(x, 12, o->rm, 0);
            if (opt == 2) a_movw(a, 12, 12);                 /* uxtw */
            else if (opt == 6) a_sbfm(a, 12, 12, 0, 31);     /* sxtw */
        }
        if (sh) a_lsl(a, 12, 12, sh);
        a_addr(a, 0, 11, 12); break;
    }
    }
}
static void a_wb(JA *x, const JOp *o) { { /* x11 += imm, written back to rn (sp allowed) */
    JAA *a = &x->a; int64_t d = (int64_t)o->imm;
    if (d >= 0 && d < 4096) a_addi(a, 11, 11, (uint32_t)d); else if (d < 0 && d > -4096) a_subi(a, 11, 11, (uint32_t)-d); else { a_movi(a, 12, o->imm); a_addr(a, 11, 11, 12); }
    ga_st(x, o->rn, 11, 1); } }
/* leave with pc = target (x0 is free) */
static int ja_emit(JA *x, const JBlk *b, unsigned n) {
    JAA *a = &x->a;
    ae(a, 0xA9BF7BF3u); a_mov(a, 19, 0);   /* stp x19,x30,[sp,#-16]!; mov x19,x0 */
    x->nlit = 0; x->body = ahere(a);
    /* body = where direct links land: the checks the chain loop makes between blocks, done here. A failed check leaves with pc already = this block's pc. */
    a_ldlit(x, 1, (uint64_t)(uintptr_t)x->vc); ae(a, 0xF9400021u);   /* ldr x1,[x1] */
    a_ldrx(a, 2, (b->pc >> 63) ? AO_VERH : AO_VER); a_cmpr(a, 1, 2); x->ex[x->nex++] = a_bcc(a, AC_NE);
    a_ldrx(a, 1, AO_STEPS); a_movi(a, 3, n); a_addr(a, 1, 1, 3); a_ldrx(a, 2, AO_LIM); a_cmpr(a, 1, 2); x->ex[x->nex++] = a_bcc(a, AC_HI);   /* steps + n <= jit_lim */
    if (!x->c->nohist) {   /* 0.4.762: nohist (default; XN_PCHIST=1 turns it off) drops the per-block diagnostics (block counter + pc history ring) */
    a_ldrx(a, 1, AO_DN); a_addi(a, 1, 1, 1); a_strx(a, 1, AO_DN);                                                                          /* jit_dn++ */
    a_mem(a, 2, 1, 1, AO_HISTI); a_addi(a, 2, 1, 1); a_mem(a, 2, 0, 2, AO_HISTI); ae(a, 0x12002C21u);                                       /* w1 = i; i++ ; and w1,w1,#4095 */
    a_movi(a, 3, b->pc); a_addoff(a, 4, AO_HIST); ae(a, 0xF8217883u);                                                           /* str x3,[x4,x1,lsl#3] */
    }
    a_ldlit(x, 1, (uint64_t)(uintptr_t)b); a_strx(a, 1, AO_CUR);                                                                          /* jit_cur = this block */
    for (unsigned k = 0; k < n; k++) {
        const JOp *o = &b->op[k];
        const uint32_t w = b->w[k];
        const int sf = o->sf;
        x->cur_ppc = x->pb + b->po[k]; x->cur_w = w;
        const int m0 = x->nmiss;
        switch (o->k) {
        case K_NOP: break;
        case K_ADR: a_movi(a, 0, o->imm); ga_st(x, o->rd, 0, 0); break;
        case K_ADDI: ga_dp(x, w, 1, 1, 0, 0, !o->a2, 1); ga_save_if(x, o->a2); break;
        case K_ADDR: ga_dp(x, w, 1, 0, 1, 0, 0, 1); ga_save_if(x, o->a2); break;
        case K_ADDX: ga_dp(x, w, 1, 1, 1, 0, !o->a2, 1); ga_save_if(x, o->a2); break;
        case K_LOGI: ga_dp(x, w, 1, 0, 0, 0, o->a1 != 3, 1); ga_save_if(x, o->a1 == 3); break;
        case K_LOGR: ga_dp(x, w, 1, 0, 1, 0, 0, 1); ga_save_if(x, o->a1 == 3); break;
        case K_MOVW: ga_dp(x, w, 0, 0, 0, o->a1 == 3, 0, 1); break;
        case K_BF: ga_dp(x, w, 1, 0, 0, 1, 0, 1); break;
        case K_SHV: ga_dp(x, w, 1, 0, 1, 0, 0, 1); break;
        case K_UN1: ga_dp(x, w, 1, 0, 0, 0, 0, 1); break;
        case K_CSEL: a_load_flags(x); ga_dp(x, w, 1, 0, 1, 0, 0, 1); break;
        case K_ADC: a_load_flags(x); ga_dp(x, w, 1, 0, 1, 0, 0, 1); ga_save_if(x, o->a2); break;
        case K_MULH: ga_dp(x, w, 1, 0, 1, 0, 0, 1); break;
        case K_MUL: {
            const int ra = (w >> 10) & 31;
            int hra = ga_in(x, 3, ra, 0);
            const int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            int hrn = ga_in(x, 1, rn, 0), hrm = ga_in(x, 2, rm, 0), hrd = rd == 31 ? 31 : 0;
            ae(a, (a_fields(w, hrd, hrn, hrm) & ~(0x1Fu << 10)) | (uint32_t)hra << 10);
            if (hrd == 0) ga_st(x, rd, 0, 0);
            break;
        }
        case K_CCMP: {
            a_load_flags(x);
            const int rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            int hrn = ga_in(x, 1, rn, 0), hrm = -1;
            if (!((w >> 11) & 1)) hrm = ga_in(x, 2, rm, 0);
            ae(a, a_fields(w, -1, hrn, hrm));
            a_save_flags(x);
            break;
        }
        case K_XPAC: ga_ld(x, 0, o->rd, 0); a_lsl(a, 0, 0, 8); a_asr(a, 0, 0, 8); ga_st(x, o->rd, 0, 0); break;
        case K_VLDST: case K_LDST: {
            const int vec = o->k == K_VLDST;
            const unsigned sz = o->a1, nb = sz == 4 ? 16u : 1u << sz; const int store = o->a2 == 0;
            ga_ldst_addr(x, o);
            a_tlb(x, nb, store);
            if (vec) {
                const uint32_t vo = AO_VR(o->rd);
                if (sz == 4) {
                    if (store) { a_mem(a, 4, 1, 0, vo); ae(a, 0x3D800100u); }          /* ldr q0,[c,vo]; str q0,[x8] */
                    else { ae(a, 0x3DC00100u); a_mem(a, 4, 0, 0, vo); }              /* ldr q0,[x8]; str q0,[c,vo] */
                } else if (store) {
                    a_ldrx(a, 13, vo);
                    ae(a, (sz == 0 ? 0x39000000u : sz == 1 ? 0x79000000u : sz == 2 ? 0xB9000000u : 0xF9000000u) | 8u << 5 | 13u);
                } else {
                    ae(a, (sz == 0 ? 0x39400000u : sz == 1 ? 0x79400000u : sz == 2 ? 0xB9400000u : 0xF9400000u) | 8u << 5 | 13u);
                    a_strx(a, 13, vo); a_movz(a, 14, 0, 0); a_strx(a, 14, vo + 8);
                }
            } else if (store) {
                ga_ld(x, 13, o->rd, 0);
                ae(a, (sz == 0 ? 0x39000000u : sz == 1 ? 0x79000000u : sz == 2 ? 0xB9000000u : 0xF9000000u) | 8u << 5 | 13u);
            } else {
                uint32_t op;
                if (o->a2 == 1) op = A_LD[0][sz];
                else if (o->a2 == 2) op = sz == 2 ? 0xB9800000u : sz == 0 ? 0x39800000u : 0x79800000u;
                else op = sz == 0 ? 0x39C00000u : 0x79C00000u;
                ae(a, op | 8u << 5 | 13u);
                ga_st(x, o->rd, 13, 0);
            }
            if (o->a3 == 1 || o->a3 == 2) a_wb(x, o);
            break;
        }
        case K_LDP: {
            const unsigned sz = o->a1 == 2 ? 3 : 2, esz = 1u << sz; const int load = o->a2;
            ga_ld(x, 11, o->rn, 1);
            { JOp t = *o; t.a3 = o->a3 == 1 ? 1 : 0; ga_ldst_addr(x, &t); }   /* x0 = first address (post-index: the base itself) */
            a_mov(a, 15, 0);                                                    /* keep it: the second access is at +esz */
            a_tlb(x, esz, !load); a_mov(a, 14, 8);                              /* x14 = host pointer of the first */
            a_addi(a, 0, 15, esz);
            a_tlb(x, esz, !load);                                               /* x8 = host pointer of the second */
            if (load) {
                if (o->a1 == 1) { ae(a, 0xB98001CDu); ae(a, 0xB980010Eu); }      /* ldrsw x13,[x14]; ldrsw x14,[x8] */
                else if (sz == 3) { ae(a, 0xF94001CDu); ae(a, 0xF940010Eu); }   /* ldr x13,[x14]; ldr x14,[x8] */
                else { ae(a, 0xB94001CDu); ae(a, 0xB940010Eu); }                /* ldr w13,[x14]; ldr w14,[x8] */
                ga_st(x, o->rd, 13, 0); ga_st(x, (int)o->imm2, 14, 0);
            } else {
                ga_ld(x, 13, o->rd, 0); ga_ld(x, 12, (int)o->imm2, 0);
                ae(a, (sz == 3 ? 0xF90001CDu : 0xB90001CDu));                    /* str x13/w13,[x14] */
                ae(a, (sz == 3 ? 0xF900010Cu : 0xB900010Cu));                    /* str x12/w12,[x8] */
            }
            if (o->a3 == 1 || o->a3 == 3) a_wb(x, o);
            break;
        }
        case K_B: if (!o->a1) { a_end_pc(x, o->imm, 1); return a->err ? -1 : 0; } break;
        case K_BL:
            a_movi(a, 0, x->cur_ppc + 4); a_strx(a, 0, AO_X(30));
            if (!o->a1) { a_end_pc(x, o->imm, 1); return a->err ? -1 : 0; }
            break;
        case K_BCOND: {
            if (o->a1 >= 14) { a_end_pc(x, o->imm, 1); return a->err ? -1 : 0; }
            a_load_flags(x);
            int jn = a_bcc(a, o->a1 ^ 1);
            a_end_pc(x, o->imm, 1); a_patch_here(a, jn); a_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_CBZ: {
            ga_ld(x, 0, o->rd, 0);
            int jn = a_cbz(a, sf, 0, !o->a1);                    /* skip the taken part when the branch is not taken */
            a_end_pc(x, o->imm, 1); a_patch_here(a, jn); a_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_TBZ: {
            ga_ld(x, 0, o->rd, 0);
            int jn = a_tbz(a, 0, o->a2, !o->a1);
            a_end_pc(x, o->imm, 1); a_patch_here(a, jn); a_end_pc(x, x->cur_ppc + 4, 1); return a->err ? -1 : 0;
        }
        case K_BR:
            if (x->cur_ppc == x->wpc[0] || x->cur_ppc == x->wpc[1] || x->cur_ppc == x->wpc[2] || x->cur_ppc == x->wpc[3]) goto gen_op;
            ga_ld(x, 0, o->rn, 0);
            if (o->a1 == 2 && x->hk) {   /* diagnostic ring of RETs */
                a_mem(a, 2, 1, 6, (uint32_t)offsetof(A64, ret_i));
                ae(a, 0x120020C1u);                                                /* and w1,w6,#511 */
                a_addoff(a, 4, (uint32_t)offsetof(A64, ret_pc)); a_movi(a, 2, x->cur_ppc); ae(a, 0xF8217882u);   /* str x2,[x4,x1,lsl#3] */
                a_addoff(a, 5, (uint32_t)offsetof(A64, ret_x0)); a_ldrx(a, 3, AO_X(0)); ae(a, 0xF82178A3u);       /* str x3,[x5,x1,lsl#3] */
                a_addi(a, 6, 6, 1); a_mem(a, 2, 0, 6, (uint32_t)offsetof(A64, ret_i));
            }
            if (o->a1 == 1) { a_movi(a, 1, x->cur_ppc + 4); a_strx(a, 1, AO_X(30)); }
            a_strx(a, 0, AO_PC); a_flush_steps(x, 1);
            /* 0.4.759 inline cache (see jitx86.h): hit = branch into the successor's body */
            ae(a, 0xD342FC01u); ae(a, 0x92402421u);                 /* lsr x1,x0,#2 ; and x1,x1,#1023 */
            a_addoff(a, 2, (uint32_t)offsetof(A64, icb)); ae(a, 0x8B011042u);   /* add x2,x2,x1,lsl#4 */
            ae(a, 0xA9401043u); ae(a, 0xEB00007Fu);                 /* ldp x3,x4,[x2] ; cmp x3,x0 */
            { int jm = a_bcc(a, 1); int jz = a_cbz(a, 1, 4, 0); ae(a, 0xD61F0080u); a_patch_here(a, jm); a_patch_here(a, jz); }   /* b.ne miss ; cbz x4,miss (empty entry) ; br x4 */
            a_epilogue(x, 0); return a->err ? -1 : 0;
        default: gen_op: {   /* everything else: the interpreter's exec() */
            a_flush_steps(x, 0); x->pend = 0;
            a_mov(a, 0, 19); a_movi(a, 1, w); a_movi(a, 2, x->cur_ppc);
            a_movi(a, 16, (uint64_t)(uintptr_t)&jn_gen); a_blr(a, 16);
            if (k + 1 < n) { int jz = a_cbz(a, 0, 0, 0); ae(a, 0xA8C17BF3u); a_ret(a); a_patch_here(a, jz); }
            else { ae(a, 0xA8C17BF3u); a_ret(a); }
            continue;
        }
        }
        for (int m = m0; m < x->nmiss; m++) x->miss[m].ret = ahere(a);
        x->pend++;
    }
    a_end_pc(x, b->fpc, 0);
    return a->err ? -1 : 0;
}

/* ---- executable memory: three ways, probed and logged (Android may forbid some of them) ------------------------------
 * mode 0: one RWX mapping        mode 2: memfd mapped twice (RW for writing, RX for running)        mode 1: RW mapping flipped to RX with mprotect
 * XN_JIT_MODE=0|1|2 forces one (tests); otherwise the first that works in the order 0, 2, 1. The report goes to ja_report. */
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/syscall.h>
static char ja_report[320];
static int ja_choose(void);
const char *a64_jit_probe_report(void) { ja_choose(); return ja_report; }
typedef int (*ja_pfn)(void);
static int ja_run_test(void *rw, void *rx) {   /* mov w0,#42; ret */
    uint32_t *p = (uint32_t *)rw; p[0] = 0x52800540u; p[1] = 0xD65F03C0u;
    __builtin___clear_cache((char *)rw, (char *)rw + 8); if (rx != rw) __builtin___clear_cache((char *)rx, (char *)rx + 8);
#ifndef __aarch64__
    return 1;   /* forced offline build on another host: the code is only inspected, never run */
#endif
    return ((ja_pfn)(void *)rx)() == 42;
}
static int ja_memfd(size_t cap, uint8_t **w, uint8_t **x, int *err) {
    int fd = (int)syscall(SYS_memfd_create, "xn-jit", 0);
    if (fd < 0) { *err = errno; return -1; }
    if (ftruncate(fd, (off_t)cap) != 0) { *err = errno; close(fd); return -2; }
    void *mw = mmap(NULL, cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mw == MAP_FAILED) { *err = errno; close(fd); return -3; }
    void *mx = mmap(NULL, cap, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (mx == MAP_FAILED) { *err = errno; munmap(mw, cap); close(fd); return -4; }
    close(fd); *w = mw; *x = mx; return 0;
}
/* status of one mode on a small buffer: 0 = works, otherwise a short code */
static int ja_probe_mode(int mode, int *err) {
    const size_t cap = 65536; *err = 0;
    if (mode == 0) {
        void *m = mmap(NULL, cap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { *err = errno; return 1; }
        int ok = ja_run_test(m, m); munmap(m, cap); return ok ? 0 : 2;
    }
    if (mode == 1) {
        void *m = mmap(NULL, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { *err = errno; return 1; }
        uint32_t *p = (uint32_t *)m; p[0] = 0x52800540u; p[1] = 0xD65F03C0u; __builtin___clear_cache((char *)m, (char *)m + 8);
        if (mprotect(m, cap, PROT_READ | PROT_EXEC) != 0) { *err = errno; munmap(m, cap); return 3; }
        int ok = ((ja_pfn)(void *)m)() == 42; munmap(m, cap); return ok ? 0 : 2;
    }
    uint8_t *w = NULL, *x = NULL; int r = ja_memfd(cap, &w, &x, err);
    if (r) return 4 - r;   /* 5.. = memfd_create / ftruncate / mmap RW / mmap RX */
    int ok = ja_run_test(w, x); munmap(w, cap); munmap(x, cap); return ok ? 0 : 2;
}
static int ja_st[3], ja_er[3], ja_mode = -2;
static int ja_choose(void) {   /* probes once, builds the report, returns the mode (-1: none) */
    if (ja_mode != -2) return ja_mode;
    const char *f = getenv("XN_JIT_MODE"); int mode = -1;
    for (int m = 0; m < 3; m++) ja_st[m] = ja_probe_mode(m, &ja_er[m]);
    const int order[3] = { 0, 2, 1 };
    if (f && *f >= '0' && *f <= '2') { mode = *f - '0'; if (ja_st[mode]) mode = -1; }
    else for (int k = 0; k < 3; k++) if (!ja_st[order[k]]) { mode = order[k]; break; }
    snprintf(ja_report, sizeof ja_report, "[jit-mem] RWX mmap: %s(errno %d); memfd RW+RX alias: %s(errno %d); RW then mprotect(RX): %s(errno %d); chosen mode: %s",
             ja_st[0] ? "FAIL " : "ok", ja_er[0], ja_st[2] ? "FAIL " : "ok", ja_er[2], ja_st[1] ? "FAIL " : "ok", ja_er[1], mode < 0 ? "none, C block engine" : mode == 0 ? "RWX" : mode == 2 ? "memfd dual mapping" : "RW<->RX mprotect");
    return ja_mode = mode;
}
static int ja_alloc(JitSt *j) {
    int mode = ja_choose();
    if (mode < 0) return -1;
    if (mode == 0) { void *m = mmap(NULL, j->ccap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return -1; j->cbuf = m; }
    else if (mode == 1) { void *m = mmap(NULL, j->ccap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return -1; j->cbuf = m; if (mprotect(m, j->ccap, PROT_READ | PROT_EXEC)) return -1; }
    else { int e; if (ja_memfd(j->ccap, &j->cwbuf, &j->cbuf, &e)) return -1; }
    j->cmode = mode; return 0;
}
/* mode 1: make the span that a compile may write (64 KB + a page after cpos) writable (rw=1) or executable again (rw=0) */
static int ja_rw(JitSt *j, int rw) {
    size_t a = j->cpos & ~(size_t)4095, e = a + 65536 + 8192; if (e > j->ccap) e = j->ccap;
    return mprotect(j->cbuf + a, e - a, rw ? (PROT_READ | PROT_WRITE) : (PROT_READ | PROT_EXEC));
}
#endif
