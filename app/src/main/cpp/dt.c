/* Device-tree (flattened tree) helpers of the boot attempt: fix-ups, lookups and property edits, plus the small plist readers. */
#define _GNU_SOURCE
#include "attempt.h"
#include "attempt_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* iBoot-equivalent device-tree fix-up (a MODELLED subset, labelled as such in the log): in Apple's flattened tree a property
 * length with bit 31 set marks a placeholder that iBoot resolves before handing the tree over. The kernel's own walker does
 * not mask that bit, so an untouched tree makes it step 2 GiB past the property (observed: pointer 0xc0010078). Here the
 * flag is only cleared; the data bytes stay exactly as the IPSW contains them (no values are invented).
 * Layout: node = u32 nprops, u32 nchildren; property = char name[32], u32 length, data padded to 4. Returns the number of
 * flagged properties, or -1 if the blob is not a well-formed tree (then nothing is modified). */
static int dt_walk(uint8_t *d, size_t n, size_t *pos, int depth, int apply, char *first, size_t firstcap, int *count) {
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4);
        if (len & 0x80000000u) {
            if (!*count && first) { memcpy(first, d + *pos, 32); first[32] = 0; (void)firstcap; }
            (*count)++;
            if (apply) { uint32_t l2 = len & 0x7FFFFFFFu; memcpy(d + *pos + 32, &l2, 4); }
            len &= 0x7FFFFFFFu;
        }
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        *pos += adv;
    }
    for (uint32_t i = 0; i < nc; i++) if (dt_walk(d, n, pos, depth + 1, apply, first, firstcap, count) < 0) return -1;
    return 0;
}
int a64_dt_fixup(uint8_t *d, size_t n, char *first_name) {
    int cnt = 0; size_t pos = 0;
    if (first_name) first_name[0] = 0;
    if (dt_walk(d, n, &pos, 0, 0, first_name, 33, &cnt) < 0) return -1;
    if (!cnt) return 0;
    int c2 = 0; pos = 0; dt_walk(d, n, &pos, 0, 1, NULL, 0, &c2);
    return cnt;
}

/* Second iBoot-equivalent fix-up (MODELLED): the kernel panics "unable to determine boot cpu!" unless exactly the boot CPU's node under /cpus
 * carries state = "running" (iBoot sets that). Here the first /cpus child that has a "state" property is marked "running" (same 8 bytes,
 * same length), and its "reg" is returned so the emulated MPIDR_EL1 can be made to agree with it. Every cpu node found is logged. */
typedef struct { size_t off[96]; int n; } DtProps;
static const uint8_t *dt_prop(const uint8_t *d, const DtProps *p, const char *name, uint32_t *len, size_t *at) {
    for (int i = 0; i < p->n; i++) if (!strncmp((const char *)d + p->off[i], name, 32)) { uint32_t l; memcpy(&l, d + p->off[i] + 32, 4); l &= 0x7FFFFFFFu; if (len) *len = l; if (at) *at = p->off[i] + 36; return d + p->off[i] + 36; }
    return NULL;
}
typedef struct { int found; int logged; uint32_t reg; char log[1500]; size_t logn; } DtCpu;
static int dt_cpus_walk(uint8_t *d, size_t n, size_t *pos, int depth, const char *parent, DtCpu *cc) {
    DtProps p; p.n = 0;
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (p.n < 96) p.off[p.n++] = *pos;
        *pos += adv;
    }
    char nm[33] = ""; uint32_t l = 0; const uint8_t *v = dt_prop(d, &p, "name", &l, NULL);
    if (v) { size_t k = l < 32 ? l : 32; memcpy(nm, v, k); nm[k] = 0; }
    if (depth == 2 && !strcmp(parent, "cpus")) {
        uint32_t rl = 0, sl = 0; size_t sat = 0; const uint8_t *rv = dt_prop(d, &p, "reg", &rl, NULL), *sv = dt_prop(d, &p, "state", &sl, &sat);
        uint32_t reg = 0; if (rv && rl >= 4) memcpy(&reg, rv, 4);
        char st[16] = "-"; if (sv && sl) { size_t k = sl < 15 ? sl : 15; memcpy(st, sv, k); st[k] = 0; }
        if (cc->logn < sizeof cc->log - 120) cc->logn += (size_t)snprintf(cc->log + cc->logn, sizeof cc->log - cc->logn, " [%s reg=0x%x state=%s]", nm, reg, st);
        if (!cc->found && sv && sl >= 8) { memcpy(d + sat, "running\0", 8); cc->found = 1; cc->reg = reg; }
    }
    for (uint32_t i = 0; i < nc; i++) if (dt_cpus_walk(d, n, pos, depth + 1, nm, cc) < 0) return -1;
    return 0;
}
/* Returns 1 and sets *reg if a boot cpu node was marked, 0 if none found, -1 if malformed. log gets the cpu list. */
int a64_dt_boot_cpu(uint8_t *d, size_t n, uint32_t *reg, char *log, size_t logcap) {
    DtCpu *cc = calloc(1, sizeof *cc); if (!cc) return -1;
    size_t pos = 0; int r = dt_cpus_walk(d, n, &pos, 0, "", cc);
    if (log && logcap) snprintf(log, logcap, "%s", cc->log);
    int res = r < 0 ? -1 : cc->found; if (res == 1) *reg = cc->reg;
    free(cc); return res;
}


