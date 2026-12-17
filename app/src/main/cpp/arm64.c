/* XNUron ARM64 core - see arm64.h for scope and limits. */
#include "arm64.h"
static int rt_rd(A64 *c, uint64_t a, uint64_t *out);
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define M32 0xFFFFFFFFull

/* ---------------------------------------------------------------- helpers */

static int fatal(A64 *c, const char *m, uint64_t v) {
    if (!c->fault)
        snprintf(c->err, sizeof c->err, "%s (value 0x%llx) at pc=0x%llx", m,
                 (unsigned long long)v, (unsigned long long)c->pc);
    c->fault = 1;
    return -1;
}

static uint64_t ones(unsigned n) { return n >= 64 ? ~0ull : ((1ull << n) - 1); }
static int64_t sx(uint64_t v, int bits) {
    uint64_t m = 1ull << (bits - 1);
    v &= ones(bits);
    return (int64_t)((v ^ m) - m);
}
static uint64_t ror_w(uint64_t v, unsigned r, unsigned w) {
    v &= ones(w);
    if (!r) return v;
    return ((v >> r) | (v << (w - r))) & ones(w);
}

static uint64_t R(A64 *c, int r, bool sp) { return r == 31 ? (sp ? c->sp : 0) : c->x[r]; }
static void W(A64 *c, int r, uint64_t v, bool sp) {
    if (r == 31) { if (sp) c->sp = v; return; }
    c->x[r] = v;
}

static uint64_t umulh(uint64_t a, uint64_t b) {
    uint64_t a0 = a & M32, a1 = a >> 32, b0 = b & M32, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & M32) + (p10 & M32);
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}
static uint64_t smulh(uint64_t a, uint64_t b) {
    uint64_t r = umulh(a, b);
    if ((int64_t)a < 0) r -= b;
    if ((int64_t)b < 0) r -= a;
    return r;
}

/* ------------------------------------------------------------ time / IRQ */

uint64_t a64_counter(const A64 *c) { return c->steps + c->cnt_skip; }
void a64_advance_time(A64 *c, uint64_t t) { c->cnt_skip += t; }

static bool timer_asserted(const A64 *c) {
    return (c->cntv_ctl & 1) && a64_counter(c) >= c->cntv_cval;
}
bool a64_irq_asserted(const A64 *c) {
    return c->irq_line || (!(c->cntv_ctl & 2) && timer_asserted(c));
}
/* MODELLED (0.4.33): the EL1 physical timer (CNTP) is delivered as a FIQ, as on Apple SoCs (the kernel's decrementer). Real hardware
   gates this with Apple-specific registers; here only the architectural enable/mask bits of CNTP_CTL_EL0 count. */
static bool fiq_asserted(const A64 *c) {
    return (c->cntp_ctl & 3) == 1 && a64_counter(c) >= c->cntp_cval;
}
static uint64_t timer_wait_ticks(const A64 *c) {      /* ticks until the nearest enabled, unmasked timer fires (0 = none) */
    uint64_t now = a64_counter(c), best = 0;
    if ((c->cntv_ctl & 3) == 1) best = c->cntv_cval > now ? c->cntv_cval - now : 1;
    if ((c->cntp_ctl & 3) == 1) { uint64_t d = c->cntp_cval > now ? c->cntp_cval - now : 1; if (!best || d < best) best = d; }
    return best;
}

/* ------------------------------------------------------- stack / EL state */

static int sp_idx(const A64 *c) { return (c->el == 0 || !c->spsel) ? 0 : 1; }
static void set_el_sp(A64 *c, int el, int spsel) {
    c->sp_bank[sp_idx(c)] = c->sp;
    c->el = el; c->spsel = spsel;
    c->sp = c->sp_bank[sp_idx(c)];
}
static uint64_t pstate_pack(const A64 *c) {
    uint64_t s = ((uint64_t)c->n << 31) | ((uint64_t)c->z << 30) |
                 ((uint64_t)c->c << 29) | ((uint64_t)c->v << 28) |
                 ((uint64_t)c->daif << 6);
    s |= (uint64_t)c->el << 2;
    if (c->el == 1 && c->spsel) s |= 1;
    if (c->pan) s |= 1ull << 22;
    return s;
}

/* Take an exception to EL1.  kind: 0 sync, 1 IRQ.  Always returns 1. */
static int fatal(A64 *c, const char *msg, uint64_t val);
static bool peek64(A64 *c, uint64_t va, uint64_t *out);
static int take_exc(A64 *c, int kind, uint32_t esr, uint64_t ret_pc) {
    if (c->mode == A64_MODE_SYSTEM && c->el == 1 && c->exc_count && ret_pc >= c->vbar_el1 && ret_pc < c->vbar_el1 + 0x800) {
        char m[300];
        snprintf(m, sizeof m, "exception inside the exception vector itself (the handler at 0x%llx faulted again: new ESR=0x%x FAR=0x%llx; first exception ESR_EL1=0x%llx FAR_EL1=0x%llx; sp=0x%llx) - endless loop avoided. Cause of first exception: %s",
                 (unsigned long long)ret_pc, esr, (unsigned long long)c->far_el1, (unsigned long long)c->esr_el1, (unsigned long long)c->far_el1, (unsigned long long)c->sp,
                 c->trap_note[0] ? c->trap_note : "see ESR_EL1");
        return fatal(c, m, esr);
    }
    if (c->mode == A64_MODE_SYSTEM && kind == 0) {          /* synchronous exceptions only: interrupts are legitimately frequent */
        if ((esr >> 26) == 0x15) { if ((int)c->x[16] == 1 && c->fsck_ttbr && (c->ttbr0_el1 == c->fsck_ttbr || c->fsck_ttbr == ~0ull) && c->x[0] == 8 && !getenv("XN_NOFSCKOK")) { static int nf; if (nf++ < 4) fprintf(stderr, "[fsck] MODELLED: raw-device reader (fsck_hfs on the APFS container) exits 0 instead of 8\n"); c->x[0] = 0; c->fsck_ttbr = (c->fsck_ttbr == ~0ull) ? 0 : ~0ull; }   /* 0.4.802 MODELLED: the reader, then its wrapper/parent (next exit(8)) */ if (c->svc_n < 96) { c->svc_nr[c->svc_n] = (uint32_t)c->x[16]; c->svc_pc[c->svc_n] = ret_pc; } c->svl_nr[c->svc_n & 4095] = (uint32_t)c->x[16]; c->svl_pc[c->svc_n & 4095] = ret_pc; c->svl_x0[c->svc_n & 4095] = c->x[0]; c->svl_x1[c->svc_n & 4095] = c->x[1]; c->svl_x2[c->svc_n & 4095] = c->x[2]; c->svl_x3[c->svc_n & 4095] = c->x[3]; c->svl_ret[c->svc_n & 4095] = ~0ull - 1; c->svl_ttbr[c->svc_n & 4095] = c->ttbr0_el1; c->svc_pend = c->svc_n + 1; if (((int)c->x[16] == 4 || (int)c->x[16] == 397) && (c->x[0] == 1 || c->x[0] == 2) && c->x[2] > 0) { unsigned wi = c->wr_n++ & 511; uint64_t nb = c->x[2] > 128 ? 128 : c->x[2]; unsigned k = 0; for (uint64_t o = 0; o < nb; o += 8) { uint64_t w; if (!peek64(c, c->x[1] + o, &w)) break; for (int q = 0; q < 8 && o + q < nb; q++) c->wr_txt[wi][k++] = (char)(w >> (8 * q)); } c->wr_txt[wi][k] = 0; c->wr_ttbr[wi] = c->ttbr0_el1; c->wr_fd[wi] = (unsigned)c->x[0]; }   /* 0.4.406: what user processes write to the console */
        c->svc_pend = c->svc_n + 1; { unsigned si = c->svc_n & 4095; for (int q = 0; q < 12; q++) c->svl_str[si][q] = 0; int sn = (int)c->x[16]; uint64_t pa0 = (sn == 244 || sn == 397 || sn == 4) ? c->x[1] : (sn == 59) ? c->x[0] : c->x[0]; if (sn == 5 || sn == 338 || sn == 189 || sn == 244 || sn == 59 || sn == -31 || ((sn == 397 || sn == 4) && c->x[0] >= 1 && c->x[0] <= 3)) for (int q = 0; q < 12; q++) { uint64_t w; if (!peek64(c, pa0 + 8u * (uint64_t)q, &w)) break; c->svl_str[si][q] = w; } if ((sn == 397 || sn == 4) && c->x[0] >= 1 && c->x[0] <= 3 && c->gw_n < 3000 && c->svl_str[si][0]) { char pb[97]; memcpy(pb, c->svl_str[si], 96); pb[96] = 0; for (int z = 0; z < 96; z++) if (pb[z] && (pb[z] < 32 || pb[z] > 126)) pb[z] = '?'; if (strlen(pb) > 3 && !strstr(pb, "launchd")) { c->gw_n++; fprintf(stderr, "[gw] %s\n", pb); } } } c->svc_n++; }   /* 0.4.451: 96-byte paths, + posix_spawn(244, path in x1) / execve(59) */
        if ((esr >> 26) == 0x20 || (esr >> 26) == 0x24) { unsigned q = c->el0l_n++ & 7; c->el0l[q].esr = esr; c->el0l[q].elr = ret_pc; c->el0l[q].far = c->far_el1; c->el0l[q].steps = c->steps; c->el0l[q].x0 = c->x[0]; c->el0l[q].x1 = c->x[1]; c->el0l[q].sp0 = c->sp; c->el0l[q].ttbr = c->ttbr0_el1; }
        if ((esr >> 26) == 0x24 && c->cov_len) { if (!c->ex_seen) c->ex_seen = (uint8_t *)calloc(c->cov_len / 32 + 1, 1); else memset(c->ex_seen, 0, c->cov_len / 32 + 1); c->ex_n = 0; c->ex_far = c->far_el1; c->ex_thr = c->tpidr_el1; c->ex_ri = 0; }   /* 0.4.397: new fault excursion: forget the first-call set */
        if ((esr >> 26) == 0x20 || (esr >> 26) == 0x24) { c->el0_last_ttbr = c->ttbr0_el1; memcpy(c->el0r.x, c->x, sizeof c->el0r.x); c->el0r.codeva = (ret_pc & ~15ull) - 16; c->el0r.tp0 = c->tpidr_el0; c->el0r.tp1 = c->tpidr_el1; c->el0r.tpro = c->tpidrro_el0; c->el0r.sp = c->sp; c->el0r.frn = 0; { uint64_t fp = c->x[29]; while (c->el0r.frn < 12 && fp) { uint64_t nfp, lr; if (!peek64(c, fp, &nfp) || !peek64(c, fp + 8, &lr)) break; c->el0r.fr[c->el0r.frn][0] = fp; c->el0r.fr[c->el0r.frn][1] = lr; c->el0r.frn++; if (nfp <= fp) break; fp = nfp; } } for (int q = 0; q < 24; q++) if (!peek64(c, c->sp + 8u * (uint64_t)q, &c->el0r.stk[q])) c->el0r.stk[q] = 0xdead; c->el0r.ok = 1; for (int q = 0; q < 8; q++) if (!peek64(c, c->el0r.codeva + 8u * (uint64_t)q, &c->el0r.code[q])) { c->el0r.ok = 0; break; } }
        if (((esr >> 26) == 0x20 || (esr >> 26) == 0x24) && c->exc_el0_n < 12) { unsigned q = c->exc_el0_n++; c->exc_el0[q].esr = esr; c->exc_el0[q].elr = ret_pc; c->exc_el0[q].far = c->far_el1; c->exc_el0[q].steps = c->steps; c->exc_el0[q].x0 = c->x[0]; c->exc_el0[q].x1 = c->x[1]; c->exc_el0[q].sp0 = c->sp; }
        { unsigned q = c->exc_ring_n++ & 7; c->exc_ring[q].esr = kind == 0 ? esr : 0; c->exc_ring[q].elr = ret_pc; c->exc_ring[q].far = c->far_el1; c->exc_ring[q].steps = c->steps; c->exc_ring[q].lr = c->x[30]; { uint64_t fp = c->x[29]; for (int k = 0; k < 6; k++) { uint64_t nl = 0, nf = 0; c->exc_ring[q].bt[k] = 0; if (!fp || (fp & 7) || rt_rd(c, fp + 8, &nl) || rt_rd(c, fp, &nf)) break; c->exc_ring[q].bt[k] = nl; fp = nf; } } }   /* 0.4.773: last 8 exceptions (+ FP chain) */
        if (c->exc_first_n < 8) {
            int k = c->exc_first_n++;
            if (!c->exc0_valid && (esr >> 26) == 0x00) {   /* 0.4.355: capture the first EC=0 (undefined-instruction) exception = the kernel's panic trap (earlier: the first exception that is not a kernel-VA translation fault) */  c->exc0_k = k; memcpy(c->exc0_x, c->x, sizeof c->exc0_x); c->exc0_sp = c->sp; c->exc0_valid = true; for (int r = 0; r < 8; r++) { c->exc0_qok[r] = 0; if (c->x[r] >= 0xffffffe000000000ull && !(c->x[r] & 7)) { int ok = 1; for (int q = 0; q < 16; q++) if (!peek64(c, c->x[r] + 8u * (uint64_t)q, &c->exc0_q[r][q])) { ok = 0; break; } c->exc0_qok[r] = (uint8_t)ok; } } { unsigned na = c->acc_i < A64_ACC_HIST ? c->acc_i : A64_ACC_HIST; c->exc0_acc_n = na; for (unsigned q = 0; q < na; q++) c->exc0_acc[q] = c->acc[(c->acc_i - na + q) % A64_ACC_HIST]; } { uint64_t fp = c->x[29]; c->exc0_chain_n = 0; while (c->exc0_chain_n < 8 && fp) { uint64_t nfp, lr; if (!peek64(c, fp, &nfp) || !peek64(c, fp + 8, &lr)) break; c->exc0_chain[c->exc0_chain_n][0] = fp; c->exc0_chain[c->exc0_chain_n][1] = lr; c->exc0_chain_n++; if (nfp <= fp) break; fp = nfp; } } { unsigned n = c->pc_hist_i < 48 ? c->pc_hist_i : 48; c->exc0_pcn = n; for (unsigned q = 0; q < n; q++) c->exc0_pc[q] = c->pc_hist[(c->pc_hist_i - n + q) % A64_PC_HIST]; } }
            c->exc_first[k].esr = kind == 0 ? esr : 0; c->exc_first[k].kind = kind; c->exc_first[k].elr = ret_pc; c->exc_first[k].far = c->far_el1; c->exc_first[k].steps = c->steps;
        }
        if (c->steps - c->exc_last_step < 400) c->exc_burst++; else c->exc_burst = 0;
        c->exc_last_step = c->steps;
        if (c->exc_burst >= 6) {
            char m[300];
            snprintf(m, sizeof m, "exception storm: 6 exceptions in a row, each within 400 instructions of the previous one (last ESR=0x%x ELR=0x%llx FAR=0x%llx, sp=0x%llx). Cause of the first exception: %s",
                     esr, (unsigned long long)ret_pc, (unsigned long long)c->far_el1, (unsigned long long)c->sp, c->trap_note[0] ? c->trap_note : "see 'first exceptions' below");
            return fatal(c, m, esr);
        }
    }
    uint64_t off;
    if (c->el == 0) off = 0x400;
    else off = c->spsel ? 0x200 : 0x000;
    off += (uint64_t)kind * 0x80;
    c->spsr_el1 = pstate_pack(c);
    c->pan = !(c->sctlr_el1 & (1ull << 23));         /* SCTLR_EL1.SPAN = 0: PAN is set on exception entry */
    c->elr_el1 = ret_pc;
    if (kind == 0) c->esr_el1 = esr;
    set_el_sp(c, 1, 1);
    c->daif = 0xF;
    c->excl_valid = false;
    c->pc = c->vbar_el1 + off;
    c->exc_count++;
    return 1;
}

enum { EC_UNKNOWN = 0x00, EC_SYSREG = 0x18, EC_SVC = 0x15, EC_IABT_LOW = 0x20, EC_IABT = 0x21,
       EC_PCALIGN = 0x22, EC_DABT_LOW = 0x24, EC_DABT = 0x25, EC_BRK = 0x3C };
#define ESR(ec, iss) (((uint32_t)(ec) << 26) | (1u << 25) | ((uint32_t)(iss) & 0x1FFFFFFu))

/* Guest-visible failure: exception in system mode, fatal emulator fault in user mode. */
static int undef(A64 *c, uint32_t insn) {
    if (c->mode == A64_MODE_SYSTEM) return take_exc(c, 0, ESR(EC_UNKNOWN, 0), c->pc);
    return fatal(c, "undefined/unsupported instruction", insn);
}
static int abort_data(A64 *c, uint64_t addr, bool wr, unsigned fsc) {
    if (c->mode != A64_MODE_SYSTEM)
        return fatal(c, wr ? "store to unmapped address" : "load from unmapped address", addr);
    c->far_el1 = addr;
    return take_exc(c, 0, ESR(c->el ? EC_DABT : EC_DABT_LOW, (fsc & 0x3F) | (wr ? 1u << 6 : 0)), c->pc);
}

/* ----------------------------------------------------------------- memory */

/* ------------------------------------------------------------------ MMU
 * Stage-1 translation for EL1&0 with 4K/16K/64K granules, TTBR0/TTBR1, T0SZ/T1SZ, TBI, table/block/page
 * descriptors, access flag (hardware update when TCR_EL1.HA, otherwise an access-flag fault).
 * NOT implemented: permission checks (AP/XN/PXN/PAN are ignored, which also sidesteps Apple's APRR re-meaning of
 * those bits), APTable/XNTable, ASIDs (the TLB is flushed on TTBR writes), 52-bit addressing, stage 2, MTE.
 * Fault status codes follow the architecture: 0x04|level translation, 0x08|level access flag, 0x00|level address size. */
static uint8_t *ptr(A64 *c, uint64_t a, uint64_t n);
#define MMU_ON(c) ((c)->mode == A64_MODE_SYSTEM && ((c)->sctlr_el1 & 1))

static void tlb_flush_u(A64 *c) { c->pf_flush++; c->jit_ver++; if (c->nosplit) c->jit_verh++; memset(c->tlb_tag, 0, sizeof c->tlb_tag); c->if_valid = false; }   /* only user-half (TTBR0) translations may have changed: kernel-half block links stay valid */
static void tlb_flush(A64 *c) { tlb_flush_u(c); c->jit_verh++; }
static inline uint64_t *jit_vp(A64 *c, uint64_t pc) { return (pc >> 63) ? &c->jit_verh : &c->jit_ver; }

__attribute__((noinline)) static int walk(A64 *c, uint64_t va, uint64_t *pa, bool update, uint8_t *ro) {
    uint64_t tcr = c->tcr_el1;
    int sel = (int)((va >> 55) & 1);
    int tsz = (int)(sel ? (tcr >> 16) & 63 : tcr & 63);
    int tg = (int)(sel ? (tcr >> 30) & 3 : (tcr >> 14) & 3);
    int g = sel ? (tg == 1 ? 14 : tg == 2 ? 12 : tg == 3 ? 16 : 0) : (tg == 0 ? 12 : tg == 1 ? 16 : tg == 2 ? 14 : 0);
    bool epd = (tcr >> (sel ? 23 : 7)) & 1, tbi = (tcr >> (sel ? 38 : 37)) & 1;
    uint64_t ttbr = sel ? c->ttbr1_el1 : c->ttbr0_el1;
    int ia = 64 - tsz;
    if (!g || epd || ia < 16 || ia > 48) return 0x04;
    uint64_t hi = tbi ? 0x00FFFFFFFFFFFFFFull : ~0ull;
    uint64_t top = (va & hi) >> ia, tmask = hi >> ia;
    if (top != (sel ? tmask : 0)) return 0x04;                       /* not canonical for this half */
    int bpl = g - 3, levels = (ia - g + bpl - 1) / bpl, start = 4 - levels;
    int sbits = ia - g - (levels - 1) * bpl;
    int tb = sbits + 3; if (tb < 6) tb = 6;
    uint64_t tbl = (ttbr & 0x0000FFFFFFFFFFFEull) & ~((1ull << tb) - 1);
    for (int lvl = start; lvl <= 3; lvl++) {
        int shift = g + (3 - lvl) * bpl;
        uint64_t idx = (va >> shift) & ((1ull << (lvl == start ? sbits : bpl)) - 1);
        uint8_t *p = ptr(c, tbl + idx * 8, 8);
        if (!p) return 0x00 | lvl;
        uint64_t d; memcpy(&d, p, 8);
        if (!(d & 1)) return 0x04 | lvl;
        bool table = (d >> 1) & 1;
        if (lvl < 3 && table) { tbl = d & 0x0000FFFFFFFFFFFFull & ~((1ull << g) - 1); continue; }
        if (lvl == 3) { if (!table) return 0x04 | lvl; }
        else if (!(g == 12 ? (lvl == 1 || lvl == 2) : lvl == 2)) return 0x04 | lvl;
        if (!(d & (1ull << 10))) {
            if (!((tcr >> 39) & 1)) return 0x08 | lvl;
            if (update) { d |= 1ull << 10; memcpy(p, &d, 8); }
        }
        if (ro) *ro = (uint8_t)(((d >> 7) & 1) | (lvl << 1));   /* AP[2]: read-only (0.4.394) */
        uint64_t oa = d & 0x0000FFFFFFFFFFFFull & ~((1ull << shift) - 1);
        *pa = oa | (va & ((1ull << shift) - 1));
        return -1;
    }
    return 0x04;
}

/* a page now holds compiled blocks: no native store may take the fast path into it (0.4.760) */
static void tlb_hw_drop(A64 *c, const uint8_t *page) {
    for (unsigned i = 0; i < 256; i++) {
        if (!c->tlb_hw[i] || !(c->tlb_tag[i] >> 63)) continue;
        const uint64_t vp = (c->tlb_tag[i] & ((1ull << 52) - 1)) << 12;
        if ((uint8_t *)(uintptr_t)(c->tlb_hw[i] + vp) == page) c->tlb_hw[i] = 0;
    }
}
/* -1 = translated, otherwise the fault status code */
static int xlate(A64 *c, uint64_t va, uint64_t *pa) {
    uint64_t tcr = c->tcr_el1;
    uint64_t v = va;
    if (((va >> 55) & 1) ? ((tcr >> 38) & 1) : ((tcr >> 37) & 1)) v = ((va >> 55) & 1) ? (va | 0xFF00000000000000ull) : (va & 0x00FFFFFFFFFFFFFFull);
    unsigned slot = (unsigned)((v >> 12) & 255);
    uint64_t tag = (v >> 12) | (1ull << 63);
    if (c->tlb_tag[slot] == tag) { c->pf_hit++; *pa = c->tlb_pa[slot] | (v & 0xFFF); c->last_ro = c->tlb_ro[slot]; return -1; }
    c->pf_miss++;
    uint64_t out; uint8_t ro = 0; int f = walk(c, v, &out, true, &ro);
    if (f >= 0) return f;
    c->last_ro = ro; c->tlb_ro[slot] = ro;
    c->tlb_tag[slot] = tag; c->tlb_pa[slot] = out & ~0xFFFull;
    c->tlb_hd[slot] = c->tlb_hw[slot] = 0;
    { const uint64_t pg = out & ~0xFFFull;   /* 0.4.760: native fast path = one tag compare and one add */
      if (!c->mw_any && c->size >= 0x1000 && pg >= c->base && pg - c->base <= c->size - 0x1000) {
          const uint64_t hd = (uint64_t)(uintptr_t)(c->mem + (pg - c->base)) - (v & ~0xFFFull);
          if (hd) { c->tlb_hd[slot] = hd; if (!((ro & 1) && !((va >> 55) & 1)) && !(c->jit_cp && c->jit_cp[(pg - c->base) >> 12])) c->tlb_hw[slot] = hd; }
      } }
    *pa = out; return -1;
}

/* Debug: human-readable page-table walk for the panic report (no side effects). */
void a64_walk_trace(A64 *c, uint64_t va, char *out, size_t cap) {
    size_t n = 0;
#define P(...) do { if (n < cap) n += (size_t)snprintf(out + n, cap - n, __VA_ARGS__); } while (0)
    uint64_t tcr = c->tcr_el1;
    int sel = (int)((va >> 55) & 1);
    int tsz = (int)(sel ? (tcr >> 16) & 63 : tcr & 63);
    int tg = (int)(sel ? (tcr >> 30) & 3 : (tcr >> 14) & 3);
    int g = sel ? (tg == 1 ? 14 : tg == 2 ? 12 : tg == 3 ? 16 : 0) : (tg == 0 ? 12 : tg == 1 ? 16 : tg == 2 ? 14 : 0);
    uint64_t ttbr = sel ? c->ttbr1_el1 : c->ttbr0_el1;
    int ia = 64 - tsz;
    if (!g || ia < 16 || ia > 48) { P("walk of 0x%llx: unusable TCR (granule/size)", (unsigned long long)va); out[cap - 1] = 0; return; }
    int bpl = g - 3, levels = (ia - g + bpl - 1) / bpl, start = 4 - levels, sbits = ia - g - (levels - 1) * bpl;
    int tb = sbits + 3; if (tb < 6) tb = 6;
    uint64_t tbl = (ttbr & 0x0000FFFFFFFFFFFEull) & ~((1ull << tb) - 1);
    P("walk of 0x%llx via TTBR%d: %dK granule, %d-bit VA, start level %d, root table 0x%llx (%d entries)", (unsigned long long)va, sel, 1 << (g - 10), ia, start, (unsigned long long)tbl, 1 << sbits);
    for (int lvl = start; lvl <= 3; lvl++) {
        int shift = g + (3 - lvl) * bpl;
        uint64_t idx = (va >> shift) & ((1ull << (lvl == start ? sbits : bpl)) - 1);
        uint8_t *p = ptr(c, tbl + idx * 8, 8);
        if (!p) { P("; L%d[%llu] at 0x%llx is outside RAM", lvl, (unsigned long long)idx, (unsigned long long)(tbl + idx * 8)); break; }
        uint64_t d; memcpy(&d, p, 8);
        P("; L%d[%llu]=0x%llx", lvl, (unsigned long long)idx, (unsigned long long)d);
        if (!(d & 1)) { P(" (invalid)"); break; }
        if (lvl < 3 && ((d >> 1) & 1)) { tbl = d & 0x0000FFFFFFFFFFFFull & ~((1ull << g) - 1); continue; }
        P(" (%s)", lvl == 3 ? "page" : "block"); break;
    }
    out[cap - 1] = 0;
#undef P
}

int a64_virt_to_phys(A64 *c, uint64_t va, uint64_t *pa) {
    if (!MMU_ON(c)) { *pa = va; return 0; }
    uint64_t tcr = c->tcr_el1, v = va;
    if (((va >> 55) & 1) ? ((tcr >> 38) & 1) : ((tcr >> 37) & 1)) v = ((va >> 55) & 1) ? (va | 0xFF00000000000000ull) : (va & 0x00FFFFFFFFFFFFFFull);
    return walk(c, v, pa, false, NULL) < 0 ? 0 : -1;
}

static uint8_t *ptr(A64 *c, uint64_t a, uint64_t n) {
    if (a < c->base) return NULL;
    uint64_t o = a - c->base;
    if (o > c->size || n > c->size - o) return NULL;
    return c->mem + o;
}

/* 0.4.79 diagnostic: DeviceTree-property-name probe. Names are compared by FNV-1a hash (collisions are practically irrelevant for a diagnostic). */
static uint32_t nm_fnv(const char *s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h ? h : 1; }
void a64_nm_add_dt_name(A64 *c, const char *name) {
    uint32_t h = nm_fnv(name); unsigned k = h & 16383;
    for (unsigned t = 0; t < 16384; t++, k = (k + 1) & 16383) { if (c->nm_dth[k] == h) break; if (!c->nm_dth[k]) { c->nm_dth[k] = h; break; } }
    c->nm_on = 1;
}
static int nm_has(const uint32_t *tab, unsigned mask, uint32_t h) { unsigned k = h & mask; for (unsigned t = 0; t <= mask; t++, k = (k + 1) & mask) { if (tab[k] == h) return 1; if (!tab[k]) return 0; } return 0; }
static void nm_probe(A64 *c, uint64_t va, uint64_t pc) {
    if (MMU_ON(c) && (va >> 40) != 0xffffffull) return;   /* kernel virtual addresses only (physical when the MMU is off) */
    int inimg = c->cov && va - c->cov_base < c->cov_len;
    if (inimg) { unsigned k = (unsigned)((va >> 2) & 4095); for (unsigned t = 0; t < 4096; t++, k = (k + 1) & 4095) { if (c->nm_seenp[k] == va) return; if (!c->nm_seenp[k]) { c->nm_seenp[k] = va; break; } } }
    if (!inimg) return;   /* 0.4.80: only literal strings of the kernel image; copies on the stack/heap were all memcpy noise in log 0.4.79 */
    uint64_t pa; if (a64_virt_to_phys(c, va, &pa)) return;
    uint64_t room = 4096 - (pa & 0xfff); if (room > 47) room = 47;
    uint8_t *p = ptr(c, pa, room); if (!p) return;
    char b[48]; unsigned n = 0, mark = 0;
    while (n < room && p[n]) { unsigned char ch = p[n]; if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '#' || ch == ',' || ch == '.' || ch == '_' || ch == '-')) return; if (ch == '-' || ch == '#') mark = 1; if (ch == ',' || ch == '.') return; b[n] = (char)ch; n++; }
    if (n < 4 || n >= 40 || n == room || !mark || !((b[0] >= 'a' && b[0] <= 'z') || b[0] == '#')) return;
    b[n] = 0; uint32_t h = nm_fnv(b);
    if (nm_has(c->nm_evh, 8191, h)) return;
    { unsigned k = h & 8191; for (unsigned t = 0; t < 8192; t++, k = (k + 1) & 8191) if (!c->nm_evh[k]) { c->nm_evh[k] = h; break; } }
    if (nm_has(c->nm_dth, 16383, h)) return;
    if (c->nm_n < 256) { memcpy(c->nm[c->nm_n], b, n + 1); c->nm_pc[c->nm_n] = pc; c->nm_n++; }
}
static const A64Dev *find_dev(const A64 *c, uint64_t a, unsigned n) {
    for (int k = 0; k < c->ndev; k++) {
        const A64Dev *d = &c->devs[k];
        if (a >= d->base && a - d->base <= d->size && n <= d->size - (a - d->base)) return d;
    }
    return NULL;
}

/* 0 ok, 1 exception taken, -1 fatal */
static inline void acc_rec(A64 *c, uint64_t va, int sz, uint64_t v, int wr) {
    struct A64Acc *e = &c->acc[c->acc_i++ % A64_ACC_HIST];
    e->pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; e->va = va; e->val = v; e->wr = (uint8_t)wr; e->sz = (uint8_t)(1u << sz);
}
static bool peek64(A64 *c, uint64_t va, uint64_t *out);
static void bh_rec(A64 *c, uint64_t a, int sz, uint64_t v, int wr) {
    if (!c->bh_hi || a + (1u << sz) <= c->bh_lo || a >= c->bh_hi || c->bh_n >= 64) return;
    if (!wr && a != c->bh_lo) return;                       /* loads: only the first word (the free-list link) */
    uint64_t pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST];
    for (unsigned q = 0; q < 4 && q < c->bh_n; q++) { unsigned p = c->bh_n - 1 - q; if (c->bh[p].pc == pc && c->bh[p].lr == c->x[30] && c->bh[p].wr == wr) return; }   /* same loop (up to 4 pcs), same caller */
    unsigned k = c->bh_n++; uint64_t l2 = 0; peek64(c, c->x[29] + 8, &l2);
    c->bh[k].steps = c->steps; c->bh[k].pc = pc; c->bh[k].lr = c->x[30]; c->bh[k].lr2 = l2; c->bh[k].off = a - c->bh_lo; c->bh[k].val = v; c->bh[k].sz = (uint8_t)(1u << sz); c->bh[k].wr = (uint8_t)wr;
}
static void watch_rec(A64 *c, uint64_t a, int sz, uint64_t v, int wr) {
    bh_rec(c, a, sz, v, wr);
    if (!c->watch_hi || a + (1u << sz) <= c->watch_lo || a >= c->watch_hi || c->watch_n >= 24) return;
    unsigned k = c->watch_n++;
    c->watch[k].pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; c->watch[k].addr = a; c->watch[k].val = v; c->watch[k].wr = (uint8_t)wr; c->watch[k].sz = (uint8_t)(1u << sz);
}
static void swb_rec(A64 *c, uint64_t a, int sz, uint64_t v) {
    for (int i = 0; i < 2; i++) {
        if (!c->swb[i].hi || a + (1u << sz) <= c->swb[i].lo || a >= c->swb[i].hi || c->swb[i].n >= 8) continue;
        unsigned k = c->swb[i].n++;
        c->swb[i].e[k].pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; c->swb[i].e[k].addr = a; c->swb[i].e[k].val = v; c->swb[i].e[k].sz = (uint8_t)(1u << sz);
    }
}
static void sw_rec(A64 *c, uint64_t a, int sz, uint64_t v) {
    swb_rec(c, a, sz, v);
    if (!c->sw_hi || a + (1u << sz) <= c->sw_lo || a >= c->sw_hi || c->sw_n >= 16) return;
    unsigned k = c->sw_n++;
    c->sw[k].pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; c->sw[k].addr = a; c->sw[k].val = v; c->sw[k].sz = (uint8_t)(1u << sz);
    if (k < 4) memcpy(c->sw_x[k], c->x, sizeof c->sw_x[k]);
}

/* fixed-size host loads/stores (a variable-size memcpy is a libc call through the PLT: it was ~15% of the run time) */
static inline uint64_t jld(const uint8_t *p, unsigned sz) {
    switch (sz) { case 0: return *p; case 1: { uint16_t v; memcpy(&v, p, 2); return v; } case 2: { uint32_t v; memcpy(&v, p, 4); return v; } default: { uint64_t v; memcpy(&v, p, 8); return v; } }
}
static inline void jst(uint8_t *p, unsigned sz, uint64_t v) {
    switch (sz) { case 0: *p = (uint8_t)v; break; case 1: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; } case 2: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; } default: memcpy(p, &v, 8); break; }
}

/* 0.4.720: a guest store into a RAM page that holds compiled blocks bumps that page's version (its blocks are re-validated against memory at their next entry). Returns 1 if the page held code. */
static inline int jit_store_chk(A64 *c, const uint8_t *p, unsigned n) {
    if (__builtin_expect(c->jit_cp != NULL, 0)) {
        size_t a = (size_t)(p - c->mem) >> 12, z = (size_t)(p + n - 1 - c->mem) >> 12;
        if (c->jit_cp[a] | c->jit_cp[z]) {
            uint16_t v;
            if (c->jit_cp[a]) { v = (uint16_t)(c->jit_cp[a] + 1); c->jit_cp[a] = v ? v : 1; }
            if (z != a && c->jit_cp[z]) { v = (uint16_t)(c->jit_cp[z] + 1); c->jit_cp[z] = v ? v : 1; }
            c->jit_smc++; c->jit_ver++; c->jit_verh++;   /* direct block links carry the version: code changed */
            return 1;
        }
    }
    return 0;
}

