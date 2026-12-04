/* Differential fuzzer of the native block backend: the same random short programs run (a) through the block cache with every block compiled at its first
 * execution and (b) through the plain interpreter (XN_NOJIT). Every register, flag, pc, step count, the RET diagnostic ring and the data memory must agree.
 * Meant for the native backend of the host (x86_64: jitx86.h, AArch64: jita64.h).
 *
 * usage: jitfuzz [cases=2000000] [seed=1] [maxfail=5]       exit code 1 on any mismatch
 * The classes include the ones where a register number has a special meaning (31 = SP or XZR depending on the field), writeback with Rt == Rn,
 * Rt == Rt2, every addressing mode, SIMD&FP loads/stores, flag producers/consumers and short forward branches. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include "arm64.h"

static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint32_t rn32(uint32_t n) { return (uint32_t)(rnd() % n); }

enum { SZ = 4 << 20 };
#define BASE 0x40000000ull
#define CODE_OFF 0x1000u
#define CODE_STRIDE 256u
#define DATA_OFF 0x200000u
#define DATA_LEN 0x4000u
#define BATCH 4096

static uint64_t rv(void) {
    switch (rnd() % 11) {
    case 0: return 0;
    case 1: return ~0ull;
    case 2: return 0x8000000000000000ull;
    case 3: return 0x7FFFFFFFFFFFFFFFull;
    case 4: return 0x80000000ull;
    case 5: return rnd() % 70;
    case 6: case 7: case 8: return BASE + DATA_OFF + 0x400 + (rnd() % (DATA_LEN - 0x800));   /* a pointer into the data area (any alignment) */
    default: return rnd();
    }
}
static uint32_t reg(void) { uint32_t r = rn32(40); return r < 32 ? r : (r < 36 ? 31u : (r < 38 ? 20u : 30u)); }   /* 31 over-represented */