/* Fourth iBoot-era fact taken from the tree (not invented): the console UART(s). The tree's /arm-io node carries "ranges" (child address -> SoC base) and each
 * uart* node a "reg"; the physical address is reg - child + parent. Both common layouts of "ranges" are understood (16 bytes: u32 child, u32+u32 parent, u32 size;
 * 24 bytes: u64 child, u64 parent, u64 size); anything else is logged raw and no device is made. */
typedef struct { uint64_t child[4], parent[4], size[4]; int nent; int have; char rawr[100]; int n; uint64_t pa[3], sz[3]; char log[900]; size_t logn;
  uint64_t want; int found; uint64_t fpa, fsz; char fname[40], fcompat[100]; A64SocNode *coll; int ncoll, maxcoll; } DtUart;
static int dt_uart_walk(uint8_t *d, size_t n, size_t *pos, int depth, DtUart *uu) {
    DtProps p; p.n = 0;
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (p.n < 96) p.off[p.n++] = *pos;
        *pos += adv;
    }
    char nm[33] = ""; uint32_t l = 0; const uint8_t *v = dt_prop(d, &p, "name", &l, NULL);
    if (v) { size_t k = l < 32 ? l : 32; memcpy(nm, v, k); nm[k] = 0; }
    if (depth == 1 && !strcmp(nm, "arm-io")) {
        uint32_t rl = 0; const uint8_t *rv = dt_prop(d, &p, "ranges", &rl, NULL);
        if (rv) {
            for (uint32_t k = 0; k < rl && k < 48; k++) snprintf(uu->rawr + 2 * k, 3, "%02x", rv[k]);
            if (rl && rl % 24 == 0) {   /* seen in a real iPhone XS tree: 48 bytes = two entries of u64 child, u64 parent, u64 size */
                for (uint32_t k = 0; k < rl / 24 && k < 4; k++) { uint64_t q[3]; memcpy(q, rv + 24 * k, 24); uu->child[k] = q[0]; uu->parent[k] = q[1]; uu->size[k] = q[2]; uu->nent++; }
                uu->have = 1;
            } else if (rl && rl % 16 == 0) {   /* u32 child, u32+u32 parent, u32 size */
                for (uint32_t k = 0; k < rl / 16 && k < 4; k++) { uint32_t w[4]; memcpy(w, rv + 16 * k, 16); uu->child[k] = w[0]; uu->parent[k] = ((uint64_t)w[1] << 32) | w[2]; uu->size[k] = w[3]; uu->nent++; }
                uu->have = 1;
            }
        }
        uu->logn += (size_t)snprintf(uu->log + uu->logn, sizeof uu->log - uu->logn, " [arm-io ranges(%u bytes)=%s -> %d entr%s%s", rl, uu->rawr, uu->nent, uu->nent == 1 ? "y" : "ies", uu->have ? "" : ", NOT UNDERSTOOD");
        for (int k = 0; k < uu->nent; k++) uu->logn += (size_t)snprintf(uu->log + uu->logn, sizeof uu->log - uu->logn, " (child 0x%llx parent 0x%llx size 0x%llx)", (unsigned long long)uu->child[k], (unsigned long long)uu->parent[k], (unsigned long long)uu->size[k]);
        uu->logn += (size_t)snprintf(uu->log + uu->logn, sizeof uu->log - uu->logn, "]");
    }
    if (depth >= 2 && !strncmp(nm, "uart", 4)) {
        uint32_t cl = 0, rl = 0; const uint8_t *cv = dt_prop(d, &p, "compatible", &cl, NULL), *rv = dt_prop(d, &p, "reg", &rl, NULL);
        int isuart = 0; for (uint32_t k = 0; cv && k + 4 <= cl; k++) if (!memcmp(cv + k, "uart", 4)) isuart = 1;
        uint64_t ra = 0, rs = 0; int okr = 0;
        if (rv && rl == 8) { uint32_t a2[2]; memcpy(a2, rv, 8); ra = a2[0]; rs = a2[1]; okr = 1; }
        else if (rv && rl == 16) { uint64_t a2[2]; memcpy(a2, rv, 16); ra = a2[0]; rs = a2[1]; okr = 1; }
        if (uu->logn < sizeof uu->log - 200) uu->logn += (size_t)snprintf(uu->log + uu->logn, sizeof uu->log - uu->logn, " [%s compatible-uart=%d reg=%s 0x%llx/0x%llx]", nm, isuart, okr ? "ok" : "?", (unsigned long long)ra, (unsigned long long)rs);
        for (int k = 0; isuart && okr && k < uu->nent && uu->n < 3; k++)
            if (ra >= uu->child[k] && ra - uu->child[k] < uu->size[k]) { uu->pa[uu->n] = ra - uu->child[k] + uu->parent[k]; uu->sz[uu->n] = rs; uu->n++; break; }
    }
    if (depth >= 2 && ((uu->want && !uu->found) || uu->coll)) {   /* which /arm-io node's "reg" covers the wanted physical address? */
        uint32_t cl = 0, rl = 0; const uint8_t *cv = dt_prop(d, &p, "compatible", &cl, NULL), *rv = dt_prop(d, &p, "reg", &rl, NULL);
        size_t esz = (rl && rl % 16 == 0) ? 16 : 8;
        for (uint32_t o = 0; rv && o + esz <= rl && !uu->found; o += (uint32_t)esz) {
            uint64_t ra, rs; if (esz == 16) { uint64_t a2[2]; memcpy(a2, rv + o, 16); ra = a2[0]; rs = a2[1]; } else { uint32_t a2[2]; memcpy(a2, rv + o, 8); ra = a2[0]; rs = a2[1]; }
            for (int k = 0; k < uu->nent; k++) if (ra >= uu->child[k] && ra - uu->child[k] < uu->size[k]) {
                uint64_t pa = ra - uu->child[k] + uu->parent[k];
                if (uu->coll && uu->ncoll < uu->maxcoll) {   /* collect every /arm-io node with its physical range (for the stop report) */
                    A64SocNode *sn = &uu->coll[uu->ncoll++]; memset(sn, 0, sizeof *sn); snprintf(sn->name, sizeof sn->name, "%s", nm);
                    size_t cn = cl < sizeof sn->compat - 1 ? cl : sizeof sn->compat - 1; if (cv) memcpy(sn->compat, cv, cn); sn->compat[cn] = 0;
                    for (size_t z = 0; z + 1 < cn; z++) if (!sn->compat[z]) sn->compat[z] = ',';
                    sn->pa = pa; sn->size = rs;
                }
                if (uu->want && !uu->found && uu->want >= pa && uu->want - pa < rs) {
                    uu->found = 1; uu->fpa = pa; uu->fsz = rs; snprintf(uu->fname, sizeof uu->fname, "%s", nm);
                    size_t cn = cl < sizeof uu->fcompat - 1 ? cl : sizeof uu->fcompat - 1; if (cv) memcpy(uu->fcompat, cv, cn); uu->fcompat[cn] = 0;
                    for (size_t z = 0; z + 1 < cn; z++) if (!uu->fcompat[z]) uu->fcompat[z] = ',';   /* several NUL-separated strings */
                }
                break;
            }
        }
    }
    for (uint32_t i = 0; i < nc; i++) if (dt_uart_walk(d, n, pos, depth + 1, uu) < 0) return -1;
    return 0;
}
/* Returns the number of UARTs found (<= 3, addresses in pa/sz), -1 if the tree is malformed. log gets what was seen. */
int a64_dt_uarts(uint8_t *d, size_t n, uint64_t *pa, uint64_t *sz, char *log, size_t logcap) {
    DtUart *uu = calloc(1, sizeof *uu); if (!uu) return -1;
    size_t pos = 0; int r = dt_uart_walk(d, n, &pos, 0, uu);
    if (log && logcap) snprintf(log, logcap, "%s", uu->log);
    int res = r < 0 ? -1 : uu->n; for (int k = 0; k < uu->n; k++) { pa[k] = uu->pa[k]; sz[k] = uu->sz[k]; }
    free(uu); return res;
}

