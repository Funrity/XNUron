#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmg.h"
static int rd(void *ud, uint64_t off, void *buf, size_t len) { FILE *f = ud; if (fseeko(f, off, SEEK_SET)) return -1; return fread(buf, 1, len, f) == len ? 0 : -1; }
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb"); uint64_t base = strtoull(argv[2], 0, 0), size = strtoull(argv[3], 0, 0); Dmg d; char why[100];
    if (dmg_open(&d, rd, f, base, size, why, sizeof why)) { printf("open failed: %s\n", why); return 1; }
    printf("runs=%zu sectors=%llu types: zero=%u raw=%u ign=%u adc=%u zlib=%u bz2=%u lzfse=%u other=%u\n", d.nr, (unsigned long long)d.nsec, d.typecnt[0], d.typecnt[1], d.typecnt[2], d.typecnt[3], d.typecnt[4], d.typecnt[5], d.typecnt[6], d.typecnt[7]);
    uint8_t g[1024]; dmg_read(&d, 512, g, 1024); printf("GPT sig %.8s entries at lba %llu count %u size %u\n", g, (unsigned long long)*(uint64_t *)(g + 72), *(uint32_t *)(g + 80), *(uint32_t *)(g + 84));
    uint8_t pe[512]; dmg_read(&d, 1024, pe, 512);
    for (int i = 0; i < 4; i++) { uint8_t *e = pe + i * 128; uint64_t a = *(uint64_t *)(e + 32), b = *(uint64_t *)(e + 40); if (!a) continue; printf("part %d type %02x%02x%02x%02x first=%llu last=%llu\n", i, e[3], e[2], e[1], e[0], (unsigned long long)a, (unsigned long long)b);
        uint8_t sb[4096]; if (!dmg_read(&d, a * 512, sb, 4096)) printf("  magic@32 %.4s blksz=%u blocks=%llu\n", sb + 32, *(uint32_t *)(sb + 36), (unsigned long long)*(uint64_t *)(sb + 40)); }
    { uint64_t pa = 409640ull * 512; uint8_t sb[4096]; dmg_read(&d, pa, sb, 4096);
      #define FL(b) ({ const uint32_t *w = (const uint32_t *)((b) + 8); uint64_t s1 = 0, s2 = 0; for (int i = 0; i < 1022; i++) { s1 = (s1 + w[i]) % 0xffffffffull; s2 = (s2 + s1) % 0xffffffffull; } uint64_t c1 = 0xffffffffull - ((s1 + s2) % 0xffffffffull), c2 = 0xffffffffull - ((s1 + c1) % 0xffffffffull); (c2 << 32) | c1; })
      uint64_t st; memcpy(&st, sb, 8); printf("sb cksum stored %016llx computed %016llx oid=%llu xid=%llu type=%08x\n", (unsigned long long)st, (unsigned long long)FL(sb), (unsigned long long)*(uint64_t *)(sb + 8), (unsigned long long)*(uint64_t *)(sb + 16), *(uint32_t *)(sb + 24));
      uint32_t xdb = *(uint32_t *)(sb + 104); int64_t xdbase = *(int64_t *)(sb + 112); uint32_t dn = *(uint32_t *)(sb + 136), dl = *(uint32_t *)(sb + 140);
      printf("xp_desc_blocks=%u base=%lld idx=%u len=%u next=%u\n", xdb, (long long)xdbase, dn, dl, *(uint32_t *)(sb + 128));
      for (uint32_t i = 0; i < xdb && i < 12; i++) { uint8_t b[4096]; dmg_read(&d, pa + (uint64_t)(xdbase + i) * 4096, b, 4096); memcpy(&st, b, 8); printf("  desc[%u] stored %016llx computed %016llx type=%08x oid=%llu xid=%llu\n", i, (unsigned long long)st, (unsigned long long)FL(b), *(uint32_t *)(b + 24), (unsigned long long)*(uint64_t *)(b + 8), (unsigned long long)*(uint64_t *)(b + 16)); } }
    { uint64_t pa = 409640ull * 512; uint8_t sb0[4096]; dmg_read(&d, pa, sb0, 4096); uint32_t xdb = *(uint32_t *)(sb0 + 104); int64_t xdbase = *(int64_t *)(sb0 + 112);
      uint8_t best[4096]; uint64_t bx = 0; int bi = -1; for (uint32_t i = 0; i < xdb; i++) { uint8_t b[4096]; dmg_read(&d, pa + (uint64_t)(xdbase + i) * 4096, b, 4096); if (!memcmp(b + 32, "NXSB", 4) && *(uint64_t *)(b + 16) >= bx) { bx = *(uint64_t *)(b + 16); memcpy(best, b, 4096); bi = (int)i; } }
      if (bi < 0) printf("no NXSB in desc area\n"); else {
        uint64_t omap = *(uint64_t *)(best + 160); uint32_t maxfs = *(uint32_t *)(best + 180);
        printf("BEST NXSB desc[%d] xid=%llu features=%llx ro=%llx incompat=%llx omap_oid=%llu spaceman=%llu reaper=%llu max_fs=%u\n", bi, (unsigned long long)bx, (unsigned long long)*(uint64_t *)(best + 48), (unsigned long long)*(uint64_t *)(best + 56), (unsigned long long)*(uint64_t *)(best + 64), (unsigned long long)omap, (unsigned long long)*(uint64_t *)(best + 152), (unsigned long long)*(uint64_t *)(best + 168), maxfs);
        for (uint32_t i = 0; i < maxfs && i < 100; i++) { uint64_t o = *(uint64_t *)(best + 184 + 8 * i); if (o) printf("  fs_oid[%u]=%llu\n", i, (unsigned long long)o); }
        uint8_t om[4096]; dmg_read(&d, pa + omap * 4096, om, 4096); printf("omap blk: type=%08x flags=%x snapcnt=%u tree_type=%08x tree_oid=%llu\n", *(uint32_t *)(om + 24), *(uint32_t *)(om + 32), *(uint32_t *)(om + 36), *(uint32_t *)(om + 40), (unsigned long long)*(uint64_t *)(om + 48));
        uint8_t nd[4096]; dmg_read(&d, pa + *(uint64_t *)(om + 48) * 4096, nd, 4096); uint16_t fl = *(uint16_t *)(nd + 32); uint32_t nk = *(uint32_t *)(nd + 36); uint16_t toff = *(uint16_t *)(nd + 40), tlen = *(uint16_t *)(nd + 42);
        printf("omap tree node: type=%08x flags=%x level=%u nkeys=%u toc_off=%u toc_len=%u\n", *(uint32_t *)(nd + 24), fl, *(uint16_t *)(nd + 34), nk, toff, tlen);
        if (fl & 2) { uint8_t *toc = nd + 56 + toff; uint8_t *ks = toc + tlen; uint8_t *ve = nd + 4096 - 40; for (uint32_t i = 0; i < nk && i < 40; i++) { uint16_t ko = *(uint16_t *)(toc + 4 * i), vo = *(uint16_t *)(toc + 4 * i + 2); uint64_t ko_oid = *(uint64_t *)(ks + ko), ko_xid = *(uint64_t *)(ks + ko + 8); uint8_t *v = ve - vo; uint32_t vf = *(uint32_t *)v, vs = *(uint32_t *)(v + 4); uint64_t vp = *(uint64_t *)(v + 8);
            printf("  omap[%u] oid=%llu xid=%llu -> flags=%x size=%u paddr=%llu", i, (unsigned long long)ko_oid, (unsigned long long)ko_xid, vf, vs, (unsigned long long)vp);
            if (vp < 2000000) { uint8_t vb[4096]; if (!dmg_read(&d, pa + vp * 4096, vb, 4096)) { printf(" [apfs omap=%llu root_tree=%llu extref=%llu snap=%llu] ", (unsigned long long)*(uint64_t *)(vb + 128), (unsigned long long)*(uint64_t *)(vb + 136), (unsigned long long)*(uint64_t *)(vb + 144), (unsigned long long)*(uint64_t *)(vb + 152)); uint8_t b4[4096]; dmg_read(&d, pa + 4 * 4096, b4, 4096); printf(" blk4: type=%08x subtype=%08x oid=%llu xid=%llu ", *(uint32_t *)(b4 + 24), *(uint32_t *)(b4 + 28), (unsigned long long)*(uint64_t *)(b4 + 8), (unsigned long long)*(uint64_t *)(b4 + 16)); } if (!dmg_read(&d, pa + vp * 4096, vb, 4096)) printf("  magic=%.4s incompat=%llx fs_flags=%llx name=%.32s", vb + 32, (unsigned long long)*(uint64_t *)(vb + 64), (unsigned long long)*(uint64_t *)(vb + 264), vb + 704); } printf("\n"); } }
      } }
    uint8_t *tmp = malloc(1 << 20); uint64_t bad = 0; for (uint64_t o = 0; o < (uint64_t)d.nsec * 512 && o < (1ull << 31); o += 1 << 20) if (dmg_read(&d, o, tmp, 1 << 20)) bad++;
    printf("read first 2 GiB: bad=%llu hits=%llu miss=%llu errs=%llu unsup=%llu\n", (unsigned long long)bad, (unsigned long long)d.hits, (unsigned long long)d.miss, (unsigned long long)d.errs, (unsigned long long)d.unsup); return 0; }