/* one random instruction word of the classes the native backend implements, or close relatives */
static int g_cls; static uint64_t cls_n[40], cls_nat[40];
static uint32_t gen(unsigned k, unsigned n) {
    uint32_t sf = rnd() & 1, rd = reg(), rn = reg(), rm = reg(), i = 0;
    const uint32_t cond = rn32(16);
    g_cls = (int)rn32(34);
    switch (g_cls) {
    case 0: i = 0x11000000u | sf << 31 | (rnd() & 1) << 30 | (rnd() & 1) << 29 | (rnd() & 1) << 22 | (rnd() & 0xFFF) << 10 | rn << 5 | rd; break;           /* ADD/SUB imm */
    case 1: { uint32_t sh = rn32(3), im = rn32(sf ? 64 : 32); i = 0x0B000000u | sf << 31 | (rnd() & 1) << 30 | (rnd() & 1) << 29 | sh << 22 | rm << 16 | im << 10 | rn << 5 | rd; break; }
    case 2: i = 0x0B200000u | sf << 31 | (rnd() & 1) << 30 | (rnd() & 1) << 29 | rm << 16 | rn32(8) << 13 | rn32(5) << 10 | rn << 5 | rd; break;           /* ADD/SUB extended */
    case 3: i = 0x12000000u | sf << 31 | rn32(4) << 29 | (sf ? (rnd() & 1) : 0u) << 22 | rn32(sf ? 64 : 32) << 16 | rn32(sf ? 63 : 31) << 10 | rn << 5 | rd; break;   /* logical imm */
    case 4: { uint32_t im = rn32(sf ? 64 : 32); i = 0x0A000000u | sf << 31 | rn32(4) << 29 | rn32(4) << 22 | (rnd() & 1) << 21 | rm << 16 | im << 10 | rn << 5 | rd; break; }   /* logical reg */
    case 5: { uint32_t opc = rn32(3); opc = opc == 1 ? 3 : opc; i = 0x12800000u | sf << 31 | opc << 29 | rn32(sf ? 4 : 2) << 21 | (rnd() & 0xFFFF) << 5 | rd; break; }   /* MOVN/MOVZ/MOVK */
    case 6: i = 0x13000000u | sf << 31 | rn32(3) << 29 | sf << 22 | rn32(sf ? 64 : 32) << 16 | rn32(sf ? 64 : 32) << 10 | rn << 5 | rd; break;             /* SBFM/BFM/UBFM */
    case 7: i = 0x1A800000u | sf << 31 | (rnd() & 1) << 30 | rm << 16 | cond << 12 | rn32(2) << 10 | rn << 5 | rd; break;                                   /* CSEL/CSINC/CSINV/CSNEG */
    case 8: i = 0x1A000000u | sf << 31 | (rnd() & 1) << 30 | (rnd() & 1) << 29 | rm << 16 | rn << 5 | rd; break;                                           /* ADC/SBC(S) */
    case 9: i = 0x3A400000u | sf << 31 | (rnd() & 1) << 30 | rm << 16 | cond << 12 | (rnd() & 1) << 11 | rn << 5 | rn32(16); break;                      /* CCMP/CCMN */
    case 10: i = 0x1B000000u | sf << 31 | (rnd() & 1) << 15 | rm << 16 | reg() << 10 | rn << 5 | rd; break;                                               /* MADD/MSUB */
    case 11: i = 0x9B400000u | (rnd() & 1) << 23 | rm << 16 | 31u << 10 | rn << 5 | rd; if (rnd() & 1) i &= ~(1u << 23); break;                          /* SMULH/UMULH */
    case 12: i = 0x1AC02000u | sf << 31 | rn32(4) << 10 | rm << 16 | rn << 5 | rd; break;                                                               /* LSLV.. */
    case 13: { static const uint32_t o[6] = { 1, 2, 3, 4, 4, 5 }; i = 0x5AC00000u | sf << 31 | o[rn32(6)] << 10 | rn << 5 | rd; break; }                 /* REV/CLZ/CLS */
    case 14: i = 0xDAC10000u | rn32(18) << 10 | (rnd() & 1 ? 31u : rn) << 5 | rd; break;                                                                 /* PAC/AUT/XPAC */
    case 15: case 16: case 17: case 18: {   /* LDR/STR of every kind, integer and SIMD&FP */
        const uint32_t v = rn32(4) == 0, size = rn32(4);
        uint32_t sz = size, opc = rn32(4);
        if (v) { sz = rn32(5); if (sz == 4) { sz = 0; opc = 2 | (rnd() & 1); } else opc &= 1; }
        else { if (opc == 3 && size == 3) opc = 0; if (opc == 2 && size == 3) opc = 1; }
        const uint32_t base = v ? 0x3C000000u : 0x38000000u, form = rn32(4), b5 = rn32(3) ? 20u : rn;
        const uint32_t shift = (v && sz == 0 && (opc & 2)) ? 4u : sz;
        if (form == 0) i = base | 0x01000000u | sz << 30 | opc << 22 | rn32(0x80) << shift << 10 | b5 << 5 | rd;
        else if (form == 1) i = base | sz << 30 | opc << 22 | (rnd() & 0x1FF) << 12 | (1u + rn32(3)) << 10 | b5 << 5 | rd;
        else if (form == 2) i = base | sz << 30 | opc << 22 | (rnd() & 0x1FF) << 12 | 0u << 10 | b5 << 5 | rd;
        else { static const uint32_t opt[4] = { 2, 3, 6, 7 }; i = base | 0x00200800u | sz << 30 | opc << 22 | rm << 16 | opt[rn32(4)] << 13 | (rnd() & 1) << 12 | b5 << 5 | rd; }
        break;
    }
    case 19: case 20: case 21: {   /* LDP/STP, integer, with Rt == Rn / Rt == Rt2 coming from the random register choice */
        uint32_t opc = rn32(3), L = rnd() & 1; if (opc == 1 && !L) opc = 2;
        const uint32_t idx = 1 + rn32(3), r2 = rn32(4) == 0 ? rd : reg(), b5 = rn32(4) ? 20u : (rn32(2) ? rd : rn);
        const int sc = opc == 2 ? 3 : 2;
        i = 0x28000000u | opc << 30 | idx << 23 | L << 22 | (((uint32_t)((int)rn32(0x40) - 0x20)) & 0x7F) << 15 | r2 << 10 | b5 << 5 | rd; (void)sc; break;
    }
    case 22: i = 0x1E260000u | (rnd() & 1) << 16 | sf << 31 | sf << 22 | rn << 5 | rd; break;                                                           /* FMOV W<->S, X<->D */
    case 23: i = 0x0E201C00u | (rnd() & 1) << 30 | rn32(4) << 22 | rm << 16 | rn << 5 | rd; break;                                                      /* vector AND/BIC/ORR/ORN/EOR */
    case 24: i = 0xF8200400u | (rnd() & 1) << 22 | (rnd() & 0x1FF) << 12 | (rnd() & 1) << 11 | 20u << 5 | rd; break;                                    /* LDRAA/LDRAB */
    case 25: { uint32_t d = 1 + rn32(n > k + 1 ? n - k : 1); i = 0x54000000u | d << 5 | cond; break; }                                                    /* B.cond forward */
    case 26: { uint32_t d = 1 + rn32(n > k + 1 ? n - k : 1); i = 0x34000000u | sf << 31 | (rnd() & 1) << 24 | d << 5 | rd; break; }                     /* CBZ/CBNZ */
    case 27: { uint32_t d = 1 + rn32(n > k + 1 ? n - k : 1), b = rn32(64); i = 0x36000000u | (b >> 5) << 31 | (rnd() & 1) << 24 | (b & 31) << 19 | d << 5 | rd; break; }   /* TBZ/TBNZ */
    case 28: switch (rn32(11)) { case 8: i = 0xD5300000u | (rn32(1u << 15) << 5) | rd; break; case 9: i = 0xD50340DFu | rn32(16) << 8; break; case 10: i = 0xD53B4220u | rd; break; case 0: i = 0xD503309Fu | rn32(16) << 8; break; case 1: i = 0xD50330BFu | rn32(16) << 8; break; case 2: i = 0xD50330DFu | rn32(16) << 8; break; case 3: i = 0xD503305Fu | rn32(16) << 8; break; case 4: i = 0xD53BD040u | rd; break; case 5: i = 0xD538D080u | rd; break; case 6: i = 0xD53BD060u | rd; break; default: i = 0xD503201Fu; } break;                                                                                                                      /* NOP */
    case 29: i = 0x10000000u | (rnd() & 1) << 31 | (rnd() & 0x7FFFF) << 5 | rd; break;                                                                    /* ADR/ADRP */
    case 30: i = 0xD63F0000u | rn << 5; if (rnd() & 1) i = 0xD65F0000u | rn << 5; if (rnd() & 4) i = 0xD61F0000u | rn << 5; break;                       /* BLR/RET/BR */
    case 33: { static const uint32_t ba[8] = { 0xD61F0800u, 0xD63F0800u, 0xD71F0800u, 0xD73F0800u, 0xD61F0C00u, 0xD63F0C00u, 0xD71F0C00u, 0xD73F0C00u }; i = ba[rn32(8)] | rn << 5 | (rn32(2) ? 31u : rn32(32)); break; }   /* BRAA/BLRAA/BRAB/BLRAB (+Z forms): target is Xn, no signature check */
    case 31: i = 0x94000000u | rn32(6); break;                                                                                                            /* BL */
    default: i = 0x91000000u | sf << 31 | (rnd() & 0xFFF) << 10 | 31u << 5 | rd; break;                                                                  /* ADD rd, sp, #imm */
    }
    if (rn32(6) == 0) i ^= 1u << rn32(32);   /* a valid word with one bit flipped: finds decoder masks that are looser than the architecture (the host would fault on them) */
    return i;
}

