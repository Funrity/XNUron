/* Headless runner: the same C sources as the APK, no phone needed.  Usage: boot_cli <ipsw.zip> [max_million_steps]
 * Runs the experimental boot attempt exactly like the app does (a64_attempt_ipsw + a64m_run) and prints the whole log
 * (boot log, kernel output, stop report) to stdout.  Nothing is faked: same stop reasons as on the phone. */
#define _GNU_SOURCE
#include <stdio.h>
#include "dmg.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "attempt.h"
#include "machine.h"
#include "arm64.h"
#include <signal.h>
#include <dlfcn.h>
#include <ucontext.h>
#include <signal.h>
#include <sys/time.h>
extern volatile int a64_phase;
static volatile unsigned long phase_n[6];
extern unsigned a64_jit_wraps;
extern uint32_t *a64_ihist, a64_iw[4096], a64_iwex[4096]; extern uint32_t a64_iw0[4096], a64_iw0ex[4096]; extern uint64_t a64_xt[16], a64_iel[2], a64_jr[2][12], a64_e0pg[4096][2];
extern uint64_t a64_cur_block_pc(const A64 *c);
static A64 *g_cpu_ph; static struct { uint64_t key; unsigned long n; } ph_nat[8192];
static void phase_tick(int sg) { (void)sg; int p = a64_phase; if (p < 0 || p > 5) p = 0; phase_n[p]++;
    if (p == 2 && g_cpu_ph) { uint64_t k = a64_cur_block_pc(g_cpu_ph) >> 8, h = (k * 0x9E3779B97F4A7C15ull) >> 51; for (int i = 0; i < 8; i++) { unsigned s = (unsigned)((h + (unsigned)i) & 8191); if (ph_nat[s].key == k + 1 || !ph_nat[s].key) { ph_nat[s].key = k + 1; ph_nat[s].n++; break; } } } }
static void phase_native_report(void) { unsigned long tot = 0; for (int i = 0; i < 8192; i++) tot += ph_nat[i].n; if (!tot) return;
    for (int r = 0; r < 30; r++) { int bi = 0; for (int i = 1; i < 8192; i++) if (ph_nat[i].n > ph_nat[bi].n) bi = i; if (!ph_nat[bi].n) break;
        fprintf(stderr, "[phase-native] %5.2f%% of native time: kernel block page %llx (256 B)\n", 100.0 * (double)ph_nat[bi].n / (double)tot, (unsigned long long)((ph_nat[bi].key - 1) << 8)); ph_nat[bi].n = 0; } }
static void phase_report(void) { static const char *nm[6] = { "outside-run", "dispatch", "native", "interp", "compile", "hle" }; unsigned long t = 0; for (int k = 0; k < 6; k++) t += phase_n[k]; if (!t) return;
    fprintf(stderr, "[phase] ms=%lu", t); for (int k = 0; k < 6; k++) fprintf(stderr, " %s=%.1f%%", nm[k], 100.0 * (double)phase_n[k] / (double)t); fprintf(stderr, "\n"); }