/* the /arm-io node whose reg range contains physical address `want`. Returns 1 found (name, compatible, base, size filled), 0 not found, -1 malformed. */
int a64_dt_find_pa(uint8_t *d, size_t n, uint64_t want, char *name, size_t ncap, char *compat, size_t ccap, uint64_t *base, uint64_t *size) {
    DtUart *uu = calloc(1, sizeof *uu); if (!uu) return -1;
    uu->want = want; size_t pos = 0; int r = dt_uart_walk(d, n, &pos, 0, uu);
    int res = r < 0 ? -1 : uu->found;
    if (res == 1) { snprintf(name, ncap, "%s", uu->fname); snprintf(compat, ccap, "%s", uu->fcompat); *base = uu->fpa; *size = uu->fsz; }
    free(uu); return res;
}

/* every /arm-io node that has a reg (name, compatible, physical base, size). Returns the count, -1 malformed. */
int a64_dt_soc_nodes(uint8_t *d, size_t n, A64SocNode *out, int max) {
    DtUart *uu = calloc(1, sizeof *uu); if (!uu) return -1;
    uu->coll = out; uu->maxcoll = max; size_t pos = 0; int r = dt_uart_walk(d, n, &pos, 0, uu);
    int res = r < 0 ? -1 : uu->ncoll; free(uu); return res;
}

/* first node called `node` (any depth): the length of property `prop` (*plen, -1 if absent) and a list "name:len" of all its properties. 1 found, 0 no such node, -1 malformed. */
typedef struct { const char *node, *prop; int found; int64_t plen; char log[2800]; size_t logn; uint8_t data[512]; size_t datan; } DtNodeInfo;
static int dt_nodeinfo_walk(uint8_t *d, size_t n, size_t *pos, int depth, DtNodeInfo *ni) {
    DtProps p; p.n = 0;
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (p.n < 96) p.off[p.n++] = *pos;
        *pos += adv;
    }
    char nm[33] = ""; uint32_t l = 0; const uint8_t *v = dt_prop(d, &p, "name", &l, NULL);
    if (v) { size_t k = l < 32 ? l : 32; memcpy(nm, v, k); nm[k] = 0; }
    if (!ni->found && !strcmp(nm, ni->node)) {
        ni->found = 1; ni->plen = -1;
        for (int i = 0; i < p.n; i++) {
            char pn[33]; memcpy(pn, d + p.off[i], 32); pn[32] = 0; uint32_t pl; memcpy(&pl, d + p.off[i] + 32, 4); pl &= 0x7FFFFFFFu;
            if (!strcmp(pn, ni->prop)) { ni->plen = pl; ni->datan = pl < sizeof ni->data ? pl : sizeof ni->data; memcpy(ni->data, d + p.off[i] + 36, ni->datan); }
            if (ni->logn < sizeof ni->log - 60) ni->logn += (size_t)snprintf(ni->log + ni->logn, sizeof ni->log - ni->logn, " %s(%u)", pn, pl);
        }
    }
    for (uint32_t i = 0; i < nc; i++) if (dt_nodeinfo_walk(d, n, pos, depth + 1, ni) < 0) return -1;
    return 0;
}
int a64_dt_node_info(uint8_t *d, size_t n, const char *node, const char *prop, int64_t *plen, char *log, size_t logcap) {
    DtNodeInfo *ni = calloc(1, sizeof *ni); if (!ni) return -1;
    ni->node = node; ni->prop = prop; size_t pos = 0; int r = dt_nodeinfo_walk(d, n, &pos, 0, ni);
    int res = r < 0 ? -1 : ni->found; if (res == 1) { *plen = ni->plen; if (log && logcap) snprintf(log, logcap, "%s", ni->log); }
    free(ni); return res;
}