static int ld(A64 *c, uint64_t a, int sz, uint64_t *out) {
    uint64_t va = a;
    if (MMU_ON(c)) {
        unsigned n = 1u << sz;
        if ((a & 0xFFF) + n > 0x1000) {                       /* crosses a page: translate each byte */
            uint64_t v = 0;
            for (unsigned k = 0; k < n; k++) { uint64_t b; int r = ld(c, a + k, 0, &b); if (r) return r; v |= b << (8 * k); }
            *out = v; return 0;
        }
        int f = xlate(c, a, &a);
        if (f >= 0) return abort_data(c, va, false, (unsigned)f);
    }
    uint8_t *p = ptr(c, a, 1u << sz);
    if (p) {
        uint64_t v = jld(p, (unsigned)sz);   /* host is little-endian */
        if (__builtin_expect(c->mw_any, 0)) watch_rec(c, a, sz, v, 0); acc_rec(c, va, sz, v, 0);
        *out = v;
        return 0;
    }
    const A64Dev *d = find_dev(c, a, 1u << sz);
    if (d && d->read) { *out = d->read(d->ud, a - d->base, 1u << sz) & ones(8u << sz); return 0; }
    if (!c->xab_n++) { c->xab_pa = a; c->xab_w = 0; }
    return abort_data(c, va, false, 0x10);                   /* external abort: nothing there */
}
static bool peek64(A64 *c, uint64_t va, uint64_t *out) {
    uint64_t pa = va;
    if (MMU_ON(c)) { if (xlate(c, va, &pa) >= 0) return false; }
    uint8_t *p = ptr(c, pa, 8); if (!p) return false;
    memcpy(out, p, 8); return true;
}
static int st(A64 *c, uint64_t a, int sz, uint64_t v) {
    uint64_t va = a;
    if (MMU_ON(c)) {
        unsigned n = 1u << sz;
        if ((a & 0xFFF) + n > 0x1000) {
            for (unsigned k = 0; k < n; k++) { int r = st(c, a + k, 0, (v >> (8 * k)) & 0xFF); if (r) return r; }
            return 0;
        }
        int f = xlate(c, a, &a);
        if (f >= 0) return abort_data(c, va, true, (unsigned)f);
        /* 0.4.394 MODELLED: stage-1 write permission for user-half (TTBR0) pages. AP[2]=1 means read-only; XNU maps copy-on-write pages that way and relies on the permission fault to copy the page. Kernel-half pages are not checked (Apple APRR re-meaning, not modelled). */
        if ((c->last_ro & 1) && !((va >> 55) & 1)) { c->ro_faults++; return abort_data(c, va, true, 0x0C | (c->last_ro >> 1)); }
    }
    uint8_t *p = ptr(c, a, 1u << sz);
    if (p) { if (c->vw_val && c->vw_n < 8 && ((sz == 3 && v == c->vw_val) || (sz == 2 && v == (c->vw_val & 0xFFFFFFFFull)))) { unsigned k = c->vw_n++; c->vw[k].pc = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; c->vw[k].va = va; c->vw[k].pa = a; c->vw[k].sz = (uint8_t)(1u << sz); c->vw[k].lr = c->x[30]; for (int q = 0; q < 4; q++) c->vw[k].x[q] = c->x[q]; }
        if (__builtin_expect(c->mw_any, 0)) { if (c->xp_hi && a + (1u << sz) > c->xp_lo && a < c->xp_hi && c->xp_n < 40) { c->xp_n++; fprintf(stderr, "[xpw] st=%llu pc=%llx va=%llx pa=%llx sz=%u v=%llx lr=%llx\n", (unsigned long long)c->steps, (unsigned long long)c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST], (unsigned long long)va, (unsigned long long)a, 1u << sz, (unsigned long long)v, (unsigned long long)c->x[30]); } if (c->xv_hi && va + (1u << sz) > c->xv_lo && va < c->xv_hi && c->xv_n < 40) { c->xv_n++; fprintf(stderr, "[xvw] st=%llu pc=%llx va=%llx sz=%u v=%llx lr=%llx\n", (unsigned long long)c->steps, (unsigned long long)c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST], (unsigned long long)va, 1u << sz, (unsigned long long)v, (unsigned long long)c->x[30]); } sw_rec(c, a, sz, v); watch_rec(c, a, sz, v, 1); } acc_rec(c, va, sz, v, 1); jit_store_chk(c, p, 1u << sz); jst(p, (unsigned)sz, v); return 0; }
    const A64Dev *d = find_dev(c, a, 1u << sz);
    if (d && d->write) { d->write(d->ud, a - d->base, 1u << sz, v & ones(8u << sz)); return 0; }
    if (!c->xab_n++) { c->xab_pa = a; c->xab_w = 1; }
    return abort_data(c, va, true, 0x10);
}

/* -------------------------------------------------------- ALU primitives */

static uint64_t shiftv(uint64_t v, int t, int a, bool sf) {
    int w = sf ? 64 : 32;
    a &= w - 1;
    if (!sf) v &= M32;
    uint64_t r;
    switch (t) {
    case 0: r = v << a; break;
    case 1: r = v >> a; break;
    case 2: r = sf ? (uint64_t)((int64_t)v >> a)
                   : (uint64_t)(uint32_t)((int32_t)(uint32_t)v >> a); break;
    default: r = a ? ((v >> a) | (v << (w - a))) : v; break;
    }
    return sf ? r : (r & M32);
}

/* a + b + cin, optionally setting NZCV. Subtraction is a + ~b + 1. */
static uint64_t addc(A64 *c, uint64_t a, uint64_t b, unsigned cin, bool sf, bool setf) {
    if (!sf) { a &= M32; b &= M32; }
    uint64_t res; bool carry;
    if (sf) {
        uint64_t s = a + b; bool c1 = s < a;
        res = s + cin; carry = c1 || res < s;
    } else {
        uint64_t t = a + b + cin; res = t & M32; carry = (t >> 32) & 1;
    }
    if (setf) {
        int top = sf ? 63 : 31;
        c->n = (res >> top) & 1; c->z = res == 0; c->c = carry;
        c->v = (((a ^ res) & (b ^ res)) >> top) & 1;
    }
    return res;
}

static bool cond(const A64 *c, int cc) {
    bool r;
    switch (cc >> 1) {
    case 0: r = c->z; break;
    case 1: r = c->c; break;
    case 2: r = c->n; break;
    case 3: r = c->v; break;
    case 4: r = c->c && !c->z; break;
    case 5: r = c->n == c->v; break;
    case 6: r = (c->n == c->v) && !c->z; break;
    default: r = true; break;
    }
    if ((cc & 1) && cc != 15) r = !r;
    return r;
}

static bool decode_bitmask(unsigned N, unsigned imms, unsigned immr, bool immediate,
                           unsigned M, uint64_t *wmask, uint64_t *tmask) {
    unsigned x = (N << 6) | (~imms & 63);
    if (!x) return false;
    int len = 0;
    while (x >> (len + 1)) len++;
    if (len < 1 || M < (1u << len)) return false;
    unsigned levels = (1u << len) - 1;
    if (immediate && (imms & levels) == levels) return false;
    unsigned S = imms & levels, Rr = immr & levels;
    unsigned esize = 1u << len;
    unsigned d = ((S - Rr) & 63) & levels;
    uint64_t welem = ones(S + 1), telem = ones(d + 1);
    welem = ror_w(welem, Rr, esize);
    uint64_t w = 0, t = 0;
    for (unsigned e = 0; e < M; e += esize) { w |= welem << e; t |= telem << e; }
    *wmask = w & ones(M); *tmask = t & ones(M);
    return true;
}

static uint64_t extend_reg(uint64_t v, int opt, int shift) {
    switch (opt & 7) {
    case 0: v &= 0xFF; break;
    case 1: v &= 0xFFFF; break;
    case 2: v &= M32; break;
    case 4: v = (uint64_t)sx(v, 8); break;
    case 5: v = (uint64_t)sx(v, 16); break;
    case 6: v = (uint64_t)sx(v, 32); break;
    default: break;
    }
    return v << shift;
}

static uint64_t bswapw(uint64_t v, int bytes) {
    uint64_t r = 0;
    for (int k = 0; k < bytes; k++) r |= ((v >> (8 * k)) & 0xFF) << (8 * (bytes - 1 - k));
    return r;
}

/* ------------------------------------------------------- user-mode HLE */

static void set_svc_ret(A64 *c, bool bsd, uint64_t val, int err) {
    if (err) {
        if (bsd) { c->x[0] = (uint64_t)err; c->c = true; }
        else c->x[0] = (uint64_t)(-(int64_t)err);
    } else {
        c->x[0] = val;
        if (bsd) c->c = false;
    }
}
/* Linux-arm64 style (x8, svc #0) and XNU/BSD style (x16, svc #0x80). */
static void do_svc(A64 *c, uint32_t imm) {
    bool bsd = imm == 0x80;
    uint64_t num = bsd ? c->x[16] : c->x[8];
    bool is_exit = bsd ? num == 1 : (num == 93 || num == 94);
    bool is_write = bsd ? num == 4 : num == 64;
    bool is_getpid = bsd ? num == 20 : num == 172;
    if (is_exit) { c->halted = true; c->exit_code = (int)c->x[0]; }
    else if (is_write) {
        uint64_t fd = c->x[0], buf = c->x[1], len = c->x[2];
        uint8_t *p = ptr(c, buf, len);
        if (fd != 1 && fd != 2) set_svc_ret(c, bsd, 0, 9);          /* EBADF */
        else if (!p) set_svc_ret(c, bsd, 0, 14);                    /* EFAULT */
        else { if (c->out) c->out(c->ud, (const char *)p, (size_t)len); set_svc_ret(c, bsd, len, 0); }
    } else if (is_getpid) set_svc_ret(c, bsd, 1, 0);
    else {
        if (c->on_unimpl_svc) c->on_unimpl_svc(c->ud, bsd, num);
        set_svc_ret(c, bsd, 0, bsd ? 78 : 38);                      /* ENOSYS */
    }
}

/* -------------------------------------------------------- system registers */

#define SYSKEY(o0, o1, n, m, o2) (((o0) << 14) | ((o1) << 11) | ((n) << 7) | ((m) << 3) | (o2))

/* returns 1 if the register is accessible from EL0 */
static bool sysreg_el0(unsigned k) {
    switch (k) {
    case SYSKEY(3,3,4,2,0): /* NZCV */
    case SYSKEY(3,3,4,4,0): case SYSKEY(3,3,4,4,1): /* FPCR FPSR */
    case SYSKEY(3,3,13,0,2): case SYSKEY(3,3,13,0,3): /* TPIDR_EL0 TPIDRRO_EL0 */
    case SYSKEY(3,3,14,0,0): case SYSKEY(3,3,14,0,1): case SYSKEY(3,3,14,0,2):
    case SYSKEY(3,3,14,3,0): case SYSKEY(3,3,14,3,1): case SYSKEY(3,3,14,3,2):
        return true;
    default: return false;
    }
}

/* 0 ok, 1 = unknown/unsupported register */
/* Pointer-authentication key registers APIA/APIB/APDA/APDB (Lo/Hi) and APGA (Lo/Hi): op0=3 op1=0 CRn=2, CRm=1..3. */
static int pac_key_idx(unsigned k) {
    if ((k >> 14) != 3 || ((k >> 11) & 7) != 0 || ((k >> 7) & 15) != 2) return -1;
    unsigned crm = (k >> 3) & 15, op2 = k & 7;
    if (crm == 1 && op2 < 4) return (int)op2;            /* APIAKeyLo/Hi, APIBKeyLo/Hi */
    if (crm == 2 && op2 < 4) return 4 + (int)op2;        /* APDAKeyLo/Hi, APDBKeyLo/Hi */
    if (crm == 3 && op2 < 2) return 8 + (int)op2;        /* APGAKeyLo/Hi */
    return -1;
}
static int sysreg_read(A64 *c, unsigned k, uint64_t *out) {
    uint64_t cnt = a64_counter(c);
    switch (k) {
    case SYSKEY(3,0,0,0,0): *out = 0x00A64000ull; return 0;            /* MIDR_EL1 (software implementer) */
    case SYSKEY(3,0,0,0,5): *out = c->mpidr ? c->mpidr : 0x80000000ull; return 0;            /* MPIDR_EL1 core 0 */
    case SYSKEY(3,0,0,6,0): *out = 0x0000000000201120ull; return 0;            /* ID_AA64ISAR0: Atomic = 2 (LSE), SHA2 = 1, SHA1 = 1, AES = 2 (AES + PMULL) - exactly what is implemented here */
    case SYSKEY(3,0,0,4,0): *out = 0x00000011ull; return 0;            /* ID_AA64PFR0: EL0/1 A64, FP and AdvSIMD implemented (no FP16) */
    case SYSKEY(3,0,0,7,1): *out = 0x00100000ull; return 0;                 /* ID_AA64MMFR1: PAN = 1 (tracked, not enforced) */
    case SYSKEY(3,0,4,2,3): *out = (uint64_t)c->pan << 22; return 0;        /* PAN */
    case SYSKEY(3,0,0,7,0): *out = 0x2; return 0;                      /* ID_AA64MMFR0: PARange 40 bit */
    case SYSKEY(3,3,4,2,0): *out = ((uint64_t)c->n << 31) | ((uint64_t)c->z << 30) |
                                   ((uint64_t)c->c << 29) | ((uint64_t)c->v << 28); return 0;
    case SYSKEY(3,3,4,2,1): *out = (uint64_t)c->daif << 6; return 0;
    case SYSKEY(3,0,4,2,2): *out = (uint64_t)c->el << 2; return 0;     /* CurrentEL */
    case SYSKEY(3,0,4,2,0): *out = (uint64_t)c->spsel; return 0;       /* SPSel */
    case SYSKEY(3,0,4,1,0): *out = sp_idx(c) == 0 ? c->sp : c->sp_bank[0]; return 0; /* SP_EL0 */
    case SYSKEY(3,0,4,0,0): *out = c->spsr_el1; return 0;
    case SYSKEY(3,0,4,0,1): *out = c->elr_el1; return 0;
    case SYSKEY(3,0,5,2,0): *out = c->esr_el1; return 0;
    case SYSKEY(3,0,6,0,0): *out = c->far_el1; return 0;
    case SYSKEY(3,0,12,0,0): *out = c->vbar_el1; return 0;
    case SYSKEY(3,0,1,0,0): *out = c->sctlr_el1; return 0;
    case SYSKEY(3,0,1,0,2): *out = c->cpacr_el1; return 0;
    case SYSKEY(3,0,2,0,0): *out = c->ttbr0_el1; return 0;
    case SYSKEY(3,0,2,0,1): *out = c->ttbr1_el1; return 0;
    case SYSKEY(3,0,2,0,2): *out = c->tcr_el1; return 0;
    case SYSKEY(3,0,10,2,0): *out = c->mair_el1; return 0;
    case SYSKEY(3,0,13,0,1): *out = c->contextidr_el1; return 0;
    case SYSKEY(3,0,13,0,4): *out = c->tpidr_el1; return 0;
    case SYSKEY(3,3,13,0,2): *out = c->tpidr_el0; return 0;
    case SYSKEY(3,3,13,0,3): *out = c->tpidrro_el0; return 0;
    case SYSKEY(3,3,4,4,0): *out = c->fpcr; return 0;
    case SYSKEY(3,3,4,4,1): *out = c->fpsr; return 0;
    case SYSKEY(3,0,0,0,6): *out = 0; return 0;                        /* REVIDR_EL1 */
    case SYSKEY(3,3,0,0,1): *out = 0x8444C004ull; return 0;            /* CTR_EL0 (64-byte lines) */
    case SYSKEY(3,3,0,0,7): *out = (c->mode == A64_MODE_SYSTEM) ? 0x4 : 0x10; return 0;   /* DCZID_EL0: system mode (MODELLED) 64-byte ZVA block allowed - the iOS kernel's bzero uses DC ZVA; user mode: prohibited */
    case SYSKEY(3,1,0,0,0): *out = 0; return 0;                        /* CCSIDR_EL1 (no cache model) */
    case SYSKEY(3,1,0,0,1): *out = 0; return 0;                        /* CLIDR_EL1 (no caches) */
    case SYSKEY(3,2,0,0,0): *out = c->csselr_el1; return 0;
    case SYSKEY(3,0,1,0,1): *out = c->actlr_el1; return 0;
    case SYSKEY(3,0,10,3,0): *out = c->amair_el1; return 0;
    case SYSKEY(3,0,7,4,0): *out = c->par_el1; return 0;
    case SYSKEY(3,0,14,1,0): *out = c->cntkctl_el1; return 0;
    case SYSKEY(3,3,14,0,0): *out = A64_TIMER_HZ; return 0;            /* CNTFRQ_EL0 */
    case SYSKEY(3,3,14,0,1): case SYSKEY(3,3,14,0,2): *out = cnt; return 0; /* CNTPCT/CNTVCT */
    case SYSKEY(3,3,14,3,1): *out = (c->cntv_ctl & 3) | ((c->cntv_ctl & 1) && cnt >= c->cntv_cval ? 4 : 0); return 0;
    case SYSKEY(3,3,14,3,2): *out = c->cntv_cval; return 0;
    case SYSKEY(3,3,14,3,0): *out = (uint64_t)(uint32_t)(int32_t)(c->cntv_cval - cnt); return 0;
    case SYSKEY(3,3,14,2,1): *out = (c->cntp_ctl & 3) | ((c->cntp_ctl & 1) && cnt >= c->cntp_cval ? 4 : 0); return 0;   /* CNTP_CTL_EL0 */
    case SYSKEY(3,3,14,2,2): *out = c->cntp_cval; return 0;                                                     /* CNTP_CVAL_EL0 */
    case SYSKEY(3,3,14,2,0): *out = (uint64_t)(uint32_t)(int32_t)(c->cntp_cval - cnt); return 0;                /* CNTP_TVAL_EL0 */
    default: break;
    }
    /* reserved ID register space reads as zero */
    if (((k >> 14) == 3) && ((k >> 11) & 7) == 0 && ((k >> 7) & 15) == 0 && ((k >> 3) & 15) >= 4) { *out = 0; return 0; }
    /* op1=1, CRn=0 (CCSIDR/CLIDR/AIDR_EL1): implementation-defined ID, not modelled -> reads as zero (ASSUMPTION). */
    if (((k >> 14) == 3) && ((k >> 11) & 7) == 1 && ((k >> 7) & 15) == 0) { *out = 0; return 0; }
    if (pac_key_idx(k) >= 0) { *out = c->pac_key[pac_key_idx(k)]; return 0; }
    /* Debug register space (op0=2, op1=0: OSLAR_EL1, OSLSR_EL1, MDSCR_EL1, DBG*R...): no debug unit is
     * emulated, so it reads as zero and ignores writes.  Kernels clear the OS lock very early. */
    if ((k >> 14) == 2 && ((k >> 11) & 7) == 0) { *out = 0; return 0; }
    if (c->stub_impl_regs && (k >> 14) == 3 && ((k >> 7) & 15) == 15) {      /* S3_x_C15_Cm_y */
        *out = c->on_impl_reg ? c->on_impl_reg(c->impl_ud, k, false, 0) : 0; return 0;
    }
    return 1;
}

static int sysreg_write(A64 *c, unsigned k, uint64_t v) {
    uint64_t cnt = a64_counter(c);
    switch (k) {
    case SYSKEY(3,3,4,2,0): c->n = (v >> 31) & 1; c->z = (v >> 30) & 1; c->c = (v >> 29) & 1; c->v = (v >> 28) & 1; return 0;
    case SYSKEY(3,3,4,2,1): c->daif = (v >> 6) & 0xF; return 0;
    case SYSKEY(3,0,4,2,0): set_el_sp(c, c->el, (int)(v & 1)); return 0;
    case SYSKEY(3,0,4,1,0): if (sp_idx(c) == 0) c->sp = v; else c->sp_bank[0] = v; return 0;
    case SYSKEY(3,0,4,0,0): c->spsr_el1 = v; return 0;
    case SYSKEY(3,0,4,2,3): c->pan = (v >> 22) & 1; return 0;
    case SYSKEY(3,0,4,0,1): c->elr_el1 = v; return 0;
    case SYSKEY(3,0,5,2,0): c->esr_el1 = v; return 0;
    case SYSKEY(3,0,6,0,0): c->far_el1 = v; return 0;
    case SYSKEY(3,0,12,0,0): c->vbar_el1 = v & ~0x7FFull; return 0;
    case SYSKEY(3,0,1,0,0): c->sctlr_el1 = v; tlb_flush(c); return 0;     /* bit 0 = MMU enable */
    case SYSKEY(3,0,1,0,2): c->cpacr_el1 = v; return 0;
    case SYSKEY(3,0,2,0,0): c->ttbr0_el1 = v; tlb_flush_u(c); return 0;
    case SYSKEY(3,0,2,0,1): c->ttbr1_el1 = v; tlb_flush(c); return 0;
    case SYSKEY(3,0,2,0,2): c->tcr_el1 = v; tlb_flush(c); return 0;
    case SYSKEY(3,0,10,2,0): c->mair_el1 = v; return 0;
    case SYSKEY(3,0,13,0,1): c->contextidr_el1 = v; return 0;
    case SYSKEY(3,0,13,0,4): if (c->tp_n < 6) { c->tp_log[c->tp_n][0] = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 1) % A64_PC_HIST]; c->tp_log[c->tp_n][1] = v; c->tp_n++; } c->tpidr_el1 = v; return 0;
    case SYSKEY(3,3,13,0,2): c->tpidr_el0 = v; return 0;
    case SYSKEY(3,3,13,0,3): c->tpidrro_el0 = v; return 0;             /* writable at EL1, read-only at EL0 */
    case SYSKEY(3,2,0,0,0): c->csselr_el1 = v; return 0;
    case SYSKEY(3,0,1,0,1): c->actlr_el1 = v; return 0;
    case SYSKEY(3,0,10,3,0): c->amair_el1 = v; return 0;
    case SYSKEY(3,0,7,4,0): c->par_el1 = v; return 0;
    case SYSKEY(3,0,14,1,0): c->cntkctl_el1 = v; return 0;
    case SYSKEY(3,3,4,4,0): c->fpcr = v; return 0;
    case SYSKEY(3,3,4,4,1): c->fpsr = v; return 0;
    case SYSKEY(3,3,14,3,1): c->cntv_ctl = v & 3; return 0;
    case SYSKEY(3,3,14,3,2): c->cntv_cval = v; return 0;
    case SYSKEY(3,3,14,3,0): c->cntv_cval = cnt + (uint64_t)(int64_t)(int32_t)v; return 0;
    case SYSKEY(3,3,14,2,1): c->cntp_ctl = v & 3; return 0;
    case SYSKEY(3,3,14,2,2): c->cntp_cval = v; return 0;
    case SYSKEY(3,3,14,2,0): c->cntp_cval = cnt + (uint64_t)(int64_t)(int32_t)v; return 0;
    default: break;
    }
    if (pac_key_idx(k) >= 0) { c->pac_key[pac_key_idx(k)] = v; return 0; }
    if ((k >> 14) == 2 && ((k >> 11) & 7) == 0) return 0;     /* debug space: write ignored (see sysreg_read) */
    if (c->stub_impl_regs && (k >> 14) == 3 && ((k >> 7) & 15) == 15) {
        if (c->on_impl_reg) c->on_impl_reg(c->impl_ud, k, true, v);
        return 0;
    }
    return 1;
}

/* ----------------------------------------------------------- execution */

#define TRY(e) do { int r_ = (e); if (r_) return r_; } while (0)

/* access size helper for exclusive / ordered accesses */
static int exec_excl(A64 *c, uint32_t i) {
    int sz = i >> 30, rt = i & 31, rn = (i >> 5) & 31, rs = (i >> 16) & 31;
    bool L = (i >> 22) & 1, o2 = (i >> 23) & 1, o1 = (i >> 21) & 1;
    uint64_t addr = R(c, rn, true);
    if (o1 && o2) {                                  /* CAS / CASP (ARMv8.1 LSE), single core: compare then store */
        uint64_t m = sz == 3 ? ~0ull : ((1ull << (8u << sz)) - 1), old;
        TRY(ld(c, addr, sz, &old));
        if (old == (R(c, rs, false) & m)) TRY(st(c, addr, sz, R(c, rt, false)));
        W(c, rs, old, false);
        return 0;
    }
    if (o1 && !(i & 0x80000000u)) {                  /* CASP: 0 sz 001000 0 L 1 Rs o0 11111 Rn Rt (bit 30 selects 32/64-bit pairs) */
        int es = (i >> 30) & 1 ? 3 : 2;
        if ((rs & 1) || (rt & 1)) return undef(c, i);
        uint64_t m = es == 3 ? ~0ull : 0xFFFFFFFFull, p0, p1;
        TRY(ld(c, addr, es, &p0)); TRY(ld(c, addr + (1u << es), es, &p1));
        if (p0 == (R(c, rs, false) & m) && p1 == (R(c, rs + 1, false) & m)) { TRY(st(c, addr, es, R(c, rt, false))); TRY(st(c, addr + (1u << es), es, R(c, rt + 1, false))); }
        W(c, rs, p0, false); W(c, rs + 1, p1, false);
        return 0;
    }
    if (o1) {                                        /* LDXP/STXP/LDAXP/STLXP */
        int es = (i >> 30) & 1 ? 3 : 2, rt2 = (i >> 10) & 31;
        if (L) { uint64_t v1, v2; TRY(ld(c, addr, es, &v1)); TRY(ld(c, addr + (1u << es), es, &v2)); c->excl_valid = true; c->excl_addr = addr; W(c, rt, v1, false); W(c, rt2, v2, false); }
        else {
            if (c->excl_valid && c->excl_addr == addr) { TRY(st(c, addr, es, R(c, rt, false))); TRY(st(c, addr + (1u << es), es, R(c, rt2, false))); W(c, rs, 0, false); }
            else W(c, rs, 1, false);
            c->excl_valid = false;
        }
        return 0;
    }
    if (!o2) {                                       /* LDXR/LDAXR/STXR/STLXR */
        if (L) {
            uint64_t v; TRY(ld(c, addr, sz, &v));
            c->excl_valid = true; c->excl_addr = addr; W(c, rt, v, false);
        } else {
            if (c->excl_valid && c->excl_addr == addr) {
                TRY(st(c, addr, sz, R(c, rt, false)));
                W(c, rs, 0, false);
            } else W(c, rs, 1, false);
            c->excl_valid = false;
        }
    } else {                                         /* LDAR/STLR (+LORegion forms) */
        if (L) { uint64_t v; TRY(ld(c, addr, sz, &v)); W(c, rt, v, false); }
        else TRY(st(c, addr, sz, R(c, rt, false)));
    }
    return 0;
}

#include "simd.inc"

static int wp_rd(A64 *c, uint64_t a, uint64_t *out) {   /* 0.4.444 diagnostic read: no abort side effects */
    if (a < 0xffffffe000000000ull) return -1;
    uint64_t pa; if (MMU_ON(c)) { int f = xlate(c, a, &pa); if (f >= 0) return -1; } else pa = a;
    uint8_t *p = ptr(c, pa, 8); if (!p) return -1; memcpy(out, p, 8); return 0;
}
static int rt_rd(A64 *c, uint64_t a, uint64_t *out) {   /* 0.4.634 retry-hook read of one aligned qword, no abort side effects (any address) */
    uint64_t pa; if (MMU_ON(c)) { int f = xlate(c, a, &pa); if (f >= 0) return -1; } else pa = a;
    uint8_t *p = ptr(c, pa, 8); if (!p) return -1; memcpy(out, p, 8); return 0;
}
static int xc_cstr(A64 *c, uint64_t obj, char *out, int n) { /* OSString/OSSymbol -> C string (string pointer at +16 or +24), 0 if it does not look like one */
    for (int so = 16; so <= 24; so += 8) { uint64_t sp = 0; if (rt_rd(c, obj + so, &sp) || (sp >> 32) < 0xffffffe0ull) continue; memset(out, 0, (size_t)n); for (int w = 0; w * 8 < n - 1; w++) { uint64_t x = 0; if (rt_rd(c, sp + 8 * w, &x)) break; memcpy(out + 8 * w, &x, 8); } out[n - 1] = 0; if (out[0] >= 32 && out[0] < 127) { for (int z = 0; out[z]; z++) if ((unsigned char)out[z] < 32 || (unsigned char)out[z] > 126) { out[z] = 0; break; } return 1; } }
    return 0; }
static void xc_dict(A64 *c, uint64_t dict, const char *tag) { /* brute-force OSDictionary walk: any qword of the object that points at an array of (key,value) pairs whose keys are strings */
    for (int di = 1; di < 8; di++) { uint64_t arr = 0; if (rt_rd(c, dict + 8 * di, &arr) || (arr >> 32) != 0xffffffe0ull) continue; int shown = 0; for (int e = 0; e < 40; e++) { uint64_t key = 0, val = 0; if (rt_rd(c, arr + 16 * e, &key) || rt_rd(c, arr + 16 * e + 8, &val) || (key >> 32) != 0xffffffe0ull) break; char ks[48], vs[96]; if (!xc_cstr(c, key, ks, 48)) break; uint64_t v0 = 0, v1 = 0; rt_rd(c, val, &v0); rt_rd(c, val + 8, &v1); int vok = xc_cstr(c, val, vs, 96); fprintf(stderr, "[cat] %s   %s = %s (obj %llx: %llx %llx)\n", tag, ks, vok ? vs : "?", (unsigned long long)val, (unsigned long long)v0, (unsigned long long)v1); shown++; if (!vok && v0 == 0xfffffff0077e4508ull) { /* OSArray (e.g. IOPropertyMatch given as an array of dictionaries): decode each element as a dictionary */ char t3[64]; snprintf(t3, sizeof t3, "%s>%s", tag, ks); for (int dj = 1; dj < 8; dj++) { uint64_t a3 = 0; if (rt_rd(c, val + 8 * dj, &a3) || (a3 >> 32) != 0xffffffe0ull) continue; int sh3 = 0; for (int e3 = 0; e3 < 6; e3++) { uint64_t el = 0; if (rt_rd(c, a3 + 8 * e3, &el) || (el >> 32) != 0xffffffe0ull) break; char t4[80]; snprintf(t4, sizeof t4, "%s[%d]", t3, e3); xc_dict(c, el, t4); sh3++; } if (sh3) break; } }
                if (!vok && (v0 >> 32) == 0xfffffff0ull) { /* nested dictionary (IOPropertyMatch etc.): one level */ char t2[64]; snprintf(t2, sizeof t2, "%s>%s", tag, ks); for (int dj = 1; dj < 8; dj++) { uint64_t a2 = 0; if (rt_rd(c, val + 8 * dj, &a2) || (a2 >> 32) != 0xffffffe0ull) continue; int sh2 = 0; for (int e2 = 0; e2 < 12; e2++) { uint64_t k2 = 0, v2 = 0; if (rt_rd(c, a2 + 16 * e2, &k2) || rt_rd(c, a2 + 16 * e2 + 8, &v2) || (k2 >> 32) != 0xffffffe0ull) break; char k2s[48], v2s[96]; if (!xc_cstr(c, k2, k2s, 48)) break; int v2ok = xc_cstr(c, v2, v2s, 96); fprintf(stderr, "[cat] %s     %s = %s (obj %llx)\n", t2, k2s, v2ok ? v2s : "?", (unsigned long long)v2); sh2++; } if (sh2) break; } } } if (shown) break; } }
static int wp_str(A64 *c, uint64_t a, char *o, int n) { /* printable C string of >=3 chars at a */
    for (int k = 0; k < n - 1; k++) { uint64_t v; if (wp_rd(c, (a + (uint64_t)k) & ~7ull, &v)) return 0; unsigned char ch = (unsigned char)(v >> (8 * ((a + (uint64_t)k) & 7))); if (ch == 0) { o[k] = 0; return k >= 3; } if (ch < 32 || ch > 126) return 0; o[k] = (char)ch; }
    o[n - 1] = 0; return 1;
}

static void wp_snapshot(A64 *c, uint64_t root, int which) {
    char *b = which == 2 ? c->wp_sn[c->wp_sn_n] : which ? c->wp_snap2 : c->wp_snap; size_t cap = which == 2 ? sizeof c->wp_sn[0] : sizeof c->wp_snap; size_t n = 0; char s[56];
    for (int i = 0; i < 8; i++) { uint64_t p1; if (wp_rd(c, root + 8u * (unsigned)i, &p1) || p1 < 0xffffffe000000000ull) continue;
        if (wp_str(c, p1, s, sizeof s)) { n += (size_t)snprintf(b + n, cap - n, " [%d]=\"%s\"", i, s); continue; }
        n += (size_t)snprintf(b + n, cap - n, " [%d]{", i);
        for (int j = 0; j < 8 && n < cap - 300; j++) { uint64_t p2; if (wp_rd(c, p1 + 8u * (unsigned)j, &p2) || p2 < 0xffffffe000000000ull) continue;
            if (wp_str(c, p2, s, sizeof s)) { n += (size_t)snprintf(b + n, cap - n, "%d=\"%s\" ", j, s); continue; }
            n += (size_t)snprintf(b + n, cap - n, "%d(", j);
            for (int w = 0; w < 8 && n < cap - 200; w++) { uint64_t p3; if (wp_rd(c, p2 + 8u * (unsigned)w, &p3) || p3 < 0xffffffe000000000ull) continue;
                if (wp_str(c, p3, s, sizeof s)) { n += (size_t)snprintf(b + n, cap - n, "%d=\"%s\" ", w, s); continue; }
                for (int y = 0; y < 8 && n < cap - 150; y++) { uint64_t p4; if (wp_rd(c, p3 + 8u * (unsigned)y, &p4) || p4 < 0xffffffe000000000ull) continue; if (wp_str(c, p4, s, sizeof s)) n += (size_t)snprintf(b + n, cap - n, "%d.%d=\"%s\" ", w, y, s); } }
            n += (size_t)snprintf(b + n, cap - n, ") "); }
        n += (size_t)snprintf(b + n, cap - n, "}"); }
    if (which == 2) {} else if (which) c->wp_snap2_n = (unsigned)n; else c->wp_snap_n = (unsigned)n;
}
static int exec_ldst(A64 *c, uint32_t i, uint64_t *next) {
    (void)next;
    if ((i >> 26) & 1) return simd_ldst(c, i, next);          /* all SIMD&FP loads/stores have V=1 */
    int rt = i & 31, rn = (i >> 5) & 31;
    if (((i >> 24) & 0x3F) == 0x08) return exec_excl(c, i);
    if ((i & 0x3F200C00u) == 0x38200000u) {          /* ARMv8.1 LSE atomics: LDADD LDCLR LDEOR LDSET LDSMAX LDSMIN LDUMAX LDUMIN SWP (and LDAPR); single core, so load-modify-store */
        int sz = i >> 30, rs = (i >> 16) & 31, o3 = (i >> 15) & 1, opc = (i >> 12) & 7;
        uint64_t addr = R(c, rn, true), m = sz == 3 ? ~0ull : ((1ull << (8u << sz)) - 1), old, nv, sv = R(c, rs, false) & m;
        if (o3 && opc == 4) { if (rs != 31) return undef(c, i); TRY(ld(c, addr, sz, &old)); W(c, rt, old, false); return 0; }   /* LDAPR */
        if (o3 && opc != 0) return undef(c, i);
        TRY(ld(c, addr, sz, &old));
        int bits = 8 << sz; int64_t so = (int64_t)(old << (64 - bits)) >> (64 - bits), ss = (int64_t)(sv << (64 - bits)) >> (64 - bits);
        if (o3) nv = sv;                             /* SWP */
        else switch (opc) {
            case 0: nv = old + sv; break;
            case 1: nv = old & ~sv; break;
            case 2: nv = old ^ sv; break;
            case 3: nv = old | sv; break;
            case 4: nv = so > ss ? old : sv; break;
            case 5: nv = so < ss ? old : sv; break;
            case 6: nv = old > sv ? old : sv; break;
            default: nv = old < sv ? old : sv; break;
        }
        TRY(st(c, addr, sz, nv & m));
        W(c, rt, old, false);
        return 0;
    }
    if ((i & 0xFF200400u) == 0xF8200400u) {          /* LDRAA / LDRAB: load with authenticated base (no check in this model) */
        int64_t off = sx((((i >> 22) & 1) << 9) | ((i >> 12) & 0x1FF), 10) * 8;
        uint64_t base = R(c, rn, true), addr = base + (uint64_t)off, v;
        TRY(ld(c, addr, 3, &v));
        W(c, rt, v, false);
        if (i & 0x800u) W(c, rn, addr, true);
        return 0;
    }

    if (((i >> 24) & 0x3F) == 0x18) {                /* LDR (literal) */
        int opc = i >> 30; uint64_t a = c->pc + (uint64_t)(sx((i >> 5) & 0x7FFFF, 19) * 4);
        uint64_t v;
        if (opc == 3) return 0;                      /* PRFM */
        TRY(ld(c, a, opc == 0 ? 2 : 3, &v));
        if (opc == 2) v = (uint64_t)sx(v, 32);
        W(c, rt, v, false);
        return 0;
    }
    if (((i >> 27) & 7) == 5) {                      /* LDP/STP */
        int opc = i >> 30, type = (i >> 23) & 3, rt2 = (i >> 10) & 31; bool L = (i >> 22) & 1;
        if (opc == 3 || (i >> 26) & 1) return undef(c, i);
        if (opc == 1 && !L) return undef(c, i);
        int sz = opc == 2 ? 3 : 2; int scale = opc == 2 ? 3 : 2;
        int64_t off = sx((i >> 15) & 0x7F, 7) * (1 << scale);
        uint64_t base = R(c, rn, true), addr = type == 1 ? base : base + (uint64_t)off;
        if (L) {
            uint64_t a, b;
            TRY(ld(c, addr, sz, &a)); TRY(ld(c, addr + (1u << sz), sz, &b));
            if (opc == 1) { a = (uint64_t)sx(a, 32); b = (uint64_t)sx(b, 32); }
            W(c, rt, a, false); W(c, rt2, b, false);
        } else {
            TRY(st(c, addr, sz, R(c, rt, false)));
            TRY(st(c, addr + (1u << sz), sz, R(c, rt2, false)));
        }
        if (type == 1) W(c, rn, base + (uint64_t)off, true);
        else if (type == 3) W(c, rn, addr, true);
        return 0;
    }
    if (((i >> 27) & 7) == 7) {                      /* LDR/STR register & immediate forms */
        int sz = i >> 30, opc = (i >> 22) & 3;
        if ((i >> 26) & 1) return undef(c, i);       /* SIMD&FP */
        uint64_t base = R(c, rn, true), addr; int wb = 0; /* 1 = post, 2 = pre */
        if ((i >> 24) & 1) addr = base + (((uint64_t)(i >> 10) & 0xFFF) << sz);
        else if ((i >> 21) & 1) {
            if (((i >> 10) & 3) != 2) return undef(c, i);  /* atomics (LSE) */
            int opt = (i >> 13) & 7, S = (i >> 12) & 1, rm = (i >> 16) & 31;
            if (!(opt & 2)) return undef(c, i);
            addr = base + extend_reg(R(c, rm, false), opt, S ? sz : 0);
        } else {
            int64_t imm = sx((i >> 12) & 0x1FF, 9);
            int t = (i >> 10) & 3;                   /* 0 unscaled, 1 post, 2 unpriv, 3 pre */
            addr = t == 1 ? base : base + (uint64_t)imm;
            wb = t == 1 ? 1 : t == 3 ? 2 : 0;
            if (wb) base = base + (uint64_t)imm;
        }
        if (opc == 0) {
            TRY(st(c, addr, sz, R(c, rt, false)));
        } else {
            if (sz == 3 && opc >= 2) { return 0; }   /* PRFM */
            if (sz == 2 && opc == 3) return undef(c, i);
            uint64_t v; TRY(ld(c, addr, sz, &v));
            if (opc == 2) v = (uint64_t)sx(v, 8 << sz);
            else if (opc == 3) v = (uint64_t)sx(v, 8 << sz) & M32;
            W(c, rt, v, false);
        }
        if (wb) W(c, rn, base, true);
        return 0;
    }
    return undef(c, i);
}

