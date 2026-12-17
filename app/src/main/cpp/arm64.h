/*
 * XNUron - ARM64 (AArch64) interpreter core.  Written from scratch.
 *
 * Two operating modes:
 *   A64_MODE_USER   (default)  EL0 user-mode emulation with high-level-emulated
 *                              system calls (Linux: x8 + "svc #0", XNU/BSD:
 *                              x16 + "svc #0x80").  Any guest error is a fatal
 *                              emulator fault (a64_run returns -1).
 *   A64_MODE_SYSTEM            EL0/EL1 system emulation: exception vectors,
 *                              ESR/ELR/SPSR/VBAR, ERET, banked SP, DAIF,
 *                              IRQ delivery, generic virtual timer, system
 *                              registers, MMIO devices.  Guest errors become
 *                              architectural exceptions, like on real hardware.
 *
 * NOT implemented (explicit limits, see docs/FEASIBILITY.md):
 *   MMU / address translation (the guest sees physical addresses; enabling
 *   SCTLR_EL1.M is reported as an emulator fault instead of being ignored),
 *   EL2/EL3, AArch32, FP/SIMD (undefined instruction), LSE atomics, pointer
 *   authentication (PAC instructions behave as unsigned identity), caches/TLB
 *   (maintenance ops are NOPs), multiple cores, Apple-specific system
 *   registers (SPRR/GXF/APRR), and everything an Apple SoC provides.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
extern volatile int a64_phase;
#endif

typedef void (*A64Out)(void *ud, const char *buf, size_t len);
typedef uint64_t (*A64MmioRead)(void *ud, uint64_t off, unsigned size);
typedef void (*A64MmioWrite)(void *ud, uint64_t off, unsigned size, uint64_t val);
/* Called when user-mode HLE meets a syscall it does not implement. */
typedef void (*A64UnimplSvc)(void *ud, bool bsd, uint64_t num);

typedef struct {
    uint64_t base, size;
    A64MmioRead read;
    A64MmioWrite write;
    void *ud;
    const char *name;
} A64Dev;

enum { A64_MODE_USER = 0, A64_MODE_SYSTEM = 1 };
enum { A64_RUN_HALTED = 0, A64_RUN_LIMIT = 1, A64_RUN_IDLE = 2, A64_RUN_FAULT = -1 };

#define A64_MAX_DEVS 400   /* 0.4.58: was 16 (8 before); every /arm-io node of the DeviceTree can become an unknown block */
#define A64_PC_HIST 4096
#define A64_TIMER_HZ 24000000ull   /* CNTFRQ_EL0; 1 executed instruction == 1 tick */