/* the data of property `prop` of the first node called `node`, as hex 32-bit little-endian words (at most 128 words). Returns the property length, -1 absent/malformed, -2 no such node. */
int a64_dt_node_prop_words(uint8_t *d, size_t n, const char *node, const char *prop, char *out, size_t cap) {
    DtNodeInfo *ni = calloc(1, sizeof *ni); if (!ni) return -1;
    ni->node = node; ni->prop = prop; size_t pos = 0; int r = dt_nodeinfo_walk(d, n, &pos, 0, ni); int64_t res;
    if (r < 0) res = -1; else if (!ni->found) res = -2; else res = ni->plen;
    if (res >= 0 && out && cap) { size_t o = 0; out[0] = 0;
        for (size_t i = 0; i + 4 <= ni->datan && i < 512 && o + 12 < cap; i += 4) { uint32_t w; memcpy(&w, ni->data + i, 4); o += (size_t)snprintf(out + o, cap - o, "%s%x", i ? " " : "", w); } }
    free(ni); return (int)res;
}

/* ApplePMGR::initDriver (ApplePMGR.cpp:843) requires, for every bridge i < "#bridges", either a property "bridge-settings-<i>" in the 'pmgr' node or bit i of "optional-bridge-mask". The IPSW tree has neither bridge-settings-<i> nor a mask covering bridge 0 (log ). MODELLED fix-up: mark every bridge that has no "bridge-settings-<i>" property as optional (set its bit in the mask, in place). Returns 1 changed, 0 nothing to change, -2 node/properties missing, -1 malformed. */
typedef struct { int found, done; uint32_t nbr, oldm, newm, nmiss; } DtPmgr;
static int dt_pmgr_walk(uint8_t *d, size_t n, size_t *pos, int depth, DtPmgr *pm) {
    DtProps p; p.n = 0;
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (p.n < 96) p.off[p.n++] = *pos;
        *pos += adv;
    }
    char nm[33] = ""; uint32_t l = 0; const uint8_t *v = dt_prop(d, &p, "name", &l, NULL);
    if (v) { size_t k = l < 32 ? l : 32; memcpy(nm, v, k); nm[k] = 0; }
    if (!pm->done && !strcmp(nm, "pmgr")) {
        pm->done = 1;
        uint32_t bl = 0, ml = 0; size_t mat = 0; const uint8_t *bv = dt_prop(d, &p, "#bridges", &bl, NULL), *mv = dt_prop(d, &p, "optional-bridge-mask", &ml, &mat);
        if (bv && mv && bl == 4 && ml == 4) {
            memcpy(&pm->nbr, bv, 4); memcpy(&pm->oldm, mv, 4); pm->newm = pm->oldm; pm->found = 1;
            if (pm->nbr <= 32) for (uint32_t i = 0; i < pm->nbr; i++) {
                char key[40]; snprintf(key, sizeof key, "bridge-settings-%u", i); uint32_t kl = 0;
                if (!dt_prop(d, &p, key, &kl, NULL)) { pm->newm |= 1u << i; pm->nmiss++; }
            }
            if (pm->newm != pm->oldm) memcpy(d + mat, &pm->newm, 4);   /* mat = offset of the property DATA (see dt_prop) */
        }
    }
    for (uint32_t i = 0; i < nc; i++) if (dt_pmgr_walk(d, n, pos, depth + 1, pm) < 0) return -1;
    return 0;
}
int a64_dt_pmgr_optional_bridges(uint8_t *d, size_t n, uint32_t *nbr, uint32_t *oldm, uint32_t *newm, uint32_t *nmiss) {
    DtPmgr pm; memset(&pm, 0, sizeof pm); size_t pos = 0; if (dt_pmgr_walk(d, n, &pos, 0, &pm) < 0) return -1;
    if (!pm.found) return -2;
    *nbr = pm.nbr; *oldm = pm.oldm; *newm = pm.newm; *nmiss = pm.nmiss; return pm.newm != pm.oldm;
}

/* Third iBoot-equivalent fix-up (MODELLED): iBoot fills /chosen "random-seed" and "entropy-data" with random bytes before handing the tree over; in the
 * IPSW tree they are empty placeholders and the kernel panics "EntropyData needed %lu bytes, but got %u". Every such property that is all zero is filled
 * with bytes from the supplied generator (production: the host's OS random source). All /chosen properties are listed in the log. */