static int exec_sys(A64 *c, uint32_t i, uint64_t *next) {
    int rt = i & 31;
    if (i == 0xD503201Fu) return 0;
    if ((i & 0xFFFFF01Fu) == 0xD503201Fu) {          /* hints */
        unsigned h = (i >> 5) & 0x7F;
        if (h == 3 || h == 2) {                      /* WFI / WFE */
            c->wfi_n++;
            if (c->mode != A64_MODE_SYSTEM || a64_irq_asserted(c) || fiq_asserted(c)) return 0;
            c->wfi_slept++;
            c->idle = true;
            c->idle_ticks = timer_wait_ticks(c);
        }
        return 0;                                    /* NOP, YIELD, SEV, PAC hints ... */
    }
    if ((i & 0xFFFFF01Fu) == 0xD503301Fu) {         /* CLREX, DSB, DMB, ISB, SB */
        if (((i >> 5) & 7) == 2) c->excl_valid = false;
        return 0;
    }
    if ((i & 0xFFF8F01Fu) == 0xD500401Fu) {          /* MSR (immediate) */
        int op1 = (i >> 16) & 7, crm = (i >> 8) & 15, op2 = (i >> 5) & 7;
        if (c->el == 0 && !(op1 == 3)) goto trap;
        if (op1 == 0 && op2 == 5) { set_el_sp(c, c->el, crm & 1); return 0; }
        if (op1 == 0 && op2 == 4) { c->pan = crm & 1; return 0; }    /* MSR PAN, #imm (ARMv8.1): tracked only */
        if (op1 == 0 && op2 == 3) return 0;                          /* MSR UAO, #imm (ARMv8.2): accepted, no effect */
        if (op1 == 3 && op2 == 6) { c->daif |= crm; return 0; }
        if (op1 == 3 && op2 == 7) { c->daif &= ~crm; return 0; }
        return undef(c, i);
    }
    if ((i & 0xFFF80000u) == 0xD5080000u) {          /* SYS: cache maintenance = NOP; TLBI (CRn=8) flushes the whole TLB */
        int sop1 = (i >> 16) & 7, scrn = (i >> 12) & 15, scrm = (i >> 8) & 15, sop2 = (i >> 5) & 7;
        if (c->mode == A64_MODE_SYSTEM && c->el >= 1 && sop1 == 0 && scrn == 7 && scrm == 8 && sop2 <= 3) {   /* AT S1E1R/S1E1W/S1E0R/S1E0W: stage-1 address translation into PAR_EL1 */
            uint64_t va = R(c, rt, false), pa = va; int f = -1;
            if (MMU_ON(c)) f = xlate(c, va, &pa);
            if (f >= 0) c->par_el1 = 1ull | ((uint64_t)(f & 0x3F) << 1);                                  /* F=1, FST = fault status code */
            else c->par_el1 = (pa & 0x0000FFFFFFFFF000ull) | (1ull << 11) | (3ull << 7) | (0xFFull << 56);  /* success: PA, RES1, inner-shareable, Normal WB (permissions are not modelled) */
            c->at_n++; c->at_va = va; c->at_par = c->par_el1;
            return 0;
        }
        if (c->mode == A64_MODE_SYSTEM && sop1 == 3 && scrn == 7 && scrm == 4 && sop2 == 1) {   /* DC ZVA: zero the 64-byte block containing Xt (before 0.4.26 this was a NOP, which left kalloc'd tables dirty) */
            uint64_t a = R(c, rt, false) & ~63ull;
            for (unsigned k = 0; k < 64; k += 8) { int r = st(c, a + k, 3, 0); if (r) return r; }
            return 0;
        }
        if (scrn == 8) {   /* TLBI: by ASID or by a user-half VA only user translations change */
            const uint64_t xt = R(c, rt, false);
            if (sop2 == 2 || ((sop2 == 1 || sop2 == 5) && !((xt >> 43) & 1))) tlb_flush_u(c); else tlb_flush(c);
        }
        if (scrn == 7 && (scrm == 5 || scrm == 1)) {   /* IC IALLU / IALLUIS / IVAU */
            if (sop1 == 3 && scrm == 5 && sop2 == 1 && c->jit_cp) {   /* by address: only that page's blocks are re-validated (the kernel issues these ~30000 times per 1G steps) */
                uint64_t va = R(c, rt, false), pa = va;
                if (!MMU_ON(c) || xlate(c, va, &pa) < 0) {
                    uint8_t *pp = ptr(c, pa, 1);
                    if (pp) { size_t pi = (size_t)(pp - c->mem) >> 12; if (c->jit_cp[pi]) { uint16_t v = (uint16_t)(c->jit_cp[pi] + 1); c->jit_cp[pi] = v ? v : 1; c->jit_ver++; c->jit_verh++; } }
                }
            } else { c->jit_gen++; c->jit_ver++; c->jit_verh++; }   /* whole instruction cache: all compiled blocks are re-validated */
        }
        return 0;
    }
    if ((i & 0xFFE00000u) == 0xD5200000u && (i & 0x00100000u) == 0) return undef(c, i); /* SYSL */
    if ((i & 0xFFF00000u) == 0xD5100000u || (i & 0xFFF00000u) == 0xD5300000u) {
        bool rd = (i >> 21) & 1;
        unsigned k = (((i >> 19) & 1) + 2) << 14 | ((i >> 16) & 7) << 11 | ((i >> 12) & 15) << 7 |
                     ((i >> 8) & 15) << 3 | ((i >> 5) & 7);
        if (c->el == 0 && !sysreg_el0(k)) goto trap;
        if (rd) {
            uint64_t v;
            if (sysreg_read(c, k, &v)) goto trap_unknown;
            W(c, rt, v, false);
        } else {
            int r = sysreg_write(c, k, R(c, rt, false));
            if (r) goto trap_unknown;
        }
        return 0;
    }
    (void)next;
    return undef(c, i);
trap_unknown:
trap:
    if (c->mode != A64_MODE_SYSTEM) return fatal(c, "privileged/unknown system register access", i);
    {
        uint32_t iss = 0;
        if ((i & 0xFFF00000u) == 0xD5300000u || (i & 0xFFF00000u) == 0xD5100000u) {
            iss = ((((i >> 19) & 1) + 2) << 20) | (((i >> 5) & 7) << 17) | (((i >> 16) & 7) << 14) |
                  (((i >> 12) & 15) << 10) | (rt << 5) | (((i >> 8) & 15) << 1) | ((i >> 21) & 1);
        }
        if (iss) snprintf(c->trap_note, sizeof c->trap_note, "%s of unimplemented system register S%u_%u_C%u_C%u_%u (op0_op1_CRn_CRm_op2)",
                          (i >> 21) & 1 ? "MRS" : "MSR", ((i >> 19) & 1) + 2, (i >> 16) & 7, (i >> 12) & 15, (i >> 8) & 15, (i >> 5) & 7);
        return take_exc(c, 0, ESR(EC_SYSREG, iss), c->pc);
    }
}

static int exec(A64 *c, uint32_t i, uint64_t *next) {
    bool sf = i >> 31;
    int rd = i & 31, rn = (i >> 5) & 31, rm = (i >> 16) & 31;
    uint64_t pc = c->pc;

    switch ((i >> 25) & 15) {

    /* ------------------------------------------------ data processing (immediate) */
    case 8: case 9: {
        switch ((i >> 23) & 7) {
        case 0: case 1: {                            /* ADR / ADRP */
            int64_t imm = sx(((i >> 5) & 0x7FFFF) << 2 | ((i >> 29) & 3), 21);
            W(c, rd, (i >> 31) ? (pc & ~0xFFFull) + (uint64_t)(imm * 4096) : pc + (uint64_t)imm, false);
            return 0;
        }
        case 2: {                                    /* ADD/SUB immediate */
            bool sub = (i >> 30) & 1, s = (i >> 29) & 1;
            uint64_t imm = (i >> 10) & 0xFFF; if ((i >> 22) & 1) imm <<= 12;
            uint64_t a = R(c, rn, true);
            uint64_t r = sub ? addc(c, a, ~imm, 1, sf, s) : addc(c, a, imm, 0, sf, s);
            W(c, rd, r, !s);
            return 0;
        }
        case 3: return undef(c, i);
        case 4: {                                    /* logical immediate */
            int opc = (i >> 29) & 3; unsigned N = (i >> 22) & 1;
            uint64_t wm, tm;
            if (!sf && N) return undef(c, i);
            if (!decode_bitmask(N, (i >> 10) & 63, (i >> 16) & 63, true, sf ? 64 : 32, &wm, &tm)) return undef(c, i);
            uint64_t a = R(c, rn, false), r;
            switch (opc) { case 0: case 3: r = a & wm; break; case 1: r = a | wm; break; default: r = a ^ wm; }
            if (!sf) r &= M32;
            if (opc == 3) { c->n = sf ? (r >> 63) : ((r >> 31) & 1); c->z = r == 0; c->c = 0; c->v = 0; }
            W(c, rd, r, opc != 3);
            return 0;
        }
        case 5: {                                    /* MOVN/MOVZ/MOVK */
            int opc = (i >> 29) & 3, hw = (i >> 21) & 3; uint64_t imm = (i >> 5) & 0xFFFF;
            if (opc == 1 || (!sf && hw > 1)) return undef(c, i);
            int sh = hw * 16; uint64_t v;
            if (opc == 0) v = ~(imm << sh);
            else if (opc == 2) v = imm << sh;
            else v = (R(c, rd, false) & ~(0xFFFFull << sh)) | (imm << sh);
            if (!sf) v &= M32;
            W(c, rd, v, false);
            return 0;
        }
        case 6: {                                    /* SBFM / BFM / UBFM */
            int opc = (i >> 29) & 3; unsigned N = (i >> 22) & 1, immr = (i >> 16) & 63, imms = (i >> 10) & 63;
            unsigned ds = sf ? 64 : 32; uint64_t wm, tm;
            if (opc == 3 || N != (unsigned)sf || (!sf && (immr > 31 || imms > 31))) return undef(c, i);
            if (!decode_bitmask(N, imms, immr, false, ds, &wm, &tm)) return undef(c, i);
            uint64_t src = R(c, rn, false) & ones(ds), dst = R(c, rd, false) & ones(ds);
            uint64_t rot = ror_w(src, immr, ds), X;
            if (opc == 0) { uint64_t top = ((src >> imms) & 1) ? ones(ds) : 0; X = (top & ~tm) | (rot & wm & tm); }
            else if (opc == 2) X = rot & wm & tm;
            else { uint64_t bot = (dst & ~wm) | (rot & wm); X = (dst & ~tm) | (bot & tm); }
            W(c, rd, X & ones(ds), false);
            return 0;
        }
        default: {                                   /* EXTR */
            unsigned N = (i >> 22) & 1, imms = (i >> 10) & 63; unsigned ds = sf ? 64 : 32;
            if (((i >> 29) & 3) || ((i >> 21) & 1) || N != (unsigned)sf || (!sf && imms > 31)) return undef(c, i);
            uint64_t hi = R(c, rn, false) & ones(ds), lo = R(c, rm, false) & ones(ds), r;
            r = imms == 0 ? lo : ((lo >> imms) | (hi << (ds - imms))) & ones(ds);
            W(c, rd, r, false);
            return 0;
        }
        }
    }

    /* ------------------------------------------------ branches / exceptions / system */
    case 10: case 11: {
        uint32_t top6 = i >> 26;
        if (top6 == 5 || top6 == 0x25) {             /* B / BL */
            if (top6 == 0x25) c->x[30] = pc + 4;
            *next = pc + (uint64_t)(sx(i & 0x3FFFFFF, 26) * 4);
            return 0;
        }
        if ((i & 0xFF000010u) == 0x54000000u) {      /* B.cond */
            if (cond(c, i & 15)) *next = pc + (uint64_t)(sx((i >> 5) & 0x7FFFF, 19) * 4);
            return 0;
        }
        if ((i & 0x7E000000u) == 0x34000000u) {      /* CBZ / CBNZ */
            uint64_t v = R(c, rd, false); if (!sf) v &= M32;
            bool nz = (i >> 24) & 1;
            if ((v == 0) != nz) *next = pc + (uint64_t)(sx((i >> 5) & 0x7FFFF, 19) * 4);
            return 0;
        }
        if ((i & 0x7E000000u) == 0x36000000u) {      /* TBZ / TBNZ */
            unsigned bit = ((i >> 31) << 5) | ((i >> 19) & 31);
            bool nz = (i >> 24) & 1;
            bool set = (R(c, rd, false) >> bit) & 1;
            if (set == nz) *next = pc + (uint64_t)(sx((i >> 5) & 0x3FFF, 14) * 4);
            return 0;
        }
        if ((i & 0xFF000000u) == 0xD4000000u) {      /* exception generation */
            uint32_t imm = (i >> 5) & 0xFFFF;
            switch (i & 0xFFE0001Fu) {
            case 0xD4000001u:                        /* SVC */
                if (c->mode == A64_MODE_SYSTEM) { *next = pc + 4; return take_exc(c, 0, ESR(EC_SVC, imm), pc + 4); }
                do_svc(c, imm);
                return 0;
            case 0xD4200000u:                        /* BRK */
                if (c->mode == A64_MODE_SYSTEM) return take_exc(c, 0, ESR(EC_BRK, imm), pc);
                return fatal(c, "BRK instruction executed", imm);
            case 0xD4400000u:                        /* HLT */
                c->halted = true; c->exit_code = (int)imm; return 0;
            default: return undef(c, i);             /* HVC / SMC / DCPS: no EL2/EL3 */
            }
        }
        if ((i & 0xFFC00000u) == 0xD5000000u) return exec_sys(c, i, next);
        if ((i >> 25) == 0x6B) {                     /* unconditional branch (register) */
            unsigned opc = (i >> 21) & 15, op3 = (i >> 10) & 63;
            if (((i >> 16) & 31) != 31 || (op3 != 0 && op3 != 2 && op3 != 3)) return undef(c, i);
            if (opc == 4) {                          /* ERET / ERETAA / ERETAB */
                if (rn != 31 || (i & 0x1F) != (op3 ? 31u : 0u)) return undef(c, i);
                if (c->mode != A64_MODE_SYSTEM || c->el == 0) return undef(c, i);
                uint64_t s = c->spsr_el1;
                if (s & 0x10) return fatal(c, "ERET to AArch32 is not supported", s);
                int el = (s >> 2) & 3, m = s & 3;
                if (el > 1 || (el == 0 && m != 0)) return fatal(c, "ERET to unsupported exception level/state", s);
                set_el_sp(c, el, el ? (int)(s & 1) : 0);
                c->n = (s >> 31) & 1; c->z = (s >> 30) & 1; c->c = (s >> 29) & 1; c->v = (s >> 28) & 1;
                c->daif = (s >> 6) & 0xF;
                c->pan = (s >> 22) & 1;
                c->excl_valid = false;
                if (el == 0 && c->ex_seen && c->tpidr_el1 == c->ex_thr) { memcpy(c->ex_sr, c->ex_rt, sizeof c->ex_sr); c->ex_sri = c->ex_ri; c->ex_sret = c->elr_el1; c->ex_sx0 = c->x[0]; c->ex_sn++; }   /* 0.4.405: ring of the last return to EL0 */
                if (el == 0 && c->svc_pend) { c->svl_ret[(c->svc_pend - 1) & 4095] = c->x[0]; { uint64_t av = 0; c->svl_aux[(c->svc_pend - 1) & 4095] = peek64(c, c->svl_x1[(c->svc_pend - 1) & 4095], &av) ? av : 0xdeadull; } { unsigned dsi = (c->svc_pend - 1) & 4095; if (c->svl_str[dsi][0] == 0x7369642f7665642full && (c->svl_str[dsi][1] & 0xffffffull) == 0x306bull) { c->dk_n++; c->dk_last_ret = c->x[0]; c->dk_last_nr = c->svl_nr[dsi]; c->dk_hist[c->x[0] < 7 ? c->x[0] : 7]++; if (c->dk_n == 1) c->dk_first_step = c->steps; c->dk_last_step = c->steps; } } c->svc_pend = 0; }   /* 0.4.702 counts every syscall on the path /dev/disk0 (return values) */   /* 0.4.384 diagnostic: x0 at the return to user mode after an SVC */
                *next = c->elr_el1;
                return 0;
            }
            if (op3 && (opc == 8 || opc == 9)) opc &= 1;     /* BRAA/BRAB/BLRAA/BLRAB (modifier in Rm): no signature check */
            if (opc > 2) return undef(c, i);
            if (op3 == 0 && (i & 0x1F)) return undef(c, i);
            if (op3 && opc == 2 && rn != 31) return undef(c, i);
            uint64_t t = (op3 && opc == 2) ? c->x[30] : R(c, rn, false);   /* RETAA/RETAB return through LR */
            if (opc == 2 && c->cap_pc) { c->ret_pc[c->ret_i & 511] = pc; c->ret_x0[c->ret_i & 511] = c->x[0]; c->ret_i++; }
            if (opc == 1) c->x[30] = pc + 4;
            for (int wi = 0; wi < 4; wi++) if (c->wpc[wi] && c->wpc[wi] == pc) { c->wtg[wi] = t & 0xfffffffffull; c->wx0[wi] = c->x[0]; c->wx1[wi] = c->x[1]; c->wn[wi]++; }
            *next = t;
            return 0;
        }
        return undef(c, i);
    }

    /* ------------------------------------------------ loads and stores */
    case 4: case 6: case 12: case 14:
        return exec_ldst(c, i, next);

    /* ------------------------------------------------ SIMD & floating point data processing */
    case 7: case 15:
        return simd_dp(c, i);

    /* ------------------------------------------------ data processing (register) */
    case 5: case 13: {
        if (!((i >> 28) & 1)) {
            int t = (i >> 22) & 3, amt = (i >> 10) & 63;
            if (!((i >> 24) & 1)) {                  /* logical (shifted register) */
                int opc = (i >> 29) & 3; bool N = (i >> 21) & 1;
                if (!sf && amt > 31) return undef(c, i);
                uint64_t b = shiftv(R(c, rm, false), t, amt, sf); if (N) b = ~b;
                uint64_t a = R(c, rn, false), r;
                switch (opc) { case 0: case 3: r = a & b; break; case 1: r = a | b; break; default: r = a ^ b; }
                if (!sf) r &= M32;
                if (opc == 3) { c->n = sf ? (r >> 63) : ((r >> 31) & 1); c->z = r == 0; c->c = 0; c->v = 0; }
                W(c, rd, r, false);
                return 0;
            }
            bool sub = (i >> 30) & 1, s = (i >> 29) & 1;
            if (!((i >> 21) & 1)) {                  /* add/sub (shifted register) */
                if (t == 3 || (!sf && amt > 31)) return undef(c, i);
                uint64_t b = shiftv(R(c, rm, false), t, amt, sf), a = R(c, rn, false);
                W(c, rd, sub ? addc(c, a, ~b, 1, sf, s) : addc(c, a, b, 0, sf, s), false);
                return 0;
            }
            {                                        /* add/sub (extended register) */
                int opt = (i >> 13) & 7, sh = (i >> 10) & 7;
                if (((i >> 22) & 3) || sh > 4) return undef(c, i);
                uint64_t b = extend_reg(R(c, rm, false), opt, sh), a = R(c, rn, true);
                uint64_t r = sub ? addc(c, a, ~b, 1, sf, s) : addc(c, a, b, 0, sf, s);
                W(c, rd, r, !s);
                return 0;
            }
        }
        switch (((i >> 24) & 0x1F) == 0x1B ? 7 : (int)((i >> 21) & 7)) {
        case 0: {                                    /* ADC / SBC */
            if ((i >> 10) & 63) return undef(c, i);
            bool sub = (i >> 30) & 1, s = (i >> 29) & 1;
            uint64_t a = R(c, rn, false), b = R(c, rm, false);
            W(c, rd, addc(c, a, sub ? ~b : b, c->c ? 1 : 0, sf, s), false);
            return 0;
        }
        case 2: {                                    /* CCMP / CCMN */
            if (!((i >> 29) & 1) || ((i >> 10) & 1) || ((i >> 4) & 1)) return undef(c, i);
            bool sub = (i >> 30) & 1;
            if (cond(c, (i >> 12) & 15)) {
                uint64_t a = R(c, rn, false);
                uint64_t b = ((i >> 11) & 1) ? (uint64_t)((i >> 16) & 31) : R(c, rm, false);
                if (sub) addc(c, a, ~b, 1, sf, true); else addc(c, a, b, 0, sf, true);
            } else {
                c->n = (i >> 3) & 1; c->z = (i >> 2) & 1; c->c = (i >> 1) & 1; c->v = i & 1;
            }
            return 0;
        }
        case 4: {                                    /* CSEL / CSINC / CSINV / CSNEG */
            if (((i >> 29) & 1) || ((i >> 11) & 1)) return undef(c, i);
            bool op = (i >> 30) & 1, o2 = (i >> 10) & 1;
            uint64_t r;
            if (cond(c, (i >> 12) & 15)) r = R(c, rn, false);
            else {
                r = R(c, rm, false);
                if (!sf) r &= M32;
                if (op) r = ~r;
                if (o2) r = r + 1;                   /* CSINC: +1, CSNEG: ~x + 1 = -x */
            }
            if (!sf) r &= M32;
            W(c, rd, r, false);
            return 0;
        }
        case 6: {
            if ((i >> 29) & 1) return undef(c, i);
            if ((i >> 30) & 1) {                     /* data-processing (1 source) */
                unsigned op = (i >> 10) & 63; uint64_t v = R(c, rn, false), r;
                if (sf && ((i >> 16) & 31) == 1 && op <= 17) {
                    /* Pointer authentication: PACIA/IB/DA/DB, AUTxx, PACxZx/AUTxZx, XPACI/XPACD.  Model: signatures are
                     * not computed, so PAC* and AUT* leave the pointer unchanged (always authenticates), XPAC* canonicalises. */
                    if (op >= 8 && rn != 31) return undef(c, i);
                    if (op >= 16) { uint64_t p = R(c, rd, false); W(c, rd, ((p >> 55) & 1) ? (p | 0xFF00000000000000ull) : (p & 0x00FFFFFFFFFFFFFFull), false); }
                    return 0;
                }
                if (((i >> 16) & 31) || (!sf && op > 5)) return undef(c, i);
                if (!sf) v &= M32;
                switch (op) {
                case 0: { r = 0; unsigned w = sf ? 64 : 32; for (unsigned k = 0; k < w; k++) if ((v >> k) & 1) r |= 1ull << (w - 1 - k); break; }
                case 1: r = 0; for (unsigned k = 0; k < (sf ? 8u : 4u); k += 2) { uint64_t h = (v >> (8 * k)) & 0xFFFF; r |= ((h >> 8) | ((h & 0xFF) << 8)) << (8 * k); } break;
                case 2: r = sf ? 0 : bswapw(v, 4);
                        if (sf) { r = (bswapw(v & M32, 4)) | (bswapw(v >> 32, 4) << 32); } break;
                case 3: if (!sf) return undef(c, i); r = bswapw(v, 8); break;
                case 4: { unsigned w = sf ? 64 : 32, n = 0; while (n < w && !((v >> (w - 1 - n)) & 1)) n++; r = n; break; }
                case 5: { unsigned w = sf ? 64 : 32, top = w - 1, msb = (v >> top) & 1, n = 0;
                          for (int k = (int)top - 1; k >= 0 && (((v >> k) & 1) == msb); k--) { n++; }
                          r = n; break; }
                default: return undef(c, i);
                }
                W(c, rd, sf ? r : (r & M32), false);
                return 0;
            }
            {                                        /* data-processing (2 source) */
                unsigned op = (i >> 10) & 63; uint64_t a = R(c, rn, false), b = R(c, rm, false), r;
                if (!sf) { a &= M32; b &= M32; }
                switch (op) {
                case 2: r = b ? a / b : 0; break;
                case 3: {
                    int64_t x = sf ? (int64_t)a : (int32_t)a, y = sf ? (int64_t)b : (int32_t)b;
                    if (y == 0) r = 0;
                    else if (y == -1) r = 0 - (uint64_t)x;
                    else r = (uint64_t)(x / y);
                    break; }
                case 12:                                 /* PACGA: deterministic stand-in MAC in the top 32 bits */
                    if (!sf) return undef(c, i);
                    r = ((a * 0x9E3779B97F4A7C15ull) ^ (b * 0xC2B2AE3D27D4EB4Full) ^ c->pac_key[8] ^ (c->pac_key[9] << 1)) & 0xFFFFFFFF00000000ull; break;
                case 8: case 9: case 10: case 11:
                    r = shiftv(a, op - 8, (int)(b & (sf ? 63 : 31)), sf); break;
                default: return undef(c, i);
                }
                W(c, rd, sf ? r : (r & M32), false);
                return 0;
            }
        }
        default:
            if (((i >> 24) & 0x1F) == 0x1B) {        /* data-processing (3 source) */
                if ((i >> 29) & 3) return undef(c, i);
                int ra = (i >> 10) & 31; bool o0 = (i >> 15) & 1; int op31 = (i >> 21) & 7;
                uint64_t a = R(c, rn, false), b = R(c, rm, false), acc = R(c, ra, false), r;
                switch (op31) {
                case 0: { uint64_t p = a * b; r = o0 ? acc - p : acc + p; if (!sf) r &= M32; break; }
                case 1: case 5: {
                    if (!sf) return undef(c, i);
                    uint64_t p = op31 == 1 ? (uint64_t)((int64_t)(int32_t)a * (int64_t)(int32_t)b)
                                           : (a & M32) * (b & M32);
                    r = o0 ? acc - p : acc + p; break; }
                case 2: case 6:
                    if (!sf || o0 || ra != 31) return undef(c, i);
                    r = op31 == 2 ? smulh(a, b) : umulh(a, b); break;
                default: return undef(c, i);
                }
                W(c, rd, r, false);
                return 0;
            }
            return undef(c, i);
        }
    }
    default:
        return undef(c, i);                          /* reserved, SVE, SIMD & FP */
    }
}

/* 0.4.688: rarely-armed diagnostic hooks moved out of the hot path of step(): they run only when pc hits a registered address (bloom filter) or a data-dependent hook is active. Behaviour unchanged. Returns 1 when the step was consumed (jmp hook). */
/* ---------------------------------------------------------------------------------------------------------------------------------
 * 0.4.752 HLE of the XNU video-console glyph painter (osfmk/console/video_console.c, 32 bpp, pre-rendered font, no attributes).
 * It is the hottest kernel code of the boot (about 28% of all steps: 16 rows x 8 pixels of "if glyph pixel: foreground else background" with
 * an optional skip of pixels equal to the previous glyph). The replacement is a C transliteration of the exact path through the compiled
 * function (every register, flag, store and the step count are the ones the interpreter would produce); it runs only when
 *  - the whole function (635 words incl. its jump table) hashes to the expected value (so another kernel or another build never matches),
 *  - depth == 32, the pre-rendered font pointer is set, attributes (w3) == 0,
 *  - every page it touches is plain RAM, mapped, and (for stores) writable, and the framebuffer rows do not overlap what is read,
 *  - no timer interrupt would fire inside the replaced instructions (the same rule the block cache uses).
 * Anything else declines and the instructions are interpreted as before. */
