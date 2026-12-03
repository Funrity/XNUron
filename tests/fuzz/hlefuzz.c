/* Differential test of the video-console HLE (arm64.c, hle_paint32): the real compiled function runs in the interpreter (reference) and, on a
 * second CPU with the hook armed, through the C replacement. Registers, flags, step count and the memory the function can touch must match
 * exactly. usage: hlefuzz [cases] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "hle_paint_words.h"
#define BASE 0x40000000ull
#define SZ (96u << 20)
#define EPG 0x2000000u          /* page of the function entry inside RAM */
#define E_T (BASE + EPG + 0x9b4)
#define RET_T (BASE + 0x300000)
#define FB_OFF 0x100000u
#define GL_OFF 0x800000u
static uint64_t rs = 88172645463325252ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint32_t rn(uint32_t n) { return (uint32_t)(rnd() % n); }
static uint64_t adrp(uint32_t w, uint64_t pc) { int64_t im = (int64_t)((((w >> 5) & 0x7ffff) << 2) | ((w >> 29) & 3)); if (im & 0x100000) im -= 0x200000; return (pc & ~0xfffull) + (uint64_t)(im << 12); }
static void put32(uint8_t *m, uint64_t pa, uint32_t v) { memcpy(m + (pa - BASE), &v, 4); }
static void put64(uint8_t *m, uint64_t pa, uint64_t v) { memcpy(m + (pa - BASE), &v, 8); }
int main(int argc, char **argv) {
    const long ncases = argc > 1 ? atol(argv[1]) : 20000; uint64_t seed = argc > 2 ? (uint64_t)atoll(argv[2]) : 1;
    setenv("XN_NOJIT", "1", 1);
    uint8_t *mem[2]; A64 *c[2];
    for (int k = 0; k < 2; k++) { mem[k] = calloc(1, SZ); c[k] = calloc(1, sizeof(A64)); a64_init(c[k], mem[k], BASE, SZ); }
    const uint64_t V = adrp(HLE_FN[0], E_T) + ((HLE_FN[1] >> 10) & 0xfff);
    const uint64_t G1A = adrp(HLE_FN[0x2c / 4], E_T + 0x2c) + ((HLE_FN[0x30 / 4] >> 10) & 0xfff) * 8;
    const uint64_t GSA = adrp(HLE_FN[0x38 / 4], E_T + 0x38) + ((HLE_FN[0x3c / 4] >> 10) & 0xfff) * 4;
    const uint64_t AA = adrp(HLE_FN[0x2ec / 4], E_T + 0x2ec) + ((HLE_FN[0x31c / 4] >> 10) & 0xfff) * 4;
    const uint64_t BA = adrp(HLE_FN[0x2f0 / 4], E_T + 0x2f0) + ((HLE_FN[0x324 / 4] >> 10) & 0xfff) * 4;
    if (getenv("HLE_ADDRS")) fprintf(stderr, "V=%llx G1=%llx GS=%llx A=%llx B=%llx\n", (unsigned long long)V, (unsigned long long)G1A, (unsigned long long)GSA, (unsigned long long)AA, (unsigned long long)BA);
    long fails = 0, handled = 0, declined = 0;
    for (long t = 0; t < ncases; t++) {
        rs = seed * 0x9E3779B97F4A7C15ull + (uint64_t)t * 0xD1B54A32D192ED03ull + 11; for (int k = 0; k < 4; k++) rnd();
        const uint64_t cs = rnd();
        for (int k = 0; k < 2; k++) {
            rs = cs; uint8_t *m = mem[k]; A64 *cp = c[k];
            memset(m + (E_T - BASE) - 0x9b4 + 0x9b4, 0, 0);
            for (unsigned i = 0; i < 635; i++) put32(m, E_T + 4ull * i, HLE_FN[i]);
            put32(m, RET_T, 0x14000000u);
            const unsigned depth = rn(20) == 0 ? (rn(2) ? 16 : 8) : 32;
            const uint32_t rb = 4 * (8 + rn(2000));
            uint64_t fb = BASE + FB_OFF + 4ull * rn(0x80000) + (rn(10) == 0 ? 1 + rn(3) : 0);
            if (rn(40) == 0) fb = BASE + GL_OFF - 100 + rn(200);   /* overlaps the glyph arrays: must decline */
            const uint64_t g1 = rn(25) == 0 ? 0 : BASE + GL_OFF;
            const uint32_t gsz = rn(20) == 0 ? 4 * (1 + rn(200)) : 512;
            put32(m, V + 8, depth); put32(m, V + 12, rb); put64(m, V + 16, fb);
            put64(m, G1A, g1); put32(m, GSA, gsz); put32(m, AA, (uint32_t)rnd()); put32(m, BA, (uint32_t)rnd());
            const unsigned eqmode = rn(3);
            for (unsigned gi = 0; gi < 8; gi++) for (unsigned w = 0; w < 128; w++) {
                uint32_t v = (rnd() & 1) ? 0xffffffffu : 0; if (rn(40) == 0) v = (uint32_t)rnd();
                if (gi > 0 && eqmode && rn(4)) { uint32_t pv; memcpy(&pv, m + (g1 ? g1 - BASE : GL_OFF) + (gi - 1) * gsz % 4096 + 4 * w, 4); (void)pv; }
                put32(m, BASE + GL_OFF + (uint64_t)gi * 512 + 4ull * w, v);
            }
            if (eqmode) for (unsigned gi = 1; gi < 8; gi++) for (unsigned w = 0; w < 128; w++) if (rn(3)) { uint32_t v; memcpy(&v, m + GL_OFF + (gi - 1) * 512 + 4 * w, 4); put32(m, BASE + GL_OFF + (uint64_t)gi * 512 + 4ull * w, v); }
            for (unsigned i = 0; i < 31; i++) cp->x[i] = ((uint64_t)rnd() << 32) | (uint32_t)rnd();
            cp->x[0] = rn(8) == 0 ? (uint32_t)rnd() : rn(130); cp->x[1] = rn(8) == 0 ? (uint32_t)rnd() : rn(90); cp->x[2] = rn(8); cp->x[3] = rn(6) == 0 ? (uint32_t)rnd() | ((uint64_t)rnd() << 32) : (uint64_t)rn(2) << 32;
            cp->x[4] = rn(3) == 0 ? 0 : rn(8); cp->x[5] = rn(2) ? 0 : rn(3); cp->x[30] = RET_T;
            cp->n = rn(2); cp->z = rn(2); cp->c = rn(2); cp->v = rn(2);
            cp->pc = E_T; cp->steps = 0; cp->hle_pc = k == 1 ? E_T : 0; cp->hle_st = 0; cp->hle_calls = cp->hle_decl = 0; cp->fault = 0;
            for (int g = 0; g < 5000 && cp->pc != RET_T && !cp->fault; g++) a64_run(cp, 1);
        }
        const A64 *a = c[0], *b = c[1];
        int bad = memcmp(a->x, b->x, sizeof a->x) || a->sp != b->sp || a->pc != b->pc || a->steps != b->steps || a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v || a->fault != b->fault;
        const size_t fo = 0, fl = 0x600000; (void)fo;
        if (!bad) bad = memcmp(mem[0] + FB_OFF - 64, mem[1] + FB_OFF - 64, fl) || memcmp(mem[0] + GL_OFF - 4096, mem[1] + GL_OFF - 4096, 16384) || memcmp(mem[0] + EPG, mem[1] + EPG, 0x1000);
        if (b->hle_calls) handled++; else declined++;
        if (bad) {
            fprintf(stderr, "MISMATCH case %ld (seed %llu) hle_calls=%llu steps %llu vs %llu\n", t, (unsigned long long)seed, (unsigned long long)b->hle_calls, (unsigned long long)a->steps, (unsigned long long)b->steps);
            for (int r = 0; r < 31; r++) if (a->x[r] != b->x[r]) fprintf(stderr, "  x%d ref %llx hle %llx\n", r, (unsigned long long)a->x[r], (unsigned long long)b->x[r]);
            if (a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v) fprintf(stderr, "  nzcv ref %d%d%d%d hle %d%d%d%d\n", a->n, a->z, a->c, a->v, b->n, b->z, b->c, b->v);
            if (memcmp(mem[0] + FB_OFF - 64, mem[1] + FB_OFF - 64, fl)) fprintf(stderr, "  framebuffer memory differs\n");
            if (++fails >= 5) break;
        }
    }
    fprintf(stderr, "hlefuzz: %ld cases (seed %llu), replaced by HLE %ld, declined %ld, mismatches %ld\n", ncases, (unsigned long long)seed, handled, declined, fails);
    return fails ? 1 : 0;
}