typedef struct { int (*rng)(void *, size_t); int filled; size_t filled_bytes; char log[1500]; size_t logn; } DtEnt;
static int dt_ent_walk(uint8_t *d, size_t n, size_t *pos, int depth, const char *parent, DtEnt *ee) {
    DtProps p; p.n = 0;
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (p.n < 96) p.off[p.n++] = *pos;
        *pos += adv;
    }
    char nm[33] = ""; uint32_t l = 0; const uint8_t *v = dt_prop(d, &p, "name", &l, NULL);
    if (v) { size_t k = l < 32 ? l : 32; memcpy(nm, v, k); nm[k] = 0; }
    if (depth == 1 && !strcmp(nm, "chosen")) {
        for (int i = 0; i < p.n; i++) {
            char pn[33]; memcpy(pn, d + p.off[i], 32); pn[32] = 0;
            uint32_t pl; memcpy(&pl, d + p.off[i] + 32, 4); pl &= 0x7FFFFFFFu;
            if (ee->logn < sizeof ee->log - 60) ee->logn += (size_t)snprintf(ee->log + ee->logn, sizeof ee->log - ee->logn, " %s(%u)", pn, pl);
            if ((!strcmp(pn, "random-seed") || !strcmp(pn, "entropy-data")) && pl) {
                uint8_t *dat = d + p.off[i] + 36; int zero = 1; for (uint32_t k = 0; k < pl; k++) if (dat[k]) { zero = 0; break; }
                if (zero && ee->rng && ee->rng(dat, pl) == 0) { ee->filled++; ee->filled_bytes += pl; }
            }
        }
    }
    (void)parent;
    for (uint32_t i = 0; i < nc; i++) if (dt_ent_walk(d, n, pos, depth + 1, nm, ee) < 0) return -1;
    return 0;
}
/* Returns the number of properties filled, or -1 if the tree is malformed. log receives the /chosen property list. */
int a64_dt_entropy(uint8_t *d, size_t n, int (*rng)(void *, size_t), size_t *bytes, char *log, size_t logcap) {
    DtEnt *ee = calloc(1, sizeof *ee); if (!ee) return -1;
    ee->rng = rng; size_t pos = 0; int r = dt_ent_walk(d, n, &pos, 0, "", ee);
    if (log && logcap) snprintf(log, logcap, "%s", ee->log);
    int res = r < 0 ? -1 : ee->filled; if (bytes) *bytes = ee->filled_bytes;
    free(ee); return res;
}
/* (MODELLED): add a missing uint32 property to /chosen, as iBoot would. Returns 1 added, 0 already present, -1 malformed tree / no room. */
static int dt_chosen_find(const uint8_t *d, size_t n, size_t *pos, int depth, size_t *hdr, size_t *ins) {
    if (depth > 32 || *pos + 8 > n) return -1;
    size_t node = *pos; uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    char nm[33] = "";
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (!memcmp(d + *pos, "name", 5)) { size_t k = len < 32 ? len : 32; memcpy(nm, d + *pos + 36, k); nm[k] = 0; }
        *pos += adv;
    }
    if (depth == 1 && !strcmp(nm, "chosen")) { *hdr = node; *ins = *pos; }
    for (uint32_t i = 0; i < nc; i++) if (dt_chosen_find(d, n, pos, depth + 1, hdr, ins) < 0) return -1;
    return 0;
}
int a64_dt_chosen_add_u32(uint8_t *d, size_t *n, size_t cap, const char *name, uint32_t val) {
    size_t pos = 0, hdr = 0, ins = 0;
    if (dt_chosen_find(d, *n, &pos, 0, &hdr, &ins) < 0 || !ins) return -1;
    uint32_t np; memcpy(&np, d + hdr, 4);
    size_t p = hdr + 8;
    for (uint32_t i = 0; i < np; i++) {
        uint32_t len; memcpy(&len, d + p + 32, 4); len &= 0x7FFFFFFFu;
        if (!strncmp((const char *)d + p, name, 32)) return 0;
        p += 36 + (((size_t)len + 3) & ~(size_t)3);
    }
    if (*n + 40 > cap) return -1;
    memmove(d + ins + 40, d + ins, *n - ins);
    memset(d + ins, 0, 32); strncpy((char *)d + ins, name, 31);
    uint32_t l4 = 4; memcpy(d + ins + 32, &l4, 4); memcpy(d + ins + 36, &val, 4);
    np++; memcpy(d + hdr, &np, 4);
    *n += 40; return 1;
}
/* add a zero-length property `prop` to the first node called `node` (appended after its last property), if it has none. 1 added, 0 already there, -1 no room / malformed, -2 node not found. */
typedef struct { const char *node; int found; size_t hdr, ins; } DtNodeAt;
static int dt_nodeat_walk(uint8_t *d, size_t n, size_t *pos, int depth, DtNodeAt *na) {
    if (depth > 32 || *pos + 8 > n) return -1;
    size_t hdr = *pos; uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    char nm[33] = "";
    for (uint32_t i = 0; i < np; i++) {
        if (*pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + *pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || *pos + adv > n) return -1;
        if (!strncmp((const char *)d + *pos, "name", 32)) { size_t k = len < 32 ? len : 32; memcpy(nm, d + *pos + 36, k); nm[k] = 0; }
        *pos += adv;
    }
    if (!na->found && !strcmp(nm, na->node)) { na->found = 1; na->hdr = hdr; na->ins = *pos; }
    for (uint32_t i = 0; i < nc; i++) if (dt_nodeat_walk(d, n, pos, depth + 1, na) < 0) return -1;
    return 0;
}
int a64_dt_node_add_empty_prop(uint8_t *d, size_t *n, size_t cap, const char *node, const char *prop) {
    DtNodeAt na; memset(&na, 0, sizeof na); na.node = node; size_t pos = 0;
    if (dt_nodeat_walk(d, *n, &pos, 0, &na) < 0) return -1;
    if (!na.found) return -2;
    uint32_t np; memcpy(&np, d + na.hdr, 4); size_t p = na.hdr + 8;
    for (uint32_t i = 0; i < np; i++) { uint32_t len; memcpy(&len, d + p + 32, 4); len &= 0x7FFFFFFFu; if (!strncmp((const char *)d + p, prop, 32)) return 0; p += 36 + (((size_t)len + 3) & ~(size_t)3); }
    if (*n + 36 > cap) return -1;
    memmove(d + na.ins + 36, d + na.ins, *n - na.ins);
    memset(d + na.ins, 0, 36); strncpy((char *)d + na.ins, prop, 31);   /* length field stays 0 */
    np++; memcpy(d + na.hdr, &np, 4); *n += 36; return 1;
}
/* rename property `oldp` to `newp` in the first node whose "name" is `node` (same-size field, the value stays). Used to disable one property of a real DeviceTree without deleting data. 1 renamed, 0 not found, -1 malformed. */
static int dt_ren_walk(uint8_t *d, size_t n, size_t *pos, int depth, const char *node, const char *oldp, const char *newp, int *done) {
    if (depth > 32 || *pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + *pos, 4); memcpy(&nc, d + *pos + 4, 4); *pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    char me[40] = "?"; size_t save = *pos;
    for (uint32_t i = 0; i < np; i++) { if (*pos + 36 > n) return -1; uint32_t l; memcpy(&l, d + *pos + 32, 4); l &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)l + 3) & ~(size_t)3); if (*pos + adv > n) return -1;
        if (!memcmp(d + *pos, "name\0", 5) && l < 39) { memcpy(me, d + *pos + 36, l); me[l] = 0; } *pos += adv; }
    size_t after = *pos; *pos = save;
    int all = !strcmp(node, "*");   /* node "*" = rename the property in EVERY node, *done counts them */
    if ((all || !*done) && (all || !strcmp(me, node))) for (uint32_t i = 0; i < np; i++) { uint32_t l; memcpy(&l, d + *pos + 32, 4); l &= 0x7FFFFFFFu;
        if (!strncmp((const char *)d + *pos, oldp, 32) && strlen(oldp) < 32) { memset(d + *pos, 0, 32); memcpy(d + *pos, newp, strlen(newp)); (*done)++; if (!all) break; }
        *pos += 36 + (((size_t)l + 3) & ~(size_t)3); }
    *pos = after;
    for (uint32_t i = 0; i < nc; i++) if (dt_ren_walk(d, n, pos, depth + 1, node, oldp, newp, done) < 0) return -1;
    return 0;
}
int a64_dt_prop_rename(uint8_t *d, size_t n, const char *node, const char *oldp, const char *newp) {
    if (strlen(newp) >= 32) return -1;
    size_t pos = 0; int done = 0;
    if (dt_ren_walk(d, n, &pos, 0, node, oldp, newp, &done) < 0) return -1;
    return done;
}
/* remove a whole node (with its subtree) called `node` from the flattened DeviceTree and fix the parent's child count. The node name is the "name" property. 1 removed (the first match), 0 not found, -1 malformed. Never removes the root. */
static char dt_sub_compat[64];   /* "compatible" of the node dt_sub parsed last at depth of the call (set only when nm != NULL) */
static int dt_sub(const uint8_t *d, size_t n, size_t pos, int depth, char *nm, size_t *end) {
    if (depth > 32 || pos + 8 > n) return -1;
    uint32_t np, nc; memcpy(&np, d + pos, 4); memcpy(&nc, d + pos + 4, 4); pos += 8;
    if (np > 4096 || nc > 4096) return -1;
    if (nm) { nm[0] = 0; dt_sub_compat[0] = 0; }
    for (uint32_t i = 0; i < np; i++) {
        if (pos + 36 > n) return -1;
        uint32_t len; memcpy(&len, d + pos + 32, 4); len &= 0x7FFFFFFFu;
        size_t adv = 36 + (((size_t)len + 3) & ~(size_t)3);
        if (len > n || pos + adv > n) return -1;
        if (nm && !strncmp((const char *)d + pos, "compatible", 32)) { size_t kk = len < 63 ? len : 63; memcpy(dt_sub_compat, d + pos + 36, kk); dt_sub_compat[kk] = 0; }
        if (nm && !strncmp((const char *)d + pos, "name", 32)) { size_t kk = len < 32 ? len : 32; memcpy(nm, d + pos + 36, kk); nm[kk] = 0; }
        pos += adv;
    }
    for (uint32_t i = 0; i < nc; i++) { size_t e2; if (dt_sub(d, n, pos, depth + 1, NULL, &e2) < 0) return -1; pos = e2; }
    *end = pos; return 0;
}
static int dt_rm_walk(uint8_t *d, size_t *n, size_t hdr, int depth, const char *node) {
    size_t pos; uint32_t np, nc; size_t e0;
    if (depth > 32 || dt_sub(d, *n, hdr, depth, NULL, &e0) < 0) return -1;   /* validates the whole subtree before any raw read below */
    memcpy(&np, d + hdr, 4); memcpy(&nc, d + hdr + 4, 4); pos = hdr + 8;
    for (uint32_t i = 0; i < np; i++) { uint32_t len; memcpy(&len, d + pos + 32, 4); len &= 0x7FFFFFFFu; pos += 36 + (((size_t)len + 3) & ~(size_t)3); }
    for (uint32_t i = 0; i < nc; i++) {
        char nm[40]; size_t e; if (dt_sub(d, *n, pos, depth + 1, nm, &e) < 0) return -1;
        if (!strcmp(nm, node)) { memmove(d + pos, d + e, *n - e); *n -= e - pos; nc--; memcpy(d + hdr + 4, &nc, 4); return 1; }
        int r = dt_rm_walk(d, n, pos, depth + 1, node); if (r) return r;
        pos = e;
    }
    return 0;
}
int a64_dt_node_remove(uint8_t *d, size_t *n, const char *node) { if (!node || !*node) return 0; return dt_rm_walk(d, n, 0, 0, node); }
/* remove every node (max 8, first-match-first) whose name or compatible contains `sub` (case-insensitive). Names of removed nodes are appended to `log` (comma separated). Returns the count, -1 malformed. */
static int dt_ci_has(const char *h, const char *nd) { size_t nl = strlen(nd); for (; *h; h++) { size_t i = 0; while (i < nl && h[i] && (h[i] | 0x20) == (nd[i] | 0x20)) i++; if (i == nl) return 1; } return 0; }
static int dt_rmc_walk(uint8_t *d, size_t *n, size_t hdr, int depth, const char *sub, char *rname, size_t rcap) {
    size_t pos, e0; uint32_t np, nc;
    if (depth > 32 || dt_sub(d, *n, hdr, depth, NULL, &e0) < 0) return -1;
    memcpy(&np, d + hdr, 4); memcpy(&nc, d + hdr + 4, 4); pos = hdr + 8;
    for (uint32_t i = 0; i < np; i++) { uint32_t len; memcpy(&len, d + pos + 32, 4); len &= 0x7FFFFFFFu; pos += 36 + (((size_t)len + 3) & ~(size_t)3); }
    for (uint32_t i = 0; i < nc; i++) {
        char nm[40]; size_t e; if (dt_sub(d, *n, pos, depth + 1, nm, &e) < 0) return -1;
        if (dt_ci_has(nm, sub) || dt_ci_has(dt_sub_compat, sub)) { snprintf(rname, rcap, "%s", nm); memmove(d + pos, d + e, *n - e); *n -= e - pos; nc--; memcpy(d + hdr + 4, &nc, 4); return 1; }
        int r = dt_rmc_walk(d, n, pos, depth + 1, sub, rname, rcap); if (r) return r;
        pos = e;
    }
    return 0;
}
int a64_dt_node_remove_match(uint8_t *d, size_t *n, const char *sub, char *log, size_t logcap) {
    int cnt = 0; if (log && logcap) log[0] = 0; if (!sub || !*sub) return 0;
    for (int it = 0; it < 16; it++) { char rn[40]; int r = dt_rmc_walk(d, n, 0, 0, sub, rn, sizeof rn); if (r < 0) return -1; if (!r) break; if (log && logcap) { size_t l = strlen(log); snprintf(log + l, logcap - l, "%s%s", cnt ? "," : "", rn); } cnt++; }
    return cnt;
}
/* add a property of `len` zero bytes to the first node with this name; 1 added, 0 exists, -1 no room, -2 no node. */
int a64_dt_node_add_prop(uint8_t *d, size_t *n, size_t cap, const char *node, const char *prop, const void *data, size_t len) {
    DtNodeAt na; memset(&na, 0, sizeof na); na.node = node; size_t pos = 0;
    if (dt_nodeat_walk(d, *n, &pos, 0, &na) < 0) return -1;
    if (!na.found) return -2;
    uint32_t np; memcpy(&np, d + na.hdr, 4); size_t p = na.hdr + 8;
    for (uint32_t i = 0; i < np; i++) { uint32_t l; memcpy(&l, d + p + 32, 4); l &= 0x7FFFFFFFu; if (!strncmp((const char *)d + p, prop, 32)) return 0; p += 36 + (((size_t)l + 3) & ~(size_t)3); }
    size_t add = 36 + ((len + 3) & ~(size_t)3);
    if (*n + add > cap) return -1;
    memmove(d + na.ins + add, d + na.ins, *n - na.ins);
    memset(d + na.ins, 0, add); strncpy((char *)d + na.ins, prop, 31);
    uint32_t l32 = (uint32_t)len; memcpy(d + na.ins + 32, &l32, 4); if (data && len) memcpy(d + na.ins + 36, data, len);
    np++; memcpy(d + na.hdr, &np, 4); *n += add; return 1;
}
/* call cb(name) for every property name of every node of the flattened DeviceTree; returns the count, -1 malformed. */
/* give an EXISTING zero-length property of the first node with this name `len` bytes of data (NULL = zeros). 1 filled, 0 absent or not empty, -1 no room/malformed, -2 no node. */
int a64_dt_node_fill_empty_prop(uint8_t *d, size_t *n, size_t cap, const char *node, const char *prop, const void *data, size_t len) {
    DtNodeAt na; memset(&na, 0, sizeof na); na.node = node; size_t pos = 0;
    if (dt_nodeat_walk(d, *n, &pos, 0, &na) < 0) return -1;
    if (!na.found) return -2;
    uint32_t np; memcpy(&np, d + na.hdr, 4); size_t p = na.hdr + 8;
    for (uint32_t i = 0; i < np; i++) {
        if (p + 36 > *n) return -1;
        uint32_t l; memcpy(&l, d + p + 32, 4); uint32_t flag = l & 0x80000000u; l &= 0x7FFFFFFFu;
        if (!strncmp((const char *)d + p, prop, 32)) {
            if (l != 0) return 0;
            size_t add = (len + 3) & ~(size_t)3;
            if (*n + add > cap) return -1;
            memmove(d + p + 36 + add, d + p + 36, *n - (p + 36));
            memset(d + p + 36, 0, add); if (data && len) memcpy(d + p + 36, data, len);
            uint32_t nl = (uint32_t)len | flag; memcpy(d + p + 32, &nl, 4); *n += add; return 1;
        }
        p += 36 + (((size_t)l + 3) & ~(size_t)3);
    }
    return 0;
}
int a64_dt_node_add_zero_prop(uint8_t *d, size_t *n, size_t cap, const char *node, const char *prop, size_t len) { return a64_dt_node_add_prop(d, n, cap, node, prop, NULL, len); }
/* property data of `prop` (first occurrence anywhere in the flat tree; the 32-byte name field + length 16) set to two u64.
   Used to fill /chosen/memory-map 'RAMDisk' = {physical address, size} once the final layout is known. 1 patched, 0 not found / length != 16, -1 ambiguous. */