volatile int a64_phase; unsigned a64_jit_wraps; uint32_t *a64_ihist; uint32_t a64_iw[4096], a64_iwex[4096]; uint32_t a64_iw0[4096], a64_iw0ex[4096]; uint64_t a64_xt[16], a64_iel[2], a64_jr[2][12], a64_e0pg[4096][2];   /* 0.4.758 XN_ISAMPLE: steps by EL, jit_try decline reasons by EL, EL0 pages */ /* 0.4.754 XN_PHASE sampler: 0 outside a64_run, 1 block dispatch, 2 native code, 3 interpreter, 4 compile, 5 HLE */
#define HLE_WORDS 635u
#define HLE_HASH 0x1dd27b9e71c22ae3ull
static int hle_rd32(A64 *c, uint64_t va, uint32_t *w) {
    uint64_t pa = va;
    if (MMU_ON(c) && xlate(c, va, &pa) >= 0) return 0;
    uint8_t *p = ptr(c, pa, 4); if (!p) return 0; memcpy(w, p, 4); return 1;
}
static uint64_t hle_adrp(uint32_t w, uint64_t pc) { int64_t im = (int64_t)((((w >> 5) & 0x7ffff) << 2) | ((w >> 29) & 3)); if (im & 0x100000) im -= 0x200000; return (pc & ~0xfffull) + (uint64_t)(im << 12); }
static int hle_verify(A64 *c) {
    const uint64_t E = c->hle_pc; uint32_t w[HLE_WORDS]; uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned k = 0; k < HLE_WORDS; k++) { if (!hle_rd32(c, E + 4ull * k, &w[k])) return 0; for (int b = 0; b < 4; b++) { h ^= (w[k] >> (8 * b)) & 0xff; h *= 0x100000001b3ull; } }
    if (h != HLE_HASH) return 0;
    #define WD(off) w[(off) / 4]
    c->hle_k[0] = hle_adrp(WD(0x00), E) + ((WD(0x04) >> 10) & 0xfff);
    c->hle_k[1] = hle_adrp(WD(0x2c), E + 0x2c) + ((WD(0x30) >> 10) & 0xfff) * 8;
    c->hle_k[2] = hle_adrp(WD(0x38), E + 0x38) + ((WD(0x3c) >> 10) & 0xfff) * 4;
    c->hle_k[3] = hle_adrp(WD(0x2ec), E + 0x2ec) + ((WD(0x31c) >> 10) & 0xfff) * 4;   /* A: background word */
    c->hle_k[4] = hle_adrp(WD(0x2f0), E + 0x2f0) + ((WD(0x324) >> 10) & 0xfff) * 4;   /* B: foreground word */
    c->hle_k[5] = hle_adrp(WD(0x2ec), E + 0x2ec);                                        /* value of x12 / x13 after the adrps */
    c->hle_k[6] = hle_adrp(WD(0x2f0), E + 0x2f0);
    #undef WD
    return 1;
}
static int hle_pages_ok(A64 *c, uint64_t va, uint64_t len, int wr) {
    for (uint64_t p = va & ~0xfffull; p < va + len; p += 0x1000) {
        uint64_t q = p < va ? va : p, pa = q;
        if (MMU_ON(c)) { if (xlate(c, q, &pa) >= 0) return 0; if (wr && (c->last_ro & 1) && !((q >> 55) & 1)) return 0; }
        if (!ptr(c, pa, 1)) return 0;
    }
    return 1;
}
/* host pointer for a range inside one page (translated once, same checks as hle_pages_ok), NULL when it spans pages */
static uint8_t *hle_hp(A64 *c, uint64_t va, unsigned len, int wr) {
    if ((va & 0xfff) + len > 0x1000) return NULL;
    uint64_t pa = va;
    if (MMU_ON(c)) { if (xlate(c, va, &pa) >= 0) return NULL; if (wr && (c->last_ro & 1) && !((va >> 55) & 1)) return NULL; }
    return ptr(c, pa, len);
}
static int hle_ovl(uint64_t a, uint64_t al, uint64_t b, uint64_t bl) { return a < b + bl && b < a + al; }
static int hle_paint32(A64 *c) {
    const uint64_t V = c->hle_k[0];
    uint64_t t; uint32_t depth, rb, gsz; uint64_t fbase, g1;
    if (c->x[3] & 0xffffffffull) return 0;   /* attributes: the cursor / inverse paths are not replaced */
    if (!hle_pages_ok(c, V + 8, 12, 0)) return 0;
    if (ld(c, V + 8, 2, &t)) return 0; depth = (uint32_t)t; if (depth != 32) return 0;
    if (ld(c, V + 12, 2, &t)) return 0; rb = (uint32_t)t;
    if (ld(c, V + 16, 3, &fbase)) return 0;
    if (!hle_pages_ok(c, c->hle_k[1], 8, 0) || !hle_pages_ok(c, c->hle_k[2], 4, 0)) return 0;
    if (ld(c, c->hle_k[1], 3, &g1) || !g1) return 0;
    if (ld(c, c->hle_k[2], 2, &t)) return 0; gsz = (uint32_t)t;
    const uint32_t w0 = (uint32_t)c->x[0], w1 = (uint32_t)c->x[1], w2 = (uint32_t)c->x[2], w4 = (uint32_t)c->x[4], w5 = (uint32_t)c->x[5];
    const uint64_t x9 = g1 + (uint64_t)(int64_t)(int32_t)(gsz * w2);
    uint64_t x12 = g1 + (uint64_t)(int64_t)(int32_t)(gsz * w4);
    if (w4 == 0) x12 = 0;
    const uint64_t pv0 = w5 == 0 ? x12 : 0;
    uint64_t x10 = fbase + (uint64_t)(uint32_t)(w0 << 5) + (uint64_t)(uint32_t)((w1 * rb) << 4);
    if (!hle_pages_ok(c, c->hle_k[3], 4, 0) || !hle_pages_ok(c, c->hle_k[4], 4, 0) || !hle_pages_ok(c, x9, 512, 0) || (pv0 && !hle_pages_ok(c, pv0, 512, 0))) return 0;
    for (int r = 0; r < 16; r++) {
        const uint64_t ra = x10 + (uint64_t)r * rb;
        if (!hle_pages_ok(c, ra, 32, 1)) return 0;
        if (hle_ovl(ra, 32, x9, 512) || (pv0 && hle_ovl(ra, 32, pv0, 512)) || hle_ovl(ra, 32, c->hle_k[3], 4) || hle_ovl(ra, 32, c->hle_k[4], 4)) return 0;
    }
    uint64_t Aq, Bq; if (ld(c, c->hle_k[3], 2, &Aq) || ld(c, c->hle_k[4], 2, &Bq)) return 0;
    const uint32_t A = (uint32_t)Aq, B = (uint32_t)Bq;
    uint32_t G[128], P[128];
    { const uint8_t *gp = hle_hp(c, x9, 512, 0), *pp = pv0 ? hle_hp(c, pv0, 512, 0) : NULL;
      if (gp) memcpy(G, gp, 512); else for (int k = 0; k < 128; k++) { uint64_t v; if (ld(c, x9 + 4ull * k, 2, &v)) return 0; G[k] = (uint32_t)v; }
      if (pv0) { if (pp) memcpy(P, pp, 512); else for (int k = 0; k < 128; k++) { uint64_t v; if (ld(c, pv0 + 4ull * k, 2, &v)) return 0; P[k] = (uint32_t)v; } } }
    /* the exact path: 30 instructions up to the branch on w3, 7 more to the loop, 16 rows, `b`, `ret` */
    uint64_t n = 30 + 7 + 2; uint64_t x0 = c->x[0], x1 = c->x[1], x16 = 0, x17 = 0; uint32_t wr[128]; unsigned wmask[4] = { 0, 0, 0, 0 };
    uint64_t x15 = pv0; const int cmpmode = pv0 != 0; unsigned pi = 0; (void)pi;
    for (int r = 0; r < 16; r++) {
        const uint32_t *g = &G[r * 8], *pp = cmpmode ? &P[r * 8] : NULL; n += 3;   /* add x17, ldr w16, cbz x15 */
        for (int k = 0; k < 8; k++) {
            const uint32_t gk = g[k];
            int wrt;
            if (cmpmode) { x0 = pp[k]; x15 += 4; n += 3; wrt = gk != pp[k]; } else wrt = 1;   /* NEXT_k: ldr w0,[x15],#4 ; cmp ; b.ne / b.eq */
            if (wrt) {
                x0 = (uint32_t)(A & ~gk); x1 = B; const uint32_t v = (B & gk) | (uint32_t)x0; wr[r * 8 + k] = v; wmask[(r * 8 + k) >> 5] |= 1u << ((r * 8 + k) & 31);
                n += k == 0 ? 9 : k < 6 ? 10 : k == 6 ? 9 : 6;   /* WRITE_k including the loads and the cbz that follow the store */
                if (k == 7) x17 = v;
            } else if (k < 7) n += 3;   /* EQ_k: the two address updates and the jump to NEXT_{k+1} */
            else x17 = gk;
            (void)x16;
        }
        n += 6;   /* row end: add x14, ldr w16, add x10, add x11, cmp, b.ne */
    }
    /* register values at `ret` that depend on the path of the last pixel */
    (void)x16;
    if (c->mode == A64_MODE_SYSTEM) {
        const uint64_t now = a64_counter(c);
        if ((c->cntv_ctl & 3) == 1 && c->cntv_cval > now && c->cntv_cval - now < n) return 0;
        if ((c->cntp_ctl & 3) == 1 && c->cntp_cval > now && c->cntp_cval - now < n) return 0;
    }
    const int slow = c->mw_any || c->vw_val;   /* watch points / value watch need every store to go through st() */
    for (int r = 0; r < 16; r++) {
        const uint64_t ra = x10 + (uint64_t)r * rb; uint8_t *hp = slow ? NULL : hle_hp(c, ra, 32, 1); int any = 0;
        for (int k = 0; k < 8; k++) { const int q = r * 8 + k; if (!(wmask[q >> 5] & (1u << (q & 31)))) continue;
            if (hp) { memcpy(hp + 4 * k, &wr[q], 4); any = 1; } else if (st(c, ra + 4ull * k, 2, wr[q])) return -1; }
        if (any) jit_store_chk(c, hp, 32);
    }
    c->x[0] = x0 & 0xffffffffull; c->x[1] = x1; c->x[8] = V; c->x[9] = x9; c->x[10] = x10 + 16ull * rb; c->x[11] = 512; c->x[12] = c->hle_k[5]; c->x[13] = c->hle_k[6];
    c->x[14] = x9 + 512; c->x[15] = cmpmode ? x15 : 0; c->x[16] = rb; c->x[17] = x17;
    c->n = 0; c->z = 1; c->c = 1; c->v = 0;
    c->pc = c->x[30]; c->steps += n; c->hle_calls++; c->hle_saved += n - 1;
    return 1;
}
static int hle_try(A64 *c) {
    if (c->hle_st == 0) c->hle_st = hle_verify(c) ? 1 : 2;
    if (c->hle_st != 1) return 0;
    a64_phase = 5; int r = hle_paint32(c); a64_phase = 3;
    if (r == 0) c->hle_decl++;
    return r;
}
/* ---------------------------------------------------------------------------------------------------------------------------------
 * 0.4.761 HLE of the XNU SHA-256 block function (ARMv8 crypto extension, entry sha_pc = 0xfffffff0081d6460, K table 0x100 bytes before it):
 * x0 = state (8 words), x1 = number of 64-byte blocks (>= 1), x2 = data, x3 = K table (code-signature hashing in the kernel). The replacement is exact:
 * the function with its K table (243 words) must hash to the expected value; it saves v0-v7 and v16-v24 in a 272-byte stack frame and restores
 * them, so the only architectural effects are the state words, those 272 bytes of dead stack, x1 = 0, x2 += 64*n, x3 = K + 256, x4 = 0,
 * NZCV = 0110 (last `subs x1` reaching zero) and the step count 107 + 104*(n-1) + 21. Declines on anything unusual (unmapped / read-only /
 * overlapping memory, unaligned sp, alignment checking on, n outside 1..256, a timer that would fire inside). */
#define SHA_WORDS 243u
#define SHA_HASH 0x2a30e2e40344c273ull
static int sha_verify(A64 *c) {
    const uint64_t E = c->sha_pc - 0x100; uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned k = 0; k < SHA_WORDS; k++) { uint32_t w; if (!hle_rd32(c, E + 4ull * k, &w)) return 0; for (int b = 0; b < 4; b++) { h ^= (w >> (8 * b)) & 0xff; h *= 0x100000001b3ull; } }
    return h == SHA_HASH;
}
static int hle_rdbuf(A64 *c, uint64_t va, uint8_t *dst, uint64_t len) {
    if (!hle_pages_ok(c, va, len, 0)) return 0;
    while (len) { unsigned k = 0x1000u - (unsigned)(va & 0xfff); if (k > len) k = (unsigned)len; const uint8_t *p = hle_hp(c, va, k, 0); if (!p) return 0; memcpy(dst, p, k); dst += k; va += k; len -= k; }
    return 1;
}
static int hle_wrbuf(A64 *c, uint64_t va, const uint8_t *src, uint64_t len) {   /* 0 ok, -1 fault inside st() */
    const int slow = c->mw_any || c->vw_val;
    while (len) { unsigned k = 0x1000u - (unsigned)(va & 0xfff); if (k > len) k = (unsigned)len; uint8_t *hp = slow ? NULL : hle_hp(c, va, k, 1);
        if (hp) { memcpy(hp, src, k); jit_store_chk(c, hp, k); } else for (unsigned q = 0; q < k; q += 8) { uint64_t v; memcpy(&v, src + q, 8); if (st(c, va + q, 3, v)) return -1; }
        src += k; va += k; len -= k; }
    return 0;
}
/* 0.4.772 MODELLED sparse block store behind the modelled disk0: 4 KiB blocks kept only once written (hash chains), zeros for everything else.
 * IOMedia::read/write (new signature: this, client, byteStart, IOMemoryDescriptor*, IOStorageAttributes*, IOStorageCompletion*) are replaced by this HLE:
 * bounds check against the media size ([this+168]) and base ([this+160]); the descriptor's kernel-virtual ranges (count [d+104], array [d+96], 16-byte {addr,len}, total length [d+80])
 * are filled from / copied into the store; then completion->action(target, parameter, 0, bytes) is called (re-entering this hook as the return address) and the call returns 0. */
typedef struct DsBlk { struct DsBlk *next; uint64_t lba; uint8_t d[4096]; } DsBlk;
static DsBlk *ds_find(A64 *c, uint64_t lba, int create) {
    if (!c->ds_tab) { if (!create) return NULL; c->ds_tab = calloc(4096, sizeof(DsBlk *)); if (!c->ds_tab) return NULL; }
    DsBlk **hb = &((DsBlk **)c->ds_tab)[(lba * 0x9E3779B97F4A7C15ull) >> 52];
    for (DsBlk *b = *hb; b; b = b->next) if (b->lba == lba) return b;
    if (!create) return NULL;
    DsBlk *b = calloc(1, sizeof *b); if (!b) return NULL; b->lba = lba; b->next = *hb; *hb = b; c->ds_n++; return b;
}
static void ds_rw_raw(A64 *c, uint64_t off, uint8_t *buf, uint64_t len, int wr) {
    while (len) { uint64_t lba = off >> 12; unsigned o = (unsigned)(off & 4095), k = 4096 - o; if (k > len) k = (unsigned)len;
        if (wr) { int zero = 1; for (unsigned q = 0; q < k; q++) if (buf[q]) { zero = 0; break; } DsBlk *b = ds_find(c, lba, 0); if (!b && !zero) b = ds_find(c, lba, 1); if (b) memcpy(b->d + o, buf, k); }
        else { DsBlk *b = ds_find(c, lba, 0); if (b) memcpy(buf, b->d + o, k); else if (c->dsk_read && c->dsk_read(c->dsk, off, buf, k) == 0) {} else memset(buf, 0, k); }
        off += k; buf += k; len -= k; }
}
/* 0.4.799 MODELLED: the IPSW's rootfs DMG has an EFI partition as GPT entry 1 and the APFS container as entry 2 (disk0s2), but a real iPhone has the APFS container as disk0s1
   and launchd's "fsck-safe" boot task checks /dev/rdisk0s1 (here: the FAT/EFI partition -> "Boot task failed: fsck-safe"). The GPT the kernel's partition scheme reads is presented with entry 1
   removed (APFS moves up to slot 1, the entry table CRC and the header CRC are recomputed); nothing else on the disk changes. Off with XN_NOGPTSWAP=1 (then boot-args use rd=disk0s2s1). */
static uint32_t gpt_crc32(const uint8_t *p, size_t n) { uint32_t c = 0xFFFFFFFFu; for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); } return ~c; }
static uint8_t *g_gpt_hdr, *g_gpt_ent; static uint64_t g_gpt_entoff, g_gpt_entlen; static int g_gpt_st;   /* st 0 untried, 1 ready, 2 not applicable */
static void gpt_prepare(A64 *c) {
    uint8_t h[512]; g_gpt_st = 2; ds_rw_raw(c, 512, h, 512, 0);
    if (memcmp(h, "EFI PART", 8)) return;
    uint32_t hs = h[12] | h[13] << 8 | h[14] << 16 | (uint32_t)h[15] << 24, ne = h[80] | h[81] << 8 | h[82] << 16 | (uint32_t)h[83] << 24, es = h[84] | h[85] << 8 | h[86] << 16 | (uint32_t)h[87] << 24;
    uint64_t el = 0; for (int k = 7; k >= 0; k--) el = el << 8 | h[72 + k];
    if (hs < 92 || hs > 512 || es != 128 || ne == 0 || ne > 256 || el < 2) return;
    uint8_t *e = malloc((size_t)ne * es); if (!e) return;
    ds_rw_raw(c, el * 512, e, (uint64_t)ne * es, 0);
    static const uint8_t z[16] = {0};
    if (memcmp(e, z, 16) == 0 || memcmp(e + 128, z, 16) == 0 || memcmp(e + 256, z, 16) != 0 || 0) { /* need two used entries, then the rest as it is */ }
    if (memcmp(e, z, 16) == 0 || memcmp(e + 128, z, 16) == 0) { free(e); return; }
    memcpy(e, e + 128, 128); memset(e + 128, 0, 128);
    uint32_t ec = gpt_crc32(e, (size_t)ne * es); h[88] = ec; h[89] = ec >> 8; h[90] = ec >> 16; h[91] = ec >> 24;
    h[16] = h[17] = h[18] = h[19] = 0; uint32_t hc = gpt_crc32(h, hs); h[16] = hc; h[17] = hc >> 8; h[18] = hc >> 16; h[19] = hc >> 24;
    g_gpt_hdr = malloc(512); if (!g_gpt_hdr) { free(e); return; } memcpy(g_gpt_hdr, h, 512);
    g_gpt_ent = e; g_gpt_entoff = el * 512; g_gpt_entlen = (uint64_t)ne * es; g_gpt_st = 1;
    fprintf(stderr, "[gpt] MODELLED: GPT entry 1 (EFI) hidden, APFS container presented as slot 1 (disk0s1), entries crc %08x header crc %08x\n", ec, hc);
}
static void ds_rw(A64 *c, uint64_t off, uint8_t *buf, uint64_t len, int wr) {
    ds_rw_raw(c, off, buf, len, wr);
    if (wr || off >= 0x100000 || !c->dsk_bytes || getenv("XN_NOGPTSWAP")) return;
    if (!g_gpt_st) gpt_prepare(c);
    if (g_gpt_st != 1) return;
    uint64_t lo = off, hi = off + len;
    if (hi > 512 && lo < 1024) { uint64_t a = lo > 512 ? lo : 512, b = hi < 1024 ? hi : 1024; memcpy(buf + (a - off), g_gpt_hdr + (a - 512), b - a); }
    if (hi > g_gpt_entoff && lo < g_gpt_entoff + g_gpt_entlen) { uint64_t a = lo > g_gpt_entoff ? lo : g_gpt_entoff, b = hi < g_gpt_entoff + g_gpt_entlen ? hi : g_gpt_entoff + g_gpt_entlen; memcpy(buf + (a - off), g_gpt_ent + (a - g_gpt_entoff), b - a); }
}
/* returns 1 when the hook consumed the step (pc/regs set) */

/* 0.4.792 diagnostic ORACLE: once the code-signature blob of the dyld shared cache has been delivered (a >1 MiB read starting with the 0xfade0cc0 magic), every page
   the io HLE delivers afterwards is hashed (SHA-256, 4 KiB) and looked up in that blob's code-slot table: a read whose pages are partly/all absent was delivered wrong. */