typedef struct {
    uint64_t x[31];          /* X0..X30 */
    uint64_t sp, pc;         /* sp = currently selected stack pointer */
    bool n, z, c, v;         /* NZCV flags */
    uint8_t *mem;            /* flat guest RAM */
    uint64_t base, size;     /* guest address of mem[0], and its length */
    bool halted;
    int exit_code;
    int fault;               /* 0 = none; non-zero = fatal emulator fault */
    uint64_t steps;          /* instructions executed (also the time base) */
    A64Out out;              /* write(1/2, ...) goes here (user mode HLE) */
    void *ud;
    char err[360];

    /* ---- system mode state ---- */
    int mode;                /* A64_MODE_* */
    int el;                  /* current exception level, 0 or 1 */
    int spsel;               /* PSTATE.SP: 1 = use SP_EL1 at EL1 */
    unsigned daif;           /* D=8 A=4 I=2 F=1 (1 = masked) */
    uint64_t sp_bank[2];     /* SP_EL0, SP_EL1 (the active one lives in sp) */
    uint64_t elr_el1, spsr_el1, esr_el1, far_el1, vbar_el1;
    uint64_t sctlr_el1, tcr_el1, ttbr0_el1, ttbr1_el1, mair_el1, cpacr_el1;
    uint64_t tpidr_el0, tpidr_el1, tpidrro_el0, contextidr_el1;
    uint64_t fpcr, fpsr;
    uint64_t vr[32][2];      /* SIMD&FP registers V0..V31 (little-endian 128 bit) */
    /* MMU (stage 1, EL1&0): software TLB at 4 KiB granularity, keyed by virtual page (bit 63 = valid) */
    uint64_t tlb_tag[256], tlb_pa[256], tlb_hd[256], tlb_hw[256]; /* 0.4.760 fast-path deltas for native code: host address = va + tlb_hd (loads) / tlb_hw (stores); 0 = take the slow path. Filled by xlate for plain RAM pages without watches (stores: also no compiled code, not read-only) */ uint8_t tlb_ro[256], last_ro; uint64_t ro_faults;
    uint64_t pf_hit, pf_miss, pf_flush, pf_ifhit;   /* 0.4.687 profile counters: TLB hits / misses (= page-table walks) / flushes / fetches served by the last-page cache */
    bool if_valid; uint64_t if_pg, if_pa; uint8_t *if_host; uint8_t wb[4096]; bool mw_any;   /* hook-pc bloom */   /* 0.4.688: host pointer of the last fetched 4K page (cleared by tlb_flush) */        /* last instruction-fetch page */
    uint64_t pac_key[10];    /* PAC key registers (stored, but signatures are not computed: see exec) */
    uint64_t actlr_el1, amair_el1, par_el1, cntkctl_el1, csselr_el1;
    uint64_t cntv_ctl, cntv_cval;
    uint64_t cntp_ctl, cntp_cval;   /* EL1 physical timer (CNTP_*_EL0): registers + ISTATUS only; its interrupt is NOT delivered (Apple routes it as FIQ, not modelled) */
    uint64_t cnt_skip;       /* virtual time added by idle fast-forward */
    bool irq_line;           /* level of the external IRQ input */
    bool idle;               /* executed WFI with nothing to wake it */
    uint64_t idle_ticks;     /* ticks until the timer fires (0 = never) */
    bool pan;                                  /* PSTATE.PAN: tracked and saved/restored, NOT enforced (no permission checks) */
    bool excl_valid; uint64_t excl_addr;
    A64Dev devs[A64_MAX_DEVS]; int ndev;
    /* Apple implementation-defined registers (op0=3, CRn=15): when enabled they read as zero and ignore
     * writes (NOT their real behaviour); each access is reported through on_impl_reg. */
    bool stub_impl_regs; uint64_t (*on_impl_reg)(void *ud, unsigned key, bool write, uint64_t val); void *impl_ud;
    char trap_note[120];     /* last decoded cause of a trapped system-register access */
    uint64_t exc0_q[8][16]; uint8_t exc0_qok[8];   /* 64 bytes behind x0..x7 at the first exception (kernel pointers only) */
    uint64_t pp_pc, pp_val, pp_x[31], pp_sp; unsigned pp_reg; int pp_hit;
    uint64_t pp2_pc, pp2_val, pp2_x[31], pp2_sp; unsigned pp2_reg; int pp2_hit;   /* second pc probe */   /* pc probe: registers captured the first time pc == pp_pc and x[pp_reg] == pp_val */
    uint64_t fiq_count;      /* CNTP FIQs delivered (MODELLED, diagnostics) */
    uint64_t exc_count;      /* exceptions taken (diagnostics) */
    struct { uint32_t esr; int kind; uint64_t elr, far, steps; } exc_first[8];   /* the first exceptions taken (diagnostics) */
    uint64_t exc0_x[31], exc0_sp; bool exc0_valid; uint64_t exc0_pc[A64_PC_HIST]; unsigned exc0_pcn;       /* registers at the very first exception */
    struct { uint32_t esr; uint64_t elr, far, steps, x0, x1, sp0; } exc_el0[12]; unsigned exc_el0_n, svc_n; uint64_t svl_ttbr[4096], el0_last_ttbr; uint64_t svl_str[4096][12]; uint64_t svl_aux[4096], svl_x1[4096], svl_x2[4096], svl_x3[4096], svl_ret[4096]; unsigned svc_pend; uint64_t fsck_ttbr; uint32_t svl_nr[4096]; uint64_t svl_pc[4096], svl_x0[4096]; struct { uint32_t esr; uint64_t elr, far, steps, x0, x1, sp0, ttbr; } el0l[8]; unsigned el0l_n; struct { uint64_t x[31]; uint64_t code[8]; uint64_t codeva; int ok; uint64_t fr[12][2]; unsigned frn; uint64_t tp0, tp1, tpro, sp, elr, spsr; uint64_t stk[24]; } el0r;   /* full register file and code of the LAST EL0 abort */   /* last 64 SVCs, last 8 EL0 aborts */ uint32_t svc_nr[96]; uint64_t svc_pc[96];   /* 0.4.381: EL0 aborts and the first syscalls of the user process */
    int exc0_k; int exc_first_n; uint64_t exc_last_step; unsigned exc_burst;
    uint64_t pc_hist[A64_PC_HIST]; unsigned pc_hist_i;
    #define A64_ACC_HIST 40
    struct A64Acc { uint64_t pc, va, val; uint8_t wr, sz; } acc[A64_ACC_HIST], exc0_acc[A64_ACC_HIST]; unsigned acc_i, exc0_acc_n;   /* ring of the latest data accesses (diagnostic) */
    uint64_t at_n, at_va, at_par;   /* AT instructions executed: count and the last (va, PAR_EL1) */
    uint64_t mpidr; uint64_t exc0_chain[8][2]; unsigned exc0_chain_n; uint64_t tp_log[6][2]; unsigned tp_n;   /* frame chain at first exception; first TPIDR_EL1 writes (pc,value) */
    struct { uint64_t lo, hi; unsigned n; struct { uint64_t pc, addr, val; uint8_t sz; } e[8]; } swb[2];   /* diagnostic: first stores to two more kernel globals */
    uint64_t xab_pa; unsigned xab_n; int xab_w;   /* diagnostic: first access that hit no RAM and no device (physical address) */
    uint64_t cap_pc, cap_x[4], cap_hist[A64_PC_HIST]; unsigned cap_n;
    uint64_t ret_pc[512], ret_x0[512], ret_snap_pc[512], ret_snap_x0[512]; unsigned ret_i;   /* 0.4.360 diagnostic: ring of (pc of RET, x0); snapshot at cap_pc */   /* 0.4.357 diagnostic: x0..x3 at the first execution of pc==cap_pc */
    uint64_t e6_pc, e6_lr, e6_x0, e6_hist[64], e6_reg[31]; unsigned e6_n, e6_arm;   /* 0.4.369: first execution of pc==e6_pc with x1==6 */
    char wp_snap[6000]; unsigned wp_snap_n; int wp_snap_done; char wp_snap2[6000]; unsigned wp_snap2_n; int wp_snap2_done; char wp_sn[24][420]; unsigned wp_sn_n; uint64_t wp_sn_lr2[24];   /* 0.4.444: string tree of x0 at the moment of the PMGR call */
    uint64_t wp_pm_x0;   /* 0.4.463: x0 of the first wait call from the PMGR client (lr 0x814a9f0) */
    uint64_t wp2_pc; unsigned wp2_n; uint64_t wp2_x0[8], wp2_x19[8], wp2_x22[8];   /* 0.4.460 */
    uint64_t fp_pc; unsigned fp_n; uint64_t fp_x0[6], fp_x1[6], fp_lr[6]; char fp_s[6][48];
    unsigned fq_n; uint64_t fq_x0[16], fq_x1[16], fq_x2[16], fq_lr[16]; char fq_s[16][120];
    unsigned fn_n; char fn_s[200][40];   /* 0.4.512 diagnostic: names built by 0x814a870 */   /* 0.4.507 diagnostic: calls of 0x814a7a0 (function-property setter) */   /* 0.4.467 diagnostic: calls of waitForFunctionParent 0x814a8f0 */
    uint64_t wp_pc; unsigned wp_n; uint64_t wp_x0[16], wp_x1[16], wp_lr[16];   /* 0.4.429 watch: first 16 entries at wp_pc */
    uint64_t ch_pc, ch_target, ch_x1, ch_x2; unsigned ch_n;
    uint64_t nh_obj, nh_obj2, nh_mrets[12]; int nh_media, nh_patched, nh_pfail; uint64_t nh_pc, nh_key, nh_val, nh_save[31], nh_sp, nh_fn, nh_ret, nh_prov; unsigned nh_n; int nh_vt_ok; uint64_t nh_key2, nh_pc3, nh_pc2, nh_mdevadd, nh_devfs, nh_disk_pa, nh_disk_pages, nh_csp, nh_rets[4]; uint32_t nh_dev, nh_cdev; unsigned dk_n; uint64_t dk_last_ret, dk_first_step, dk_last_step; uint32_t dk_last_nr; unsigned dk_hist[8]; unsigned nh_step; int nh_infl, nh_disk, nh_mdready;   /* 0.4.700 disk chain */   /* 0.4.694 MODELLED one-shot call setProperty(provider, key, value) at nh_pc (see arm64.c) */
    uint64_t bt_pc, bt_target, bt_save[19], bt_sp; unsigned bt_n; uint64_t bt_obj;   /* 0.4.675 MODELLED one-shot call 'boot request' with register save/restore (see arm64.c) */   /* 0.4.414 MODELLED one-shot call */
    /* 0.4.645 diagnostic (changes nothing): control-flow trace of ONE call. Armed when pc==ct_arm_pc and the qword at [x0+ct_off] has low 24 bits ct_val; then records the start of every straight-line run on the same 16 KB stack (the calling thread only) up to ct_cap entries / ct_max instructions */
    uint64_t ct_arm_pc, ct_off, ct_val, ct_last, ct_sp_page, ct_cnt, ct_max; unsigned ct_on, ct_done, ct_n, ct_cap; uint64_t ct_buf[4096];
    unsigned gw_n; struct { uint32_t esr; uint64_t elr, far, steps, lr, bt[6]; } exc_ring[8]; unsigned exc_ring_n; uint64_t ub_r[20]; uint64_t xsw_min, xtp_f, xtp_d, xcat_pc, xcat_svc, xcat_n, xsw_pc, xsw_lo, xsw_hi, xsw_n, ret1_pc, ret1_hits, ap_media, ap_obj, ap_sp, ap_csp, ap_save[31], ap_r[6]; unsigned ap_step, ap_cnt; int ap_infl, ap_done, ap_on;   /* 0.4.777 XN_APSCHEME experiment */ void *dsk; int (*dsk_read)(void *, uint64_t, void *, size_t); uint64_t dsk_bytes, dsk_poff, dsk_plen; int ub_on, ub_matched; uint64_t ub_setp; uint64_t nv_sync; int nv_on, nv_st; uint64_t nv_sv[6], nv_n; void *ds_tab; uint64_t ds_n, io_calls, io_fail, io_rd, io_wr; uint64_t io_sp[8], io_lr[8]; int io_n, io_on; uint64_t er_pc[8], er_hits; int er_n; int wq_on; uint64_t wq_hits; int wf_on; uint64_t wf_polls, wf_fake; uint64_t ret0_pc, ret0_hits; uint64_t trcp[32]; int trcp_n, trcp_hit[32];   /* 0.4.764 XN_TRACEPC diagnostic */
    uint64_t sha_pc, sha_calls, sha_decl, sha_saved; int sha_st;   /* 0.4.761 HLE of the kernel SHA-256 block function */
    uint64_t hle_pc; int hle_st; uint64_t hle_k[8]; uint64_t hle_calls, hle_decl, hle_saved;   /* 0.4.752 HLE: native replacement of the kernel's video-console glyph painter (entry pc = hle_pc); hle_st 0 unchecked / 1 verified / 2 refused */
    uint64_t jmp_pc, jmp_to; unsigned jmp_n;   /* 0.4.378 MODELLED redirect: when pc==jmp_pc the instruction is NOT executed and execution continues at jmp_to */
    uint64_t hk_pc; unsigned hk_n;   /* 0.4.354 MODELLED hook: when pc==hk_pc, store byte [x19+0x10b]=1 and [x19+0x10c]=0 (see attempt.c; used for the missing SEP key store answer) */
    uint64_t wpc[4], wtg[4], wx0[4], wx1[4]; unsigned wn[4];   /* 0.4.306 diagnostic: for an indirect call at pc==wpc[i] remember the last target (low 36 bits) and the number of executions */
    uint8_t *cov, *callseen, *ex_seen; char wr_txt[512][136]; uint64_t wr_ttbr[512]; unsigned wr_fd[512], wr_n; uint64_t ex_list[1500], ex_far, ex_thr, ex_rs[256], ex_rt[256], ex_sr[256], ex_sret, ex_sx0, ex_sn; unsigned ex_sri; unsigned ex_n, ex_ri; uint64_t cov_base, cov_len; uint64_t callring[160]; unsigned call_total;   /* diagnostic: 1 bit per executed instruction word in [cov_base, cov_base+cov_len) */
    uint64_t tr_pc; unsigned tr_n; int tr_on; uint64_t tr_pcs[400];   /* diagnostic: the 400 pcs executed from the first execution of tr_pc on */
    uint64_t ctr_pc; int ctr_mode; unsigned ctr_total; unsigned ctr_n; uint64_t ctr[40][8];
    uint64_t nw_pc[96]; unsigned nw_n; uint64_t nw_step[96], nw_x0[96], nw_x1[96], nw_lr[96];   /* 0.4.171 diagnostic: ring of the most recently FIRST-executed instructions (the frontier of new code) */
    uint64_t cr_pc[64], cr_tg[64]; unsigned cr_n; int cr_on;   /* 0.4.157 diagnostic: ring of the last bl call sites executed with interrupts unmasked (daif==0) = what the last non-interrupt kernel thread called */
    uint64_t snap_pc, snap_fp, snap_lr, snap_sp, snap_x0, snap_step; unsigned snap_n;   /* diagnostic 0.4.212: snapshot at first entry of snap_pc */
    uint64_t wfi_n, wfi_slept; uint64_t hist_pc; unsigned hist_n; uint64_t hist_lr[24], hist_x1[24], hist_cnt[24], hist_other;   /* diagnostic 0.4.138: histogram of (lr, x1) at every entry of one pc */
       /* diagnostic: x0..x6 and lr at each entry of one function */
    uint64_t vw_val; unsigned vw_n; struct { uint64_t pc, va, pa, lr, x[4]; uint8_t sz; } vw[8];   /* diagnostic: stores of a given value */
    uint64_t xv_lo, xv_hi; unsigned xv_n; uint64_t xp_lo, xp_hi; unsigned xp_n; uint64_t sw_lo, sw_hi; unsigned sw_n; struct { uint64_t pc, addr, val; uint8_t sz; } sw[16]; uint64_t sw_x[4][31];   /* diagnostic: first stores to a physical range (kernel global) */
    uint64_t aw_val; unsigned aw_n; struct { uint64_t steps, pc, tgt, x1, x2; char kind; } aw[48];   /* diagnostic: calls with x0/x1 == value, returns with x0 == value */
    uint64_t bh_lo, bh_hi; unsigned bh_n; struct { uint64_t steps, pc, lr, lr2, off, val; uint8_t sz, wr; } bh[64];   /* diagnostic: history of accesses to a physical block */
    uint64_t watch_lo, watch_hi; unsigned watch_n; struct { uint64_t pc, addr, val; uint8_t wr, sz; } watch[24];   /* diagnostic: accesses to a physical range (boot_args) */
    /* 0.4.79 diagnostic: strings passed (x1/x2) to calls that look like DeviceTree property names but are not in the DeviceTree */
    int nolit;     /* 0.4.762: default 1: host pointers in native blocks use mov/movk; XN_LIT=1 loads them from a literal pool (measured 6% slower) */
    int nohist;    /* 0.4.762: default 1: native blocks do not count entries nor record their pc in pc_hist; XN_PCHIST=1 sets 0 (debugging) */
    int nofast;    /* 0.4.760: XN_NOFASTTLB=1 keeps the old (long) native soft-TLB sequence (A/B) */
    int jitfast;   /* 0.4.759: a block whose page generation/write counter is unchanged is not re-compared word by word (set by the machine; the fuzzers write guest memory behind the cache's back and keep the full scan) */
    int nosplit;   /* 0.4.759: XN_NOSPLIT=1: every TLB flush bumps both link versions (A/B) */
    int noic;      /* 0.4.759: XN_NOIC=1 leaves the inline cache empty (A/B) */
    int callnat;   /* 0.4.758: calls (BL/BLR/BLRAA) may be compiled although the call diagnostics (DT-name probe, first-call list, exception ring) are on: those then see only interpreted calls */
    int nm_on; uint32_t nm_dth[16384]; uint32_t nm_evh[8192]; uint64_t nm_seenp[4096]; unsigned nm_n, nm_calls; char nm[256][40]; uint64_t nm_pc[256];
    A64UnimplSvc on_unimpl_svc;
    uint32_t jit_smc;        /* 0.4.720 number of guest stores that hit a page holding compiled blocks */
    uint32_t jit_gen;        /* 0.4.719 code generation: bumped by IC (all blocks dropped); a store into a code page only bumps that page's version in jit_cp */
    uint64_t jit_lim, jit_dn; void *jit_cur;   /* 0.4.746 direct block links: absolute step limit of the running chain, blocks entered, the last block entered */
    uint64_t icb[2048];      /* 0.4.759 inline cache for indirect branches/returns: 1024 entries {guest pc, native body}, direct-mapped by (pc>>2)&1023; filled by the block dispatcher, emptied when the code buffer wraps */
    uint64_t jit_verh;       /* 0.4.759: like jit_ver but for blocks in the kernel half (pc bit 63 set): a write to TTBR0 / a user-space TLBI bumps only jit_ver */
    uint64_t jit_ver;        /* bumped by every TLB flush (translation may have changed) and every IC: chain links carry it */
    uint32_t jit_g0;         /* jit_smc at the start of the running native block */
    uint16_t *jit_cp;        /* per 4 KiB RAM page: 0 = no compiled block, otherwise the page version (bumped by a guest store into it) */
    void *jit;               /* 0.4.712 block cache (arm64.c, lazily allocated, freed by a64_jit_free) */
} A64;