int a64_dt_patch_u64x2(uint8_t *d, size_t n, const char *prop, uint64_t a, uint64_t b) {
    uint8_t pat[36]; memset(pat, 0, sizeof pat); strncpy((char *)pat, prop, 32); uint32_t l16 = 16; memcpy(pat + 32, &l16, 4);
    uint8_t *hit = NULL; int cnt = 0;
    for (size_t i = 0; i + 36 + 16 <= n; i += 4) if (!memcmp(d + i, pat, 36)) { if (!hit) hit = d + i; cnt++; }
    if (cnt > 1) return -1;
    if (!hit) return 0;
    memcpy(hit + 36, &a, 8); memcpy(hit + 44, &b, 8); return 1;
}
/* BuildManifest.plist (XML text, `n` bytes, no NUL needed): the <string> after the first '<key>Path</key>' that follows the first
   '<key>`key`</key>' whose value is a <dict>; copied to out. 1 found, 0 not found. */
int a64_plist_first_path(const char *p, size_t n, const char *key, char *out, size_t cap) {
    char pat[96]; snprintf(pat, sizeof pat, "<key>%s</key>", key);
    const char *e = p + n, *k = NULL; size_t pl = strlen(pat);
    /* the key also occurs as <key>K</key><string>Production</string> (policy lists); only the occurrence whose value is a <dict> is the entry */
    for (const char *q = p; q + pl <= e; q++) if (!memcmp(q, pat, pl)) {
        const char *v = q + pl; while (v < e && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')) v++;
        if (v + 6 <= e && !memcmp(v, "<dict>", 6)) { k = q; break; } }
    if (!k) return 0;
    static const char pk[] = "<key>Path</key>"; const char *pp = NULL;
    for (const char *q = k; q + sizeof pk - 1 <= e; q++) if (!memcmp(q, pk, sizeof pk - 1)) { pp = q + sizeof pk - 1; break; }
    if (!pp) return 0;
    const char *a = NULL; for (const char *q = pp; q + 8 <= e; q++) if (!memcmp(q, "<string>", 8)) { a = q + 8; break; }
    if (!a) return 0;
    const char *z = NULL; for (const char *q = a; q + 9 <= e; q++) if (!memcmp(q, "</string>", 9)) { z = q; break; }
    if (!z || (size_t)(z - a) + 1 > cap) return 0;
    memcpy(out, a, (size_t)(z - a)); out[z - a] = 0; return 1;
}
/* the <string> value that directly follows '<key>`key`</key>' (plain key/string pair, e.g. ProductVersion in BuildManifest.plist). 1 found, 0 not found/too long. */
int a64_plist_string_value(const char *p, size_t n, const char *key, char *out, size_t cap) {
    char pat[96]; snprintf(pat, sizeof pat, "<key>%s</key>", key); size_t pl = strlen(pat);
    for (size_t i = 0; i + pl <= n; i++) if (!memcmp(p + i, pat, pl)) {
        const char *v = p + i + pl, *e = p + n; while (v < e && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')) v++;
        if (v + 8 > e || memcmp(v, "<string>", 8)) continue;
        const char *a = v + 8, *z = NULL; for (const char *q = a; q + 9 <= e; q++) if (!memcmp(q, "</string>", 9)) { z = q; break; }
        if (!z || (size_t)(z - a) + 1 > cap) return 0;
        memcpy(out, a, (size_t)(z - a)); out[z - a] = 0; return 1; }
    return 0;
}
