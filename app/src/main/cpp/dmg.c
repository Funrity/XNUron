#include "dmg.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <zlib.h>
#include "lzfse/lzfse.h"
static uint32_t dmg_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t dmg_be64(const uint8_t *p) { return (uint64_t)dmg_be32(p) << 32 | dmg_be32(p + 4); }
static int b64v(int c) { if (c >= 'A' && c <= 'Z') return c - 'A'; if (c >= 'a' && c <= 'z') return c - 'a' + 26; if (c >= '0' && c <= '9') return c - '0' + 52; return c == '+' ? 62 : c == '/' ? 63 : -1; }
static int cmp_run(const void *a, const void *b) { uint64_t x = ((const DmgRun *)a)->sec, y = ((const DmgRun *)b)->sec; return x < y ? -1 : x > y; }
int dmg_open(Dmg *d, DmgReadAt rd, void *ud, uint64_t base, uint64_t size, char *why, size_t wc) {
    memset(d, 0, sizeof *d); d->rd = rd; d->ud = ud; d->base = base;
    uint8_t k[512]; if (size < 512 || rd(ud, base + size - 512, k, 512) || memcmp(k, "koly", 4)) { snprintf(why, wc, "no koly trailer"); return -1; }
    d->fork = dmg_be64(k + 24); uint64_t xo = dmg_be64(k + 216), xl = dmg_be64(k + 224); d->nsec = dmg_be64(k + 492);
    if (!xl || xl > (64u << 20)) { snprintf(why, wc, "bad xml length"); return -1; }
    char *x = malloc(xl + 1); if (!x || rd(ud, base + xo, x, xl)) { free(x); snprintf(why, wc, "cannot read plist"); return -1; } x[xl] = 0;
    char *p = strstr(x, "<key>blkx</key>"), *end = p ? strstr(p, "</array>") : NULL; if (!p || !end) { free(x); snprintf(why, wc, "no blkx"); return -1; }
    size_t cap = 0; d->nr = 0; d->runs = NULL;
    while ((p = strstr(p, "<data>")) && p < end) {
        p += 6; char *q = strstr(p, "</data>"); if (!q) break;
        size_t n = 0; uint8_t *bin = malloc((size_t)(q - p) * 3 / 4 + 8); uint32_t acc = 0; int bits = 0;
        for (char *s = p; s < q; s++) { int v = b64v((unsigned char)*s); if (v < 0) continue; acc = acc << 6 | (uint32_t)v; bits += 6; if (bits >= 8) { bits -= 8; bin[n++] = (uint8_t)(acc >> bits); } }
        if (n >= 204 && !memcmp(bin, "mish", 4)) { uint64_t first = dmg_be64(bin + 8), dofs = dmg_be64(bin + 24); uint32_t cnt = dmg_be32(bin + 200);
            for (uint32_t i = 0; i < cnt && 204 + (size_t)(i + 1) * 40 <= n; i++) { const uint8_t *e = bin + 204 + (size_t)i * 40; uint32_t t = dmg_be32(e);
                if (t == 0xffffffffu || t == 0x7ffffffeu) continue;
                if (d->nr == cap) { cap = cap ? cap * 2 : 4096; d->runs = realloc(d->runs, cap * sizeof(DmgRun)); }
                DmgRun *r = &d->runs[d->nr++]; r->type = t; r->sec = first + dmg_be64(e + 8); r->n = dmg_be64(e + 16); r->coff = dofs + dmg_be64(e + 24); r->clen = dmg_be64(e + 32);
                d->typecnt[t == 0 ? 0 : t == 1 ? 1 : t == 2 ? 2 : t == 0x80000004u ? 3 : t == 0x80000005u ? 4 : t == 0x80000006u ? 5 : t == 0x80000007u ? 6 : 7]++; } }
        free(bin); p = q + 7; }
    free(x); if (!d->nr) { snprintf(why, wc, "no chunks"); return -1; }
    qsort(d->runs, d->nr, sizeof(DmgRun), cmp_run); return 0;
}
static uint8_t *chunk(Dmg *d, size_t ri) {
    for (int i = 0; i < 8; i++) if (d->cache[i].d && d->cache[i].run == ri) { d->cache[i].tick = ++d->tick; d->hits++; return d->cache[i].d; }
    DmgRun *r = &d->runs[ri]; size_t un = (size_t)(r->n * 512); uint8_t *out = malloc(un ? un : 1); if (!out) return NULL; d->miss++;
    if (r->type == 0 || r->type == 2) memset(out, 0, un);
    else if (r->type == 1) { if (d->rd(d->ud, d->base + d->fork + r->coff, out, un)) { free(out); d->errs++; return NULL; } }
    else if (r->type == 0x80000005u || r->type == 0x80000007u) {
        uint8_t *c = malloc(r->clen ? r->clen : 1); if (!c || d->rd(d->ud, d->base + d->fork + r->coff, c, (size_t)r->clen)) { free(c); free(out); d->errs++; return NULL; }
        int ok; if (r->type == 0x80000005u) { uLongf dl = (uLongf)un; ok = uncompress(out, &dl, c, (uLong)r->clen) == Z_OK && dl == un; }
        else { size_t got = lzfse_decode_buffer(out, un, c, (size_t)r->clen, NULL); ok = got == un; }
        free(c); if (!ok) { free(out); d->errs++; return NULL; } }
    else { free(out); d->unsup++; return NULL; }
    int v = 0; for (int i = 0; i < 8; i++) { if (!d->cache[i].d) { v = i; break; } if (d->cache[i].tick < d->cache[v].tick) v = i; }
    free(d->cache[v].d); d->cache[v].d = out; d->cache[v].run = ri; d->cache[v].tick = ++d->tick; return out;
}
int dmg_read(Dmg *d, uint64_t off, void *buf, size_t len) {
    uint8_t *o = buf;
    while (len) {
        uint64_t sec = off >> 9; size_t lo = 0, hi = d->nr;
        while (hi - lo > 1) { size_t mid = (lo + hi) / 2; if (d->runs[mid].sec <= sec) lo = mid; else hi = mid; }
        DmgRun *r = &d->runs[lo]; size_t take;
        if (sec < r->sec || sec >= r->sec + r->n) { take = 512 - (size_t)(off & 511); if (take > len) take = len; memset(o, 0, take); }
        else { uint8_t *c = chunk(d, lo); if (!c) return -1; uint64_t co = off - r->sec * 512, avail = r->n * 512 - co; take = avail < len ? (size_t)avail : len; memcpy(o, c + co, take); }
        o += take; off += take; len -= take; }
    return 0;
}