void a64_nm_add_dt_name(A64 *c, const char *name);   /* 0.4.79: register a DeviceTree property name (hash set) and switch the probe on */
void a64_init(A64 *c, uint8_t *mem, uint64_t base, uint64_t size);
/* Switch to system mode: EL1h, all DAIF masked, MMU off (reset-like state). */
void a64_system_init(A64 *c);
int  a64_add_device(A64 *c, const A64Dev *d);   /* 0 ok, -1 table full/overlap */

/* returns A64_RUN_HALTED, _LIMIT (step limit hit), _IDLE (WFI, nothing can
 * wake the core until a device raises IRQ or time advances), _FAULT (c->err). */
int a64_run(A64 *c, uint64_t max_steps);
void a64_jit_free(A64 *c);
void a64_jit_crashinfo(const A64 *c, uint64_t rip, uint64_t addr);
void a64_jit_nstats(const A64 *c, uint64_t *runs, uint64_t *bails, uint64_t *comp, uint64_t *fail);
/* 0.4.712 block-cache statistics: blocks executed, instructions executed through blocks, blocks built, 'dead' entries (first instruction not eligible) */
const char *a64_jit_probe_report(void);
void a64_jit_stats(const A64 *c, uint64_t *runs, uint64_t *ops, uint64_t *built, uint64_t *dead);
/* Add virtual time (used by hosts that sleep while the guest idles). */
void a64_advance_time(A64 *c, uint64_t ticks);
uint64_t a64_counter(const A64 *c);
/* True when an interrupt is currently asserted towards the core. */
bool a64_irq_asserted(const A64 *c);
/* Debug helper: translates va through the guest page tables exactly like a load would (no side effects).
 * With the MMU off, pa = va. Returns 0 on success, -1 if the address is not mapped. */
int a64_virt_to_phys(A64 *c, uint64_t va, uint64_t *pa);
void a64_walk_trace(A64 *c, uint64_t va, char *out, size_t cap);   /* debug text for panic reports */
/* Formats the last executed PCs (oldest first) for fault diagnostics. */
size_t a64_format_pc_history(const A64 *c, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