typedef struct { A64 *c; uint8_t *mem; } Eng;
static volatile long g_case; static uint32_t g_w[16]; static unsigned g_n, g_reps; static Eng *g_e; static uint64_t g_seed;
static void on_segv(int sig, siginfo_t *si, void *uc) {   /* a crash inside generated code: say which program did it */
    char b[600]; uint64_t pc = 0, addr = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__aarch64__)
    pc = ((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
    pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    int n = snprintf(b, sizeof b, "CRASH signal %d at host pc %llx, address %llx; case %ld (seed %llu), reps %u, words:", sig, (unsigned long long)pc, (unsigned long long)addr, g_case, (unsigned long long)g_seed, g_reps);
    for (unsigned k = 0; k <= g_n && n < 540; k++) n += snprintf(b + n, sizeof b - (size_t)n, " %08x", g_w[k]);
    n += snprintf(b + n, sizeof b - (size_t)n, "\n"); if (write(2, b, (size_t)n) < 0) { }
    if (g_e) a64_jit_crashinfo(g_e[0].c, pc, addr);
    _exit(139);
}

#define TBL_OFF 0x300000u
/* 0.4.760: every other pair of batches runs with the MMU on (16K granule, 39-bit VA, identity map of the RAM in 16 KiB pages, some of them read-only):
 * the native soft-TLB fast path (tag compare + delta) is only reachable with translation enabled */
static void build_tables(uint8_t *mem) {
    uint64_t *l1 = (uint64_t *)(mem + TBL_OFF), *l2 = (uint64_t *)(mem + TBL_OFF + 0x4000), *l3 = (uint64_t *)(mem + TBL_OFF + 0x8000);
    memset(mem + TBL_OFF, 0, 0xC000);
    l1[0] = (BASE + TBL_OFF + 0x4000) | 3; l2[(BASE >> 25) & 0x7ff] = (BASE + TBL_OFF + 0x8000) | 3;
    for (unsigned i = 0; i < SZ / 0x4000; i++) l3[i] = (BASE + (uint64_t)i * 0x4000) | 3 | (1u << 10) | (3u << 8) | ((i > 128 && i % 7 == 5) ? (1u << 7) : 0);
}
static void reset(A64 *c, uint64_t seed, int cap, int mm) {
    memset(c->tlb_tag, 0, sizeof c->tlb_tag); memset(c->tlb_hd, 0, sizeof c->tlb_hd); memset(c->tlb_hw, 0, sizeof c->tlb_hw); c->if_valid = false;
    if (mm) { c->mode = A64_MODE_SYSTEM; c->el = 1; c->daif = 0xf; c->sctlr_el1 |= 1; c->tcr_el1 = 25 | (2ull << 14) | (1ull << 23); c->ttbr0_el1 = BASE + TBL_OFF; } else { c->mode = A64_MODE_USER; c->sctlr_el1 &= ~1ull; }
    rs = seed ? seed : 1; for (int k = 0; k < 4; k++) rnd();
    c->fault = 0; c->halted = 0; c->idle = 0; c->err[0] = 0; c->steps = 0; c->excl_valid = 0;
    for (int r = 0; r < 31; r++) c->x[r] = rv();
    for (int r = 0; r < 32; r++) { c->vr[r][0] = rv(); c->vr[r][1] = rv(); }
    c->sp = (BASE + DATA_OFF + 0x400 + (rnd() % (DATA_LEN - 0x800))) & ~15ull;
    c->n = rnd() & 1; c->z = rnd() & 1; c->c = rnd() & 1; c->v = rnd() & 1;
    c->cap_pc = cap ? 0x1234 : 0;   /* constant for a whole batch: a change flushes the whole block table */
    c->x[20] = BASE + DATA_OFF + 0x400 + (rnd() % (DATA_LEN - 0x800));
    c->ret_i = 0; memset(c->ret_pc, 0, 8 * sizeof c->ret_pc[0]); memset(c->ret_x0, 0, 8 * sizeof c->ret_x0[0]);
}

static void dump(const char *tag, const A64 *c, int ret) {
    fprintf(stderr, "  %-6s ret=%d pc=%llx steps=%llu sp=%llx nzcv=%d%d%d%d fault=%d err='%.60s'\n   x:", tag, ret, (unsigned long long)c->pc, (unsigned long long)c->steps, (unsigned long long)c->sp, c->n, c->z, c->c, c->v, c->fault, c->err);
    for (int r = 0; r < 31; r++) fprintf(stderr, " %llx", (unsigned long long)c->x[r]);
    fprintf(stderr, "\n");
}

int main(int argc, char **argv) {
    const long ncases = argc > 1 ? atol(argv[1]) : 2000000; const uint64_t seed0 = argc > 2 ? (uint64_t)atoll(argv[2]) : 1; const int maxfail = argc > 3 ? atoi(argv[3]) : 5;
    setenv("XN_JIT_THR", "1", 1); setenv("XN_JIT_CAPK", "8192", 1);
    Eng e[2];   /* [0] native block cache, [1] interpreter */
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO; sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0); g_seed = seed0; g_e = e; }
    for (int k = 0; k < 2; k++) { e[k].mem = calloc(1, SZ); e[k].c = calloc(1, sizeof(A64)); a64_init(e[k].c, e[k].mem, BASE, SZ); }
    for (int k = 0; k < 2; k++) build_tables(e[k].mem);
    { uint64_t r = 88172645463325252ull; rs = r; uint8_t *p0 = e[0].mem + DATA_OFF; for (unsigned t = 0; t < DATA_LEN; t++) p0[t] = (uint8_t)rnd(); memcpy(e[1].mem + DATA_OFF, p0, DATA_LEN); }
    int first = 1, fails = 0; uint64_t insns = 0;
    for (long t = 0; t < ncases; t++) {
        if (t % BATCH == 0 && t) { a64_jit_free(e[0].c); memset(e[0].mem + CODE_OFF, 0, BATCH * CODE_STRIDE); memset(e[1].mem + CODE_OFF, 0, BATCH * CODE_STRIDE); void *none = 0; (void)none; }
        const uint32_t slot = (uint32_t)(t % BATCH), off = CODE_OFF + slot * CODE_STRIDE;
        rs = seed0 * 0x9E3779B97F4A7C15ull + (uint64_t)t * 0xD1B54A32D192ED03ull + 7; for (int k = 0; k < 4; k++) rnd();
        const uint64_t cseed = rnd();
        const unsigned n = 1 + rn32(7);
        uint32_t w[16];
        for (unsigned k = 0; k < n; k++) w[k] = gen(k, n);
        const int cl = g_cls; uint64_t r0, b0, c0, f0; a64_jit_nstats(e[0].c, &r0, &b0, &c0, &f0);
        const unsigned reps = 1 + rn32(3);   /* the program is a loop that runs `reps` times: second and later rounds go through direct block links */
        w[n] = reps > 1 ? (0x14000000u | ((uint32_t)(-(int)n) & 0x3FFFFFFu)) : (0x14000000u | 1u);   /* B start / B .+4 */
        g_case = t; g_n = n; g_reps = reps; memcpy(g_w, w, (n + 1) * 4);
        const uint64_t pcs = BASE + off;
        for (int k = 0; k < 2; k++) {
            memcpy(e[k].mem + off, w, (n + 1) * 4);
            A64 *c = e[k].c; reset(c, cseed, (int)((t / BATCH) & 1), (int)(((t / BATCH) >> 1) & 1));
            /* registers that hold code addresses, for BR/BLR/RET */
            c->x[30] = pcs + 4 * (1 + rn32(n + 1)); if (rn32(3) == 0) c->x[rn32(30)] = pcs + 4 * rn32(n + 1);
            c->pc = pcs;
        }
        /* identical state (reset() draws from the same stream, and the two post-reset draws above are the same too, because rs was re-seeded) */
        int ret[2];
        for (int k = 1; k >= 0; k--) {
            if (first && k == 1) setenv("XN_NOJIT", "1", 1);
            ret[k] = a64_run(e[k].c, (n + 1) * reps);
            if (first && k == 1) { unsetenv("XN_NOJIT"); first = 0; }
        }
        insns += e[1].c->steps;
        { uint64_t r1, b1, c1, f1; a64_jit_nstats(e[0].c, &r1, &b1, &c1, &f1); if (n == 1) { cls_n[cl]++; if (r1 > r0) cls_nat[cl]++; } }
        int bad = ret[0] != ret[1];
        const A64 *a = e[0].c, *b = e[1].c;
        if (!bad) bad = memcmp(a->x, b->x, sizeof a->x) || a->sp != b->sp || a->pc != b->pc || a->steps != b->steps || a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v
                        || memcmp(a->vr, b->vr, sizeof a->vr) || a->fault != b->fault || strncmp(a->err, b->err, 200) != 0
                        || memcmp(e[0].mem + DATA_OFF, e[1].mem + DATA_OFF, DATA_LEN) || a->ret_i != b->ret_i || memcmp(a->ret_pc, b->ret_pc, 8 * sizeof a->ret_pc[0]) || memcmp(a->ret_x0, b->ret_x0, 8 * sizeof a->ret_x0[0]);
        if (bad) {
            fprintf(stderr, "MISMATCH case %ld (seed %llu): words", t, (unsigned long long)seed0);
            for (unsigned k = 0; k <= n; k++) fprintf(stderr, " %08x", w[k]);
            fprintf(stderr, "\n"); dump("native", a, ret[0]); dump("interp", b, ret[1]);
            if (memcmp(a->vr, b->vr, sizeof a->vr)) fprintf(stderr, "  (SIMD registers differ)\n");
            if (memcmp(e[0].mem + DATA_OFF, e[1].mem + DATA_OFF, DATA_LEN)) fprintf(stderr, "  (data memory differs)\n");
            if (++fails >= maxfail) break;
            memcpy(e[0].mem + DATA_OFF, e[1].mem + DATA_OFF, DATA_LEN);   /* resynchronise and go on */
        }
    }
    uint64_t runs, bails, comp, failc; a64_jit_nstats(e[0].c, &runs, &bails, &comp, &failc);
    printf("jitfuzz: %ld cases (seed %llu), %llu interpreted instructions, native block runs %llu (last batch), direct links %llu, blocks compiled %llu, compile failures %llu, mismatches %d\n",
           ncases, (unsigned long long)seed0, (unsigned long long)insns, (unsigned long long)runs, (unsigned long long)bails, (unsigned long long)comp, (unsigned long long)failc, fails);
    if (getenv("FZ_STAT")) for (int k = 0; k < 34; k++) fprintf(stderr, "class %2d: %llu one-instruction cases, native in %llu\n", k, (unsigned long long)cls_n[k], (unsigned long long)cls_nat[k]);
    return fails ? 1 : 0;
}