static uint32_t csh_rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void csh_sha256(const uint8_t *m, size_t n, uint8_t out[32]) {
    static const uint32_t K[64] = {0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t blk[128]; size_t full = n & ~(size_t)63, rem = n - full; memcpy(blk, m + full, rem); blk[rem] = 0x80; size_t pl = rem < 56 ? 64 : 128; memset(blk + rem + 1, 0, pl - rem - 1);
    uint64_t bits = (uint64_t)n * 8; for (int i = 0; i < 8; i++) blk[pl - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < full + pl; off += 64) {
        const uint8_t *q = off < full ? m + off : blk + (off - full); uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)q[4*i] << 24 | (uint32_t)q[4*i+1] << 16 | (uint32_t)q[4*i+2] << 8 | q[4*i+3];
        for (int i = 16; i < 64; i++) { uint32_t s0 = csh_rotr(w[i-15],7) ^ csh_rotr(w[i-15],18) ^ (w[i-15] >> 3), s1 = csh_rotr(w[i-2],17) ^ csh_rotr(w[i-2],19) ^ (w[i-2] >> 10); w[i] = w[i-16] + s0 + w[i-7] + s1; }
        uint32_t a=h[0],b=h[1],cc=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) { uint32_t S1 = csh_rotr(e,6) ^ csh_rotr(e,11) ^ csh_rotr(e,25), ch = (e & f) ^ (~e & g), t1 = hh + S1 + ch + K[i] + w[i], S0 = csh_rotr(a,2) ^ csh_rotr(a,13) ^ csh_rotr(a,22), mj = (a & b) ^ (a & cc) ^ (b & cc), t2 = S0 + mj; hh=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2; }
        h[0]+=a;h[1]+=b;h[2]+=cc;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh; }
    for (int i = 0; i < 8; i++) { out[4*i] = h[i] >> 24; out[4*i+1] = h[i] >> 16; out[4*i+2] = h[i] >> 8; out[4*i+3] = h[i]; }
}
static uint64_t *csh_tab; static uint64_t csh_mask; static uint64_t csh_n;
static void csh_add(uint64_t k) { uint64_t i = (k * 0x9E3779B97F4A7C15ull) >> 20 & csh_mask; while (csh_tab[i] && csh_tab[i] != k) i = (i + 1) & csh_mask; csh_tab[i] = k; }
static int csh_has(uint64_t k) { uint64_t i = (k * 0x9E3779B97F4A7C15ull) >> 20 & csh_mask; while (csh_tab[i]) { if (csh_tab[i] == k) return 1; i = (i + 1) & csh_mask; } return 0; }
static uint32_t csh_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void csh_init(const uint8_t *b, uint64_t len) {
    if (csh_tab || len < 64 || csh_be32(b) != 0xfade0cc0u) return;
    uint32_t cnt = csh_be32(b + 8); csh_mask = (1u << 20) - 1; csh_tab = calloc(csh_mask + 1, 8); if (!csh_tab) return;
    for (uint32_t i = 0; i < cnt && 12 + 8 * i + 8 <= len; i++) { uint32_t off = csh_be32(b + 12 + 8 * i + 4); if (off + 44 > len || csh_be32(b + off) != 0xfade0c02u) continue;
        uint32_t ho = csh_be32(b + off + 16), ns = csh_be32(b + off + 24), nc = csh_be32(b + off + 28); unsigned hs = b[off + 36], ht = b[off + 37], pg = b[off + 39];
        fprintf(stderr, "[io-cs] CD slot %u at %x: hashType=%u hashSize=%u pageLog2=%u nCode=%u nSpecial=%u\n", i, off, ht, hs, pg, nc, ns);
        if (ht != 2 || hs != 32 || pg != 12) continue;
        for (uint32_t k = 0; k < nc && (uint64_t)ho + 32 * (uint64_t)k + 32 <= len; k++) { uint64_t key; memcpy(&key, b + off + ho + 32 * (uint64_t)k, 8); if (key) { csh_add(key); csh_n++; } } }
    fprintf(stderr, "[io-cs] oracle ready: %llu SHA-256 page hashes\n", (unsigned long long)csh_n);
}
static void csh_check(const uint8_t *b, uint64_t len, uint64_t start) {
    if (!csh_tab || !csh_n) return; static int nl; unsigned f = 0, n = 0, zero = 0; char mp[80]; unsigned mpl = 0;
    for (uint64_t o = 0; o + 4096 <= len; o += 4096) { uint8_t h[32]; csh_sha256(b + o, 4096, h); uint64_t key; memcpy(&key, h, 8); int hit = csh_has(key); n++; f += hit; if (mpl < sizeof mp - 1) mp[mpl++] = hit ? '+' : '-'; }
    (void)zero; mp[mpl] = 0; if (nl++ < 600 && f) fprintf(stderr, "[io-cs] start=%llx len=%llx found=%u/%u %s\n", (unsigned long long)start, (unsigned long long)len, f, n, mp);
}
/* 0.4.791: does the UPL's own page list (word 7 of the ioGMDData payload) differ from the contiguous run [ppn-cnt+1..ppn]? 1 = yes and the list is fully inside RAM (use it) */
static int upl_list_differs(A64 *c, uint64_t d, unsigned cnt, uint64_t ppn) {
    if (cnt < 2) return 0;
    uint64_t od = 0, pl = 0, plist = 0;
    if (rt_rd(c, d + 144, &od) || rt_rd(c, od + 24, &pl) || rt_rd(c, pl + 56, &plist) || (plist >> 36) != 0xffffffeull) return 0;
    int diff = 0;
    for (unsigned k = 0; k < cnt; k++) { uint64_t ew = 0; if (rt_rd(c, plist + 8 * (uint64_t)k, &ew)) return 0; uint64_t pp = (uint64_t)(uint32_t)ew << 14; if (pp < 0x800000000ull || pp + 0x4000 > 0x900000000ull) return 0; if ((uint32_t)ew != (uint32_t)(ppn - (cnt - 1) + k)) diff = 1; }
    if (diff) { static int nlog; if (nlog++ < 20) fprintf(stderr, "[io-mism] d=%llx cnt=%u ppn=%llx list differs from the contiguous run\n", (unsigned long long)d, cnt, (unsigned long long)ppn); }
    return diff;
}
static int io_rw_hook(A64 *c, uint64_t pc, int wr) {
    if (c->x[30] == pc) {   /* continuation after the completion action returned */
        for (int k = 0; k < c->io_n; k++) if (c->io_sp[k] == c->sp) { c->x[0] = 0; c->pc = c->io_lr[k]; c->io_n--; c->io_sp[k] = c->io_sp[c->io_n]; c->io_lr[k] = c->io_lr[c->io_n]; c->steps++; return 1; }
        c->x[0] = 0xe00002bcull; c->pc = c->x[30]; c->steps++; return 1;
    }
    c->io_calls++;
    uint64_t med = c->x[0], start = c->x[2], d = c->x[3], comp = c->x[5], size = 0, base = 0, len = 0, rarr = 0, rcnt = 0, w = 0, lr = c->x[30];
    int ok = !rt_rd(c, med + 168, &size) && !rt_rd(c, med + 160, &base) && !rt_rd(c, d + 80, &len) && !rt_rd(c, d + 96, &rarr) && !rt_rd(c, d + 104, &rcnt);
    { uint64_t vp0 = 0;   /* 0.4.800: an IOSubMemoryDescriptor (vtable 0xfffffff0077eb948: _parent at +96, _start at +104) at offset 0 of the real descriptor: the clamped tail read of fsck_hfs (0x7000 of a 0x8000 buffer) */
      if (ok && !rt_rd(c, d, &vp0) && vp0 == 0xfffffff0077eb948ull && rcnt == 0 && (rarr >> 36) == 0xffffffeull) { uint64_t par = rarr; ok = !rt_rd(c, par + 96, &rarr) && !rt_rd(c, par + 104, &rcnt); d = par; } }
    if (ok && (len == 0 || len > (16u << 20) || rcnt == 0 || rcnt > 16 || start + len < start || start + len > size)) ok = 0;
    if (ok) { uint64_t done = 0, off = base + start;
        uint64_t iov = rarr, niov = rcnt, p0 = 0;   /* 0.4.796: a kIOMemoryTypeUIO descriptor (raw device read by fsck_hfs): _ranges points at the caller's uio_t; its iovec array pointer is the first word (inside the uio), the iovec count the second */
        if (!rt_rd(c, rarr, &p0) && (p0 >> 48) == 0xffffull && p0 > rarr && p0 < rarr + 0x100 && !rt_rd(c, rarr + 8, &niov) && niov >= 1 && niov <= 16) iov = p0; else niov = rcnt;
        for (uint64_t r = 0; r < niov && done < len && ok; r++) { uint64_t ra = 0, rl = 0; if (rt_rd(c, iov + 16 * r, &ra) || rt_rd(c, iov + 16 * r + 8, &rl)) { ok = 0; break; }
            if (rl > len - done) rl = len - done;
            if ((ra >> 48) != 0xffffull && (ra >> 48) != 0) { ok = 0; break; }   /* kernel virtual, or (0.4.793) a user VA of the calling thread (fsck_hfs reads /dev/rdisk0s1 into its own buffer; the caller's TTBR0 is live) */
            if ((ra >> 48) == 0 && !wr) { c->fsck_ttbr = c->ttbr0_el1; int pk = hle_pages_ok(c, ra, rl ? rl : 1, 1); static int nu; if (nu++ < 12) fprintf(stderr, "[io-uio] user ra=%llx rl=%llx resident+writable=%d iov=%llx niov=%llu\n", (unsigned long long)ra, (unsigned long long)rl, pk, (unsigned long long)iov, (unsigned long long)niov); if (!pk) {   /* 0.4.798: the caller's buffer is not wired (demand-zero page of fsck_hfs): raise the data abort the driver's own access would have raised, at the hook entry, so the kernel faults the page in (vm_fault) and the hook runs again */
                static uint64_t lastf; static int nf; uint64_t fva = ra, fpa = 0; unsigned fsc = 0x07;
                for (uint64_t q = ra & ~0xfffull; q < ra + (rl ? rl : 1); q += 0x1000) { uint64_t qq = q < ra ? ra : q; if (!MMU_ON(c)) break; if (xlate(c, qq, &fpa) >= 0) { fva = qq; fsc = 0x07; break; } if ((c->last_ro & 1) && !((qq >> 55) & 1)) { fva = qq; fsc = 0x0F; break; } }
                if (fva == lastf) nf++; else { lastf = fva; nf = 1; }
                if (nf <= 3) { fprintf(stderr, "[io-uio] page-in fault va=%llx fsc=%x try=%d\n", (unsigned long long)fva, fsc, nf); c->pc = pc; return abort_data(c, fva, true, fsc); }
                ok = 0; break; } }   /* 0.4.797: never fault inside the HLE */
            uint8_t *tmp = malloc(rl ? rl : 1); if (!tmp) { ok = 0; break; }
            if (wr) { if (!hle_rdbuf(c, ra, tmp, rl)) ok = 0; else ds_rw(c, off + done, tmp, rl, 1); }
            else { ds_rw(c, off + done, tmp, rl, 0); if (hle_wrbuf(c, ra, tmp, rl)) ok = 0; }
            free(tmp); done += rl; }
        if (ok && done != len) ok = 0; }
    if (!ok && !wr && rarr == 0 && rcnt == 0 && len && len <= (1u << 24) && !rt_rd(c, med + 168, &size) && start + len <= size) {
        /* 0.4.780 MODELLED: a UPL-backed IOGeneralMemoryDescriptor (the vnode pager / vn_rdwr into a kernel buffer): no range array; the pages are an upl_page_info list
           (8 bytes each, ppnum in the low 32 bits) inside the ioGMDData that sits inline at d+0x138 (pointer at d+288), the first entry 24 bytes into it. ppnum is in
           16 KiB pages (pa = ppn << 14); the kernel reaches RAM through a linear map whose offset is calibrated from the descriptor object itself. */
        {   /* 0.4.781 MODELLED: the destination of a UPL-backed IOGeneralMemoryDescriptor is the physical run described at d+152 = { ppnum (16 KiB units) << 32 | page count }; the ioGMDData page list is stale/shared. */
            uint64_t e19 = 0; unsigned cnt = 0;
            if (!rt_rd(c, d + 152, &e19)) { uint64_t ppn = e19 >> 32; cnt = (unsigned)(e19 & 0xffffffffu); uint64_t np2 = (len + 0x3fff) >> 14; uint64_t pa = (cnt ? ppn - (cnt - 1) : ppn) << 14; /* verified by the kernel's own copy-out: the run is [ppn-cnt+1 .. ppn], the data starts at its first page */
                if (ppn && cnt == np2 && cnt <= 8192 && pa >= 0x800000000ull && pa + len <= 0x900000000ull) { uint8_t *buf = malloc(len); int ldf = upl_list_differs(c, d, cnt, ppn); uint8_t *hp = (buf && cnt <= 64 && !ldf) ? ptr(c, pa, len) : NULL; /* cnt > 64: see the page-list path below */
                    if (hp) { ds_rw(c, base + start, buf, len, 0); csh_check(buf, len, start); memcpy(hp, buf, len); jit_store_chk(c, hp, len); ok = 1; if (c->io_fail < 4 || c->io_calls < 40) fprintf(stderr, "[io-upl3] d=%llx pa=%llx cnt=%u len=%llx first8=%016llx\n", (unsigned long long)d, (unsigned long long)pa, cnt, (unsigned long long)len, (unsigned long long)(*(uint64_t *)buf)); }
                    if ((cnt > 64 || ldf) && !ok && buf) { /* 0.4.788: a big UPL is scattered: the real upl_page_info list (8 bytes each, ppnum in the low 32 bits, one per 16 KiB page) is
                           pointed at by word 7 of the ioGMDData payload (OSData at d+144, data pointer at +24); its last entry equals the ppn held at d+152 */
                        uint64_t od2 = 0, pl = 0, plist = 0, lastw = 0; int good = !rt_rd(c, d + 144, &od2) && !rt_rd(c, od2 + 24, &pl) && !rt_rd(c, pl + 56, &plist) && (plist >> 36) == 0xffffffeull
                            && !rt_rd(c, plist + 8 * (uint64_t)(cnt - 1), &lastw);
                        if (good) { ds_rw(c, base + start, buf, len, 0); if (len > (1u << 20)) csh_init(buf, len); else csh_check(buf, len, start); unsigned k2;
                            for (k2 = 0; k2 < cnt; k2++) { uint64_t ew = 0; if (rt_rd(c, plist + 8 * (uint64_t)k2, &ew)) break; uint64_t ppa = (uint64_t)(uint32_t)ew << 14; uint64_t n2 = len - (uint64_t)k2 * 0x4000; if (n2 > 0x4000) n2 = 0x4000;
                                uint8_t *pp2 = (ppa >= 0x800000000ull && ppa + 0x4000 <= 0x900000000ull) ? ptr(c, ppa, n2) : NULL; if (!pp2) break; memcpy(pp2, buf + (uint64_t)k2 * 0x4000, n2); jit_store_chk(c, pp2, n2); }
                            if (k2 == cnt) ok = 1;
                            fprintf(stderr, "[io-upl4] d=%llx plist=%llx cnt=%u len=%llx ok=%d first8=%016llx\n", (unsigned long long)d, (unsigned long long)plist, cnt, (unsigned long long)len, ok, (unsigned long long)(*(uint64_t *)buf)); }
                        if (!good) { /* 0.4.789 diag: list as runs of consecutive ppns, 1100 entries, and where ppn shows up */
                            uint64_t pv = 0, rs = 0; unsigned rl2 = 0, hit = 0xffffffffu; fprintf(stderr, "[io-runs] plist=%llx:", (unsigned long long)plist);
                            for (unsigned k3 = 0; k3 < 1100; k3++) { uint64_t ew = 0; if (rt_rd(c, plist + 8 * (uint64_t)k3, &ew)) break; uint32_t pn = (uint32_t)ew; if (pn == (uint32_t)ppn && hit == 0xffffffffu) hit = k3;
                                if (rl2 && pn == pv + 1) { pv = pn; rl2++; } else { if (rl2) fprintf(stderr, " %llx+%u", (unsigned long long)rs, rl2); rs = pn; pv = pn; rl2 = 1; } }
                            fprintf(stderr, " %llx+%u hit=%u\n", (unsigned long long)rs, rl2, hit); }
                        if (!good) fprintf(stderr, "[io-upl4] bad list d=%llx plist=%llx last=%llx ppn=%llx\n", (unsigned long long)d, (unsigned long long)plist, (unsigned long long)lastw, (unsigned long long)ppn); }
                    if (cnt > 1) { uint64_t q[72]; for (int k = 0; k < 72; k++) { q[k] = 0; rt_rd(c, d + 8 * k, &q[k]); } fprintf(stderr, "[io-up3d] d=%llx:", (unsigned long long)d); for (int k = 0; k < 72; k++) fprintf(stderr, " %llx", (unsigned long long)q[k]); fprintf(stderr, "\n"); for (int k = 0; k < 72; k++) if ((q[k] >> 36) == 0xffffffeull && k > 0 && k != 18) { uint64_t qq[16]; for (int z = 0; z < 16; z++) { qq[z] = 0; rt_rd(c, q[k] + 8 * z, &qq[z]); } fprintf(stderr, "[io-up3d] +%d -> %llx:", k * 8, (unsigned long long)q[k]); for (int z = 0; z < 16; z++) fprintf(stderr, " %llx", (unsigned long long)qq[z]); fprintf(stderr, "\n"); } }
                    free(buf); } } }
        if (!ok) {
        uint64_t gmd = 0, dpa = 0; int u = !rt_rd(c, d + 288, &gmd) && (gmd >> 36) == 0xffffffeull && (MMU_ON(c) ? xlate(c, d, &dpa) < 0 : 0);
        if (!u && MMU_ON(c) && xlate(c, d, &dpa) < 0) {   /* the ioGMDData is not inline: _memoryEntries (an OSData at d+144) points at it (data pointer at +24) */
            uint64_t od = 0; gmd = 0;
            if (!rt_rd(c, d + 144, &od) && (od >> 36) == 0xffffffeull && !rt_rd(c, od + 24, &gmd) && (gmd >> 36) == 0xffffffeull) u = 1;
            if (c->io_fail < 6) { uint64_t g[8]; for (int z = 0; z < 8; z++) { g[z] = 0; rt_rd(c, gmd + 8 * z, &g[z]); } fprintf(stderr, "[io-upl2] od=%llx gmd=%llx u=%d:", (unsigned long long)od, (unsigned long long)gmd, u); for (int z = 0; z < 8; z++) fprintf(stderr, " %llx", (unsigned long long)g[z]); fprintf(stderr, "\n"); } }
        if (u) { uint64_t delta = d - dpa, done = 0; unsigned np = (unsigned)((len + 0x3fff) >> 14); u = np >= 1 && np <= 64;
            uint8_t *buf = u ? malloc(len) : NULL; if (!buf) u = 0;
            if (u) { ds_rw(c, base + start, buf, len, 0);
                for (unsigned k = 0; k < np && u; k++) { uint64_t ent = 0; if (rt_rd(c, gmd + 24 + 8 * k, &ent)) { u = 0; break; } uint64_t pa = (ent & 0xffffffffull) << 14, va = pa + delta, n = len - done > 0x4000 ? 0x4000 : len - done;
                    int wf = (pa < 0x800000000ull || pa >= 0x900000000ull) ? -2 : ({ uint8_t *hp = ptr(c, pa, n); hp ? (memcpy(hp, buf + done, n), jit_store_chk(c, hp, n), 0) : -3; }); if (c->io_fail < 4) fprintf(stderr, "[io-upl] k=%u ent=%llx pa=%llx va=%llx wf=%d\n", k, (unsigned long long)ent, (unsigned long long)pa, (unsigned long long)va, wf); if (wf) { u = 0; break; } done += n; }
                if (u) { uint64_t e19 = 0; if (!rt_rd(c, d + 152, &e19)) { uint64_t pa2 = (e19 >> 32) << 14; uint64_t ent0 = 0; rt_rd(c, gmd + 24, &ent0); if ((e19 >> 32) && pa2 >= 0x800000000ull && pa2 < 0x900000000ull && pa2 != ((ent0 & 0xffffffffull) << 14) && len <= 0x4000) { uint8_t *hp2 = ptr(c, pa2, len); if (hp2) { memcpy(hp2, buf, len); jit_store_chk(c, hp2, len); fprintf(stderr, "[io-upl] also wrote pa=%llx (d+152 page)\n", (unsigned long long)pa2); } } } }
                if (c->io_fail < 4) { uint64_t q[72], g[16]; for (int k = 0; k < 72; k++) { q[k] = 0; rt_rd(c, d + 8 * k, &q[k]); } for (int z = 0; z < 16; z++) { g[z] = 0; rt_rd(c, gmd + 8 * z, &g[z]); } fprintf(stderr, "[io-updesc] d=%llx:", (unsigned long long)d); for (int k = 0; k < 72; k++) fprintf(stderr, " %llx", (unsigned long long)q[k]); fprintf(stderr, "\n[io-upgmd] gmd=%llx:", (unsigned long long)gmd); for (int z = 0; z < 16; z++) fprintf(stderr, " %llx", (unsigned long long)g[z]); fprintf(stderr, "\n"); }
                if (c->io_fail < 4) fprintf(stderr, "[io-upl] d=%llx np=%u delta=%llx ok=%d first8=%016llx\n", (unsigned long long)d, np, (unsigned long long)delta, u, (unsigned long long)(*(uint64_t *)buf)); if (c->io_fail < 4) { fprintf(stderr, "[io-upl] hex:"); for (int q = 0; q < 96 && q < (int)len; q++) fprintf(stderr, "%s%02x", (q & 15) ? "" : "\n[io-upl] ", buf[q]); fprintf(stderr, "\n"); } free(buf); }
            if (u) ok = 1; } }
        }
    if (!ok && c->io_fail < 4 && rarr && rcnt) { uint64_t ra = 0, rl = 0, pa = 0; rt_rd(c, rarr, &ra); rt_rd(c, rarr + 8, &rl); int xr = MMU_ON(c) ? xlate(c, ra, &pa) : 0;   /* 0.4.794 diag */
        fprintf(stderr, "[io-hle] range0 ra=%llx rl=%llx xlate=%d pa=%llx pages_ok=%d wr=%d\n", (unsigned long long)ra, (unsigned long long)rl, xr, (unsigned long long)pa, hle_pages_ok(c, ra, rl ? rl : 1, 1), wr); }
    if (!ok && c->io_fail < 4) fprintf(stderr, "[io-hle] fail med=%llx start=%llx d=%llx size=%llx base=%llx len=%llx rarr=%llx rcnt=%llx comp=%llx\n", (unsigned long long)med, (unsigned long long)start, (unsigned long long)d, (unsigned long long)size, (unsigned long long)base, (unsigned long long)len, (unsigned long long)rarr, (unsigned long long)rcnt, (unsigned long long)comp);
    if (!ok && c->io_fail < 4) { uint64_t q[72]; for (int k = 0; k < 72; k++) { q[k] = 0; rt_rd(c, d + 8 * k, &q[k]); } fprintf(stderr, "[io-desc] d=%llx:", (unsigned long long)d); for (int k = 0; k < 72; k++) fprintf(stderr, " %llx", (unsigned long long)q[k]); fprintf(stderr, "\n"); uint64_t v = 0; for (int k = 0; k < 72; k++) if ((q[k] >> 36) == 0xffffffeull && k > 0) { uint64_t qq[24]; for (int z = 0; z < 24; z++) qq[z] = 0, rt_rd(c, q[k] + 8 * z, &qq[z]); fprintf(stderr, "[io-desc] +%d -> %llx:", k * 8, (unsigned long long)q[k]); for (int z = 0; z < 24; z++) fprintf(stderr, " %llx", (unsigned long long)qq[z]); fprintf(stderr, "\n"); } (void)v; }
    if (!ok) { c->io_fail++;
        /* 0.4.800: IOStorage::read returns void, the completion is the only answer: returning without calling it left the caller (fsck_hfs reading past the end of the container) waiting forever.
           Complete with an error (kIOReturnBadArgument for a request beyond the media, kIOReturnError otherwise), exactly what IOMedia::read does for a bad request. */
        uint64_t tgt = 0, act = 0, par = 0; uint64_t st = (size && start + len > size) ? 0xe00002c2ull : 0xe00002bcull;
        if (comp && !rt_rd(c, comp, &tgt) && !rt_rd(c, comp + 8, &act) && !rt_rd(c, comp + 16, &par) && (act >> 32) == 0xfffffff0ull && c->io_n < 8) {
            if (c->io_fail <= 8) fprintf(stderr, "[io-hle] completing with error %llx (start=%llx len=%llx size=%llx)\n", (unsigned long long)st, (unsigned long long)start, (unsigned long long)len, (unsigned long long)size);
            c->io_sp[c->io_n] = c->sp; c->io_lr[c->io_n++] = lr;
            c->x[0] = tgt; c->x[1] = par; c->x[2] = st; c->x[3] = 0; c->x[30] = pc; c->pc = act; c->steps++; return 1; }
        c->x[0] = 0xe00002bcull; c->pc = lr; c->steps++; return 1; }
    if (wr) c->io_wr += len; else c->io_rd += len;
    if (c->io_calls <= 2000) fprintf(stderr, "[io-trace] %s media=%llx base=%llx start=%llx len=%llx st=%llu first8=%016llx\n", wr ? "W" : "R", (unsigned long long)med, (unsigned long long)base, (unsigned long long)start, (unsigned long long)len, (unsigned long long)c->steps, 0ull);
    if (start == 0x4000 && c->io_calls <= 2000) { fprintf(stderr, "[io-bt] lr=%llx", (unsigned long long)c->x[30]); uint64_t fp = c->x[29]; for (int k = 0; k < 14 && fp; k++) { uint64_t nf = 0, rl = 0; if (rt_rd(c, fp, &nf) || rt_rd(c, fp + 8, &rl)) break; fprintf(stderr, " %llx", (unsigned long long)(rl & 0xfffffffffull)); if (nf <= fp) break; fp = nf; } fprintf(stderr, "\n"); }
    uint64_t tgt = 0, act = 0, par = 0;
    if (comp && !rt_rd(c, comp, &tgt) && !rt_rd(c, comp + 8, &act) && !rt_rd(c, comp + 16, &par) && (act >> 32) == 0xfffffff0ull && c->io_n < 8) {
        c->io_sp[c->io_n] = c->sp; c->io_lr[c->io_n++] = lr;
        c->x[0] = tgt; c->x[1] = par; c->x[2] = 0; c->x[3] = len; c->x[30] = pc; c->pc = act; c->steps++; return 1; }
    (void)w; c->x[0] = 0; c->pc = lr; c->steps++; return 1;
}
static inline uint32_t sha_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void sha_compress(uint32_t s[8], const uint8_t *blk) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    uint32_t w[64], a = s[0], b = s[1], cc = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (int i = 0; i < 16; i++) w[i] = ((uint32_t)blk[4 * i] << 24) | ((uint32_t)blk[4 * i + 1] << 16) | ((uint32_t)blk[4 * i + 2] << 8) | blk[4 * i + 3];
    for (int i = 16; i < 64; i++) { const uint32_t s0 = sha_ror(w[i - 15], 7) ^ sha_ror(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = sha_ror(w[i - 2], 17) ^ sha_ror(w[i - 2], 19) ^ (w[i - 2] >> 10); w[i] = w[i - 16] + s0 + w[i - 7] + s1; }
    for (int i = 0; i < 64; i++) {
        const uint32_t S1 = sha_ror(e, 6) ^ sha_ror(e, 11) ^ sha_ror(e, 25), ch = (e & f) ^ (~e & g), t1 = h + S1 + ch + K[i] + w[i];
        const uint32_t S0 = sha_ror(a, 2) ^ sha_ror(a, 13) ^ sha_ror(a, 22), mj = (a & b) ^ (a & cc) ^ (b & cc), t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += cc; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}
static int hle_sha256(A64 *c) {
    const uint64_t st0 = c->x[0], data = c->x[2], nb = c->x[1], sp = c->sp;
    if (nb < 1 || nb > 256 || (sp & 15) || (c->sctlr_el1 & 2)) return 0;
    const uint64_t dl = nb * 64, fr = sp - 272;
    if (st0 + 32 < st0 || data + dl < data || hle_ovl(st0, 32, fr, 272) || hle_ovl(data, dl, fr, 272) || hle_ovl(st0, 32, data, dl)) return 0;
    if (!hle_pages_ok(c, st0, 32, 1) || !hle_pages_ok(c, fr, 272, 1)) return 0;
    static uint8_t buf[256 * 64]; uint8_t stb[32], fb[272]; uint32_t s[8];
    if (!hle_rdbuf(c, data, buf, dl) || !hle_rdbuf(c, st0, stb, 32)) return 0;
    const uint64_t n = 107 + 104 * (nb - 1) + 21;
    if (c->mode == A64_MODE_SYSTEM) {
        const uint64_t now = a64_counter(c);
        if ((c->cntv_ctl & 3) == 1 && c->cntv_cval > now && c->cntv_cval - now < n) return 0;
        if ((c->cntp_ctl & 3) == 1 && c->cntp_cval > now && c->cntp_cval - now < n) return 0;
    }
    memcpy(s, stb, 32); for (uint64_t b = 0; b < nb; b++) sha_compress(s, buf + 64 * b); memcpy(stb, s, 32);
    for (int q = 0; q < 8; q++) memcpy(fb + 16 * q, c->vr[q], 16);
    for (int q = 0; q < 8; q++) memcpy(fb + 128 + 16 * q, c->vr[16 + q], 16);
    memcpy(fb + 256, c->vr[24], 16);
    if (hle_wrbuf(c, fr, fb, 272) < 0) return -1;
    if (hle_wrbuf(c, st0, stb, 32) < 0) return -1;
    c->x[1] = 0; c->x[2] = data + dl; c->x[3] = c->sha_pc - 0x100 + 256; c->x[4] = 0;
    c->n = 0; c->z = 1; c->c = 1; c->v = 0;
    c->pc = c->x[30]; c->steps += n; c->sha_calls++; c->sha_saved += n - 1;
    return 1;
}
static int sha_try(A64 *c) {
    if (c->sha_st == 0) c->sha_st = sha_verify(c) ? 1 : 2;
    if (c->sha_st != 1) return 0;
    a64_phase = 5; int r = hle_sha256(c); a64_phase = 3;
    if (r == 0) c->sha_decl++;
    return r;
}
__attribute__((noinline)) static int step_hooks_a(A64 *c, uint64_t pc, uint32_t i) {
    if (__builtin_expect(c->e6_pc != 0, 0) && pc == 0xfffffff007ed1ca8ull) c->e6_arm = 1;   /* armed when load_init_program starts */
    if (__builtin_expect(c->e6_pc != 0, 0) && c->e6_arm && !c->e6_n && (i & 0xffc00000u) == 0xb9000000u && ((i >> 10) & 0xfff) == 21 && (i & 31) != 31 && ((i >> 5) & 31) != 31 && ((i >> 5) & 31) != 29 && (uint32_t)c->x[i & 31] == 6 && pc >= 0xfffffff007000000ull && pc < 0xfffffff00a800000ull) { c->e6_n = 1; c->e6_lr = c->x[30]; c->e6_x0 = pc; memcpy(c->e6_reg, c->x, sizeof c->e6_reg); for (unsigned hi = 0; hi < 64; hi++) c->e6_hist[hi] = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 64 + hi) % A64_PC_HIST]; }  /* 0.4.370: first kernel-text 32-bit store of 6 to [xN,#84] (b_error = ENXIO); e6_x0 holds the store pc */
    if (__builtin_expect(c->cap_pc != 0, 0) && pc == c->cap_pc && !c->cap_n) { c->cap_n = 1; for (int ci = 0; ci < 4; ci++) c->cap_x[ci] = c->x[ci]; for (unsigned hi = 0; hi < 512; hi++) { c->ret_snap_pc[hi] = c->ret_pc[(c->ret_i + hi) & 511]; c->ret_snap_x0[hi] = c->ret_x0[(c->ret_i + hi) & 511]; } for (unsigned hi = 0; hi < A64_PC_HIST; hi++) c->cap_hist[hi] = c->pc_hist[(c->pc_hist_i + hi) % A64_PC_HIST]; }
    if (__builtin_expect(c->hk_pc != 0, 0) && pc == c->hk_pc && c->x[19] >= 0x1000) { c->hk_n++; (void)st(c, c->x[19] + 0x10b, 1, 1); (void)st(c, c->x[19] + 0x10c, 1, 0); }   /* 0.4.354 MODELLED hook */
    if (__builtin_expect(c->wp_pc != 0, 0) && pc == c->wp_pc && !c->wp_pm_x0 && (c->x[30] & 0xfffffffffull) == 0x814a9f0ull) c->wp_pm_x0 = c->x[0];   /* 0.4.463 */
    if (__builtin_expect(c->fp_pc != 0, 0) && pc == 0xfffffff00814a8c0ull && c->fn_n < 200) { unsigned k = c->fn_n++; c->fn_s[k][0] = 0; if (!wp_str(c, c->x[0], c->fn_s[k], 32)) snprintf(c->fn_s[k], 32, "?"); else { size_t l = strlen(c->fn_s[k]); if (l + 8 < 40) snprintf(c->fn_s[k] + l, 40 - l, "@%x", ({ uint64_t sl = 0; wp_rd(c, c->x[29] + 8, &sl); (unsigned)(sl & 0xfffffu); })); } }   /* 0.4.515 +lr; 0.4.512 diagnostic only */
    if (__builtin_expect(c->fp_pc != 0, 0) && pc == 0xfffffff00814a7a0ull && c->fq_n < 16 && (c->x[30] & 0xfffffffffull) >= 0x82c0000ull && (c->x[30] & 0xfffffffffull) < 0x8330000ull) { unsigned k = c->fq_n++; c->fq_x0[k] = c->x[0]; c->fq_x1[k] = c->x[1]; c->fq_x2[k] = c->x[2]; c->fq_lr[k] = c->x[30]; c->fq_s[k][0] = 0; { size_t nn = 0; for (unsigned off = 0; off < 0x400 && nn < 100; off += 8) { uint64_t w, sp; char t[24]; if (wp_rd(c, c->x[0] + off, &w) || w < 0xffffffe000000000ull || wp_rd(c, w + 0x10, &sp) || sp < 0xffffffe000000000ull) continue; if (wp_str(c, sp, t, sizeof t)) nn += (size_t)snprintf(c->fq_s[k] + nn, sizeof c->fq_s[k] - nn, "%x=%s ", off, t); } } }   /* 0.4.510 diagnostic only: A7IOP-zone callers of publishFunctionParent(nub, RTBuddy); fq_s = role of x1 */
    if (__builtin_expect(c->fp_pc != 0, 0) && pc == c->fp_pc && c->fp_n < 6 && (c->x[30] & 0xfffffffffull) == 0x8178864ull) { unsigned k = c->fp_n++; c->fp_x0[k] = c->x[0]; c->fp_x1[k] = c->x[1]; c->fp_lr[k] = c->x[30]; c->fp_s[k][0] = 0; if (!wp_str(c, c->x[1], c->fp_s[k], 48)) c->fp_s[k][0] = 0; }   /* 0.4.467 diagnostic only */
    if (__builtin_expect(c->wp2_pc != 0, 0) && pc == c->wp2_pc && c->wp2_n < 8) { unsigned k = c->wp2_n++; c->wp2_x0[k] = c->x[0]; c->wp2_x19[k] = c->x[19]; c->wp2_x22[k] = c->x[22]; }   /* 0.4.460 diagnostic only */
    if (__builtin_expect(c->wp_pc != 0, 0) && pc == c->wp_pc && !c->wp_snap_done && (c->x[30] & 0xfffffffffull) == 0x816bdccull) { c->wp_snap_done = 1; wp_snapshot(c, c->x[0], 0); }   /* 0.4.444: PMGR wait */
    if (__builtin_expect(c->wp_pc != 0, 0) && c->wp_sn_n < 24 && pc == 0xfffffff0082e94dcull) {   /* 0.4.506 diagnostic: RTBuddy::start before the firmware-service wait: this+192 = role object; x0 field shows 'this' */ c->wp_sn[c->wp_sn_n][0] = 0; wp_snapshot(c, c->x[19] + 192, 2); c->wp_sn_lr2[c->wp_sn_n] = c->x[19]; c->wp_sn_n++; }
    if (__builtin_expect(c->wp_pc != 0, 0) && c->wp_sn_n < 24 && ((pc == c->wp_pc && (c->x[30] & 0xfffffffffull) == 0x816bdccull) || (pc == 0xfffffff008075e48ull && (c->x[30] & 0xfffffffffull) == 0x82e94ecull))) {   /* 0.4.492: also the wait of RTBuddy (0x8075e48 called from 0x82e94e8) */ c->wp_snap2_done = 1; c->wp_sn[c->wp_sn_n][0] = 0; wp_snapshot(c, c->x[0], 2); c->wp_sn_lr2[c->wp_sn_n] = c->x[0]; c->wp_sn_n++; }   /* 0.4.449: every resource wait (up to 24) */   /* 0.4.446: second waiter (thread via 81613c0) */
    if (__builtin_expect(c->wp_pc != 0, 0) && pc == c->wp_pc) { unsigned k = (c->wp_n++) & 15; c->wp_x0[k] = c->x[0]; c->wp_x1[k] = c->x[1]; if (pc == 0xfffffff0082e9becull) { uint64_t q = 0; if (!rt_rd(c, c->sp + 40, &q)) c->wp_x1[k] = q >> 32; /* requested state ([sp+44]) */ } c->wp_lr[k] = (pc == 0xfffffff0082e9becull) ? c->x[19] : c->x[30]; }   /* 0.4.429 diagnostic only; 0.4.627: at 0x82e9bec (after runAction in RTBuddy::setPowerState) x0=return value, "lr" slot = object x19 */
    /* 0.4.414 MODELLED one-shot call: the first time pc == ch_pc, x1/x2 are set, x30 = pc (the call returns to the same instruction, which then executes normally) and execution continues at ch_target */
    if (__builtin_expect(c->ch_pc != 0, 0) && pc == c->ch_pc && c->ch_n == 0) { c->ch_n = 1; c->x[1] = c->ch_x1; c->x[2] = c->ch_x2; c->x[30] = pc; c->pc = c->ch_target; c->steps++; return 1; }
    /* 0.4.675 MODELLED one-shot call (ASSUMPTION): at pc == bt_pc (entry of RTBuddy::setPowerState) with x0 = an RTBuddy whose DT flags look like ANS2 (bytes 289..294 = 0,0,1,0,0,1; [+336]==0; [+304]==0), the emulator issues ONE call bt_target(x0, 0, 0) - the kernel's own code that RTBuddyUserClient runs when a userspace daemon asks an IOP to boot without a firmware name. x0..x18 are saved and restored around it; the call returns to the same pc. */
    if (__builtin_expect(c->bt_pc != 0, 0) && pc == c->bt_pc) {
        if (c->bt_n == 0) { uint64_t q8 = 0, q3 = 0, q4 = 0;
            if (!rt_rd(c, c->x[0] + 288, &q8) && !rt_rd(c, c->x[0] + 304, &q3) && !rt_rd(c, c->x[0] + 336, &q4) && ((q8 >> 8) & 0xffffffffffffull) == 0x010000010000ull && q3 == 0 && (q4 & 0xff) == 0) {
                c->bt_n = 1; c->bt_obj = c->x[0]; memcpy(c->bt_save, c->x, sizeof c->bt_save); c->bt_sp = c->sp; c->x[1] = 0; c->x[2] = 0; c->x[30] = pc; c->pc = c->bt_target; c->steps++; return 1; } }
        else if (c->bt_n == 1 && c->sp == c->bt_sp) { memcpy(c->x, c->bt_save, sizeof c->bt_save); c->bt_n = 2; }   /* the call returned: registers back, the original instruction runs next */
    }
    /* 0.4.694/0.4.700 MODELLED one-shot call chain (ASSUMPTION, NOT what real hardware does), run at the entry (PACIBSP) of AppleANS2NVMeController::probe / ::start (nh_pc / nh_pc2), every call is a direct jump to the function (no BLRAA, no PAC signing) that returns to the entry; x0..x30/sp are restored afterwards and the driver then runs unchanged:
       step 0: IORegistryEntry::setProperty(provider x1, "AppleNANDStatus", "Ready") via the provider's own vtable slot +200 (creates an OSString);
       step 1 (0.4.700, only when the kernel's memory device md0 exists): mdevadd(-1, nh_disk_pa >> 12, nh_disk_pages, phys=1) -> block dev_t of md1;
       step 2: devfs_make_node(dev, DEVFS_BLOCK, 0, 5, 0600, "disk0"); step 3: devfs_make_node(cdev(md1), DEVFS_CHAR, 0, 5, 0600, "rdisk0").
       The name strings are written just below the stack pointer and the callee runs on a lowered sp. Real firmware path: the NVMe/ANS driver publishes IOMedia disk0 over the real NAND (ANS coprocessor: not emulated). */
    if (__builtin_expect(c->nh_pc != 0, 0) && (pc == c->nh_pc || pc == c->nh_pc2 || pc == c->nh_pc3) && (i == 0xd503237fu || (c->nh_pc3 == pc && (c->nh_vt_ok = -2)))) {
        if (c->nh_infl && c->sp == c->nh_csp) {   /* a call returned here */
            uint64_t r = c->x[0]; c->nh_rets[c->nh_step < 4 ? c->nh_step : 3] = r; memcpy(c->x, c->nh_save, sizeof c->nh_save); c->sp = c->nh_sp; c->nh_infl = 0;
            if (c->nh_step == 0) c->nh_ret = r;
            if (c->nh_step == 5) { c->nh_obj = r; if (!r) c->nh_step = 98; }
            if (c->nh_step == 10) { c->nh_obj2 = r; if (!r) c->nh_step = 98; }
            if (c->nh_step >= 5 && c->nh_step < 16) c->nh_mrets[c->nh_step - 5] = r;
            if (c->nh_step >= 20 && c->nh_step < 40) c->ub_r[c->nh_step - 20] = r;
            if ((c->nh_step == 23 || c->nh_step == 30) && !r) c->nh_step = 98;
            if (c->nh_step == 26 && c->ub_r[3]) { uint64_t pa, va = c->ub_r[3] + 72; if (MMU_ON(c) ? xlate(c, va, &pa) < 0 : (pa = va, 1)) { uint8_t *pp = ptr(c, pa, 4); if (pp) { uint32_t v; memcpy(&v, pp, 4); v |= 4u; memcpy(pp, &v, 4); c->ub_matched = 1; } } }
            if (c->nh_step == 33 && c->ub_r[10]) { uint64_t pa, va = c->ub_r[10] + 72; if (MMU_ON(c) ? xlate(c, va, &pa) < 0 : (pa = va, 1)) { uint8_t *pp = ptr(c, pa, 4); if (pp) { uint32_t v; memcpy(&v, pp, 4); v |= 4u; memcpy(pp, &v, 4); c->ub_matched |= 2; } } }   /* MODELLED: IOUSBDeviceController service Matched */   /* MODELLED: mark the USB mux service Matched (no real IOUSB stack drives the matching) */
            if (c->nh_step == 1) { c->nh_dev = (uint32_t)r; uint64_t q = 0; if ((int32_t)r >= 0 && !rt_rd(c, 0xfffffff00912e490ull + 0x30ull * (c->nh_dev & 0xffffff) + 24, &q)) c->nh_cdev = (uint32_t)q; else c->nh_step = 99; }
            if (c->nh_step < 99) c->nh_step++; }
        if (!c->nh_infl && c->nh_step == 15) c->nh_step = 16;
        if (!c->nh_infl && c->nh_step == 16 && c->nh_obj && !c->nh_patched) {   /* 0.4.765 MODELLED: the IOKit matching thread never finishes the ANS2 job (provider and media stay Registered|FirstPublish = 0xa, never Matched), so IOServiceGetMatchingService (copyExistingServices(kIOServiceMatchedState)) finds nothing; set kIOServiceMatchedState (0x4) in the media's __state[0] (+72) by hand */
            c->nh_patched = 1; for (int k = 0; k < 2; k++) { uint64_t pa; uint64_t va = (k ? c->nh_obj2 : c->nh_obj) + 72; if (!va || va == 72) continue;
            if (MMU_ON(c) ? xlate(c, va, &pa) < 0 : (pa = va, 1)) { uint8_t *pp = ptr(c, pa, 4); if (pp) { uint32_t v; memcpy(&v, pp, 4); v |= 4u; memcpy(pp, &v, 4); c->nh_patched++; } } } }
        if (!c->nh_infl && c->nh_step == 16 && c->nh_patched && c->ub_on) c->nh_step = 20;   /* 0.4.774: USB phase (AppleUSBDeviceMux) */
        if (!c->nh_infl && c->nh_step >= 16 && (c->nh_step < 20 || c->nh_step >= 40) && pc == c->nh_pc && c->nh_pfail) { c->x[0] = 0; c->pc = c->x[30]; c->steps++; return 1; }   /* 0.4.766 MODELLED: AppleANS2NVMeController::probe returns NULL (probe failed) so the IOKit matching job ends and the busy count drops (restored's io_service_wait_quiet returns); the real probe/start would wait for ANS hardware forever */
        if (!c->nh_infl && c->nh_step == 15) c->nh_step = 16;
        if (!c->nh_infl && (c->nh_step < 16 || (c->nh_step >= 20 && c->nh_step < 40))) {
            uint64_t fn = 0, a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0; int go = 0, zstk = 0; const char *nm = NULL;
            if (c->nh_step == 0) { uint64_t vt = 0; if (c->nh_n == 0 && c->x[1] != 0 && pc != c->nh_pc3) { if (!rt_rd(c, c->x[1], &vt) && !rt_rd(c, vt + 200, &fn) && (fn >> 32) == 0xfffffff0ull && !(fn & 3)) { c->nh_n = 1; c->nh_fn = fn; c->nh_prov = c->x[1]; a0 = c->x[1]; a1 = c->nh_key; a2 = c->nh_val; go = 1; } else { c->nh_vt_ok = -1; c->nh_fn = fn; c->nh_prov = vt; c->nh_step = c->nh_disk ? 1 : 4; } } else c->nh_step = c->nh_disk ? 1 : 4; }
            if (c->nh_step == 1 && !go) { uint64_t q = 0; if (c->nh_disk && !rt_rd(c, 0xfffffff00912e490ull + 8, &q) && ((q >> 32) & 1)) { c->nh_mdready = 1; fn = c->nh_mdevadd; a0 = (uint64_t)(int64_t)-1; a1 = c->nh_disk_pa >> 12; a2 = c->nh_disk_pages; a3 = 1; go = 1; } else { c->nh_mdready = c->nh_disk ? -1 : 0; if (!c->nh_disk) c->nh_step = 4; } }
            if (c->nh_step == 2 && !go) { fn = c->nh_devfs; a0 = c->nh_dev; a1 = 1; a2 = 0; a3 = 5; a4 = 0x180; nm = "disk0"; go = 1; }
            if (c->nh_step == 3 && !go) { fn = c->nh_devfs; a0 = c->nh_cdev; a1 = 0; a2 = 0; a3 = 5; a4 = 0x180; nm = "rdisk0"; go = 1; }
            if (c->nh_step == 4 && !go) { if (c->nh_prov && c->nh_fn && c->nh_key2) { fn = c->nh_fn; a0 = c->nh_prov; a1 = c->nh_key2; nm = "disk0"; go = 1; } else c->nh_step = c->nh_media && c->nh_prov ? 5 : 16; }   /* 0.4.704: setProperty(nub, "BSD Name", "disk0") so that IOBSDNameMatching("disk0") finds a service */
            /* 0.4.764 MODELLED IOMedia chain (ASSUMPTION): IOMedia::MetaClass::alloc -> IOMedia::init(base 0, size, block 4096, attrs 0, whole 1, writable 1, hint 0, props 0) -> [vt+856](media, provider) (attach, slot found from the platform-nub code at 0x80be1a4) -> setProperty(media,"BSD Name","disk0") -> registerService(media, 0) = [vt+664]. Real path: the NVMe driver publishes it. */
            if (c->nh_step >= 5 && c->nh_step < 10 && !go) {
                uint64_t vt = 0, f = 0; const uint64_t sz = c->dsk_bytes ? c->dsk_bytes : c->nh_disk_pages << 12;
                if (c->nh_step == 5) { fn = 0xfffffff00813e260ull; a0 = 0; go = 1; }
                else if (!c->nh_obj || rt_rd(c, c->nh_obj, &vt)) c->nh_step = 99;
                else if (c->nh_step == 6) { fn = 0xfffffff00813f8c0ull; a0 = c->nh_obj; a1 = 0; a2 = sz; a3 = c->dsk_bytes ? 512 : 4096; a4 = 0; a5 = 1; a6 = 1; go = 1; zstk = 1; nm = "LightweightVolumeManager_Media"; }
                else if (c->nh_step == 7) { if (!rt_rd(c, vt + 856, &f)) { fn = f; a0 = c->nh_obj; a1 = c->nh_prov; go = 1; } else c->nh_step = 99; }
                else if (c->nh_step == 8) { if (c->nh_key2 && !rt_rd(c, vt + 200, &f)) { fn = f; a0 = c->nh_obj; a1 = c->nh_key2; nm = "disk0"; go = 1; } else c->nh_step = 9; }
                else if (c->nh_step == 9) { if (!rt_rd(c, vt + 664, &f)) { fn = f; a0 = c->nh_obj; a1 = 0; go = 1; } else c->nh_step = 99; }
                if (fn && (fn >> 32) != 0xfffffff0ull) { go = 0; c->nh_step = 99; }
            }
            /* 0.4.770 MODELLED child media: the partition restored's ramrod_probe_media looks for under disk0 (Content Hint = APFS container GUID 7C3457EF-0000-11AA-AA11-00306543ECAC, BSD Name disk0s1, not whole), same alloc/init/attach/setProperty/register sequence, attached to the disk0 media */
            if (c->dsk_bytes && c->nh_step >= 10 && c->nh_step < 16) c->nh_step = 16;   /* rootfs: the real IOGUIDPartitionScheme publishes the partitions from the DMG's GPT (512-byte blocks) */
            if (c->nh_step >= 10 && c->nh_step < 16 && !go) {
                uint64_t vt = 0, f = 0; const uint64_t sz = c->dsk_bytes ? c->dsk_bytes : c->nh_disk_pages << 12;
                if (c->nh_step == 10) { fn = 0xfffffff00813e260ull; a0 = 0; go = 1; }
                else if (!c->nh_obj2 || rt_rd(c, c->nh_obj2, &vt)) c->nh_step = 99;
                else if (c->nh_step == 11) { fn = 0xfffffff00813f8c0ull; a0 = c->nh_obj2; a1 = c->dsk_bytes ? c->dsk_poff : 0x100000; a2 = c->dsk_bytes ? c->dsk_plen : sz - 0x200000; a3 = 4096; a4 = 0; a5 = 0; a6 = 1; go = 1; zstk = 1; nm = "7C3457EF-0000-11AA-AA11-00306543ECAC"; }
                else if (c->nh_step == 12) { if (!rt_rd(c, vt + 856, &f)) { fn = f; a0 = c->nh_obj2; a1 = c->nh_obj; go = 1; } else c->nh_step = 99; }
                else if (c->nh_step == 13) { if (c->nh_key2 && !rt_rd(c, vt + 200, &f)) { fn = f; a0 = c->nh_obj2; a1 = c->nh_key2; nm = "disk0s1"; go = 1; } else c->nh_step = 14; }
                else if (c->nh_step == 14) { if (!rt_rd(c, vt + 664, &f)) { fn = f; a0 = c->nh_obj2; a1 = 0; go = 1; } else c->nh_step = 99; }
                if (fn && (fn >> 32) != 0xfffffff0ull) { go = 0; c->nh_step = 99; }
            }
            if (c->nh_step >= 20 && c->nh_step < 40 && !go) { if (c->nh_step == 20) { fn = 0xfffffff00800af44ull; go = 1; a0 = 0xfffffff0074cd89aull; }   /* kext id "__kernel__" (persistent kernel cstring): there is no OSKext for AppleUSBDeviceMux in this image, the kernel kext takes the class */   /* OSMetaClass::preModLoad(kextId) -> load handle */
                else if (c->nh_step == 21) { fn = 0xfffffff008ea70e4ull; go = 1; }   /* the class's static initializer (OSMetaClass ctor) */
                else if (c->nh_step == 22) { fn = 0xfffffff00800b080ull; a0 = c->ub_r[0]; go = 1; }   /* OSMetaClass::postModLoad(handle): class name -> OSSymbol, registers the class */
                else if (c->nh_step == 23) { fn = 0xfffffff008ea2a5cull; go = 1; }   /* AppleUSBDeviceMux metaclass alloc (vtable slot 12) */
                else if (c->nh_step >= 27) { uint64_t o = c->ub_r[10], vt = 0, f = 0;   /* 0.4.775: IOUSBDeviceController (provider class restored polls for) */
                    if (c->nh_step == 27) { fn = 0xfffffff00800af44ull; go = 1; a0 = 0xfffffff0074cd89aull; }   /* AppleSynopsysOTGDevice (concrete IOUSBDeviceController subclass): metaclass 0x9160930 */
                    else if (c->nh_step == 28) { fn = 0xfffffff008831c7cull; go = 1; }
                    else if (c->nh_step == 29) { fn = 0xfffffff00800b080ull; a0 = c->ub_r[7]; go = 1; }
                    else if (c->nh_step == 30) { fn = 0xfffffff008829008ull; a0 = c->ub_r[8]; go = 1; }
                    else if (!o || rt_rd(c, o, &vt)) c->nh_step = 99;
                    else if (c->nh_step == 31) { if (!rt_rd(c, vt + 160, &f)) { fn = f; a0 = o; a1 = 0; go = 1; } else c->nh_step = 99; }
                    else if (c->nh_step == 32) { if (c->nh_prov && !rt_rd(c, vt + 856, &f)) { fn = f; a0 = o; a1 = c->nh_prov; go = 1; } else c->nh_step = 99; }
                    else if (c->nh_step == 33) { if (!rt_rd(c, vt + 664, &f)) { fn = f; a0 = o; a1 = 0; go = 1; } else c->nh_step = 99; }
                    else c->nh_step = 99;
                    if (fn && (fn >> 32) != 0xfffffff0ull) { go = 0; c->nh_step = 99; } }
                else { uint64_t o = c->ub_r[3], vt = 0, f = 0; if (!o || rt_rd(c, o, &vt)) c->nh_step = 99;
                    else if (c->nh_step == 24) { if (!rt_rd(c, vt + 160, &f)) { fn = f; a0 = o; a1 = 0; go = 1; } else c->nh_step = 99; }   /* IOService::init(dict) */
                    else if (c->nh_step == 25) { if (c->nh_prov && !rt_rd(c, vt + 856, &f)) { fn = f; a0 = o; a1 = c->nh_prov; go = 1; } else c->nh_step = 99; }
                    else if (c->nh_step == 26) { if (!rt_rd(c, vt + 664, &f)) { fn = f; a0 = o; a1 = 0; go = 1; } else c->nh_step = 99; }
                    else c->nh_step = 99;
                    if (fn && (fn >> 32) != 0xfffffff0ull) { go = 0; c->nh_step = 99; } } }
            if (go) {
                memcpy(c->nh_save, c->x, sizeof c->nh_save); c->nh_sp = c->sp; c->nh_csp = c->sp - 0x400; c->nh_infl = 1;
                if (nm) { uint64_t sa = c->sp - 0x200, pa; if (!MMU_ON(c) || xlate(c, sa, &pa) < 0) { if (!MMU_ON(c)) pa = sa; uint8_t *pp = ptr(c, pa, 48); if (pp) { memset(pp, 0, 48); memcpy(pp, nm, strlen(nm)); } } if (c->nh_step == 4 || c->nh_step == 8 || c->nh_step == 13) a2 = sa; else if (c->nh_step == 6 || c->nh_step == 11) a7 = sa; else a5 = sa; }
                c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; c->x[3] = a3; c->x[4] = a4; c->x[5] = a5; c->x[6] = a6; c->x[7] = a7; c->x[30] = pc; c->sp = c->nh_csp;
                if (zstk) { uint64_t pa; if (!MMU_ON(c) || xlate(c, c->nh_csp, &pa) < 0) { if (!MMU_ON(c)) pa = c->nh_csp; uint8_t *pp = ptr(c, pa, 8); if (pp) memset(pp, 0, 8); } } c->pc = fn; c->steps++; return 1; }
        }
    }
    if (__builtin_expect(c->ct_arm_pc != 0, 0) && !c->ct_done) {
        if (!c->ct_on && pc == c->ct_arm_pc) { uint64_t q = 0; if ((c->ct_off == ~0ull ? (q = c->x[0], 0) : rt_rd(c, c->x[0] + c->ct_off, &q)) == 0 && (q & 0xffffffull) == c->ct_val) { c->ct_on = 1; c->ct_sp_page = c->sp >> 14; c->ct_last = 0; c->ct_cnt = 0; } }
        if (c->ct_on && (c->sp >> 14) == c->ct_sp_page) { if (pc != c->ct_last + 4 && c->ct_n < c->ct_cap && c->ct_n < 4096) c->ct_buf[c->ct_n++] = pc; c->ct_last = pc; if (++c->ct_cnt > c->ct_max || c->ct_n >= c->ct_cap) { c->ct_on = 0; c->ct_done = 1; } }
    }
    if (__builtin_expect(c->hle_pc != 0, 0) && pc == c->hle_pc && hle_try(c) > 0) return 1;
    if (__builtin_expect(c->sha_pc != 0, 0) && pc == c->sha_pc && sha_try(c) > 0) return 1;
    if (__builtin_expect(c->xsw_pc != 0, 0) && pc == c->xsw_pc && c->xsw_n < 40 && c->steps >= c->xsw_min) { /* 0.4.777 diag XN_BTRANGE: at the context-switch entry print the frame-pointer chain when it passes through [bt_lo, bt_hi) */
        uint64_t fp = c->x[29], rets[28]; int n = 0, hit = 0; rets[n++] = c->x[30]; for (int k = 0; k < 26 && fp; k++) { uint64_t nf = 0, rl = 0; if (rt_rd(c, fp, &nf) || rt_rd(c, fp + 8, &rl)) break; rl &= 0xfffffffffull; rets[n++] = rl; if (nf <= fp) break; fp = nf; }
        for (int k = 0; k < n; k++) if ((rets[k] & 0xfffffffffull) >= c->xsw_lo && (rets[k] & 0xfffffffffull) < c->xsw_hi) hit = 1;
        if (hit) { c->xsw_n++; fprintf(stderr, "[sw-bt]"); for (int k = 0; k < n; k++) fprintf(stderr, " %llx", (unsigned long long)(rets[k] & 0xfffffffffull)); fprintf(stderr, "\n"); } }
    if (__builtin_expect(c->xcat_pc != 0, 0) && pc == c->xcat_pc && c->xcat_n < 6 && c->x[19] == c->xcat_svc) { /* 0.4.777 diag XN_CATDUMP: result of IOCatalogue::findDrivers(0x8092ac0) inside IOService::doServiceMatch for the given service: x22 = OSOrderedSet of personality dictionaries; print the IOClass etc. of each */
        c->xcat_n++; uint64_t s = c->x[0], q[10]; for (int k = 0; k < 10; k++) q[k] = 0, rt_rd(c, s + 8 * k, &q[k]); fprintf(stderr, "[cat] svc %llx set %llx:", (unsigned long long)c->x[19], (unsigned long long)s); for (int k = 0; k < 10; k++) fprintf(stderr, " %llx", (unsigned long long)q[k]);
        fprintf(stderr, "\n"); for (int pi = 1; pi < 8; pi++) { uint64_t arr = q[pi]; if ((arr >> 32) != 0xffffffe0ull) continue; for (int e = 0; e < 40; e++) { uint64_t el = 0, d = 0; if (rt_rd(c, arr + 8 * e, &el)) break; /* element may be the object itself or a struct whose first word is it */ if ((el >> 32) != 0xffffffe0ull) continue; d = el; uint64_t in0 = 0; rt_rd(c, el, &in0); if ((in0 >> 32) == 0xffffffe0ull) d = in0; char tag[24]; snprintf(tag, sizeof tag, "cand%d", e); xc_dict(c, d, tag); } } }
    if (__builtin_expect(c->ret1_pc != 0, 0) && pc == c->ret1_pc && i == 0xd503237fu) { if (c->ret1_hits++ < 3) fprintf(stderr, "[ret1] hit x0=%llx x1=%llx lr=%llx\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[30]); c->x[0] = 0; c->pc = c->x[30]; c->steps++; return 1; }   /* 0.4.777 EXPERIMENT (XN_PREBOOTFAIL): IOAPFSPreBootDevice::start (0x89d63e8, provider = the APFS partition media) returns false at once, so it does not win the IOKit match category and the real AppleAPFSContainerScheme can start */
    if (__builtin_expect(c->ret0_pc != 0, 0) && pc == c->ret0_pc && i == 0xd503237fu) { c->ret0_hits++; c->x[0] = 0; c->pc = c->x[30]; c->steps++; return 1; }   /* 0.4.767 MODELLED: AppleSOCTuner::start waits forever for the "function-dispidle_ctrl" provider (blocks the IOKit matching thread, so nothing after it - IOMedia, IOMediaBSDClient - is ever matched); (the first attempt, a NULL from the waiting helper, made its REQUIRE macro panic) AppleSOCTuner::start (0x8836b20) is entered and returns false at once, so the driver just does not attach */
    /* 0.4.773 MODELLED: IODTNVRAM::setProperty (0x80c8c60) while _ofDict ([this+192]) is still NULL (the NVRAM controller is never registered here, so initOFVariables never ran) does what that function's prologue does, as guest calls on a scratch stack below sp:
     * OSDictionary::withCapacity(1) (0x80157fc) -> [this+192], then kalloc_canblock(&16, 1, site 0x8f97b80) (0x7a554b8) -> a 16-byte record {0, 0, byte 11 = 0x22} -> [this+224] (the code at 0x80c8e54 reads byte 11 of it); then the original call continues unchanged. */
    /* 0.4.774 MODELLED: AppleUSBDeviceMux::setProperties (0x8ea4388) runs its action through an IOCommandGate ([this+352]) that start() would have created; there is no USB stack, so the property set just succeeds. */
    if (__builtin_expect(c->ub_on != 0, 0) && pc == 0xfffffff008282e4cull && i == 0xd503237fu) { c->x[0] = 0; c->pc = c->x[30]; c->ub_setp += 1000; c->steps++; return 1; }   /* MODELLED: IOUSBDeviceController::setProperties (restored's USB description); needs members created by start() */
    if (__builtin_expect(c->ub_on != 0, 0) && pc == 0xfffffff008ea4388ull && i == 0xd503237fu) { c->x[0] = 0; c->pc = c->x[30]; c->ub_setp++; c->steps++; return 1; }
    /* 0.4.773 MODELLED: IODTNVRAM::syncOFVariables (0x80c6170) returns success without writing a flash image (there is no NVRAM controller / image); the variables stay in _ofDict and are read back from there. */
    if (__builtin_expect(c->nv_on != 0, 0) && pc == 0xfffffff0080c6170ull && i == 0xd503237fu) { c->x[0] = 0; c->pc = c->x[30]; c->nv_sync++; c->steps++; return 1; }
    if (__builtin_expect(c->nv_on != 0, 0) && pc == 0xfffffff0080c8c60ull) {
        if ((c->nv_st == 1 || c->nv_st == 3) && c->x[30] == pc) {
            if (c->nv_st == 1) {
                uint64_t d = c->x[0]; if (d && !hle_wrbuf(c, c->nv_sv[0] + 192, (uint8_t *)&d, 8)) c->nv_n++;
                uint64_t sz = 16; if (d && !hle_wrbuf(c, c->sp + 8, (uint8_t *)&sz, 8)) { c->nv_st = 3; c->x[0] = c->sp + 8; c->x[1] = 1; c->x[2] = 0xfffffff008f97b80ull; c->x[30] = pc; c->pc = 0xfffffff007a554b8ull; c->steps++; return 1; }
            } else {
                uint64_t b = c->x[0]; uint8_t rec[16] = {0}; rec[11] = 0x22;
                if (b && !hle_wrbuf(c, b, rec, 16)) { hle_wrbuf(c, c->nv_sv[0] + 224, (uint8_t *)&b, 8); c->nv_n += 1000; }
            }
            c->nv_st = 2; c->sp = c->nv_sv[5]; for (int k = 0; k < 4; k++) c->x[k] = c->nv_sv[k]; c->x[30] = c->nv_sv[4]; c->pc = pc; c->steps++; return 1;
        }
        if (c->nv_st == 0 && i == 0xd503237fu && c->x[30] != pc) { uint64_t dd = 1; if (!rt_rd(c, c->x[0] + 192, &dd) && dd == 0) {
            for (int k = 0; k < 4; k++) c->nv_sv[k] = c->x[k]; c->nv_sv[4] = c->x[30]; c->nv_sv[5] = c->sp; c->nv_st = 1; c->sp -= 0x400;
            c->x[0] = 1; c->x[30] = pc; c->pc = 0xfffffff0080157fcull; c->steps++; return 1; } }
        if (c->nv_st == 2) c->nv_st = 0;
    }
    /* 0.4.777 EXPERIMENT (XN_APSCHEME, rootfs only, NOT what real hardware does): the IOKit matching never creates AppleAPFSContainerScheme for disk0s1, so after 60 reads of the APFS partition media the emulator runs, as guest calls on a scratch stack at the entry of IOMedia::read (registers restored afterwards, the read then runs unchanged): alloc (metaclass 0x91681f0 vtable slot 12), init(0), attach(media), start(media), registerService(0) */
    if (__builtin_expect(c->ap_on != 0, 0) && !c->ap_done && pc == 0xfffffff00813ef0cull && i == 0xd503237fu) {
        if (c->ap_infl) { if (c->sp == c->ap_csp && c->x[30] == pc) { uint64_t r = c->x[0]; memcpy(c->x, c->ap_save, sizeof c->ap_save); c->sp = c->ap_sp; c->ap_infl = 0; if (c->ap_step < 6) c->ap_r[c->ap_step] = r; fprintf(stderr, "[ap-chain] step %u ret %llx\n", c->ap_step, (unsigned long long)r); if (c->ap_step == 0) { c->ap_obj = r; if (!r) c->ap_step = 98; } c->ap_step++; if (c->ap_step >= 6) c->ap_done = 1; } }
        else { uint64_t b = 0; if (c->ap_step == 0 && !rt_rd(c, c->x[0] + 160, &b) && c->dsk_poff && b == c->dsk_poff) { if (!c->ap_media) c->ap_media = c->x[0]; if (c->x[0] == c->ap_media) c->ap_cnt++; } }
        if (c->ap_on == 2 && !c->ap_done && c->ap_cnt >= 60) { c->ap_done = 1; uint64_t m = c->ap_media, q[12]; for (int k = 0; k < 12; k++) q[k] = 0, rt_rd(c, m + 8 * k, &q[k]); fprintf(stderr, "[ap-props] media %llx:", (unsigned long long)m); for (int k = 0; k < 12; k++) fprintf(stderr, " %llx", (unsigned long long)q[k]); fprintf(stderr, "\n");
            for (int pi = 2; pi < 8; pi++) { uint64_t dict = q[pi], dq[12]; if ((dict >> 32) != 0xffffffe0ull && (dict >> 32) != 0xfffffff0ull) continue; for (int k = 0; k < 12; k++) dq[k] = 0, rt_rd(c, dict + 8 * k, &dq[k]); fprintf(stderr, "[ap-props] q[%d]=%llx dict:", pi, (unsigned long long)dict); for (int k = 0; k < 12; k++) fprintf(stderr, " %llx", (unsigned long long)dq[k]);  fprintf(stderr, "\n");
                for (int di = 1; di < 8; di++) { uint64_t arr = dq[di]; if ((arr >> 32) != 0xffffffe0ull) continue; int shown = 0; for (int e = 0; e < 40; e++) { uint64_t key = 0, val = 0, sp = 0; if (rt_rd(c, arr + 16 * e, &key) || rt_rd(c, arr + 16 * e + 8, &val) || (key >> 32) != 0xffffffe0ull) break;
                        char ks[48] = {0}; int ok = 0; for (int so = 16; so <= 24 && !ok; so += 8) { if (rt_rd(c, key + so, &sp) || (sp >> 32) < 0xffffffe0ull) continue; for (int w = 0; w < 5; w++) { uint64_t x = 0; if (rt_rd(c, sp + 8 * w, &x)) break; memcpy(ks + 8 * w, &x, 8); } ks[47] = 0; ok = ks[0] >= 32 && ks[0] < 127; }
                        if (!ok) break; char vs[64] = {0}; uint64_t vv[3] = {0, 0, 0}; for (int k = 0; k < 3; k++) rt_rd(c, val + 8 * k, &vv[k]); int vok = 0; for (int so = 16; so <= 24 && !vok; so += 8) { if (rt_rd(c, val + so, &sp) || (sp >> 32) < 0xffffffe0ull) continue; for (int w = 0; w < 6; w++) { uint64_t x = 0; if (rt_rd(c, sp + 8 * w, &x)) break; memcpy(vs + 8 * w, &x, 8); } vs[63] = 0; vok = vs[0] >= 32 && vs[0] < 127; }
                        fprintf(stderr, "[ap-props]   [%d/%d] %s = %s (obj %llx: %llx %llx %llx)\n", di, e, ks, vok ? vs : "?", (unsigned long long)val, (unsigned long long)vv[0], (unsigned long long)vv[1], (unsigned long long)vv[2]); shown++; } if (shown) break; } } }
        if (!c->ap_infl && !c->ap_done && (c->ap_step > 0 || c->ap_cnt >= 60)) {
            uint64_t o = c->ap_obj, vt = 0, fn = 0, a0 = 0, a1 = 0; int ok = 1;
            if (c->ap_step == 0) { a0 = 0xfffffff0091681f0ull; if (rt_rd(c, a0, &vt) || rt_rd(c, vt + 96, &fn)) ok = 0; }
            else if (!o || rt_rd(c, o, &vt) || rt_rd(c, vt + (c->ap_step == 1 ? 160 : c->ap_step == 2 ? 856 : c->ap_step == 3 ? 720 : c->ap_step == 4 ? 728 : 664), &fn)) ok = 0;
            else { a0 = o; a1 = (c->ap_step == 1 || c->ap_step == 5) ? 0 : c->ap_media; }
            if (!ok || (fn >> 32) != 0xfffffff0ull) { c->ap_done = 1; fprintf(stderr, "[ap-chain] abort step %u fn %llx\n", c->ap_step, (unsigned long long)fn); }
            else { { uint64_t q0 = 0, q1 = 0, q2 = 0; if (c->ap_step == 99 && !rt_rd(c, vt + 672, &q0) && !rt_rd(c, vt + 680, &q1) && !rt_rd(c, vt + 688, &q2)) fprintf(stderr, "[ap-chain] vt=%llx slots 672/680/688 = %llx %llx %llx\n", (unsigned long long)vt, (unsigned long long)q0, (unsigned long long)q1, (unsigned long long)q2); }
                memcpy(c->ap_save, c->x, sizeof c->ap_save); c->ap_sp = c->sp; c->ap_csp = c->sp - 0x400; c->ap_infl = 1; c->x[0] = a0; c->x[1] = a1; c->x[2] = c->ap_step == 3 ? c->ap_sp - 0x300 : 0; c->x[3] = 0; c->x[30] = pc; c->sp = c->ap_csp; c->pc = fn; c->steps++; return 1; } }
    }
    if (__builtin_expect(c->io_on != 0, 0) && (pc == 0xfffffff00813ef0cull || pc == 0xfffffff00813f05cull) && (i == 0xd503237fu || c->x[30] == pc)) return io_rw_hook(c, pc, pc == 0xfffffff00813f05cull);
    if (__builtin_expect(c->er_n != 0, 0)) for (int k = 0; k < c->er_n; k++) if (pc == c->er_pc[k] && i == 0xd503237fu) { c->er_hits++; if (c->er_hits <= 40) fprintf(stderr, "[io] %llx x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx lr=%llx\n", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[5], (unsigned long long)(c->x[30] & 0xfffffffffull)); if (c->er_hits <= 6) for (int o = 0; o < 2; o++) { uint64_t base = o ? c->x[5] : c->x[3], w; fprintf(stderr, "[io]  %s words:", o ? "completion" : "buffer"); for (int z = 0; z < 16; z++) { if (rt_rd(c, base + 8 * z, &w)) { fprintf(stderr, " ?"); } else fprintf(stderr, " %llx", (unsigned long long)w); } fprintf(stderr, "\n"); } c->x[0] = 0xe00002bcull; c->pc = c->x[30]; c->steps++; return 1; }   /* 0.4.771 MODELLED: IOMedia::read/write (+ attribute variants) fail with kIOReturnError at once: there is no storage provider under the modelled disk0, the partition schemes that probe the new media would otherwise call a non-IOStorage provider ("IOGMD: not wired for the IODMACommand" panic); the synchronous IOStorage::read returns the error without waiting for a completion */
    if (__builtin_expect(c->wq_on != 0, 0) && pc == 0xfffffff0080761f4ull && c->x[30] == 0xfffffff007b73e84ull) { c->wq_hits++; c->x[0] = 0; c->pc = c->x[30]; c->steps++; return 1; }   /* 0.4.769 MODELLED: the user-space MIG routine 2832 (_Xio_service_wait_quiet, stub 0x7b73de0 -> IOService::waitQuiet(ns) at 0x80761f4) returns kIOReturnSuccess at once: the IOKit matching workers wait for SoC "function-*" services this emulator never publishes, so the busy count never drops; kernel-internal waitForService calls are untouched */
    if (__builtin_expect(c->wf_on != 0, 0)) {   /* 0.4.768 MODELLED: the helper at 0x814a944 ends with waitForMatchingService(dict, UINT64_MAX): drivers (AppleSOCTuner and others) block the IOKit matching workers forever on services this emulator never publishes (function-*), the busy count never drops and restored's io_service_wait_quiet never returns. Poll instead (timeout 0); if nothing exists hand back IOResources so the driver's REQUIRE does not panic */
        if (pc == 0xfffffff00814a9e4ull && c->steps > 600000000ull) { c->x[1] = 0; c->wf_polls++; c->pc = pc + 4; c->steps++; return 1; }   /* mov x1,#-1 skipped: x1 = 0 */
        if (pc == 0xfffffff00814a9f0ull && c->x[0] == 0 && c->wf_polls) { uint64_t g = 0; if (!rt_rd(c, 0xfffffff0091ba628ull, &g) && g) { c->x[0] = g; c->wf_fake++; uint64_t pa; if (MMU_ON(c) ? xlate(c, g + 8, &pa) < 0 : (pa = g + 8, 1)) { uint8_t *pp = ptr(c, pa, 4); if (pp) { uint32_t v; memcpy(&v, pp, 4); v += 0x1000u; memcpy(pp, &v, 4); } } } }
    }
    if (__builtin_expect(c->trcp_n != 0, 0)) for (int k = 0; k < c->trcp_n; k++) if (pc == c->trcp[k] && c->trcp_hit[k] < 400 && (c->xtp_f == 0 || c->x[19] == c->xtp_f)) { c->trcp_hit[k]++; char ms[100]; int mn = 0; uint64_t mid = 0; if (c->x[0] >> 48 == 0xffffull) { for (int w = 0; w < 12 && mn < 96; w++) { uint64_t v = 0; if (rt_rd(c, c->x[0] + 32 + 8 * w, &v)) break; for (int bq = 0; bq < 8; bq++) { unsigned ch = (v >> (8 * bq)) & 255; ms[mn++] = (ch >= 32 && ch < 127) ? (char)ch : '.'; } } rt_rd(c, c->x[0] + 16, &mid); } ms[mn] = 0;
                    uint64_t xvp = 0; rt_rd(c, c->x[27], &xvp); uint64_t xvp0 = 0; if ((c->x[0] >> 36) == 0xffffffeull) rt_rd(c, c->x[0], &xvp0); if ((pc & 0xfffffffull) == 0x8140d68) { char nm[33] = {0}; for (int w = 0; w < 4; w++) { uint64_t v = 0; if (rt_rd(c, c->x[2] + 8 * w, &v)) break; memcpy(nm + 8 * w, &v, 8); } for (int q = 0; q < 32; q++) if (nm[q] && (nm[q] < 32 || nm[q] > 126)) nm[q] = 0; fprintf(stderr, "[bsdname] media %llx name=%s\n", (unsigned long long)c->x[0], nm); } if (c->xtp_d == 2 && (pc & 0xfffffffull) == 0x806bd80) { for (int pi = 2; pi < 8; pi++) { uint64_t dq = 0; rt_rd(c, c->x[19] + 8 * pi, &dq); if ((dq >> 32) == 0xffffffe0ull) xc_dict(c, dq, "svc19"); } } if (c->xtp_d && (pc & 0xfffffffull) == 0x806c010) xc_dict(c, c->x[26], "d26"); if (c->xtp_d == 3) { const int rg[2] = {19, 22}; for (int ri = 0; ri < 2; ri++) { fprintf(stderr, "[tpmem] x%d=%llx:", rg[ri], (unsigned long long)c->x[rg[ri]]); for (int w = 0; w < 40; w++) { uint64_t v = 0; if (rt_rd(c, c->x[rg[ri]] + 8 * w, &v)) break; fprintf(stderr, " %016llx", (unsigned long long)v); } fprintf(stderr, "\n"); } { const int of[2] = {64, 112}; for (int ri = 0; ri < 2; ri++) { uint64_t pp = 0; if (rt_rd(c, c->x[19] + of[ri], &pp)) continue; fprintf(stderr, "[tpmem] *(x19+%d)=%llx:", of[ri], (unsigned long long)pp); for (int w = 0; w < 8; w++) { uint64_t v = 0; if (rt_rd(c, pp + 8 * w, &v)) break; fprintf(stderr, " %016llx", (unsigned long long)v); } fprintf(stderr, "\n"); } } } if (c->xtp_d == 9 && !c->xp_hi) { const char *sv = getenv("XN_SWPA"); if (sv) { c->xp_lo = strtoull(sv, NULL, 16); c->xp_hi = c->xp_lo + 0x4000; c->mw_any = 1; fprintf(stderr, "[xpw] watching pa %llx from step %llu\n", (unsigned long long)c->xp_lo, (unsigned long long)c->steps); } }
                    if (c->xtp_d == 7 && !c->xv_hi) { const char *sv = getenv("XN_SWVA"); if (sv) { c->xv_lo = strtoull(sv, NULL, 16); c->xv_hi = c->xv_lo + 0x4000; c->mw_any = 1; fprintf(stderr, "[xvw] watching va %llx from step %llu\n", (unsigned long long)c->xv_lo, (unsigned long long)c->steps); } }
                    if (c->xtp_d == 5) fprintf(stderr, "[swva] try sw_hi=%llx env=%s\n", (unsigned long long)c->sw_hi, getenv("XN_SWVA") ? getenv("XN_SWVA") : "(null)");
                    if (c->xtp_d == 6 && !c->sw_hi) { uint64_t va = 0, pa = 0; if (!rt_rd(c, c->x[19] + 64, &va) && (va >> 36) == 0xffffffeull && xlate(c, va, &pa) < 0) { c->sw_lo = pa; c->sw_hi = pa + 0x4000; c->sw_n = 0; c->mw_any = 1; fprintf(stderr, "[swva] ip_vdata va=%llx pa=%llx watched from step %llu\n", (unsigned long long)va, (unsigned long long)pa, (unsigned long long)c->steps); } else fprintf(stderr, "[swva] ip_vdata not ready va=%llx\n", (unsigned long long)va); }
                    if (c->xtp_d == 5 && !c->sw_hi) { const char *sv = getenv("XN_SWVA"); uint64_t pa = 0; if (sv && xlate(c, strtoull(sv, NULL, 16), &pa) < 0) { c->sw_lo = pa; c->sw_hi = pa + 0x4000; c->sw_n = 0; c->mw_any = 1; fprintf(stderr, "[swva] watching pa %llx..+4000 from step %llu\n", (unsigned long long)pa, (unsigned long long)c->steps); } }
                    if (c->xtp_d == 4) { fprintf(stderr, "[tpbt] pc=%llx thr=%llx fp-chain:", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->tpidr_el1); uint64_t fp = c->x[29]; for (int fr = 0; fr < 14 && fp; fr++) { uint64_t nf = 0, rl = 0; if (rt_rd(c, fp, &nf) || rt_rd(c, fp + 8, &rl)) break; fprintf(stderr, " %llx", (unsigned long long)(rl & 0xfffffffffull)); if (nf <= fp) break; fp = nf; } fprintf(stderr, "\n"); }
                    if (c->xtp_d == 10) { fprintf(stderr, "[tph] pc=%llx last 400 pcs (oldest first):", (unsigned long long)(pc & 0xfffffffffull)); uint64_t prev = 0; for (int k = 400; k >= 1; k--) { uint64_t h = c->pc_hist[(c->pc_hist_i + A64_PC_HIST - k) % A64_PC_HIST] & 0xfffffffffull; if (h != prev) fprintf(stderr, " %llx", (unsigned long long)h); prev = h; } fprintf(stderr, "\n"); }
                    if (c->xtp_d == 11) { fprintf(stderr, "[tpm0] pc=%llx x0=%llx x1=%llx:", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->x[0], (unsigned long long)c->x[1]); for (int w = 0; w < 12; w++) { uint64_t v = 0; if (rt_rd(c, c->x[0] + 8 * w, &v)) break; fprintf(stderr, " %016llx", (unsigned long long)v); } fprintf(stderr, "\n"); }
                    if (c->xtp_d == 8) { uint64_t m1 = 0, m2 = 0, m3 = 0; rt_rd(c, c->x[29] - 96, &m1); rt_rd(c, c->x[29] - 168, &m2); rt_rd(c, c->x[29] - 88, &m3); fprintf(stderr, "[tpf] pc=%llx x29=%llx [x29-96]=%llx [x29-168]=%llx [x29-88]=%llx x8=%llx x19=%llx\n", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->x[29], (unsigned long long)m1, (unsigned long long)m2, (unsigned long long)m3, (unsigned long long)c->x[8], (unsigned long long)c->x[19]); }
                    if (c->xtp_d == 4) fprintf(stderr, "[tpx] %llx x4=%llx x5=%llx x20=%llx x21=%llx x23=%llx x24=%llx x25=%llx x28=%llx sp=%llx\n", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->x[4], (unsigned long long)c->x[5], (unsigned long long)c->x[20], (unsigned long long)c->x[21], (unsigned long long)c->x[23], (unsigned long long)c->x[24], (unsigned long long)c->x[25], (unsigned long long)c->x[28], (unsigned long long)c->sp); fprintf(stderr, "[tp] %llx x0=%llx x1=%llx x2=%llx x3=%llx x8=%llx x9=%llx x22=%llx lr=%llx st=%llu mid=%llu m=%s x19=%llx x26=%llx x27=%llx vp27=%llx vp0=%llx x10=%llx x11=%llx x12=%llx\n", (unsigned long long)(pc & 0xfffffffffull), (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[8], (unsigned long long)c->x[9], (unsigned long long)c->x[22], (unsigned long long)c->x[30], (unsigned long long)c->steps, (unsigned long long)(mid >> 32), ms, (unsigned long long)c->x[19], (unsigned long long)c->x[26], (unsigned long long)c->x[27], (unsigned long long)xvp, (unsigned long long)xvp0, (unsigned long long)c->x[10], (unsigned long long)c->x[11], (unsigned long long)c->x[12]); }
    if (__builtin_expect(c->jmp_pc != 0, 0) && pc == c->jmp_pc) { c->jmp_n++; c->pc = c->jmp_to; c->steps++; return 1; }
    return 0;
}
__attribute__((noinline)) static void step_hooks_b(A64 *c, uint64_t pc, uint32_t i) {
    if (c->pp2_pc && pc == c->pp2_pc && !c->pp2_hit && c->x[c->pp2_reg & 31] == c->pp2_val) { c->pp2_hit = 1; memcpy(c->pp2_x, c->x, sizeof c->x); c->pp2_sp = c->sp; }
    if (c->pp_pc && pc == c->pp_pc && !c->pp_hit && c->x[c->pp_reg & 31] == c->pp_val) { c->pp_hit = 1; memcpy(c->pp_x, c->x, sizeof c->x); c->pp_sp = c->sp; }
    if (c->tr_pc) { if (!c->tr_on && pc == c->tr_pc) c->tr_on = 1; if (c->tr_on && c->tr_n < 400) c->tr_pcs[c->tr_n++] = pc; }
    if (c->cr_on && (i & 0xfc000000u) == 0x94000000u && (c->daif & 3) == 0 && c->el == 1) { int64_t dd = (int64_t)(i & 0x3ffffffu); if (dd & 0x2000000) dd -= 0x4000000; unsigned q = c->cr_n++ % 64; c->cr_pc[q] = pc; c->cr_tg[q] = pc + (uint64_t)(dd * 4); }
    if (c->snap_pc && pc == c->snap_pc && !c->snap_n) { c->snap_n = 1; c->snap_fp = c->x[29]; c->snap_lr = c->x[30]; c->snap_sp = c->sp; c->snap_x0 = c->x[0]; c->snap_step = c->steps; }   /* 0.4.212 diagnostic: first entry into the panic function */
    if (c->hist_pc && pc == c->hist_pc) { unsigned q = 0; while (q < c->hist_n && !(c->hist_lr[q] == c->x[30] && c->hist_x1[q] == c->x[1])) q++; if (q < c->hist_n) c->hist_cnt[q]++; else if (c->hist_n < 24) { c->hist_lr[q] = c->x[30]; c->hist_x1[q] = c->x[1]; c->hist_cnt[q] = 1; c->hist_n++; } else c->hist_other++; }
    if (c->ctr_pc && pc == c->ctr_pc && c->ctr_mode == 1) { static const int rr[8] = {0, 8, 9, 10, 24, 25, 26, 27}; unsigned slot = c->ctr_total % 40; for (int q = 0; q < 8; q++) c->ctr[slot][q] = c->x[rr[q]]; c->ctr_total++; }
    else if (c->ctr_pc && pc == c->ctr_pc && c->ctr_n < 40 && c->x[2] != 0) { for (int q = 0; q < 7; q++) c->ctr[c->ctr_n][q] = c->x[q]; c->ctr[c->ctr_n][7] = c->x[30]; c->ctr_n++; }
}

#define A64_IHIST (1u << 20)
extern uint32_t *a64_ihist, a64_iw[4096], a64_iwex[4096]; extern uint32_t a64_iw0[4096], a64_iw0ex[4096]; extern uint64_t a64_xt[16], a64_iel[2], a64_jr[2][12], a64_e0pg[4096][2];
static int step(A64 *c) {
    if (c->mode == A64_MODE_SYSTEM && (c->el == 0 || !(c->daif & 2)) && a64_irq_asserted(c)) {
        take_exc(c, 1, 0, c->pc);
        c->steps++;
        return 0;
    }
    if (c->mode == A64_MODE_SYSTEM && (c->el == 0 || !(c->daif & 1)) && fiq_asserted(c)) {
        c->fiq_count++;
        take_exc(c, 2, 0, c->pc);
        c->steps++;
        return 0;
    }
    uint64_t pc = c->pc;
    if (__builtin_expect(a64_ihist != NULL, 0)) { a64_iel[c->el ? 1 : 0]++; if (!c->el) { unsigned h = (unsigned)((pc >> 12) * 0x9E3779B1u) >> 20; if (a64_e0pg[h][0] != (pc >> 12)) { a64_e0pg[h][0] = pc >> 12; a64_e0pg[h][1] = 0; } a64_e0pg[h][1]++; } }
    if (__builtin_expect(a64_ihist != NULL, 0)) { uint64_t k = (pc - 0xfffffff007004000ull) >> 6; a64_ihist[k < A64_IHIST ? k : A64_IHIST - 1]++; }   /* XN_ISAMPLE: steps that really ran in the interpreter, by 64-byte kernel bucket */
    uint64_t ppc = pc; int ffsc = 0x04;
    uint8_t *p = NULL;
    if (MMU_ON(c)) {
        if (__builtin_expect(c->if_valid && (pc >> 12) == c->if_pg, 1)) { p = c->if_host + (pc & 0xfff); c->pf_ifhit++; }
        else {
            int f = xlate(c, pc, &ppc);
            if (f >= 0) ffsc = f; else {
                p = ptr(c, ppc, 4);
                uint8_t *b = p ? ptr(c, ppc & ~0xfffull, 4096) : NULL;
                if (b && !(pc & 3)) { c->if_valid = true; c->if_pg = pc >> 12; c->if_host = b; }
            }
        }
    } else p = ptr(c, pc, 4);
    if (!p || (pc & 3)) {
        if (c->mode != A64_MODE_SYSTEM) return fatal(c, "bad instruction fetch", pc);
        if (pc >= c->vbar_el1 && pc < c->vbar_el1 + 0x800)
        {
            char m[512]; snprintf(m, sizeof m, "double fault: exception vector table is not reachable (%s). Cause of the first exception: %s. ESR_EL1",
                                  MMU_ON(c) ? "MMU is on: VBAR_EL1 address does not translate to RAM" : "guest never set up VBAR_EL1 in RAM",
                                  c->trap_note[0] ? c->trap_note : "see ESR_EL1");
            return fatal(c, m, c->esr_el1);
        }
        c->far_el1 = pc;
        take_exc(c, 0, ESR((pc & 3) ? EC_PCALIGN : (c->el ? EC_IABT : EC_IABT_LOW), (unsigned)ffsc), pc);
        c->steps++;
        return 0;
    }
    uint32_t i; memcpy(&i, p, 4);
    if (__builtin_expect(a64_ihist != NULL, 0)) { a64_iw[(i >> 20) & 4095]++; a64_iwex[(i >> 20) & 4095] = i; if (!c->el) { a64_iw0[(i >> 20) & 4095]++; a64_iw0ex[(i >> 20) & 4095] = i; } }
    c->pc_hist[c->pc_hist_i++ % A64_PC_HIST] = pc;
    if (__builtin_expect(c->wb[(pc >> 2) & 4095] | (c->e6_arm & !c->e6_n) | (c->ct_arm_pc != 0), 0)) { if (step_hooks_a(c, pc, i)) return 0; }
    if (c->cov) {
        uint64_t co = pc - c->cov_base; if (co < c->cov_len) { uint8_t bm = (uint8_t)(1u << ((co >> 2) & 7)); if (!(c->cov[co >> 5] & bm)) { unsigned q = c->nw_n++ % 96; c->nw_pc[q] = pc; c->nw_step[q] = c->steps; c->nw_x0[q] = c->x[0]; c->nw_x1[q] = c->x[1]; c->nw_lr[q] = c->x[30]; } c->cov[co >> 5] |= bm; }
        if ((i & 0xfc000000u) == 0x94000000u) {   /* BL: remember the first call of every target, newest 160 kept */
            int64_t d = (int64_t)(i & 0x3ffffffu); if (d & 0x2000000) d -= 0x4000000;
            uint64_t tg = pc + (uint64_t)(d * 4), to = tg - c->cov_base;
            if (c->ex_seen && c->tpidr_el1 == c->ex_thr && to < c->cov_len) { c->ex_rs[c->ex_ri & 255] = pc; c->ex_rt[c->ex_ri & 255] = tg; c->ex_ri++; }
            if (c->ex_seen && c->tpidr_el1 == c->ex_thr && c->ex_n < 1500 && to < c->cov_len && !(c->ex_seen[to >> 5] & (1u << ((to >> 2) & 7)))) { c->ex_seen[to >> 5] |= (uint8_t)(1u << ((to >> 2) & 7)); c->ex_list[c->ex_n++] = tg; }
            if (to < c->cov_len && !(c->callseen[to >> 5] & (1u << ((to >> 2) & 7)))) { c->callseen[to >> 5] |= (uint8_t)(1u << ((to >> 2) & 7)); c->callring[c->call_total++ % 160] = tg; }
        }
    }
    if (c->nm_on && ((i & 0xfc000000u) == 0x94000000u || (i & 0xfffffc1fu) == 0xd63f0000u || (i & 0xfffff800u) == 0xd73f0800u)) { nm_probe(c, c->x[1], pc); nm_probe(c, c->x[2], pc); }
    if (__builtin_expect(c->wb[(pc >> 2) & 4095] | (unsigned)c->tr_on, 0)) step_hooks_b(c, pc, i);
    if (c->aw_val && c->aw_n < 48) {
        uint32_t t6 = i >> 26; char kd = 0; uint64_t tg = 0;
        if (t6 == 0x25) { kd = 'C'; int64_t d = (int64_t)(i & 0x3ffffffu); if (d & 0x2000000) d -= 0x4000000; tg = pc + (uint64_t)(d * 4); }
        else if ((i & 0xFFFFFC1Fu) == 0xD63F0000u) { kd = 'C'; tg = c->x[(i >> 5) & 31]; }
        if (kd == 'C' && (c->x[0] == c->aw_val || c->x[1] == c->aw_val)) { unsigned k = c->aw_n++; c->aw[k].steps = c->steps; c->aw[k].pc = pc; c->aw[k].tgt = tg; c->aw[k].x1 = c->x[1]; c->aw[k].x2 = c->x[2]; c->aw[k].kind = kd; }
        else if ((i == 0xD65F0FFFu || i == 0xD65F0BFFu || (i & 0xFFFFFC1Fu) == 0xD65F0000u) && c->x[0] == c->aw_val) { unsigned k = c->aw_n++; c->aw[k].steps = c->steps; c->aw[k].pc = pc; c->aw[k].tgt = c->x[30]; c->aw[k].x1 = c->x[1]; c->aw[k].x2 = c->x[2]; c->aw[k].kind = 'R'; }
    }
    uint64_t next = pc + 4;
    int r = exec(c, i, &next);
    if (r < 0) return -1;
    if (r == 0) c->pc = next;
    c->steps++;
    return 0;
}

/* -------------------------------------------------------------- public API */

void a64_init(A64 *c, uint8_t *mem, uint64_t base, uint64_t size) {
    memset(c, 0, sizeof *c);
    c->mem = mem; c->base = base; c->size = size;
    c->sp = base + size;
}

void a64_system_init(A64 *c) {
    c->mode = A64_MODE_SYSTEM;
    c->el = 1; c->spsel = 1; c->daif = 0xF;
    c->sp_bank[0] = 0; c->sp_bank[1] = c->sp;
}

int a64_add_device(A64 *c, const A64Dev *d) {
    if (c->ndev >= A64_MAX_DEVS) return -1;
    for (int k = 0; k < c->ndev; k++)
        if (d->base < c->devs[k].base + c->devs[k].size && c->devs[k].base < d->base + d->size) return -1;
    if (d->base < c->base + c->size && c->base < d->base + d->size) return -1;
    c->devs[c->ndev++] = *d;
    return 0;
}


/* ------------------------------------------------------------------------------------------------
 * 0.4.712 block cache (stage 0 of the block JIT).  Hot straight-line runs of instructions are
 * remembered as blocks; running a block skips the per-step overhead of step() (interrupt checks, fetch,
 * hook bloom, coverage, ...) and executes the SAME exec() as the interpreter, so the semantics are
 * identical by construction.  Safety rules:
 *  - a block only contains instruction classes that cannot change EL/DAIF/MMU state, idle or halt
 *    (no SYS/MSR/MRS/SVC/ERET/WFI; only HINT from the system group); it ends after the first branch;
 *  - entry is validated every time: same virtual pc, same host page (= same translation) and the
 *    stored instruction words still equal the memory (self-modifying code needs no IC/ISB);
 *  - the block never runs if an interrupt could be taken inside it (timer deadline) or would exceed the step limit;
 *  - any non-zero exec() result (exception) or a raised irq_line leaves the block at once;
 *  - instructions never executed before (coverage diagnostics) and hook pcs are not put in blocks.
 * XN_NOJIT=1 disables it, XN_JIT_THR=n sets the hotness threshold (1 = every pc: used to run the whole test-suite through blocks).
 * ---------------------------------------------------------------------------------------------- */
#define JB_MAX 32
#ifndef JB_BITS
#define JB_BITS 14
#endif
enum { K_GEN = 0, K_NOP, K_ADDI, K_ADDR, K_LOGI, K_LOGR, K_MOVW, K_ADR, K_BF, K_CSEL, K_LDST, K_LDP, K_B, K_BL, K_BCOND, K_CBZ, K_TBZ, K_BR, K_MUL, K_MULH, K_ADC, K_ADDX, K_CCMP, K_SHV, K_UN1, K_XPAC, K_VLDST, K_VLOG, K_FMOVG };
typedef struct { uint8_t k, rd, rn, rm, sf, a1, a2, a3; uint64_t imm, imm2; } JOp;
typedef struct JBlk { uint64_t pc; const uint8_t *host; uint32_t n, w0, gen; uint16_t pv, *cpp; uint32_t w[JB_MAX]; uint16_t po[JB_MAX]; JOp op[JB_MAX]; uint64_t fpc, tp[2], nv[2]; uint8_t nl; struct JBlk *nx[2]; int (*fn)(A64 *); uint64_t wsig; uint8_t mmu; uint16_t bails; uint32_t cg; uint64_t *vc; uint8_t *body, *lkp[2], *lkto[2]; } JBlk;
typedef struct { JBlk *tab; uint16_t *cnt, *cp; unsigned thr; int off; uint8_t wbsave[4096]; uint64_t runs, ops, built, dead, chained, flushes; JBlk *lb; int ls; uint64_t lt, lsteps, lver; uint8_t *cbuf; size_t cpos, ccap; uint32_t cgen; const JBlk *lastb; int nonat; uint64_t nruns, nbail, ncomp, nfail, gf[5]; uint8_t *cwbuf; int cmode; uint64_t *vpool; size_t vn, vcap; unsigned k_mm; uint64_t k_ws, k_vw; uint64_t nlink, vbump; } JitSt;
#include "jitx86.h"
#include "jita64.h"
#if defined(JIT_X86) || defined(JIT_A64)
#define JIT_NATIVE 1
#endif
#ifndef JIT_A64
const char *a64_jit_probe_report(void) { return "native arm64 backend: not built for this host"; }
#endif

void a64_jit_free(A64 *c) { JitSt *j = c->jit; if (j) {
#ifdef JIT_NATIVE
        if (j->cbuf) munmap(j->cbuf, j->ccap);
        if (j->cwbuf) munmap(j->cwbuf, j->ccap);
#endif
        free(j->tab); free(j->cnt); free(j->cp); free(j->vpool); free(j); c->jit = NULL; c->jit_cp = NULL; memset(c->icb, 0, sizeof c->icb); } }
static uint64_t jn_hist[2048]; static int jn_hist_on = -1; static uint32_t *jn_h2;   /* per-pattern histogram: w with Rd/Rn cleared */
/* crash diagnostics (SIGSEGV handler in boot_cli): where is the faulting rip relative to the JIT buffer, and which block was running */
void a64_jit_crashinfo(const A64 *c, uint64_t rip, uint64_t addr) {
    const JitSt *j = c->jit;
    fprintf(stderr, "[crash] fault addr=%#llx rip=%#llx steps=%llu guest pc=%#llx\n", (unsigned long long)addr, (unsigned long long)rip, (unsigned long long)c->steps, (unsigned long long)c->pc);
#ifdef JIT_NATIVE
    fprintf(stderr, "[crash] jit=%p\n", (const void *)j); fflush(stderr);
    if (j && j->cbuf) {
        fprintf(stderr, "[crash] jit buffer %p..%p, rip offset %lld\n", (void *)j->cbuf, (void *)(j->cbuf + j->ccap), (long long)(rip - (uint64_t)(uintptr_t)j->cbuf));
        const JBlk *b = (const JBlk *)c->jit_cur;
        if (b) {
            fprintf(stderr, "[crash] last native block pc=%#llx n=%u fn=%p fn-offset=%lld words:", (unsigned long long)b->pc, b->n, (void *)b->fn, (long long)((const uint8_t *)b->fn - j->cbuf));
            for (unsigned k = 0; k < b->n; k++) fprintf(stderr, " %08x", b->w[k]);
            fprintf(stderr, "\n[crash] code:");
            if (b->fn) for (int k = 0; k < 600 && (const uint8_t *)b->fn + k < j->cbuf + j->ccap; k++) fprintf(stderr, "%02x", ((const uint8_t *)b->fn)[k]);
            fprintf(stderr, "\n");
        }
    }
#endif
}
void a64_jit_nstats(const A64 *c, uint64_t *runs, uint64_t *bails, uint64_t *comp, uint64_t *fail) {
    const JitSt *j = c->jit; *runs = j ? j->nruns : 0; *bails = j ? j->nbail + j->nlink : 0;   /* the old bail count is always 0 now; this slot reports the direct links made */ *comp = j ? j->ncomp : 0; *fail = j ? j->nfail : 0;
    if (jn_hist_on > 0) { uint64_t tot = 0; for (int k = 0; k < 2048; k++) tot += jn_hist[k]; fprintf(stderr, "[jit-gen] exec() calls from native blocks=%llu; top opcode classes (w>>21):", (unsigned long long)tot); for (int r = 0; r < 14; r++) { int bi = 0; for (int k = 1; k < 2048; k++) if (jn_hist[k] > jn_hist[bi]) bi = k; if (!jn_hist[bi]) break; fprintf(stderr, " %03x:%.1f%%", bi, 100.0 * jn_hist[bi] / tot); jn_hist[bi] = 0; } fprintf(stderr, "\n"); }
    if (jn_hist_on > 0 && jn_h2) { fprintf(stderr, "[jit-gen2] top patterns (w & 0xfffffc00):"); for (int r = 0; r < 28; r++) { uint32_t bi = 0; for (uint32_t k = 1; k < (1u << 22); k++) if (jn_h2[k] > jn_h2[bi]) bi = k; if (!jn_h2[bi]) break; fprintf(stderr, " %08x:%u", bi << 10, jn_h2[bi]); jn_h2[bi] = 0; } fprintf(stderr, "\n"); }
    if (j) fprintf(stderr, "[jit-gate] nofn=%llu mmu=%llu wsig=%llu vw=%llu tbi=%llu\n", (unsigned long long)j->gf[0], (unsigned long long)j->gf[1], (unsigned long long)j->gf[2], (unsigned long long)j->gf[3], (unsigned long long)j->gf[4]);
}
void a64_jit_stats(const A64 *c, uint64_t *runs, uint64_t *ops, uint64_t *built, uint64_t *dead) {
    const JitSt *j = c->jit; *runs = j ? j->runs : 0; *ops = j ? j->ops : 0; *built = j ? j->built : 0; *dead = j ? j->dead : 0;
}
static JitSt *jit_get(A64 *c) {
    JitSt *j = c->jit;
    if (j) return j;
    j = calloc(1, sizeof *j);
    if (!j) return NULL;
    memset(c->icb, 0, sizeof c->icb);   /* a new block cache starts with an empty inline cache */
    const char *t = getenv("XN_JIT_THR");
    j->thr = t ? (unsigned)strtoul(t, 0, 10) : 24; if (!j->thr) j->thr = 1;
    j->off = getenv("XN_NOJIT") != NULL;
#ifdef JIT_NATIVE
    j->nonat = getenv("XN_NONAT") != NULL;
#ifdef JIT_X86
    if (!j->off && !j->nonat) { j->ccap = getenv("XN_JIT_CAPK") ? (size_t)strtoul(getenv("XN_JIT_CAPK"), 0, 10) << 10 : (size_t)64 << 20; void *m = mmap(NULL, j->ccap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) j->nonat = 1; else j->cbuf = m; }
#else
    if (!j->off && !j->nonat) { j->ccap = getenv("XN_JIT_CAPK") ? (size_t)strtoul(getenv("XN_JIT_CAPK"), 0, 10) << 10 : (size_t)64 << 20; if (ja_alloc(j)) j->nonat = 1; }
#endif
#else
    j->nonat = 1;
#endif
    if (!j->off) { j->tab = calloc((size_t)1 << JB_BITS, sizeof(JBlk)); j->cnt = calloc((size_t)1 << 16, sizeof(uint16_t)); j->cp = calloc((c->size >> 12) + 2, sizeof(uint16_t)); if (!j->tab || !j->cnt || !j->cp) j->off = 1; else { c->jit_gen = 1; c->jit_cp = j->cp; } }
    if (!j->off) { j->vcap = (size_t)1 << 22;   /* 4M cells (32 MB of lazily touched memory): at 512K the pool, not the code buffer, forced a full recompile every ~0.5M compiles */ j->vpool = calloc(j->vcap, sizeof(uint64_t)); if (!j->vpool) j->nonat = 1; }
    if (!c->jit_ver) c->jit_ver = 1;
    if (!c->jit_verh) c->jit_verh = 1;   /* 0 is the 'never valid' stamp of a direct-link cell */
    c->jit = j;
    return j;
}
/* 0 = not allowed in a block, 1 = ordinary, 2 = ends the block (branch) */
static int jit_class(const A64 *c, uint32_t w) {
    switch ((w >> 25) & 15) {
    case 8: case 9: return 1;                                   /* data processing, immediate */
    case 4: case 6: case 12: case 14: return 1;                 /* loads and stores */
    case 5: case 13: case 7: case 15: return 1;                 /* data processing, register; SIMD/FP */
    case 10: case 11: {
        uint32_t t6 = w >> 26;
        if (t6 == 0x05) return 2;                                                   /* B */
        if (t6 == 0x25) { }                                                         /* BL */
        else if ((w & 0xff000010u) == 0x54000000u) return 2;                        /* B.cond */
        else if ((w & 0x7e000000u) == 0x34000000u) return 2;                        /* CBZ / CBNZ */
        else if ((w & 0x7e000000u) == 0x36000000u) return 2;                        /* TBZ / TBNZ */
        else if ((w & 0xfffffc1fu) == 0xd61f0000u || (w & 0xfffffc1fu) == 0xd65f0000u) return 2;   /* BR, RET */
        else if ((w & 0xfffffc1fu) == 0xd63f0000u) { }                             /* BLR */
        else if ((w >> 25) == 0x6B && ((w >> 16) & 31) == 31 && (((w >> 10) & 63) == 2 || ((w >> 10) & 63) == 3) && ((((w >> 21) & 15) == 0) || (((w >> 21) & 15) == 8))) return 2;   /* BRAA/BRAB/BRAAZ/BRABZ: like BR, no signature check */
        else if ((w >> 25) == 0x6B && ((w >> 16) & 31) == 31 && (((w >> 10) & 63) == 2 || ((w >> 10) & 63) == 3) && ((((w >> 21) & 15) == 1) || (((w >> 21) & 15) == 9))) { }   /* BLRAA/BLRAB/BLRAAZ/BLRABZ: like BLR */
        else if ((w & 0xfffff01fu) == 0xd503301fu) return ((w >> 5) & 7) == 2 ? 0 : 1;   /* DSB/DMB/ISB/SB: no effect (CLREX clears the monitor: stays in exec) */
        else if ((w & 0xfff00000u) == 0xd5300000u) return 1;   /* 0.4.759 MRS (any system register): a read, executed through exec() with the step count flushed (a fault or trap leaves the block like a load fault) */
        else if ((w & 0xfffff0ffu) == 0xd50340dfu) return 1;   /* MSR DAIFSet,#imm: only masks interrupts, so nothing can become takeable inside the block (DAIFClr stays in the interpreter) */
        else if (w == 0xd65f0bffu || w == 0xd65f0fffu) return 2;                   /* RETAA, RETAB */
        else if ((w & 0xfffff01fu) == 0xd503201fu) { unsigned h = (w >> 5) & 0x7f; return (h >= 2 && h <= 5) ? 0 : 1; }   /* HINT (NOP, PACIBSP, ...) but not WFE/WFI/SEV/SEVL */
        else return 0;
        return (!c->callnat && (c->nm_on || c->ex_seen)) ? 0 : 2;                                    /* calls carry per-call diagnostics */
    }
    default: return 0;
    }
}

/* decode one allowed instruction into a micro-op; anything not recognised (or invalid) stays K_GEN = executed by exec() */
static void jit_decode(uint32_t i, uint64_t pc, JOp *o) {
    memset(o, 0, sizeof *o);
    o->k = K_GEN;
    bool sf = i >> 31; int rd = i & 31, rn = (i >> 5) & 31, rm = (i >> 16) & 31;
    o->rd = (uint8_t)rd; o->rn = (uint8_t)rn; o->rm = (uint8_t)rm; o->sf = sf;
    if ((i & 0x9F20FC00u) == 0x0E201C00u) {                                      /* AdvSIMD three-same logic: AND BIC ORR ORN EOR (bit 30 = Q) */
        unsigned U = (i >> 29) & 1, sz2 = (i >> 22) & 3;
        if (!U) { o->k = K_VLOG; o->a1 = (uint8_t)sz2; } else if (sz2 == 0) { o->k = K_VLOG; o->a1 = 4; } else return;
        o->a2 = (i >> 30) & 1; return;
    }
    if ((i & 0x7F3EFC00u) == 0x1E260000u && !((i >> 23) & 1) && ((i >> 31) == ((i >> 22) & 1))) { o->k = K_FMOVG; o->a1 = (i >> 16) & 1; return; }   /* FMOV Wd,Sn / Sd,Wn / Xd,Dn / Dd,Xn */
    switch ((i >> 25) & 15) {
    case 8: case 9:
        switch ((i >> 23) & 7) {
        case 0: case 1: {
            int64_t imm = sx(((i >> 5) & 0x7FFFF) << 2 | ((i >> 29) & 3), 21);
            o->k = K_ADR; o->imm = (i >> 31) ? (pc & ~0xFFFull) + (uint64_t)(imm * 4096) : pc + (uint64_t)imm; return;
        }
        case 2: {
            uint64_t imm = (i >> 10) & 0xFFF; if ((i >> 22) & 1) imm <<= 12;
            o->k = K_ADDI; o->a1 = (i >> 30) & 1; o->a2 = (i >> 29) & 1; o->imm = imm; return;
        }
        case 4: {
            unsigned N = (i >> 22) & 1; uint64_t wm, tm;
            if (!sf && N) return;
            if (!decode_bitmask(N, (i >> 10) & 63, (i >> 16) & 63, true, sf ? 64 : 32, &wm, &tm)) return;
            o->k = K_LOGI; o->a1 = (i >> 29) & 3; o->imm = wm; return;
        }
        case 5: {
            int opc = (i >> 29) & 3, hw = (i >> 21) & 3; uint64_t imm = (i >> 5) & 0xFFFF;
            if (opc == 1 || (!sf && hw > 1)) return;
            int sh = hw * 16; o->k = K_MOVW; o->a1 = (uint8_t)opc;
            if (opc == 0) o->imm = sf ? ~(imm << sh) : (~(imm << sh)) & M32;
            else if (opc == 2) o->imm = imm << sh;
            else { o->imm = imm << sh; o->imm2 = ~(0xFFFFull << sh); }
            return;
        }
        case 6: {
            int opc = (i >> 29) & 3; unsigned N = (i >> 22) & 1, immr = (i >> 16) & 63, imms = (i >> 10) & 63;
            unsigned ds = sf ? 64 : 32; uint64_t wm, tm;
            if (opc == 1 || opc == 3 || N != (unsigned)sf || (!sf && (immr > 31 || imms > 31))) return;
            if (!decode_bitmask(N, imms, immr, false, ds, &wm, &tm)) return;
            o->k = K_BF; o->a1 = (uint8_t)opc; o->a2 = (uint8_t)immr; o->a3 = (uint8_t)imms; o->imm = wm; o->imm2 = tm; return;
        }
        default: return;
        }
    case 5: case 13:
        if (!((i >> 28) & 1)) {
            int t = (i >> 22) & 3, amt = (i >> 10) & 63;
            if (!sf && amt > 31 && !(((i >> 24) & 1) && ((i >> 21) & 1))) return;   /* (extended-register forms keep the option field in these bits) */
            if (!((i >> 24) & 1)) { o->k = K_LOGR; o->a1 = (i >> 29) & 3; o->a2 = (i >> 21) & 1; o->a3 = (uint8_t)t; o->imm = (uint64_t)amt; return; }
            if (!((i >> 21) & 1)) {
                if (t == 3) return;
                o->k = K_ADDR; o->a1 = (i >> 30) & 1; o->a2 = (i >> 29) & 1; o->a3 = (uint8_t)t; o->imm = (uint64_t)amt; return;
            }
            if (!((i >> 22) & 3) && ((i >> 10) & 7) <= 4) { o->k = K_ADDX; o->a1 = (i >> 30) & 1; o->a2 = (i >> 29) & 1; o->a3 = (i >> 13) & 7; o->imm = (i >> 10) & 7; }   /* add/sub extended register */
            return;
        }
        if ((i & 0x3FE00410u) == 0x3A400000u) { o->k = K_CCMP; o->a1 = (i >> 30) & 1; o->a2 = i & 15; o->a3 = (i >> 12) & 15; o->imm = (i >> 11) & 1; return; }   /* CCMP/CCMN: rm = rm or imm5 */
        if ((i & 0x7FE0F000u) == 0x1AC02000u) { o->k = K_SHV; o->a1 = (i >> 10) & 3; return; }                                             /* LSLV LSRV ASRV RORV */
        if ((i & 0xFFFF0000u) == 0xDAC10000u) {                                                                   /* pointer authentication: PAC and AUT leave the pointer unchanged, XPAC canonicalises */
            unsigned op = (i >> 10) & 63;
            if (op <= 17 && (op < 8 || (i & 0x3E0) == 0x3E0)) { if (op >= 16) { o->k = K_XPAC; } else o->k = K_NOP; return; }
            return;
        }
        if ((i & 0x7FFFE000u) == 0x5AC00000u) { unsigned op = (i >> 10) & 63; if ((!sf && op == 2) || (sf && op == 3) || op == 4) { o->k = K_UN1; o->a1 = (uint8_t)op; } return; }   /* REV, CLZ */
        if ((i & 0x1FE0FC00u) == 0x1A000000u) { o->k = K_ADC; o->a1 = (i >> 30) & 1; o->a2 = (i >> 29) & 1; return; }          /* ADC/ADCS/SBC/SBCS */
        if ((i & 0x7FE00000u) == 0x1B000000u) { o->k = K_MUL; o->a1 = (i >> 15) & 1; o->a2 = (i >> 10) & 31; return; }          /* MADD/MSUB (MUL, MNEG) */
        if ((i & 0xFF608000u) == 0x9B400000u && ((i >> 10) & 31) == 31) { o->k = K_MULH; o->a1 = (i >> 23) & 1; return; }          /* SMULH/UMULH */
        if (((i >> 24) & 0x1F) == 0x1A && ((i >> 21) & 7) == 4 && !((i >> 29) & 1) && !((i >> 11) & 1)) {
            o->k = K_CSEL; o->a1 = (i >> 12) & 15; o->a2 = (i >> 30) & 1; o->a3 = (i >> 10) & 1; return;
        }
        return;
    case 4: case 6: case 12: case 14: {
        if ((i >> 26) & 1) {                                         /* SIMD&FP: LDR/STR B H S D Q (immediate, register); the rest stays in exec */
            if (((i >> 27) & 7) != 7) return;
            unsigned size = i >> 30, opc2 = (i >> 22) & 3;
            if ((opc2 & 2) && size != 0) return;
            if ((opc2 & 2) ? 0 : (opc2 > 1)) return;
            unsigned sh = (opc2 & 2) ? 4 : size;
            o->k = K_VLDST; o->a1 = (uint8_t)sh; o->a2 = opc2 & 1;
            if ((i >> 24) & 1) { o->a3 = 0; o->imm = (uint64_t)((i >> 10) & 0xFFF) << sh; }
            else if ((i >> 21) & 1) {
                if (((i >> 10) & 3) != 2 || !(((i >> 13) & 7) & 2)) { o->k = K_GEN; return; }
                o->a3 = 3; o->imm = ((i >> 12) & 1) ? sh : 0; o->imm2 = (i >> 13) & 7;
            } else {
                unsigned t = (i >> 10) & 3; o->imm = (uint64_t)sx((i >> 12) & 0x1FF, 9);
                o->a3 = t == 1 ? 1 : t == 3 ? 2 : 0;
            }
            return;
        }
        if (((i >> 24) & 0x3F) == 0x08) return;                      /* exclusives */
        if ((i & 0x3F200C00u) == 0x38200000u) return;                /* LSE atomics */
        if ((i & 0xFF200400u) == 0xF8200400u) {                      /* LDRAA/LDRAB: load through the base, no signature check in this model */
            o->k = K_LDST; o->a1 = 3; o->a2 = 1; o->a3 = (i & 0x800u) ? 2 : 0;
            o->imm = (uint64_t)(sx((((i >> 22) & 1) << 9) | ((i >> 12) & 0x1FF), 10) * 8); return;
        }
        if (((i >> 24) & 0x3F) == 0x18) return;                      /* LDR literal */
        if (((i >> 27) & 7) == 5) {                                  /* LDP/STP */
            int opc = i >> 30, type = (i >> 23) & 3; bool L = (i >> 22) & 1;
            if (opc == 3 || (opc == 1 && !L)) return;
            int scale = opc == 2 ? 3 : 2;
            o->k = K_LDP; o->a1 = (uint8_t)opc; o->a2 = L; o->a3 = (uint8_t)type;
            o->imm = (uint64_t)(sx((i >> 15) & 0x7F, 7) * (1 << scale)); o->imm2 = (i >> 10) & 31; return;
        }
        if (((i >> 27) & 7) == 7) {
            int sz = i >> 30, opc = (i >> 22) & 3;
            if (sz == 3 && opc >= 2) return;                         /* PRFM */
            if (sz == 2 && opc == 3) return;
            o->k = K_LDST; o->a1 = (uint8_t)sz; o->a2 = (uint8_t)opc;
            if ((i >> 24) & 1) { o->a3 = 0; o->imm = ((uint64_t)(i >> 10) & 0xFFF) << sz; return; }
            if ((i >> 21) & 1) {
                if (((i >> 10) & 3) != 2) { o->k = K_GEN; return; }
                int opt = (i >> 13) & 7, S = (i >> 12) & 1;
                if (!(opt & 2)) { o->k = K_GEN; return; }
                o->a3 = 3; o->imm = (uint64_t)(S ? sz : 0); o->imm2 = (uint64_t)opt; return;
            }
            int t = (i >> 10) & 3;
            if (t == 2) { o->k = K_GEN; return; }                    /* unprivileged LDTR/STTR: exec */
            o->a3 = t == 0 ? 0 : t == 1 ? 1 : 2; o->imm = (uint64_t)sx((i >> 12) & 0x1FF, 9); return;
        }
        return;
    }
    case 10: case 11: {
        uint32_t t6 = i >> 26;
        if (t6 == 0x05 || t6 == 0x25) { o->k = t6 == 5 ? K_B : K_BL; o->imm = pc + (uint64_t)(sx(i & 0x3FFFFFF, 26) * 4); return; }
        if ((i & 0xFF000010u) == 0x54000000u) { o->k = K_BCOND; o->a1 = i & 15; o->imm = pc + (uint64_t)(sx((i >> 5) & 0x7FFFF, 19) * 4); return; }
        if ((i & 0x7E000000u) == 0x34000000u) { o->k = K_CBZ; o->a1 = (i >> 24) & 1; o->imm = pc + (uint64_t)(sx((i >> 5) & 0x7FFFF, 19) * 4); return; }
        if ((i & 0x7E000000u) == 0x36000000u) { o->k = K_TBZ; o->a1 = (i >> 24) & 1; o->a2 = (uint8_t)(((i >> 31) << 5) | ((i >> 19) & 31)); o->imm = pc + (uint64_t)(sx((i >> 5) & 0x3FFF, 14) * 4); return; }
        if (i == 0xd65f0bffu || i == 0xd65f0fffu) { o->k = K_BR; o->a1 = 2; o->rn = 30; return; }   /* RETAA/RETAB: return through LR, no signature check in this model */
        if ((i & 0xfffffc1fu) == 0xd61f0000u) { o->k = K_BR; o->a1 = 0; return; }
        if ((i & 0xfffffc1fu) == 0xd63f0000u) { o->k = K_BR; o->a1 = 1; return; }
        if ((i >> 25) == 0x6B && ((i >> 16) & 31) == 31 && (((i >> 10) & 63) == 2 || ((i >> 10) & 63) == 3)) { unsigned oc = (i >> 21) & 15; if (oc == 0 || oc == 1 || oc == 8 || oc == 9) { o->k = K_BR; o->a1 = oc & 1; return; } }   /* BRAA/BLRAA families: target = Xn, no signature check (as in exec) */
        if ((i & 0xfffff01fu) == 0xd503301fu && ((i >> 5) & 7) != 2) { o->k = K_NOP; return; }
        if ((i & 0xfffffc1fu) == 0xd65f0000u) { o->k = K_BR; o->a1 = 2; return; }
        if ((i & 0xfffff01fu) == 0xd503201fu) o->k = K_NOP;
        return;
    }
    default: return;
    }
}
/* fast data access: host pointer for [va, va+n) when the soft TLB already holds the page, it is RAM, no page crossing, no
 * permission/TBI special case; otherwise NULL and the instruction is executed by exec() (which also produces faults / MMIO). */
static inline uint8_t *jmem(A64 *c, uint64_t va, unsigned n, int wr) {
    uint64_t pa;
    if (MMU_ON(c)) {
        if ((va & 0xFFF) + n > 0x1000) return NULL;
        uint64_t v = va;
        if (((va >> 55) & 1) ? ((c->tcr_el1 >> 38) & 1) : ((c->tcr_el1 >> 37) & 1)) v = ((va >> 55) & 1) ? (va | 0xFF00000000000000ull) : (va & 0x00FFFFFFFFFFFFFFull);
        unsigned slot = (unsigned)((v >> 12) & 255);
        if (c->tlb_tag[slot] != ((v >> 12) | (1ull << 63))) return NULL;
        if (wr && (c->tlb_ro[slot] & 1) && !((va >> 55) & 1)) return NULL;
        pa = c->tlb_pa[slot] | (v & 0xFFF);
        c->pf_hit++;
    } else pa = va;
    if (pa < c->base) return NULL;
    uint64_t o = pa - c->base;
    if (o > c->size || n > c->size - o) return NULL;
    if (__builtin_expect(c->mw_any, 0)) {   /* memory-watch diagnostics are range based: only accesses touching a watched physical range take the slow path */
        uint64_t e = pa + n;
        if ((c->bh_hi && pa < c->bh_hi && e > c->bh_lo) || (c->watch_hi && pa < c->watch_hi && e > c->watch_lo) || (c->sw_hi && pa < c->sw_hi && e > c->sw_lo)
            || (c->swb[0].hi && pa < c->swb[0].hi && e > c->swb[0].lo) || (c->swb[1].hi && pa < c->swb[1].hi && e > c->swb[1].lo)) return NULL;
    }
    return c->mem + o;
}
/* runs one block; 0 = completed (c->pc = successor), 1 = stopped early (exception, irq, code write: c->pc already correct), -1 fatal */
#define JEXIT(code) do { j->ops += k + 1; return (code); } while (0)
static inline int jit_run(A64 *c, JitSt *j, const JBlk *b) {
    const uint64_t pb = b->pc & ~0xfffull;
    const unsigned n = b->n;
    const uint32_t g0 = c->jit_smc;
    const bool slowmem = c->vw_val != 0;
    unsigned k = 0;
    j->runs++;
    for (; k < n; k++) {
        const JOp *o = &b->op[k];
        uint64_t ppc = pb + b->po[k];
        c->pc_hist[c->pc_hist_i++ % A64_PC_HIST] = ppc;
        const bool sf = o->sf; bool smc = false;
        switch (o->k) {
        case K_NOP: break;
        case K_ADR: W(c, o->rd, o->imm, false); break;
        case K_ADDI: {
            uint64_t a = R(c, o->rn, true), r;
            if (o->a1) r = addc(c, a, ~o->imm, 1, sf, o->a2); else r = addc(c, a, o->imm, 0, sf, o->a2);
            W(c, o->rd, r, !o->a2); break;
        }
        case K_ADDR: {
            uint64_t b2 = shiftv(R(c, o->rm, false), o->a3, (int)o->imm, sf), a = R(c, o->rn, false), r;
            if (o->a1) r = addc(c, a, ~b2, 1, sf, o->a2); else r = addc(c, a, b2, 0, sf, o->a2);
            W(c, o->rd, r, false); break;
        }
        case K_LOGI: {
            uint64_t a = R(c, o->rn, false), r; int opc = o->a1;
            switch (opc) { case 0: case 3: r = a & o->imm; break; case 1: r = a | o->imm; break; default: r = a ^ o->imm; }
            if (!sf) r &= M32;
            if (opc == 3) { c->n = sf ? (r >> 63) : ((r >> 31) & 1); c->z = r == 0; c->c = 0; c->v = 0; }
            W(c, o->rd, r, opc != 3); break;
        }
        case K_LOGR: {
            uint64_t b2 = shiftv(R(c, o->rm, false), o->a3, (int)o->imm, sf); if (o->a2) b2 = ~b2;
            uint64_t a = R(c, o->rn, false), r; int opc = o->a1;
            switch (opc) { case 0: case 3: r = a & b2; break; case 1: r = a | b2; break; default: r = a ^ b2; }
            if (!sf) r &= M32;
            if (opc == 3) { c->n = sf ? (r >> 63) : ((r >> 31) & 1); c->z = r == 0; c->c = 0; c->v = 0; }
            W(c, o->rd, r, false); break;
        }
        case K_MOVW: {
            uint64_t v = o->imm;
            if (o->a1 == 3) { v = (R(c, o->rd, false) & o->imm2) | o->imm; if (!sf) v &= M32; }
            W(c, o->rd, v, false); break;
        }
        case K_BF: {
            unsigned ds = sf ? 64 : 32;
            uint64_t src = R(c, o->rn, false) & ones(ds), rot = ror_w(src, o->a2, ds), X;
            if (o->a1 == 0) { uint64_t top = ((src >> o->a3) & 1) ? ones(ds) : 0; X = (top & ~o->imm2) | (rot & o->imm & o->imm2); }
            else X = rot & o->imm & o->imm2;
            W(c, o->rd, X & ones(ds), false); break;
        }
        case K_CSEL: {
            uint64_t r;
            if (cond(c, o->a1)) r = R(c, o->rn, false);
            else { r = R(c, o->rm, false); if (!sf) r &= M32; if (o->a2) r = ~r; if (o->a3) r = r + 1; }
            if (!sf) r &= M32;
            W(c, o->rd, r, false); break;
        }
        case K_LDST: {
            if (slowmem) goto gen;
            uint64_t base = R(c, o->rn, true), addr; unsigned sz = o->a1;
            switch (o->a3) {
            case 0: addr = base + o->imm; break;
            case 1: addr = base; break;
            case 2: addr = base + o->imm; break;
            default: addr = base + extend_reg(R(c, o->rm, false), (int)o->imm2, (int)o->imm); break;
            }
            uint8_t *p = jmem(c, addr, 1u << sz, o->a2 == 0);
            if (!p) goto gen;
            if (o->a2 == 0) { smc = jit_store_chk(c, p, 1u << sz); jst(p, sz, R(c, o->rd, false)); }
            else {
                uint64_t v = jld(p, sz);
                if (o->a2 == 2) v = (uint64_t)sx(v, 8 << sz); else if (o->a2 == 3) v = (uint64_t)sx(v, 8 << sz) & M32;
                W(c, o->rd, v, false);
            }
            if (o->a3 == 1 || o->a3 == 2) W(c, o->rn, base + o->imm, true);
            break;
        }
        case K_LDP: {
            if (slowmem) goto gen;
            unsigned sz = o->a1 == 2 ? 3 : 2; unsigned esz = 1u << sz;
            uint64_t base = R(c, o->rn, true), addr = o->a3 == 1 ? base : base + o->imm;
            uint8_t *p1 = jmem(c, addr, esz, !o->a2), *p2 = p1 ? jmem(c, addr + esz, esz, !o->a2) : NULL;
            if (!p2) goto gen;
            if (o->a2) {
                uint64_t x1 = jld(p1, sz), x2 = jld(p2, sz);
                if (o->a1 == 1) { x1 = (uint64_t)sx(x1, 32); x2 = (uint64_t)sx(x2, 32); }
                W(c, o->rd, x1, false); W(c, (int)o->imm2, x2, false);
            } else {
                uint64_t x1 = R(c, o->rd, false), x2 = R(c, (int)o->imm2, false); smc = jit_store_chk(c, p1, esz) | jit_store_chk(c, p2, esz); jst(p1, sz, x1); jst(p2, sz, x2);
            }
            if (o->a3 == 1) W(c, o->rn, base + o->imm, true); else if (o->a3 == 3) W(c, o->rn, addr, true);
            break;
        }
        case K_B: if (o->a1) break; c->pc = o->imm; c->steps++; JEXIT(0);
        case K_BL: c->x[30] = ppc + 4; if (o->a1) break; c->pc = o->imm; c->steps++; JEXIT(0);
        case K_BCOND: c->pc = cond(c, o->a1) ? o->imm : ppc + 4; c->steps++; JEXIT(0);
        case K_CBZ: { uint64_t v = R(c, o->rd, false); if (!sf) v &= M32; c->pc = ((v == 0) != (bool)o->a1) ? o->imm : ppc + 4; c->steps++; JEXIT(0); }
        case K_TBZ: { bool set = (R(c, o->rd, false) >> o->a2) & 1; c->pc = (set == (bool)o->a1) ? o->imm : ppc + 4; c->steps++; JEXIT(0); }
        case K_BR: {
            if (c->wpc[0] == ppc || c->wpc[1] == ppc || c->wpc[2] == ppc || c->wpc[3] == ppc) goto gen;   /* the watched indirect calls stay in exec() */
            uint64_t t = R(c, o->rn, false);
            if (o->a1 == 2 && c->cap_pc) { c->ret_pc[c->ret_i & 511] = ppc; c->ret_x0[c->ret_i & 511] = c->x[0]; c->ret_i++; }
            if (o->a1 == 1) c->x[30] = ppc + 4;
            c->pc = t; c->steps++; JEXIT(0);
        }
        case K_ADDX: {
            uint64_t b2 = extend_reg(R(c, o->rm, false), (int)o->a3, (int)o->imm), a = R(c, o->rn, true);
            uint64_t r = o->a1 ? addc(c, a, ~b2, 1, sf, o->a2) : addc(c, a, b2, 0, sf, o->a2);
            W(c, o->rd, r, !o->a2); break;
        }
        case K_CCMP: {
            if (cond(c, o->a3)) {
                uint64_t a = R(c, o->rn, false), b2 = o->imm ? (uint64_t)o->rm : R(c, o->rm, false);
                if (o->a1) addc(c, a, ~b2, 1, sf, true); else addc(c, a, b2, 0, sf, true);
            } else { c->n = (o->a2 >> 3) & 1; c->z = (o->a2 >> 2) & 1; c->c = (o->a2 >> 1) & 1; c->v = o->a2 & 1; }
            break;
        }
        case K_SHV: {
            uint64_t v = R(c, o->rn, false), s = R(c, o->rm, false), r; unsigned ds = sf ? 64 : 32; s &= ds - 1;
            if (!sf) v &= M32;
            switch (o->a1) { case 0: r = v << s; break; case 1: r = v >> s; break; case 2: r = sf ? (uint64_t)((int64_t)v >> s) : (uint64_t)((int32_t)v >> s); break; default: r = s ? ((v >> s) | (v << (ds - s))) : v; }
            if (!sf) r &= M32;
            W(c, o->rd, r, false); break;
        }
        case K_UN1: {
            uint64_t v = R(c, o->rn, false), r;
            if (o->a1 == 4) r = sf ? (v ? (uint64_t)__builtin_clzll(v) : 64) : ((uint32_t)v ? (uint64_t)__builtin_clz((uint32_t)v) : 32);
            else r = sf ? __builtin_bswap64(v) : __builtin_bswap32((uint32_t)v);
            W(c, o->rd, r, false); break;
        }
        case K_XPAC: { uint64_t p = R(c, o->rd, false); W(c, o->rd, ((p >> 55) & 1) ? (p | 0xFF00000000000000ull) : (p & 0x00FFFFFFFFFFFFFFull), false); break; }
        case K_MUL: {
            uint64_t p = R(c, o->rn, false) * R(c, o->rm, false), a = R(c, o->a2, false);
            uint64_t r = o->a1 ? a - p : a + p; if (!sf) r &= M32;
            W(c, o->rd, r, false); break;
        }
        case K_MULH: {
            uint64_t a = R(c, o->rn, false), b2 = R(c, o->rm, false);
            uint64_t r = o->a1 ? umulh(a, b2) : smulh(a, b2);
            W(c, o->rd, r, false); break;
        }
        case K_ADC: {
            uint64_t a = R(c, o->rn, false), b2 = R(c, o->rm, false);
            if (o->a1) b2 = ~b2;
            uint64_t r = addc(c, a, b2, c->c, sf, o->a2);
            W(c, o->rd, r, false); break;
        }
        default:
        gen: {
            c->pc = ppc;
            uint64_t next = ppc + 4;
            int r = exec(c, b->w[k], &next);
            if (r < 0) return -1;
            if (r == 0) c->pc = next;
            c->steps++;
            if (r < 0) return -1;
            if (r || c->irq_line || c->jit_smc != g0) JEXIT(1);
            if (k + 1 == n) JEXIT(0);
            continue;
        }
        }
        c->steps++;
        if (smc) { c->pc = ppc + 4; JEXIT(1); }
    }
    j->ops += n;
    c->pc = b->fpc;
    return 0;
}
#undef JEXIT

#ifdef JIT_NATIVE
static int jn_gen(A64 *c, uint32_t w, uint64_t ppc) {
    if (__builtin_expect(jn_hist_on != 0, 0)) { if (jn_hist_on < 0) jn_hist_on = getenv("XN_JIT_HIST") != NULL; if (jn_hist_on) { jn_hist[w >> 21]++; if (!jn_h2) jn_h2 = calloc((size_t)1 << 22, 4); if (jn_h2) jn_h2[(w & 0xFFFFFC00u) >> 10]++; } }
    c->pc = ppc;
    uint64_t next = ppc + 4;
    int r = exec(c, w, &next);
    if (r < 0) return -1;
    if (r == 0) c->pc = next;
    c->steps++;
    if (r || c->irq_line || c->jit_smc != c->jit_g0) return 1;
    return 0;
}
/* watch ranges the fast path must respect (same set as in jmem); the signature changes when any of them does */
static uint64_t jit_ranges(const A64 *c, uint64_t *lo, uint64_t *hi, int *nw) {
    int n = 0; uint64_t sg = 0;
    if (c->mw_any) {
        const uint64_t L[5] = { c->bh_lo, c->watch_lo, c->sw_lo, c->swb[0].lo, c->swb[1].lo }, H[5] = { c->bh_hi, c->watch_hi, c->sw_hi, c->swb[0].hi, c->swb[1].hi };
        for (int k = 0; k < 5; k++) if (H[k]) { if (lo) { lo[n] = L[k]; hi[n] = H[k]; } n++; sg = (sg ^ L[k] ^ (H[k] << 1)) * 0x9E3779B97F4A7C15ull + (uint64_t)k + 1; }
        sg |= 1;
    }
    sg = (sg ^ (c->cap_pc ? 0xB5297A4D3F1E9C61ull : 0x1234567ull) ^ c->wpc[0] ^ (c->wpc[1] << 1) ^ (c->wpc[2] << 2) ^ (c->wpc[3] << 3)) * 0x9E3779B97F4A7C15ull | 1;   /* RET ring / watched BR pcs are baked into native blocks */
    if (nw) *nw = n;
    return sg;
}
#ifdef JIT_X86
static JX *jx_buf;
static void jit_compile(A64 *c, JitSt *j, JBlk *b, uint64_t ws) {
    b->fn = NULL; b->cg = j->cgen;
    if (b->vc) *b->vc = 0;   /* a link into the old code of this slot must never validate again */
    b->vc = NULL; b->body = NULL; b->lkp[0] = b->lkp[1] = NULL; b->lkto[0] = b->lkto[1] = NULL;
    if (j->nonat || !j->cbuf) return;
    if (j->cpos + 65536 > j->ccap || j->vn + 1 > j->vcap) { j->cpos = 0; j->cgen++; a64_jit_wraps++; memset(c->icb, 0, sizeof c->icb); j->vn = 0; memset(j->vpool, 0, j->vcap * sizeof(uint64_t)); b->cg = j->cgen; }   /* buffer full: every block's code is stale, recompiled lazily on its next run */
    if (!jx_buf) { jx_buf = calloc(1, sizeof *jx_buf); if (!jx_buf) { j->nonat = 1; return; } }
    JX *x = jx_buf;
    x->a.base = x->a.p = j->cbuf + j->cpos; x->a.end = j->cbuf + j->ccap; x->a.err = 0;
    x->c = c; x->pb = b->pc & ~0xfffull; x->mmu = MMU_ON(c) ? 1 : 0; x->pend = 0; x->nmiss = 0; x->cur_ppc = b->pc;
    jit_ranges(c, x->wlo, x->whi, &x->nw); x->hk = c->cap_pc != 0; for (int wi = 0; wi < 4; wi++) x->wpc[wi] = c->wpc[wi];
    x->tp[0] = b->tp[0]; x->tp[1] = b->tp[1]; x->nl = b->nl; x->lk[0] = x->lk[1] = -1; x->nex = 0; x->vc = &j->vpool[j->vn++];
    int r = jx_emit(x, b, b->n, 0);
    if (r || x->a.err) { j->nfail++; return; }
    { const int e0 = x_here(&x->a); x_ret(x, 0); for (int k = 0; k < x->nex; k++) x_patch32(&x->a, x->ex[k], e0); }   /* shared exit: pc is already set */
    for (int k = 0; k < x->nmiss; k++) {   /* slow path: run this one instruction through exec() and go on in the block */
        const JMiss *m = &x->miss[k];
        x_patch32(&x->a, m->at, x_here(&x->a));
        if (m->pend) { op_m(&x->a, 0, 1, 0, 0x81, 0, RBX, -1, 0, OFF_STEPS); xd(&x->a, m->pend); }
        x_mov_rr(&x->a, 1, RDI, RBX); x_mov_ri(&x->a, RSI, m->w); x_mov_ri(&x->a, RDX, m->ppc);
        x_mov_ri(&x->a, RAX, (uint64_t)(uintptr_t)&jn_gen); xb(&x->a, 0xFF); xb(&x->a, 0xD0);
        x_alu_rr(&x->a, 0, 0x85, RAX, RAX);
        int jz = x_jcc8(&x->a, CC_E); xb(&x->a, 0x5B); xb(&x->a, 0xC3); x_patch8_here(&x->a, jz);
        op_m(&x->a, 0, 1, 0, 0x81, 5, RBX, -1, 0, OFF_STEPS); xd(&x->a, m->pend + 1);
        int jm = x_jmp32(&x->a); x_patch32(&x->a, jm, m->ret);
    }
    if (x->a.err) { j->nfail++; return; }
    size_t len = (size_t)(x->a.p - x->a.base);
    if (getenv("XN_JIT_DUMP") && j->ncomp < 40) { fprintf(stderr, "[jitdump] blk %#llx n=%u len=%zu:", (unsigned long long)b->pc, b->n, len); for (size_t t = 0; t < len; t++) fprintf(stderr, "%02x", x->a.base[t]); fprintf(stderr, "\n"); }
    b->fn = (int (*)(A64 *))(void *)x->a.base; b->mmu = x->mmu; b->wsig = ws;
    b->vc = x->vc; *b->vc = 0; b->body = x->a.base + x->body; for (int k = 0; k < 2; k++) b->lkp[k] = x->lk[k] >= 0 ? x->a.base + x->lk[k] : NULL;
    j->cpos += (len + 15) & ~(size_t)15; j->ncomp++;
}
#else
static JA *ja_buf;
static void jit_compile(A64 *c, JitSt *j, JBlk *b, uint64_t ws) {
    b->fn = NULL; b->cg = j->cgen;
    if (j->nonat || !j->cbuf) return;
    if (b->vc) *b->vc = 0;   /* a link into the old code of this slot must never validate again */
    b->vc = NULL; b->body = NULL; b->lkp[0] = b->lkp[1] = NULL; b->lkto[0] = b->lkto[1] = NULL;
    if (j->cpos + 65536 > j->ccap || j->vn + 1 > j->vcap) { j->cpos = 0; j->cgen++; a64_jit_wraps++; memset(c->icb, 0, sizeof c->icb); j->vn = 0; memset(j->vpool, 0, j->vcap * sizeof(uint64_t)); b->cg = j->cgen; }
    if (!ja_buf) { ja_buf = calloc(1, sizeof *ja_buf); if (!ja_buf) { j->nonat = 1; return; } }
    JA *x = ja_buf;
    uint8_t *wb = (j->cmode == 2 ? j->cwbuf : j->cbuf) + j->cpos;   /* where we write; the executable address is cbuf + cpos */
    if (j->cmode == 1 && ja_rw(j, 1)) { j->nfail++; j->nonat = 1; return; }
    x->a.base = x->a.p = (uint32_t *)(void *)wb; x->a.end = (uint32_t *)(void *)((j->cmode == 2 ? j->cwbuf : j->cbuf) + j->ccap); x->a.err = 0;
    x->c = c; x->pb = b->pc & ~0xfffull; x->mmu = MMU_ON(c) ? 1 : 0; x->pend = 0; x->nmiss = 0; x->cur_ppc = b->pc;
    jit_ranges(c, x->wlo, x->whi, &x->nw); x->hk = c->cap_pc != 0; for (int wi = 0; wi < 4; wi++) x->wpc[wi] = c->wpc[wi];
    x->tp[0] = b->tp[0]; x->tp[1] = b->tp[1]; x->nl = j->cmode == 1 ? 0 : b->nl; x->lk[0] = x->lk[1] = -1; x->nex = 0; x->vc = &j->vpool[j->vn++];
    int r = ja_emit(x, b, b->n);
    if (r || x->a.err) { j->nfail++; if (j->cmode == 1) ja_rw(j, 0); return; }
    { const int e0 = ahere(&x->a); a_epilogue(x, 0); for (int k = 0; k < x->nex; k++) a_patch(&x->a, x->ex[k], e0); }   /* shared exit: pc is already set */
    for (int k = 0; k < x->nmiss; k++) {   /* slow path: one instruction through exec(), then back into the block */
        const JAMiss *m = &x->miss[k]; JAA *a = &x->a;
        a_patch(a, m->at, ahere(a));
        if (m->pend) { a_ldrx(a, 1, AO_STEPS); a_addi(a, 1, 1, m->pend); a_strx(a, 1, AO_STEPS); }
        a_mov(a, 0, 19); a_movi(a, 1, m->w); a_movi(a, 2, m->ppc);
        a_movi(a, 16, (uint64_t)(uintptr_t)&jn_gen); a_blr(a, 16);
        int jz = a_cbz(a, 0, 0, 0); ae(a, 0xA8C17BF3u); a_ret(a); a_patch_here(a, jz);
        a_ldrx(a, 1, AO_STEPS); a_subi(a, 1, 1, m->pend + 1); a_strx(a, 1, AO_STEPS);
        int jm = a_b(a); a_patch(a, jm, m->ret);
    }
    for (int k = 0; k < x->nlit; k++) { a_patch(&x->a, x->lit_at[k], ahere(&x->a)); ae(&x->a, (uint32_t)x->lit_v[k]); ae(&x->a, (uint32_t)(x->lit_v[k] >> 32)); }   /* literal pool */
    if (x->a.err) { j->nfail++; if (j->cmode == 1) ja_rw(j, 0); return; }
    size_t len = (size_t)((uint8_t *)x->a.p - (uint8_t *)x->a.base);
    if (getenv("XN_JIT_A64DUMP")) { fprintf(stderr, "A64BLK %#llx guest:", (unsigned long long)b->pc); for (unsigned t = 0; t < b->n; t++) fprintf(stderr, " %08x", b->w[t]); fprintf(stderr, "\nA64CODE"); for (const uint32_t *q = x->a.base; q < x->a.p; q++) fprintf(stderr, " %08x", *q); fprintf(stderr, "\n"); }
#ifndef __aarch64__
    return;   /* forced offline build on another host: code is only inspected, never run */
#endif
    __builtin___clear_cache((char *)x->a.base, (char *)x->a.p);
    if (j->cmode == 2) __builtin___clear_cache((char *)(j->cbuf + j->cpos), (char *)(j->cbuf + j->cpos + len));
    if (j->cmode == 1 && ja_rw(j, 0)) { j->nfail++; j->nonat = 1; return; }
    b->fn = (int (*)(A64 *))(void *)(j->cbuf + j->cpos); b->mmu = x->mmu; b->wsig = ws;
    b->vc = x->vc; *b->vc = 0; b->body = j->cbuf + j->cpos + 4u * (unsigned)x->body; for (int k = 0; k < 2; k++) b->lkp[k] = x->lk[k] >= 0 ? j->cbuf + j->cpos + 4u * (unsigned)x->lk[k] : NULL;
    j->cpos += (len + 15) & ~(size_t)15; j->ncomp++;
}
#endif
#endif
#ifndef JIT_X86
/* patch the `b` at the end of block b (exit slot sl) to land in the body of nb: imm26 words, written through the writable alias, then the instruction cache is cleaned */
static int jit_link(JitSt *j, JBlk *b, int sl, JBlk *nb) {
#ifdef __aarch64__
    if (j->cmode == 1 || !j->cbuf) return 0;
    uint8_t *at = b->lkp[sl]; int64_t rel = ((int64_t)(intptr_t)nb->body - (int64_t)(intptr_t)at) / 4;
    if (rel >= (1 << 25) || rel < -(1 << 25)) return 0;
    uint32_t w = 0x14000000u | ((uint32_t)rel & 0x3FFFFFFu);
    uint8_t *wat = j->cmode == 2 ? j->cwbuf + (at - j->cbuf) : at;
    memcpy(wat, &w, 4);
    __builtin___clear_cache((char *)at, (char *)at + 4);
    if (j->cmode == 2) __builtin___clear_cache((char *)wat, (char *)wat + 4);
    b->lkto[sl] = nb->body; return 1;
#else
    (void)j; (void)b; (void)sl; (void)nb; return 0;
#endif
}
#endif
#ifdef JIT_X86
/* patch the JMP rel32 at the end of block b (exit slot sl) to land in the body of nb */
static int jit_link(JitSt *j, JBlk *b, int sl, JBlk *nb) {
    (void)j; uint8_t *at = b->lkp[sl]; int64_t rel = (int64_t)(nb->body - (at + 4));
    if (rel > INT32_MAX || rel < INT32_MIN) return 0;
    int32_t r32 = (int32_t)rel; memcpy(at, &r32, 4); b->lkto[sl] = nb->body; return 1;
}
#endif
static int a64_nn(JitSt *j, uint64_t tgt) {   /* XN_ISAMPLE: why is there no linked successor: 4 = block present (link never learned), 11 = slot taken by another pc (evicted), 12 = slot empty (never built / cold) */
    const JBlk *sb = &j->tab[((uint32_t)(tgt >> 2) * 0x9E3779B1u) >> (32 - JB_BITS)];
    return (sb->n && sb->pc == tgt) ? 4 : sb->n ? 11 : 12;
}
#define JR(r) do { if (__builtin_expect(a64_ihist != NULL, 0)) a64_jr[c->el ? 1 : 0][r]++; } while (0)
static int jit_try(A64 *c, uint64_t limit) {
    JitSt *j = c->jit ? c->jit : jit_get(c);
    if (!j || j->off) return 0;
    if (c->tr_on | c->aw_val | (c->ct_arm_pc != 0) | (c->e6_arm & !c->e6_n)) { JR(0); return 0; }
    uint64_t pc = c->pc;
    if (pc & 3) return 0;
    const uint8_t *page;
    if (MMU_ON(c)) {
        if (!(c->if_valid && (pc >> 12) == c->if_pg)) {   /* 0.4.758: fill the ifetch page cache here (same walk as the interpreter's fetch) instead of spending one interpreted step per page change */
            if (c->mode == A64_MODE_SYSTEM && (((c->el == 0 || !(c->daif & 2)) && (c->irq_line || a64_irq_asserted(c))) || ((c->el == 0 || !(c->daif & 1)) && fiq_asserted(c)))) { JR(1); return 0; }   /* an interrupt is taken before the fetch: no walk */
            uint64_t ppc; if (xlate(c, pc, &ppc) >= 0) { JR(1); return 0; }
            uint8_t *fb = ptr(c, ppc & ~0xfffull, 4096); if (!fb || !ptr(c, ppc, 4)) { JR(1); return 0; }
            c->if_valid = true; c->if_pg = pc >> 12; c->if_host = fb; JR(7);
        }
        page = c->if_host; }
    else { page = ptr(c, pc & ~0xfffull, 4096); if (!page) return 0; }
    const uint32_t *pw = (const uint32_t *)(const void *)page;
    unsigned off = (unsigned)(pc & 0xfff);
    JBlk *b = &j->tab[((uint32_t)(pc >> 2) * 0x9E3779B1u) >> (32 - JB_BITS)];
    int valid = b->pc == pc && b->host == page && b->w0 == pw[off >> 2];
    if (valid && b->n > 1) { for (unsigned q = 1; q < b->n; q++) if (b->w[q] != pw[b->po[q] >> 2]) { valid = 0; break; } }
    if (valid && (b->gen != c->jit_gen || b->pv != *b->cpp)) {   /* the page was written or an IC happened, but the words are unchanged: keep the block */
        uint16_t *cpp = &j->cp[(size_t)(page - c->mem) >> 12]; if (!*cpp) { *cpp = 1; tlb_hw_drop(c, page); }
        b->gen = c->jit_gen; b->cpp = cpp; b->pv = *cpp; j->flushes++;
    }
    if (!valid) {
        unsigned hi = ((uint32_t)(pc >> 2) * 0x9E3779B1u) >> 16;
        if (++j->cnt[hi] < j->thr) { JR(2); return 0; }
        j->cnt[hi] = 0;
        const uint64_t pb = pc & ~0xfffull;
        unsigned n = 0, coff = off; uint64_t np = pc; int term = 0;
        while (n < JB_MAX) {
            uint64_t q = pb + coff;
            np = q;
            if (c->wb[(q >> 2) & 4095]) break;
            if (c->cov) { uint64_t co = q - c->cov_base; if (co < c->cov_len && !(c->cov[co >> 5] & (1u << ((co >> 2) & 7)))) break; }
            uint32_t w = pw[coff >> 2];
            int k = jit_class(c, w);
            if (!k) break;
            { int dup = 0; for (unsigned t = 0; t < n; t++) if (b->po[t] == coff) dup = 1; if (dup) break; }
            b->w[n] = w; b->po[n] = (uint16_t)coff; jit_decode(w, q, &b->op[n]);
            JOp *o = &b->op[n++];
            np = q + 4;
            if (k == 2) {
                if ((o->k == K_B || o->k == K_BL) && n < JB_MAX && (o->imm >> 12) == (q >> 12) && !(o->imm & 3)) { o->a1 = 1; np = o->imm; coff = (unsigned)(o->imm & 0xfff); continue; }   /* stitch: the block goes on at the branch target */
                term = 1; break;
            }
            coff += 4;
            if (coff >= 4096) break;
        }
        b->pc = pc; b->host = page; b->n = n; b->w0 = pw[off >> 2]; b->gen = c->jit_gen;
        { uint16_t *cpp = &j->cp[(size_t)(page - c->mem) >> 12]; if (!*cpp) { *cpp = 1; tlb_hw_drop(c, page); } b->cpp = cpp; b->pv = *cpp; }
        b->nx[0] = b->nx[1] = NULL; b->nl = 0; b->fpc = np; b->tp[0] = b->tp[1] = 0;
        if (n) {
            j->built++;
            const JOp *lo = &b->op[n - 1];
            if (term) {
                switch (lo->k) {
                case K_B: case K_BL: b->nl = 1; b->tp[0] = lo->imm; break;
                case K_BCOND: case K_CBZ: case K_TBZ: b->nl = 3; b->tp[0] = lo->imm; b->tp[1] = b->pc & ~0xfffull; b->tp[1] += b->po[n - 1] + 4ull; break;
                default: break;
                }
            } else { b->nl = 2; b->tp[1] = np; }
        } else j->dead++;
#ifdef JIT_NATIVE
        b->fn = NULL; b->bails = 0;
        if (n) { a64_phase = 4; jit_compile(c, j, b, jit_ranges(c, NULL, NULL, NULL)); a64_phase = 1; }
#endif
    }
    unsigned n = b->n;
    if (!n) { JR(3); return 0; }
    if (j->lb) {   /* the previous block ended at exactly this pc: remember the direct link */
        if (j->lsteps == c->steps && j->lt == pc && j->lver == *jit_vp(c, pc)) { j->lb->nx[j->ls] = b; j->lb->nv[j->ls] = *jit_vp(c, pc); }
        j->lb = NULL;
    }
    uint64_t budget = limit - c->steps;
    if (c->mode == A64_MODE_SYSTEM) {
        uint64_t now = a64_counter(c);
        if ((c->cntv_ctl & 3) == 1 && c->cntv_cval > now && c->cntv_cval - now < budget) budget = c->cntv_cval - now;
        if ((c->cntp_ctl & 3) == 1 && c->cntp_cval > now && c->cntp_cval - now < budget) budget = c->cntp_cval - now;
        if ((c->el == 0 || !(c->daif & 2)) && a64_irq_asserted(c)) { JR(4); return 0; }
        if ((c->el == 0 || !(c->daif & 1)) && fiq_asserted(c)) { JR(4); return 0; }
        if (c->irq_line && (c->el == 0 || !(c->daif & 2))) { JR(4); return 0; }
    }
    if (n > budget) { JR(5); return 0; }
#ifdef JIT_NATIVE
    const unsigned mm0 = MMU_ON(c) ? 1u : 0u; const uint64_t ws0 = jit_ranges(c, NULL, NULL, NULL);   /* constant while a chain runs: MMU / watch ranges change only through instructions that end the chain */
#endif
#ifdef JIT_NATIVE
    /* direct links are valid only for the state they were made under: any change of it ends them all (they compare the version in their prologue) */
    if (j->k_mm != mm0 || j->k_ws != ws0 || j->k_vw != (c->vw_val != 0)) { j->k_mm = mm0; j->k_ws = ws0; j->k_vw = c->vw_val != 0; c->jit_ver++; c->jit_verh++; j->vbump++; }
#endif
    for (;;) {
        int r;
#ifdef JIT_NATIVE
        if (b->cg != j->cgen && b->n) { a64_phase = 4; jit_compile(c, j, b, ws0); a64_phase = 1; }
        if (b->fn && b->mmu == mm0 && b->wsig == ws0 && !c->vw_val) {
            c->jit_g0 = c->jit_smc; c->jit_cur = b; if (b->vc) *b->vc = *jit_vp(c, b->pc);
            if (b->body && b->cg == j->cgen && !c->noic) { uint64_t *e = &c->icb[((b->pc >> 2) & 1023) * 2]; e[0] = b->pc; e[1] = (uint64_t)(uintptr_t)b->body; if (a64_ihist) a64_xt[9]++; } c->jit_lim = c->steps + budget;
            const uint64_t s0 = c->steps;
            a64_phase = 2; r = b->fn(c); a64_phase = 1;
            j->nruns += c->jit_dn; c->jit_dn = 0; j->ops += c->steps - s0;
            if (r) return r < 0 ? -1 : 1;
            b = (JBlk *)c->jit_cur;                    /* the last block of the (possibly linked) chain */
            budget = c->jit_lim - c->steps;
        } else {
            if (!b->fn) j->gf[0]++; else if (b->mmu != mm0) j->gf[1]++; else if (b->wsig != ws0) j->gf[2]++; else j->gf[3]++;
            r = jit_run(c, j, b);
            if (r) return r < 0 ? -1 : 1;
            budget -= b->n;
        }
#else
        r = jit_run(c, j, b);
        if (r) return r < 0 ? -1 : 1;
        budget -= b->n;
#endif
        uint64_t tgt = c->pc;
        int sl = ((b->nl & 1) && tgt == b->tp[0]) ? 0 : (((b->nl & 2) && tgt == b->tp[1]) ? 1 : -1);
        if (__builtin_expect(a64_ihist != NULL && b->n, 0)) { const JOp *xo = &b->op[b->n - 1]; if (sl < 0) { if (xo->k == K_BR) { a64_xt[xo->a1 > 2 ? 2 : xo->a1]++; if (c->icb[((tgt >> 2) & 1023) * 2] == tgt && c->icb[((tgt >> 2) & 1023) * 2 + 1]) a64_xt[10]++; } else a64_xt[3]++; } else { JBlk *q = b->nx[sl]; a64_xt[!q ? (a64_nn(j, tgt)) : !q->n ? 4 : b->nv[sl] != *jit_vp(c, tgt) ? 5 : (q->pc != tgt || q->gen != c->jit_gen || q->pv != *q->cpp) ? 6 : q->n > budget ? 7 : 8]++; } }
        if (sl < 0) return 1;
        JBlk *nb = b->nx[sl];
        if (nb && nb->n && b->nv[sl] == *jit_vp(c, tgt) && nb->pc == tgt && nb->gen == c->jit_gen && nb->pv == *nb->cpp && nb->n <= budget) {
#ifdef JIT_NATIVE
            if (b->lkp[sl] && b->cg == j->cgen && nb->cg == j->cgen && nb->fn && nb->mmu == mm0 && nb->wsig == ws0 && !c->vw_val && nb->body && b->lkto[sl] != nb->body && jit_link(j, b, sl, nb)) j->nlink++;
#endif
            b = nb; j->chained++; continue;
        }
        j->lb = b; j->ls = sl; j->lt = tgt; j->lsteps = c->steps; j->lver = *jit_vp(c, tgt);
        return 1;
    }
}
uint64_t a64_cur_block_pc(const A64 *c) { const JBlk *b = (const JBlk *)c->jit_cur; return b ? b->pc : 0; }   /* XN_PHASE=2: where the native time goes (sampler, signal context) */
static void wb_rebuild(A64 *c) {
    uint64_t l[] = { c->e6_pc ? 0xfffffff007ed1ca8ull : 0, c->nh_pc, c->nh_pc2, c->nh_pc3, c->cap_pc, c->hk_pc, c->wp_pc, c->wp_pc ? 0xfffffff0082e94dcull : 0, c->wp_pc ? 0xfffffff008075e48ull : 0, c->wp_pc ? 0xfffffff0082e9becull : 0,
        c->fp_pc ? 0xfffffff00814a8c0ull : 0, c->fp_pc ? 0xfffffff00814a7a0ull : 0, c->fp_pc, c->wp2_pc, c->ch_pc, c->bt_pc, c->ct_arm_pc, c->jmp_pc, c->pp2_pc, c->pp_pc, c->tr_pc, c->snap_pc, c->hist_pc, c->ctr_pc, c->hle_pc, c->sha_pc, c->ret0_pc, c->ret1_pc, c->xcat_pc, c->xsw_pc, c->wq_on ? 0xfffffff0080761f4ull : 0, c->wf_on ? 0xfffffff00814a9e4ull : 0, c->wf_on ? 0xfffffff00814a9f0ull : 0, c->nv_on ? 0xfffffff0080c8c60ull : 0, c->nv_on ? 0xfffffff0080c6170ull : 0, c->ub_on ? 0xfffffff008ea4388ull : 0, c->ub_on ? 0xfffffff008282e4cull : 0 };
    const int mw0 = c->mw_any;
    c->mw_any = (c->xp_hi && c->xp_n < 40) || (c->xv_hi && c->xv_n < 40) || (c->bh_hi && c->bh_n < 64) || (c->watch_hi && c->watch_n < 24) || (c->sw_hi && c->sw_n < 16) || (c->swb[0].hi && c->swb[0].n < 8) || (c->swb[1].hi && c->swb[1].n < 8);   /* 0.4.690: memory-watch recorders only while one can still record */
    if (mw0 != c->mw_any) { memset(c->tlb_tag, 0, sizeof c->tlb_tag); memset(c->tlb_hd, 0, sizeof c->tlb_hd); memset(c->tlb_hw, 0, sizeof c->tlb_hw); c->if_valid = false; }   /* watches switched on/off: refill the fast-path deltas */
    memset(c->wb, 0, sizeof c->wb);
    for (unsigned k = 0; k < sizeof l / sizeof l[0]; k++) if (l[k]) c->wb[(l[k] >> 2) & 4095] = 1;
    for (int k = 0; k < c->trcp_n; k++) c->wb[(c->trcp[k] >> 2) & 4095] = 1;
    for (int k = 0; k < c->er_n; k++) c->wb[(c->er_pc[k] >> 2) & 4095] = 1;   /* 0.4.764 XN_TRACEPC */
    { JitSt *j = c->jit; if (j && j->tab && memcmp(j->wbsave, c->wb, sizeof c->wb)) { memcpy(j->wbsave, c->wb, sizeof c->wb); memset(j->tab, 0, ((size_t)1 << JB_BITS) * sizeof(JBlk)); memset(c->icb, 0, sizeof c->icb); c->jit_ver++; c->jit_verh++; } }   /* hook set changed: blocks may contain a hook pc */
}

int a64_run(A64 *c, uint64_t max_steps) {
    if (c->fault) return -1;
    wb_rebuild(c);
    if (c->idle) {
        if (!a64_irq_asserted(c) && !fiq_asserted(c)) {
            c->idle_ticks = timer_wait_ticks(c);
            return A64_RUN_IDLE;
        }
        c->idle = false;
    }
    uint64_t limit = c->steps + max_steps;
    while (!c->halted && c->steps < limit) {
        a64_phase = 1; { int jr = jit_try(c, limit); if (jr < 0) { a64_phase = 0; return -1; } if (jr) continue; }
        a64_phase = 3; if (step(c)) { a64_phase = 0; return -1; }
        if (c->idle) { a64_phase = 0; return A64_RUN_IDLE; }
    }
    a64_phase = 0;
    return c->halted ? 0 : 1;
}

size_t a64_format_pc_history(const A64 *c, char *buf, size_t cap) {
    size_t n = 0; unsigned cnt = c->pc_hist_i < A64_PC_HIST ? c->pc_hist_i : A64_PC_HIST;
    if (cap) buf[0] = 0;
    for (unsigned k = 0; k < cnt && n + 28 < cap; ) {          /* runs of the same pc are printed once with a count */
        unsigned idx = (c->pc_hist_i - cnt + k) % A64_PC_HIST, run = 1;
        while (k + run < cnt && c->pc_hist[(c->pc_hist_i - cnt + k + run) % A64_PC_HIST] == c->pc_hist[idx]) run++;
        n += (size_t)snprintf(buf + n, cap - n, "%s0x%llx", k ? " " : "", (unsigned long long)c->pc_hist[idx]);
        if (run > 1) n += (size_t)snprintf(buf + n, cap - n, " x%u", run);
        k += run;
    }
    return n;
}