int main(int, char **);
static A64 *g_cpu;
static void on_segv(int sig, siginfo_t *si, void *uc) {
    (void)sig; uint64_t rip = 0;
#if defined(__x86_64__)
    rip = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#else
    (void)uc;
#endif
    { Dl_info di; if (dladdr((void *)main, &di) && di.dli_fbase) fprintf(stderr, "[crash] binary-offset=0x%llx\n", (unsigned long long)(rip - (uint64_t)(uintptr_t)di.dli_fbase)); }
    if (g_cpu) a64_jit_crashinfo(g_cpu, rip, (uint64_t)(uintptr_t)si->si_addr);
    fflush(stderr); _exit(139);
}
static int file_read(void *ud, uint64_t off, void *buf, size_t len) {
    FILE *f = ud; if (fseeko(f, (off_t)off, SEEK_SET)) return -1; return fread(buf, 1, len, f) == len ? 0 : -1;
}
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s ipsw.zip [max_million_steps]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb"); if (!f) { perror("open"); return 2; }
    fseeko(f, 0, SEEK_END); uint64_t sz = (uint64_t)ftello(f);
    uint64_t maxm = argc > 2 ? strtoull(argv[2], 0, 10) : 4000;
    A64Machine *m = a64_attempt_ipsw(file_read, f, sz); if (!m) { fprintf(stderr, "out of memory\n"); return 2; }
    uint64_t steps = 0; A64MState st; clock_t t0 = clock(), tp = t0; uint64_t ph = 0, pm = 0;
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO; sigaction(SIGSEGV, &sa, NULL); g_cpu = g_cpu_ph = a64m_cpu(m); }
    { /* XN_DUMPFN="7b85600+800,8d24680+1800" prints the kernel-image words at 0xfffffff0<hex>.. as "[fnw] <va>: <words>" (kernel text is static, so a run of 1 M steps is enough); disassemble offline with llvm-objdump */
      const char *df = getenv("XN_DUMPFN"); const uint64_t KB = 0x801004000ull, KV = 0xfffffff007004000ull;
      while (df && *df) { char *e; uint64_t va = 0xfffffff000000000ull | strtoull(df, &e, 16); if (*e != '+') break; uint64_t len = strtoull(e + 1, &e, 16);
        fprintf(stderr, "[fnw] %llx:", (unsigned long long)(va & 0xfffffffffull));
        for (uint64_t z = 0; z < len; z += 4) { uint32_t w = 0; uint8_t *q = a64m_ram_at(m, va + z - KV + KB, 4); if (q) memcpy(&w, q, 4); fprintf(stderr, " %08x", w); }
        fprintf(stderr, "\n"); df = *e == ',' ? e + 1 : e; } }
    { /* XN_FINDSTR="IOMedia,BSD Name" lists every exact NUL-delimited occurrence of each string in the kernel image ("[fstr] <string> @ <va>") and every adrp+add pair (add within 6 instructions, same register) that builds that address ("[fxref] <string> <va of the add>") */
      const char *fs = getenv("XN_FINDSTR"); const uint64_t KB = 0x801004000ull, KV = 0xfffffff007004000ull, LEN = 0x3000000ull;
      const uint8_t *img = fs ? a64m_ram_at(m, KB, LEN) : NULL;
      while (img && fs && *fs) { char str[96]; size_t n = 0; while (*fs && *fs != ',' && n < 95) str[n++] = *fs++; str[n] = 0; if (*fs == ',') fs++; if (!n) continue;
        for (uint64_t o = 1; o + n + 1 < LEN; o++) { if (img[o - 1] != 0 || memcmp(img + o, str, n) || img[o + n] != 0) continue; uint64_t sva = KV + o; fprintf(stderr, "[fstr] %s @ %llx\n", str, (unsigned long long)(sva & 0xfffffffffull));
          for (uint64_t c = 0; c + 4 <= LEN; c += 4) { uint32_t w; memcpy(&w, img + c, 4); if ((w & 0x9f000000u) != 0x90000000u) continue; int rd = w & 31; int64_t im = (((int64_t)((w >> 5) & 0x7ffff) << 2) | ((w >> 29) & 3)); if (im & 0x100000) im -= 0x200000; uint64_t pg = ((KV + c) & ~0xfffull) + ((uint64_t)im << 12); if (pg != (sva & ~0xfffull)) continue;
            for (int q = 1; q <= 6 && c + 4 * (uint64_t)(q + 1) <= LEN; q++) { uint32_t x; memcpy(&x, img + c + 4 * q, 4); if ((x & 0xffc003e0u) == (0x91000000u | ((uint32_t)rd << 5)) && ((x >> 10) & 0xfff) == (sva & 0xfff)) { fprintf(stderr, "[fxref] %s %llx\n", str, (unsigned long long)((KV + c + 4 * q) & 0xfffffffffull)); break; } } } } } }
    { /* XN_FINDBL="813f8c0,..." lists every bl/b instruction in the kernel image that targets 0xfffffff0<hex> ("[fbl] <target> <va of the caller instruction> bl|b") */
      const char *fb = getenv("XN_FINDBL"); const uint64_t KB = 0x801004000ull, KV = 0xfffffff007004000ull, LEN = 0x3000000ull;
      const uint8_t *img = fb ? a64m_ram_at(m, KB, LEN) : NULL;
      while (img && fb && *fb) { char *e; uint64_t t = 0xfffffff000000000ull | strtoull(fb, &e, 16); fb = *e == ',' ? e + 1 : e;
        for (uint64_t c = 0; c + 4 <= LEN; c += 4) { uint32_t w; memcpy(&w, img + c, 4); if ((w & 0x7c000000u) != 0x14000000u) continue; int64_t im = w & 0x3ffffff; if (im & 0x2000000) im -= 0x4000000; if (KV + c + (uint64_t)(im * 4) == t) fprintf(stderr, "[fbl] %llx %llx %s\n", (unsigned long long)(t & 0xfffffffffull), (unsigned long long)((KV + c) & 0xfffffffffull), (w >> 31) ? "bl" : "b"); } } }
    { /* XN_FINDCTOR="9146e10,..." lists code where "adrp x0/add x0" forms 0xfffffff00<hex> and a bl to the OSMetaClass ctor (0x8009f14) follows within 8 instructions ("[fctor] <target> <va of the adrp> <entry guess>") */
      const char *fc = getenv("XN_FINDCTOR"); const uint64_t KB = 0x801004000ull, KV = 0xfffffff007004000ull, LEN = 0x3000000ull;
      const uint8_t *img = fc ? a64m_ram_at(m, KB, LEN) : NULL;
      while (img && fc && *fc) { char *e; uint64_t t = 0xfffffff000000000ull | strtoull(fc, &e, 16); fc = *e == ',' ? e + 1 : e;
        for (uint64_t c = 0; c + 200 <= LEN; c += 4) { uint32_t w, w2; memcpy(&w, img + c, 4); memcpy(&w2, img + c + 4, 4); if ((w & 0x9f000000u) != 0x90000000u || (w2 & 0xffc00000u) != 0x91000000u || (w & 31u) != ((w2 >> 5) & 31u)) continue;
          int64_t im = (int64_t)(((w >> 29) & 3) | (((w >> 5) & 0x7ffff) << 2)); if (im & 0x100000) im -= 0x200000; uint64_t T = ((KV + c) & ~0xfffull) + (uint64_t)(im << 12) + ((w2 >> 10) & 0xfff);
          if (T != t) continue;
          int hit = 0; for (int k2 = 2; k2 < 40; k2++) { uint32_t b; memcpy(&b, img + c + 4 * k2, 4); if ((b & 0xfc000000u) == 0x94000000u) { int64_t bi = b & 0x3ffffff; if (bi & 0x2000000) bi -= 0x4000000; if (KV + c + 4 * k2 + (uint64_t)(bi * 4) == 0xfffffff008009f14ull) hit = 1; } }
          uint64_t g = c; for (int k2 = 0; k2 < 16 && g >= 4; k2++, g -= 4) { uint32_t b; memcpy(&b, img + g, 4); if (b == 0xd503237fu) break; }
          fprintf(stderr, "[fctor]%s %llx %llx %llx\n", hit ? "" : "?", (unsigned long long)(t & 0xfffffffffull), (unsigned long long)((KV + c) & 0xfffffffffull), (unsigned long long)((KV + g) & 0xfffffffffull)); } } }
    { /* XN_FINDMIG=2800 lists 8-aligned qwords of the kernel image whose low half is the given MIG subsystem start id and whose high half (end id) is within +400 ("[fmig] <va> end=<n>"); the routine table follows at +24 */
      const char *fm = getenv("XN_FINDMIG"); const uint64_t KB = 0x801004000ull, KV = 0xfffffff007004000ull, LEN = 0x3000000ull;
      const uint8_t *img = fm ? a64m_ram_at(m, KB, LEN) : NULL;
      if (img) { uint32_t st0 = (uint32_t)strtoul(fm, 0, 10); for (uint64_t o = 0; o + 8 <= LEN; o += 8) { uint64_t w; memcpy(&w, img + o, 8); if ((uint32_t)w == st0 && (w >> 32) > st0 && (w >> 32) < st0 + 400) fprintf(stderr, "[fmig] %llx end=%u\n", (unsigned long long)(KV + o), (unsigned)(w >> 32)); } } }
    if (getenv("XN_ISAMPLE")) a64_ihist = calloc(1u << 20, sizeof(uint32_t));
    if (getenv("XN_PHASE")) {   /* where the wall time goes: SIGPROF every ms, counted by the phase the run loop was in */
        static const char *nm[6] = { "outside-run", "dispatch", "native", "interp", "compile", "hle" };
        (void)nm; struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = phase_tick; sigaction(SIGPROF, &sa, NULL);
        struct itimerval it = { { 0, 1000 }, { 0, 1000 } }; setitimer(ITIMER_PROF, &it, NULL); }
    { const char *hp = getenv("XN_HIST_PC"); if (hp) a64m_cpu(m)->hist_pc = strtoull(hp, 0, 16); } a64m_cpu(m)->cr_on = 1; a64m_cpu(m)->snap_pc = 0xfffffff007a44164ull;   /* ; snapshot at the first entry of panic() */
    /*  sampling profiler (XN_SAMPLE=1): runs in odd slices of 1009 steps and records the PC; aggregated per kernel function entry (nearest preceding PACIBSP) or per 256-byte EL0 block */
    struct { uint64_t key; uint64_t n; int el; } *sp = NULL; const unsigned SPN = 1u << 18; uint64_t nsamp = 0, el0s = 0, idles = 0; unsigned slice = 200000;
    if (getenv("XN_SAMPLE")) { sp = calloc(SPN, sizeof *sp); slice = 100003; }
    while ((st = a64m_run(m, slice, false)) == A64M_RUNNING) {
        if (sp) { A64 *cs = a64m_cpu(m); uint64_t pcv = cs->pc, key; int el = cs->el; nsamp++; if (el == 0) el0s++; if (cs->idle) idles++;
            if (el == 1 && getenv("XN_SAMPLE")[0] == '2') key = (pcv & ~0x3full) | 1;   /* XN_SAMPLE=2 buckets kernel PCs by 64 bytes (where inside a hot function the steps go) */
            else if (el == 1 && pcv >= 0xfffffff007004000ull && pcv < 0xfffffff007004000ull + 0x2400000ull) { uint64_t fv = pcv & ~3ull; key = 0; for (int back = 0; back < 2048; back++, fv -= 4) { uint8_t *f8 = a64m_ram_at(m, fv - 0xfffffff007004000ull + 0x801004000ull, 4); if (!f8) break; uint32_t w; memcpy(&w, f8, 4); if (w == 0xd503237fu) { key = fv; break; } } if (!key) key = (pcv & ~0xffull) | 1; }
            else key = (pcv & ~0xffull) | 2;
            unsigned h = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 46) & (SPN - 1); while (sp[h].n && sp[h].key != key) h = (h + 1) & (SPN - 1); sp[h].key = key; sp[h].n++; sp[h].el = el; steps += slice; if (steps >= maxm * 1000000ull) break; continue; }
         steps += 200000; if (steps % 500000000ull == 0) { A64 *c0 = a64m_cpu(m); { clock_t tn = clock(); fprintf(stderr, "[prof-int] up to %llu M: %.1f s for this 500M interval (%.1f M steps/s), tlb hit +%llu miss +%llu\n", (unsigned long long)(steps / 1000000ull), (double)(tn - tp) / CLOCKS_PER_SEC, 500.0 / ((double)(tn - tp) / CLOCKS_PER_SEC + 1e-9), (unsigned long long)(c0->pf_hit - ph), (unsigned long long)(c0->pf_miss - pm)); tp = tn; ph = c0->pf_hit; pm = c0->pf_miss; } fprintf(stderr, "[progress] %llu M steps: EL%d pc=0x%llx daif=0x%x exceptions=%llu x0=%llx lr=%llx\n", (unsigned long long)(steps / 1000000ull), c0->el, (unsigned long long)c0->pc, c0->daif, (unsigned long long)c0->exc_count, (unsigned long long)c0->x[0], (unsigned long long)c0->x[30]); } if (steps > maxm * 1000000ull) { fprintf(stderr, "step limit reached\n"); break; } }
    if (sp) { fprintf(stderr, "[sample] %llu samples (1 per 100003 steps), EL0 %.1f%%, idle(WFI) %.1f%%\n", (unsigned long long)nsamp, 100.0 * el0s / (nsamp + 1), 100.0 * idles / (nsamp + 1));
        for (int rank = 0; rank < 45; rank++) { unsigned bi = SPN; uint64_t bn = 0; for (unsigned q = 0; q < SPN; q++) if (sp[q].n > bn) { bn = sp[q].n; bi = q; } if (bi == SPN) break;
            fprintf(stderr, "[sample] %5.2f%%  EL%d %s %llx\n", 100.0 * bn / (nsamp + 1), sp[bi].el, (sp[bi].key & 3) == 0 ? "fn@" : (sp[bi].key & 3) == 1 ? "kernel-block" : "block", (unsigned long long)(sp[bi].key & 0xfffffffffull)); sp[bi].n = 0; } }
    a64m_log_flush(m);
    { const A64 *hc = a64m_cpu(m); fprintf(stderr, "[jit-wraps] code-buffer/version-pool wraps (each recompiles every live block): %u\n", a64_jit_wraps); fprintf(stderr, "[hle] paint32 st=%d replaced=%llu declined=%llu steps-saved=%llu\n", hc->hle_st, (unsigned long long)hc->hle_calls, (unsigned long long)hc->hle_decl, (unsigned long long)hc->hle_saved); fprintf(stderr, "[hle] sha256 st=%d replaced=%llu declined=%llu steps-saved=%llu\n", hc->sha_st, (unsigned long long)hc->sha_calls, (unsigned long long)hc->sha_decl, (unsigned long long)hc->sha_saved); }
    { uint64_t nr, nb, nc, nf; a64_jit_nstats(a64m_cpu(m), &nr, &nb, &nc, &nf); fprintf(stderr, "[jit-native] compiled=%llu failed=%llu native runs=%llu direct-links=%llu\n", (unsigned long long)nc, (unsigned long long)nf, (unsigned long long)nr, (unsigned long long)nb); }
    { uint64_t jr, jo, jb, jd; a64_jit_stats(a64m_cpu(m), &jr, &jo, &jb, &jd); fprintf(stderr, "[jit] blocks run=%llu, instructions through blocks=%llu (%.1f%% of steps, %.1f per block), blocks built=%llu, dead entries=%llu, gen=%u ver=%llu smc=%u\n", (unsigned long long)jr, (unsigned long long)jo, 100.0 * jo / (a64m_cpu(m)->steps + 1), jr ? (double)jo / jr : 0.0, (unsigned long long)jb, (unsigned long long)jd, a64m_cpu(m)->jit_gen, (unsigned long long)a64m_cpu(m)->jit_ver, a64m_cpu(m)->jit_smc); }
    if (a64_ihist) fprintf(stderr, "[isample-exits] to C dispatcher: br=%llu blr=%llu ret=%llu other-nolink=%llu | linked-candidate: no-next(present-unlinked)=%llu ver-changed=%llu stale=%llu budget=%llu ok=%llu | ic fills=%llu would-hit=%llu | no-next evicted=%llu never-built=%llu\n", (unsigned long long)a64_xt[0], (unsigned long long)a64_xt[1], (unsigned long long)a64_xt[2], (unsigned long long)a64_xt[3], (unsigned long long)a64_xt[4], (unsigned long long)a64_xt[5], (unsigned long long)a64_xt[6], (unsigned long long)a64_xt[7], (unsigned long long)a64_xt[8], (unsigned long long)a64_xt[9], (unsigned long long)a64_xt[10], (unsigned long long)a64_xt[11], (unsigned long long)a64_xt[12]);
    if (a64_ihist) { fprintf(stderr, "[isample-el] EL0=%llu EL1+=%llu steps interpreted\n", (unsigned long long)a64_iel[0], (unsigned long long)a64_iel[1]);
        for (int e = 0; e < 2; e++) fprintf(stderr, "[isample-why] el%d decline: off/trace=%llu no-ifetch=%llu cold(thr)=%llu empty-block=%llu irq=%llu budget=%llu\n", e, (unsigned long long)a64_jr[e][0], (unsigned long long)a64_jr[e][1], (unsigned long long)a64_jr[e][2], (unsigned long long)a64_jr[e][3], (unsigned long long)a64_jr[e][4], (unsigned long long)a64_jr[e][5]);
        for (int r = 0; r < 12; r++) { unsigned bi = 0; for (unsigned k = 1; k < 4096; k++) if (a64_e0pg[k][1] > a64_e0pg[bi][1]) bi = k; if (!a64_e0pg[bi][1]) break; fprintf(stderr, "[isample-el0pg] %llu steps page %llx000\n", (unsigned long long)a64_e0pg[bi][1], (unsigned long long)a64_e0pg[bi][0]); a64_e0pg[bi][1] = 0; } }
    if (a64_ihist) { for (int r = 0; r < 16; r++) { unsigned bi = 0; for (unsigned k = 1; k < 4096; k++) if (a64_iw0[k] > a64_iw0[bi]) bi = k; if (!a64_iw0[bi]) break; fprintf(stderr, "[isample-el0op] %llu steps word>>20=%03x e.g. %08x\n", (unsigned long long)a64_iw0[bi], bi, a64_iw0ex[bi]); a64_iw0[bi] = 0; } }
    if (a64_ihist) { uint64_t tot = 0; for (unsigned k = 0; k < (1u << 20); k++) tot += a64_ihist[k]; fprintf(stderr, "[isample] %llu interpreted steps; top 64-byte kernel buckets:\n", (unsigned long long)tot);
        for (int r = 0; r < 30; r++) { unsigned bi = 0; for (unsigned k = 1; k < (1u << 20); k++) if (a64_ihist[k] > a64_ihist[bi]) bi = k; if (!a64_ihist[bi]) break;
            fprintf(stderr, "[isample] %5.2f%% %llx\n", 100.0 * a64_ihist[bi] / (double)tot, (unsigned long long)(0xfffffff007004000ull + ((uint64_t)bi << 6)) & 0xfffffffffull); a64_ihist[bi] = 0; }
        for (int r = 0; r < 25; r++) { unsigned bi = 0; for (unsigned k = 1; k < 4096; k++) if (a64_iw[k] > a64_iw[bi]) bi = k; if (!a64_iw[bi]) break;
            fprintf(stderr, "[isample-op] %5.2f%% word>>20=%03x e.g. %08x\n", 100.0 * a64_iw[bi] / (double)tot, bi, a64_iwex[bi]); a64_iw[bi] = 0; } }
    if (getenv("XN_PHASE")) { struct itimerval z; memset(&z, 0, sizeof z); setitimer(ITIMER_PROF, &z, NULL); phase_report(); phase_native_report(); }   /* stop the sampler before the end-of-run diagnostics */
    { A64 *c = a64m_cpu(m); double w = (double)(clock() - t0) / CLOCKS_PER_SEC; fprintf(stderr, "[prof] total %llu steps in %.1f s cpu = %.2f M steps/s; tlb hit=%llu miss(walk)=%llu flush=%llu (miss %.3f%% of translations, %.1f steps per flush); wfi slept=%llu cnt_skip=%llu ifetch-page-cache hits=%llu\n", (unsigned long long)c->steps, w, c->steps / w / 1e6, (unsigned long long)c->pf_hit, (unsigned long long)c->pf_miss, (unsigned long long)c->pf_flush, 100.0 * c->pf_miss / (double)(c->pf_hit + c->pf_miss + 1), c->pf_flush ? (double)c->steps / c->pf_flush : 0.0, (unsigned long long)c->wfi_slept, (unsigned long long)c->cnt_skip, (unsigned long long)c->pf_ifhit); }
    size_t off = 0, n; char *b = malloc(65536);
    while ((n = a64m_log_read(m, off, b, 65536)) > 0) { fwrite(b, 1, n, stdout); off += n; }
    fprintf(stderr, "final state %d, log %zu bytes\n", (int)st, off);
    { A64 *c = a64m_cpu(m);   /* where is the CPU when the run ends? */
      fprintf(stderr, "[timers] counter=%llu CNTP ctl=%llx cval=%llu | CNTV ctl=%llx cval=%llu\n", (unsigned long long)a64_counter(c), (unsigned long long)c->cntp_ctl, (unsigned long long)c->cntp_cval, (unsigned long long)c->cntv_ctl, (unsigned long long)c->cntv_cval);
      fprintf(stderr, "[cpu] EL%d pc=0x%llx sp=0x%llx daif=0x%x idle=%d steps=%llu cnt_skip=%llu exceptions=%llu fiq=%llu irq_line=%d esr=0x%llx elr=0x%llx far=0x%llx\n", c->el, (unsigned long long)c->pc, (unsigned long long)c->sp, c->daif, (int)c->idle,
              (unsigned long long)c->steps, (unsigned long long)c->cnt_skip, (unsigned long long)c->exc_count, (unsigned long long)c->fiq_count, (int)c->irq_line, (unsigned long long)c->esr_el1, (unsigned long long)c->elr_el1, (unsigned long long)c->far_el1);
      if (c->hist_pc) { fprintf(stderr, "[hist] entries of pc 0x%llx by (lr, x1): other=%llu\n", (unsigned long long)c->hist_pc, (unsigned long long)c->hist_other); for (unsigned k = 0; k < c->hist_n; k++) fprintf(stderr, "[hist]  lr=%llx x1=%llx n=%llu\n", (unsigned long long)c->hist_lr[k], (unsigned long long)c->hist_x1[k], (unsigned long long)c->hist_cnt[k]); }
      fprintf(stderr, "[cpu] wfi/wfe executed=%llu, of which put the cpu to sleep=%llu\n", (unsigned long long)c->wfi_n, (unsigned long long)c->wfi_slept);
      fprintf(stderr, "[tempsensor] LAST 60 accesses (r/w +offset from the pmgr block start = value):%s\n", a64m_tempsensor_trace());
      { unsigned tot = c->call_total, n = tot < 60 ? tot : 60; fprintf(stderr, "[calls] %u distinct bl targets seen; the %u most recently FIRST-called (newest last):", tot, n); for (unsigned k = tot - n; k < tot; k++) fprintf(stderr, " %llx", (unsigned long long)c->callring[k % 160]); fprintf(stderr, "\n"); }
      for (int k = 0; k < c->exc_first_n; k++) fprintf(stderr, "[exc] sync exception #%d at step %llu: esr=0x%x elr=0x%llx far=0x%llx\n", k, (unsigned long long)c->exc_first[k].steps, c->exc_first[k].esr, (unsigned long long)c->exc_first[k].elr, (unsigned long long)c->exc_first[k].far);
      for (unsigned q = c->exc_ring_n > 8 ? c->exc_ring_n - 8 : 0; q < c->exc_ring_n; q++) { fprintf(stderr, "[exc-last] #%u step %llu esr=0x%x elr=0x%llx far=0x%llx\n", q, (unsigned long long)c->exc_ring[q & 7].steps, c->exc_ring[q & 7].esr, (unsigned long long)c->exc_ring[q & 7].elr, (unsigned long long)c->exc_ring[q & 7].far); fprintf(stderr, "[exc-bt] #%u lr=%llx bt=%llx %llx %llx %llx %llx %llx\n", q, (unsigned long long)c->exc_ring[q & 7].lr, (unsigned long long)c->exc_ring[q & 7].bt[0], (unsigned long long)c->exc_ring[q & 7].bt[1], (unsigned long long)c->exc_ring[q & 7].bt[2], (unsigned long long)c->exc_ring[q & 7].bt[3], (unsigned long long)c->exc_ring[q & 7].bt[4], (unsigned long long)c->exc_ring[q & 7].bt[5]); }
      if (c->exc0_valid) { fprintf(stderr, "[exc] regs at the first sync exception: sp=%llx", (unsigned long long)c->exc0_sp); for (int r = 0; r < 31; r++) fprintf(stderr, " x%d=%llx", r, (unsigned long long)c->exc0_x[r]); fprintf(stderr, "\n"); }
      if (c->trap_note[0]) fprintf(stderr, "[exc] trap note: %s\n", c->trap_note);
      { unsigned n = c->cr_n < 64 ? c->cr_n : 64, st = c->cr_n < 64 ? 0 : c->cr_n % 64; fprintf(stderr, "[bl] last %u bl call sites executed with interrupts unmasked (site->target, newest last):", n); for (unsigned k = 0; k < n; k++) { unsigned qq = (st + k) % 64; fprintf(stderr, " %llx>%llx", (unsigned long long)c->cr_pc[qq], (unsigned long long)c->cr_tg[qq]); } fprintf(stderr, "\n"); }
        { /* XN_PEEK="**9188628:140,77ff500:20,Vffffffe000ee7390:6" prints 64-bit words at kernel VA 0xfffffff0<hex> after the run; each leading '*' dereferences the value once first ("[peek] <spec> @<va>: <idx>=<word>..."); entries of runtime vtables are plain function pointers */
          A64 *c7 = c; const char *pk = getenv("XN_PEEK");
          while (pk && *pk) { char sp[64]; size_t n = 0; while (*pk && *pk != ',' && n < 63) sp[n++] = *pk++; sp[n] = 0; if (*pk == ',') pk++;
            const char *q = sp; int der = 0; while (*q == '*') { der++; q++; } int full = *q == 'V', tb = *q == 'T'; if (full || tb) q++; char *e; uint64_t va = strtoull(q, &e, 16); if (tb) va += c7->tpidr_el1; else if (!full) va |= 0xfffffff000000000ull;   /* "T<hex>" = TPIDR_EL1 (current thread) + offset */   /* "V<hex>" = full virtual address */ unsigned cnt = *e == ':' ? (unsigned)strtoul(e + 1, NULL, 0) : 8; int ok = 1;
            for (int d = 0; d < der && ok; d++) { uint64_t pa8; uint8_t *q8; uint64_t v = 0; if (a64_virt_to_phys(c7, va, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) { ok = 0; break; } memcpy(&v, q8, 8); va = v; }
            { uint64_t pp = 0; int pr = a64_virt_to_phys(c7, va, &pp); fprintf(stderr, "[peek] %s @%llx (pa %llx%s):", sp, (unsigned long long)va, (unsigned long long)pp, pr ? " unmapped" : ""); } if (!ok) { fprintf(stderr, " unreadable\n"); continue; }
            for (unsigned z = 0; z < cnt; z++) { uint64_t pa8; uint8_t *q8; uint64_t v = 0; if (a64_virt_to_phys(c7, va + 8ull * z, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) { fprintf(stderr, " %u=?", z); continue; } memcpy(&v, q8, 8); fprintf(stderr, " %u=%llx", z, (unsigned long long)v); }
            fprintf(stderr, "\n"); } }
      if (getenv("XN_THREADS")) {   /* kernel thread census: thread structs found by w[33]==w[80]==own address in the kernel heap; prints wait event/queue words and the lowest frame-pointer-chain return addresses of the kernel stack ("[thr] <va> w0 w1 w4 stack: lr lr ...") */
        unsigned nt = 0;
        for (uint64_t va = 0xffffffe000800000ull; va < 0xffffffe001400000ull && nt < 200; va += 16) { uint64_t pa8, w33 = 0, w80 = 0; uint8_t *q8;
          if (a64_virt_to_phys(c, va + 264, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) continue; memcpy(&w33, q8, 8); if (w33 != va) continue;
          if (a64_virt_to_phys(c, va + 640, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) continue; memcpy(&w80, q8, 8); if (w80 != va) continue;
          uint64_t w[20] = {0}; for (int z = 0; z < 20; z++) { if (!a64_virt_to_phys(c, va + 8 * z, &pa8) && (q8 = a64m_ram_at(m, pa8, 8))) memcpy(&w[z], q8, 8); }
          fprintf(stderr, "[thr] %llx w0=%llx w1=%llx w4=%llx stack=%llx:", (unsigned long long)va, (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[4], (unsigned long long)w[18]); nt++;
          uint64_t sb = w[18]; int shown = 0;
          if (sb >> 36 == 0xffffffeull) for (uint64_t a = sb; a < sb + 0x4000 && shown < 14; a += 8) { uint64_t v = 0, nx = 0; if (a64_virt_to_phys(c, a, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) continue; memcpy(&v, q8, 8); if (a64_virt_to_phys(c, a + 8, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) continue; memcpy(&nx, q8, 8);
            if (v > a && v < sb + 0x4000 && nx >= 0xfffffff007004000ull && nx < 0xfffffff00a000000ull && (nx & 3) == 0) { fprintf(stderr, " %llx", (unsigned long long)(nx & 0xfffffffffull)); shown++; } }
          fprintf(stderr, "\n"); } }
      if (getenv("XN_SCAN64")) { uint64_t want = strtoull(getenv("XN_SCAN64"), NULL, 16); unsigned hits = 0;   /* kernel image 64-bit word scan (stride 8): "[scan64] <va> w-3..w0 (the 3 words before, then the match)" */
        for (uint64_t va = 0xfffffff007004000ull; va < 0xfffffff00a400000ull && hits < 60; va += 8) { uint64_t pa8, w = 0; uint8_t *q8; if (a64_virt_to_phys(c, va, &pa8) || !(q8 = a64m_ram_at(m, pa8, 8))) continue; memcpy(&w, q8, 8); if (w == want) { fprintf(stderr, "[scan64] %llx:", (unsigned long long)va); for (int z = -3; z <= 0; z++) { uint64_t x = 0; if (!a64_virt_to_phys(c, va + 8 * z, &pa8) && (q8 = a64m_ram_at(m, pa8, 8))) memcpy(&x, q8, 8); fprintf(stderr, " %llx", (unsigned long long)x); } fprintf(stderr, "\n"); hits++; } } }
      if (getenv("XN_SCANW")) { uint32_t want = (uint32_t)strtoul(getenv("XN_SCANW"), NULL, 16), mask = getenv("XN_SCANM") ? (uint32_t)strtoul(getenv("XN_SCANM"), NULL, 16) : 0xffffffe0u; unsigned hits = 0;   /* kernel text scan: word & mask == want (default: mov wN,#400 = 52803200) */
        for (uint64_t va = 0xfffffff007004000ull; va < 0xfffffff008f00000ull && hits < 80; va += 4) { uint64_t pa8; uint8_t *q8; uint32_t w; if (a64_virt_to_phys(c, va, &pa8) || !(q8 = a64m_ram_at(m, pa8, 4))) continue; memcpy(&w, q8, 4); if ((w & mask) == want) { fprintf(stderr, "[scanw] %llx %08x\n", (unsigned long long)(va & 0xfffffffffull), w); hits++; } } }
      if (getenv("XN_PEEK")) fprintf(stderr, "[peek] tpidr_el1=%llx\n", (unsigned long long)c->tpidr_el1);
      if (getenv("XN_WATCHPA")) for (unsigned k = 0; k < c->watch_n; k++) fprintf(stderr, "[watchpa] #%u +%llx sz%u %s val=%llx pc=%llx x20=%llx x8=%llx lr=%llx x19=%llx x22=%llx x24=%llx x25=%llx x26=%llx\n", k, (unsigned long long)(c->watch[k].addr - c->watch_lo), c->watch[k].sz, c->watch[k].wr ? "W" : "R", (unsigned long long)c->watch[k].val, (unsigned long long)(c->watch[k].pc & 0xfffffffffull), (unsigned long long)c->watch_x[k][0], (unsigned long long)c->watch_x[k][1], (unsigned long long)c->watch_x[k][2], (unsigned long long)c->watch_x[k][3], (unsigned long long)c->watch_x[k][4], (unsigned long long)c->watch_x[k][5], (unsigned long long)c->watch_x[k][6], (unsigned long long)c->watch_x[k][7]);
      { /* which unknown SoC blocks the kernel touched (name reads/writes), to see whether the SEP mailbox block 'sep' (0x242400000) was ever accessed */
        static char us[6000]; int un = a64m_unknown_summary(m, us, sizeof us); fprintf(stderr, "[unk] %d touched blocks:%s\n", un, us);
      }
      { /* syscalls (SVC) and aborts from user mode (EL0) */
        fprintf(stderr, "[el0] SVC count %u; first syscall numbers (x16@pc):", c->svc_n); for (unsigned q = 0; q < c->svc_n && q < 96; q++) fprintf(stderr, " %d@%llx", (int)c->svc_nr[q], (unsigned long long)(c->svc_pc[q] & 0xfffffffffull)); fprintf(stderr, "\n");
        if (c->el0r.ok || c->el0l_n) { fprintf(stderr, "[el0r] regs at the last EL0 abort:"); for (int q = 0; q < 31; q++) fprintf(stderr, " x%d=%llx", q, (unsigned long long)c->el0r.x[q]); fprintf(stderr, "\n[el0r] code at %llx (%s):", (unsigned long long)c->el0r.codeva, c->el0r.ok ? "readable" : "NOT readable"); for (int q = 0; q < 8; q++) fprintf(stderr, " %016llx", (unsigned long long)c->el0r.code[q]); fprintf(stderr, "\n"); }
        if (c->el0r.ok) fprintf(stderr, "[el0r] at the last abort: tpidr_el0=%llx tpidrro_el0=%llx tpidr_el1(thread)=%llx sp=%llx\n", (unsigned long long)c->el0r.tp0, (unsigned long long)c->el0r.tpro, (unsigned long long)c->el0r.tp1, (unsigned long long)c->el0r.sp);
        if (c->el0r.ok) { fprintf(stderr, "[el0r] user frame chain (fp:lr):"); for (unsigned q = 0; q < c->el0r.frn; q++) fprintf(stderr, " %llx:%llx", (unsigned long long)c->el0r.fr[q][0], (unsigned long long)c->el0r.fr[q][1]); fprintf(stderr, "\n[el0r] user stack at the abort:"); for (int q = 0; q < 24; q++) fprintf(stderr, " %llx", (unsigned long long)c->el0r.stk[q]); fprintf(stderr, "\n"); }
        fprintf(stderr, "[el0] last abort ran in address space <%llx>\n", (unsigned long long)((c->el0_last_ttbr >> 48) << 24 | ((c->el0_last_ttbr >> 14) & 0xffffffull)));
        fprintf(stderr, "[paths] files the user process stat()/open()ed (first 95 bytes of each path; 0.4.451: also posix_spawn/execve), in order:"); for (unsigned q = c->svc_n > 4096 ? c->svc_n - 4096 : 0; q < c->svc_n; q++) if (c->svl_str[q & 4095][0] && (int)c->svl_nr[q & 4095] != -31) { char pb[97]; memcpy(pb, c->svl_str[q & 4095], 96); pb[96] = 0; for (int z = 0; z < 96; z++) if (pb[z] && (pb[z] < 32 || pb[z] > 126)) pb[z] = '?'; if (strstr(pb, ".dylib")) continue; fprintf(stderr, " <%llx>%d:%s=%llx", (unsigned long long)((c->svl_ttbr[q & 4095] >> 48) << 24 | ((c->svl_ttbr[q & 4095] >> 14) & 0xffffffull)), (int)c->svl_nr[q & 4095], pb, (unsigned long long)c->svl_ret[q & 4095]); } fprintf(stderr, "\n");
        { uint64_t T = 0; int have = 0; for (unsigned q = c->svc_n > 4096 ? c->svc_n - 4096 : 0; q < c->svc_n; q++) if (!memcmp(c->svl_str[q & 4095], "entering", 8)) { T = c->svl_ttbr[q & 4095]; have = 1; } if (have) { unsigned cnt = 0, idx[40]; for (unsigned q = c->svc_n; q > (c->svc_n > 4096 ? c->svc_n - 4096 : 0) && cnt < 40; q--) if (c->svl_ttbr[(q - 1) & 4095] == T) idx[cnt++] = q - 1; fprintf(stderr, "[el0p] last 40 syscalls of the restored process (nr(x0,x1,x2)=ret@pc), newest first:"); for (unsigned k = 0; k < cnt; k++) { unsigned q = idx[k]; if ((int)c->svl_nr[q & 4095] == -31) fprintf(stderr, " [msg bits=%llx size=%x id=%d]", (unsigned long long)(c->svl_str[q & 4095][0] & 0xffffffffull), (unsigned)(c->svl_str[q & 4095][0] >> 32), (int)(c->svl_str[q & 4095][2] >> 32)); fprintf(stderr, " %d(%llx,%llx,%llx)=%llx@%llx", (int)c->svl_nr[q & 4095], (unsigned long long)c->svl_x0[q & 4095], (unsigned long long)c->svl_x1[q & 4095], (unsigned long long)c->svl_x2[q & 4095], (unsigned long long)c->svl_ret[q & 4095], (unsigned long long)(c->svl_pc[q & 4095] & 0xfffffffffull)); } fprintf(stderr, "\n"); } }
        { unsigned q0 = c->svc_n > 4096 ? c->svc_n - 4096 : 0; fprintf(stderr, "[el0] PROC syscalls (exit/fork/wait4/execve/posix_spawn):"); for (unsigned q = q0; q < c->svc_n; q++) { int n = (int)c->svl_nr[q & 4095]; if (n == 1 || n == 2 || n == 7 || n == 59 || n == 244) fprintf(stderr, " <%llx>%d(%llx,%llx,%llx)=%llx", (unsigned long long)((c->svl_ttbr[q & 4095] >> 48) << 24 | ((c->svl_ttbr[q & 4095] >> 14) & 0xffffffull)), n, (unsigned long long)c->svl_x0[q & 4095], (unsigned long long)c->svl_x1[q & 4095], (unsigned long long)c->svl_x2[q & 4095], (unsigned long long)c->svl_ret[q & 4095]); } fprintf(stderr, "\n"); }
        fprintf(stderr, "[el0] LAST syscalls (nr(x0,x1,x2)=ret[*x1]@pc), oldest first:"); for (unsigned q = c->svc_n > 64 ? c->svc_n - 64 : 0; q < c->svc_n; q++) fprintf(stderr, " <%llx>%d(%llx,%llx,%llx)=%llx[*x1=%llx]@%llx", (unsigned long long)((c->svl_ttbr[q & 4095] >> 48) << 24 | ((c->svl_ttbr[q & 4095] >> 14) & 0xffffffull)), (int)c->svl_nr[q & 4095], (unsigned long long)c->svl_x0[q & 4095], (unsigned long long)c->svl_x1[q & 4095], (unsigned long long)c->svl_x2[q & 4095], (unsigned long long)c->svl_ret[q & 4095], (unsigned long long)c->svl_aux[q & 4095], (unsigned long long)(c->svl_pc[q & 4095] & 0xfffffffffull)); fprintf(stderr, "\n");
        if (getenv("XN_PROCDUMP")) { const char *pd = getenv("XN_PROCDUMP"); unsigned tot = 0, found = 0, q0 = c->svc_n > 4096 ? c->svc_n - 4096 : 0; char *lines[4096]; for (unsigned q = q0; q < c->svc_n; q++) { char b[200]; tot++;   /* XN_PROCDUMP=<substring of the "<id>" prefix>: last 200 syscalls of that process from the 4096-entry ring */
            snprintf(b, sizeof b, "<%llx>%d(%llx,%llx,%llx)=%llx[*x1=%llx]@%llx", (unsigned long long)((c->svl_ttbr[q & 4095] >> 48) << 24 | ((c->svl_ttbr[q & 4095] >> 14) & 0xffffffull)), (int)c->svl_nr[q & 4095], (unsigned long long)c->svl_x0[q & 4095], (unsigned long long)c->svl_x1[q & 4095], (unsigned long long)c->svl_x2[q & 4095], (unsigned long long)c->svl_ret[q & 4095], (unsigned long long)c->svl_aux[q & 4095], (unsigned long long)(c->svl_pc[q & 4095] & 0xfffffffffull));
            if (strstr(b, pd)) lines[found++] = strdup(b); }
          fprintf(stderr, "[procdump] ring entries %u, matching '%s': %u; last 200:\n", tot, pd, found); for (unsigned k = found > 200 ? found - 200 : 0; k < found; k++) fprintf(stderr, "[procdump] %s\n", lines[k]); }
        fprintf(stderr, "[vmops] user VM operations of the last 4096 syscalls (nr(x0,x1,x2,x3)=ret[*x1]): mmap 197 / munmap 73 / mprotect 74 / mach vm_allocate -10 / deallocate -12 / protect -14 / map -15:"); for (unsigned q = c->svc_n > 4096 ? c->svc_n - 4096 : 0; q < c->svc_n; q++) { int nr = (int)c->svl_nr[q & 4095]; if (nr == 59 || nr == 244 || nr == 380 || nr == 1 || nr == 197 || nr == 73 || nr == 74 || nr == -10 || nr == -12 || nr == -14 || nr == -15) fprintf(stderr, " <%llx>%d(%llx,%llx,%llx,%llx)=%llx[%llx]", (unsigned long long)((c->svl_ttbr[q & 4095] >> 48) << 24 | ((c->svl_ttbr[q & 4095] >> 14) & 0xffffffull)), nr, (unsigned long long)c->svl_x0[q & 4095], (unsigned long long)c->svl_x1[q & 4095], (unsigned long long)c->svl_x2[q & 4095], (unsigned long long)c->svl_x3[q & 4095], (unsigned long long)c->svl_ret[q & 4095], (unsigned long long)c->svl_aux[q & 4095]); } fprintf(stderr, "\n");
        for (unsigned q = c->el0l_n > 8 ? c->el0l_n - 8 : 0; q < c->el0l_n; q++) fprintf(stderr, "[el0] LAST abort %u <%llx> step %llu esr=%x elr=%llx far=%llx x0=%llx x1=%llx sp=%llx\n", q, (unsigned long long)((c->el0l[q & 7].ttbr >> 48) << 24 | ((c->el0l[q & 7].ttbr >> 14) & 0xffffffull)), (unsigned long long)c->el0l[q & 7].steps, c->el0l[q & 7].esr, (unsigned long long)c->el0l[q & 7].elr, (unsigned long long)c->el0l[q & 7].far, (unsigned long long)c->el0l[q & 7].x0, (unsigned long long)c->el0l[q & 7].x1, (unsigned long long)c->el0l[q & 7].sp0);
        if (c->el0l_n) { char wb[900]; uint64_t sv = c->ttbr0_el1; unsigned li = (c->el0l_n - 1) & 7; c->ttbr0_el1 = c->el0l[li].ttbr; a64_walk_trace(c, c->el0l[li].far, wb, sizeof wb); c->ttbr0_el1 = sv; fprintf(stderr, "[el0w] 0.4.395 page-table walk of the last EL0 fault address under its own TTBR0 (0x%llx): %s\n", (unsigned long long)c->el0l[li].ttbr, wb); }
        if (c->el0l_n) { unsigned li = (c->el0l_n - 1) & 7; uint64_t tt = c->el0l[li].ttbr, fv = c->el0l[li].far, tb = (tt & 0x0000FFFFFFFFFFFEull) & ~0x3full, d = 0; uint8_t *q; int okw = 1;
            for (int lv = 1; lv <= 2 && okw; lv++) { uint64_t idx = lv == 1 ? ((fv >> 36) & 7) : ((fv >> 25) & 2047); if (!(q = a64m_ram_at(m, tb + idx * 8, 8))) { okw = 0; break; } memcpy(&d, q, 8); tb = d & 0x0000FFFFFFFFC000ull; }
            if (okw) { unsigned i3 = (unsigned)((fv >> 14) & 2047); fprintf(stderr, "[el0w3] L3 table at phys 0x%llx, entries around index %u:", (unsigned long long)tb, i3); for (int k = -6; k <= 6; k++) { uint64_t e = 0; if ((q = a64m_ram_at(m, tb + (uint64_t)((int)i3 + k) * 8, 8))) memcpy(&e, q, 8); fprintf(stderr, " [%d]=%llx", (int)i3 + k, (unsigned long long)e); } fprintf(stderr, "\n"); } }
        if (c->ex_n) { fprintf(stderr, "[exc-calls] 0.4.397 first-called kernel bl targets since the last EL0 data abort (far=0x%llx), in order (%u):", (unsigned long long)c->ex_far, c->ex_n); for (unsigned q = 0; q < c->ex_n; q++) fprintf(stderr, " %llx", (unsigned long long)c->ex_list[q] & 0xfffffffffull); fprintf(stderr, "\n"); }
        if (c->ex_ri) { fprintf(stderr, "[exc-ring] 0.4.403 last bl (site>target) of the thread that took the last EL0 data abort (thread 0x%llx), newest last:", (unsigned long long)c->ex_thr); for (unsigned q = c->ex_ri > 256 ? c->ex_ri - 256 : 0; q < c->ex_ri; q++) fprintf(stderr, " %llx>%llx", (unsigned long long)c->ex_rs[q & 255] & 0xfffffffffull, (unsigned long long)c->ex_rt[q & 255] & 0xfffffffffull); fprintf(stderr, "\n"); }
        if (c->ex_sn) { fprintf(stderr, "[exc-ret] 0.4.405 last 256 bl targets of that thread before its LAST return to EL0 (to 0x%llx, x0=%llx, %llu returns of that thread so far), newest last:", (unsigned long long)c->ex_sret, (unsigned long long)c->ex_sx0, (unsigned long long)c->ex_sn); for (unsigned q = c->ex_sri > 256 ? c->ex_sri - 256 : 0; q < c->ex_sri; q++) fprintf(stderr, " %llx", (unsigned long long)c->ex_sr[q & 255] & 0xfffffffffull); fprintf(stderr, "\n"); }
        for (unsigned q = c->wr_n > 512 ? c->wr_n - 512 : 0; q < c->wr_n; q++) { char tb[300]; size_t tn = 0; for (const char *z = c->wr_txt[q & 511]; *z && tn < 280; z++) { unsigned char ch = (unsigned char)*z; if (ch >= 32 && ch < 127) tb[tn++] = (char)ch; else tn += (size_t)snprintf(tb + tn, 8, "\\x%02x", ch); } tb[tn] = 0; fprintf(stderr, "[con-write] 0.4.406 write(fd %u) by TTBR0 0x%llx: \"%s\"\n", c->wr_fd[q & 511], (unsigned long long)c->wr_ttbr[q & 511], tb); }
        for (unsigned q = 0; q < c->exc_el0_n; q++) fprintf(stderr, "[el0] abort #%u step %llu esr=%x elr=%llx far=%llx x0=%llx x1=%llx sp_el0=%llx\n", q, (unsigned long long)c->exc_el0[q].steps, c->exc_el0[q].esr, (unsigned long long)c->exc_el0[q].elr, (unsigned long long)c->exc_el0[q].far, (unsigned long long)c->exc_el0[q].x0, (unsigned long long)c->exc_el0[q].x1, (unsigned long long)c->exc_el0[q].sp0); }
      { /* look for the kernel's panic log text in guest RAM ("panic(cpu N caller ...): <message>") - scan physical RAM in 1 MiB chunks */
        int hits = 0; for (uint64_t pa = 0x800000000ull; pa < 0x800000000ull + (3ull << 30) && hits < 3; pa += 0x100000) { uint8_t *q = a64m_ram_at(m, pa, 0x100000); if (!q) break;
          for (uint32_t o = 0; o + 12 < 0x100000 && hits < 3; o++) if (q[o] == 'p' && !memcmp(q + o, "panic(cpu ", 10)) { char sx[4000]; int n = 0; while (n < 3999 && o + n < 0x100000 && q[o + n] >= 9 && q[o + n] < 127) { sx[n] = (char)q[o + n]; n++; } sx[n] = 0; fprintf(stderr, "[ptext] phys %llx: %s\n", (unsigned long long)(pa + o), sx); hits++; } }
        if (!hits) fprintf(stderr, "[ptext] no 'panic(cpu ' text found in the first 3 GiB of RAM\n"); }
      { /* frame chain at the FIRST entry into panic() (0x7a44164), i.e. the code that triggered the first panic ("thread_invoke: preemption_level 1 ...") */
        if (!c->snap_n) fprintf(stderr, "[pfirst] panic() was never entered\n");
        else { fprintf(stderr, "[pfirst] panic() first entered at step %llu: lr=%llx sp=%llx x0=%llx\n", (unsigned long long)c->snap_step, (unsigned long long)(c->snap_lr & 0xfffffffffull), (unsigned long long)c->snap_sp, (unsigned long long)c->snap_x0);
          { /* the first panic's x0 as text, and as a pointer to text */
            uint64_t cand[2] = { c->snap_x0, 0 }; uint64_t pa0, pv = 0; uint8_t *q0; if (!a64_virt_to_phys(c, c->snap_x0, &pa0) && (q0 = a64m_ram_at(m, pa0, 8))) { memcpy(&pv, q0, 8); cand[1] = pv; }
            for (int ci = 0; ci < 2; ci++) { uint64_t pq; uint8_t *qq; char sx[260]; if (cand[ci] > 0x1000 && !a64_virt_to_phys(c, cand[ci], &pq) && (qq = a64m_ram_at(m, pq, 256))) { int n = 0; while (n < 255 && qq[n] >= 9 && qq[n] < 127) { sx[n] = (char)qq[n]; n++; } sx[n] = 0; if (n >= 4) fprintf(stderr, "[pfirst] x0%s as text: \"%s\"\n", ci ? " -> pointer" : "", sx); } } }
          uint64_t fp = c->snap_fp;
          for (int d = 0; d < 20 && fp; d++) { uint64_t pa, nf = 0, lr = 0; uint8_t *q; if (a64_virt_to_phys(c, fp, &pa) || !(q = a64m_ram_at(m, pa, 16))) break; memcpy(&nf, q, 8); memcpy(&lr, q + 8, 8);
            uint64_t t = 0xfffffff000000000ull | (lr & 0xfffffffffull); fprintf(stderr, "[pfirst] #%d lr %llx", d, (unsigned long long)(t & 0xfffffffffull));
            uint64_t pp; uint8_t *iq; uint32_t ins = 0; if (!a64_virt_to_phys(c, t - 4, &pp) && (iq = a64m_ram_at(m, pp, 4))) { memcpy(&ins, iq, 4); if ((ins >> 26) == 0x25) fprintf(stderr, " (bl %llx)", (unsigned long long)((t - 4 + (uint64_t)(((int64_t)(int32_t)(ins << 6) >> 6) * 4)) & 0xfffffffffull)); }
            int cnt = 0; for (uint64_t a = t - 0x300; a < t && cnt < 5; a += 4) { uint32_t i1 = 0, i2 = 0; uint64_t p1, p2; uint8_t *r1, *r2;
              if (a64_virt_to_phys(c, a, &p1) || !(r1 = a64m_ram_at(m, p1, 4)) || a64_virt_to_phys(c, a + 4, &p2) || !(r2 = a64m_ram_at(m, p2, 4))) continue;
              memcpy(&i1, r1, 4); memcpy(&i2, r2, 4);
              if ((i1 & 0x9f000000u) != 0x90000000u || (i2 & 0xff800000u) != 0x91000000u || ((i2 >> 5) & 31) != (i1 & 31)) continue;
              int64_t im = ((int64_t)(((i1 >> 5) & 0x7ffff) << 2 | ((i1 >> 29) & 3)) << 43) >> 43; uint64_t tg = ((a & ~0xfffull) + (uint64_t)(im << 12)) + ((i2 >> 10) & 0xfff);
              uint64_t sp; uint8_t *sq; char buf[64]; if (a64_virt_to_phys(c, tg, &sp) || !(sq = a64m_ram_at(m, sp, 60))) continue; memcpy(buf, sq, 60); buf[60] = 0;
              int ok = 1, n = 0; while (n < 60 && buf[n]) { if ((unsigned char)buf[n] < 32 || (unsigned char)buf[n] > 126) ok = 0; n++; } if (!ok || n < 4) continue;
              fprintf(stderr, " @%llx\"%s\"", (unsigned long long)(a & 0xfffffffffull), buf); cnt++; }
            fprintf(stderr, "\n"); if (nf <= fp) break; fp = nf; } }
      }
      fprintf(stderr, "[aic-info] %s\n", a64m_aic_info(m)); { size_t fn = 0; const uint8_t *fw = a64m_pmp_fw(&fn); fprintf(stderr, "[pmpfw] captured bytes written to 0x23b500000: highest end 0x%zx\n", fn);
          for (size_t o = 0; o < fn; o += 32) { int nz = 0; for (size_t i = 0; i < 32 && o + i < fn; i++) if (fw[o + i]) nz = 1; if (!nz) continue; fprintf(stderr, "[pmpfw] %05zx ", o); for (size_t i = 0; i < 32 && o + i < fn; i++) fprintf(stderr, "%02x", fw[o + i]); fputc('\n', stderr); } }
          fputs(a64m_pmp_print_trace(), stderr); fputs(a64m_asc_log(), stderr);
      fprintf(stderr, "[aicw] distinct AIC register writes (+offset:count|OR of values):%s\n", a64m_aic_writes(m));
      fprintf(stderr, "[i2c] last accesses:%s\n", a64m_i2c_trace());
      fprintf(stderr, "[ans-trace] 0.4.417 accesses to ans / sart-ans blocks (r|w physical+offset=value@pc, xN = N identical repeats):%s\n", a64m_ans_trace());
      { unsigned n = c->nw_n < 96 ? c->nw_n : 96, st = c->nw_n < 96 ? 0 : c->nw_n % 96; fprintf(stderr, "[new] %u instructions executed for the first time in total; the last %u (pc@step/1e6, newest last):", c->nw_n, n); for (unsigned k = 0; k < n; k++) { unsigned qq = (st + k) % 96; fprintf(stderr, " %llx@%llu", (unsigned long long)c->nw_pc[qq], (unsigned long long)(c->nw_step[qq] / 1000000)); } fprintf(stderr, "\n"); for (unsigned k = n > 6 ? n - 6 : 0; k < n; k++) { unsigned qq = (st + k) % 96; fprintf(stderr, "[new] regs at new pc %llx: x0=%llx x1=%llx lr=%llx\n", (unsigned long long)c->nw_pc[qq], (unsigned long long)c->nw_x0[qq], (unsigned long long)c->nw_x1[qq], (unsigned long long)c->nw_lr[qq]); } }
      fprintf(stderr, "[cpu] last pcs:"); for (unsigned k = 0; k < 24; k++) fprintf(stderr, " 0x%llx", (unsigned long long)c->pc_hist[(c->pc_hist_i + A64_PC_HIST - 24 + k) % A64_PC_HIST]); fprintf(stderr, "\n");
      fprintf(stderr, "[cpu] x9..x29:"); for (int k = 9; k < 30; k++) fprintf(stderr, " %llx", (unsigned long long)c->x[k]); fprintf(stderr, "\n");   
      fprintf(stderr, "[cpu] x0..x8:"); for (int k = 0; k < 9; k++) fprintf(stderr, " %llx", (unsigned long long)c->x[k]); fprintf(stderr, " lr=%llx ttbr0=%llx ttbr1=%llx tpidr_el0=%llx\n", (unsigned long long)c->x[30], (unsigned long long)c->ttbr0_el1, (unsigned long long)c->ttbr1_el1, (unsigned long long)c->tpidr_el0); }
    return 0;
}
