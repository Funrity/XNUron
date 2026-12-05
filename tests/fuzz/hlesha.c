/* Differential test of the SHA-256 HLE (arm64.c, hle_sha256): the real compiled function (kernel words) runs in the interpreter (reference) and,
 * on a second CPU with the hook armed, through the C replacement. Registers, SIMD registers, flags, step count and memory must match exactly.
 * usage: hlesha [cases] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "arm64.h"
#include "hle_sha_words.h"
#define BASE 0x40000000ull
#define SZ (16u << 20)
#define EPG 0x100000u
#define E_T (BASE + EPG + 0x460)
#define RET_T (BASE + 0x300000)
#define DATA_OFF 0x400000u
#define STK_OFF 0x800000u
static uint64_t rs = 88172645463325252ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint32_t rn(uint32_t n) { return (uint32_t)(rnd() % n); }
int main(int argc, char **argv) {
    const long ncases = argc > 1 ? atol(argv[1]) : 3000; uint64_t seed = argc > 2 ? (uint64_t)atoll(argv[2]) : 1;
    setenv("XN_NOJIT", "1", 1);
    uint8_t *mem[2]; A64 *c[2];
    for (int k = 0; k < 2; k++) { mem[k] = calloc(1, SZ); c[k] = calloc(1, sizeof(A64)); a64_init(c[k], mem[k], BASE, SZ); }
    long fails = 0, handled = 0, declined = 0;
    for (long t = 0; t < ncases; t++) {
        rs = seed * 0x9E3779B97F4A7C15ull + (uint64_t)t * 0xD1B54A32D192ED03ull + 11; for (int k = 0; k < 4; k++) rnd();
        const uint64_t cs = rnd();
        for (int k = 0; k < 2; k++) {
            rs = cs; uint8_t *m = mem[k]; A64 *cp = c[k];
            memset(m + DATA_OFF - 0x1000, 0, 0x500000);
            for (unsigned i = 0; i < 243; i++) memcpy(m + (E_T - BASE) - 0x100 + 4 * i, &SHA_FN[i], 4);
            { uint32_t b = 0x14000000u; memcpy(m + (RET_T - BASE), &b, 4); }
            unsigned nb = rn(10) == 0 ? rn(300) : rn(6);
            uint64_t data = BASE + DATA_OFF + rn(0x30000) * (rn(3) ? 1 : 16) + (rn(8) == 0 ? rn(64) : 0);
            uint64_t st = BASE + DATA_OFF + 0x100000 + rn(0x1000) * 4 + (rn(8) == 0 ? rn(4) : 0) + (rn(6) == 0 ? 0xfd0 : 0);
            uint64_t sp = BASE + STK_OFF + 0x10000 + (rn(30) == 0 ? rn(300) : (uint64_t)rn(0x1000) * 16);
            if (rn(40) == 0) st = sp - 100 + rn(200);        /* overlaps the saved-register frame */
            if (rn(40) == 0) data = st - rn(64 * nb + 1);    /* overlaps the state */
            if (rn(60) == 0) sp |= 8;
            for (unsigned i = 0; i < 0x200000 / 8; i++) { uint64_t v = rnd(); memcpy(m + DATA_OFF + 8 * i, &v, 8); }
            for (unsigned i = 0; i < 0x2000 / 8; i++) { uint64_t v = rnd(); memcpy(m + STK_OFF + 0x8000 + 8 * i, &v, 8); }
            for (unsigned i = 0; i < 31; i++) cp->x[i] = ((uint64_t)rnd() << 32) | (uint32_t)rnd();
            cp->x[0] = st; cp->x[1] = nb; cp->x[2] = data; cp->x[30] = RET_T; cp->sp = sp;
            for (unsigned i = 0; i < 32; i++) { cp->vr[i][0] = rnd(); cp->vr[i][1] = rnd(); }
            cp->n = rn(2); cp->z = rn(2); cp->c = rn(2); cp->v = rn(2);
            cp->pc = E_T; cp->steps = 0; cp->sha_pc = k == 1 ? E_T : 0; cp->sha_st = 0; cp->sha_calls = cp->sha_decl = 0; cp->fault = 0;
            for (int g = 0; g < 200000 && cp->pc != RET_T && !cp->fault; g++) a64_run(cp, 1);
        }
        const A64 *a = c[0], *b = c[1];
        int bad = memcmp(a->x, b->x, sizeof a->x) || a->sp != b->sp || a->pc != b->pc || a->steps != b->steps || a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v || a->fault != b->fault || memcmp(a->vr, b->vr, sizeof a->vr);
        if (!bad) bad = memcmp(mem[0] + STK_OFF, mem[1] + STK_OFF, 0x20000) || memcmp(mem[0] + DATA_OFF, mem[1] + DATA_OFF, 0x200000);
        if (b->sha_calls) handled++; else declined++;
        if (bad) {
            fprintf(stderr, "MISMATCH case %ld (seed %llu) calls=%llu nb=%llu steps %llu vs %llu\n", t, (unsigned long long)seed, (unsigned long long)b->sha_calls, (unsigned long long)a->x[1], (unsigned long long)a->steps, (unsigned long long)b->steps);
            for (int r = 0; r < 31; r++) if (a->x[r] != b->x[r]) fprintf(stderr, "  x%d ref %llx hle %llx\n", r, (unsigned long long)a->x[r], (unsigned long long)b->x[r]);
            if (a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v) fprintf(stderr, "  nzcv ref %d%d%d%d hle %d%d%d%d\n", a->n, a->z, a->c, a->v, b->n, b->z, b->c, b->v);
            if (memcmp(a->vr, b->vr, sizeof a->vr)) fprintf(stderr, "  vregs differ\n");
            if (memcmp(mem[0] + STK_OFF, mem[1] + STK_OFF, 0x20000)) fprintf(stderr, "  stack memory differs\n");
            if (memcmp(mem[0] + DATA_OFF, mem[1] + DATA_OFF, 0x200000)) fprintf(stderr, "  data memory differs\n");
            if (++fails >= 5) break;
        }
    }
    fprintf(stderr, "hlesha: %ld cases (seed %llu), replaced by HLE %ld, declined %ld, mismatches %ld\n", ncases, (unsigned long long)seed, handled, declined, fails);
    return fails ? 1 : 0;
}
