#!/usr/bin/env python3
"""Fill the blank HFS+ "Data" template (app/src/main/cpp/hfs_blank.h) with the directory skeleton of /private/var.
Input: a header with the EMPTY template (root folder only); output: the same header with a rebuilt catalog B-tree
(index + leaf nodes), root valence, folderCount, nextCatalogID.  Usage: gen_hfs_dirs.py empty_template.h out.h"""
import re, struct, sys

NODE = 4096
CAT_OFF = 3153920            # catalog file starts at block 770 (4 KiB blocks)
TOTAL_NODES = 64

# (path, owner, group, mode) - mode without the S_IFDIR bits
ROOT, MOB, WHEEL = (0, 0), (501, 501), (0, 0)
DIRS = """
root 0 0 755
root/Library 0 0 755
root/Library/Caches 0 0 755
root/Library/Preferences 0 0 755
root/Library/Logs 0 0 755
root/Library/Keychains 0 0 755
mobile 501 501 755
mobile/Library 501 501 755
mobile/Library/Caches 501 501 755
mobile/Library/Preferences 501 501 755
mobile/Library/Logs 501 501 755
mobile/Library/Cookies 501 501 755
mobile/Library/Keyboard 501 501 755
mobile/Library/Application Support 501 501 755
mobile/Library/Caches/com.apple.mobile.installation 501 501 755
mobile/Library/Logs/CrashReporter 501 501 755
mobile/Media 501 501 755
mobile/Media/DCIM 501 501 755
mobile/Media/PhotoData 501 501 755
mobile/Media/Recordings 501 501 755
mobile/Media/Downloads 501 501 755
mobile/Containers 501 501 755
mobile/Containers/Data 501 501 755
mobile/Containers/Data/Application 501 501 755
mobile/Containers/Data/PluginKitPlugin 501 501 755
mobile/Containers/Data/InternalDaemon 501 501 755
mobile/Containers/Data/System 501 501 755
mobile/Containers/Shared 501 501 755
mobile/Containers/Shared/AppGroup 501 501 755
mobile/Containers/Shared/SystemGroup 501 501 755
mobile/Containers/Bundle 501 501 755
mobile/Containers/Bundle/Application 501 501 755
mobile/Applications 501 501 755
mobile/Documents 501 501 755
db 0 0 755
db/timezone 0 0 755
db/lockdown 0 0 755
db/diagnostics 0 0 755
db/uuidtext 0 0 755
db/dyld 0 0 755
db/mds 0 0 755
db/CoreDuet 0 0 755
db/MobileIdentityData 0 0 755
db/dhcpclient 0 0 755
db/sandbox 0 0 755
tmp 0 0 1777
tmp/MobileInternetSharing 0 0 755
log 0 0 755
log/asl 0 0 755
log/DiagnosticMessages 0 0 755
logs 0 0 755
run 0 0 755
keybags 0 0 755
empty 0 0 755
folders 0 0 755
vm 0 0 755
cache 0 0 755
networkd 0 0 755
preferences 0 0 755
wireless 0 0 755
wireless/Library 0 0 755
wireless/Library/Preferences 0 0 755
wireless/Library/Databases 0 0 755
wireless/Library/Logs 0 0 755
installd 0 0 755
installd/Library 0 0 755
installd/Library/Caches 0 0 755
installd/Library/Logs 0 0 755
MobileDevice 0 0 755
MobileSoftwareUpdate 0 0 755
Keychains 0 0 755
hardware 0 0 755
stash 0 0 755
lib 0 0 755
spool 0 0 755
mobile/Library/Fonts 501 501 755
""".strip().splitlines()

def key(parent, name):
    u = name.encode('utf-16-be')
    return struct.pack('>HIH', 6 + len(u), parent, len(u) // 2) + u
def fold(name): return name.lower().encode('utf-16-be')   # all names are ASCII
def folder_rec(cnid, valence, owner, group, mode, dates):
    return struct.pack('>hHII5IIIBBHI16s16sII', 1, 0, valence, cnid, *dates, owner, group, 0, 0, 0o040000 | mode, 0, b'\0' * 16, b'\0' * 16, 0, 0)
def thread_rec(parent, name):
    u = name.encode('utf-16-be')
    return struct.pack('>hhIH', 3, 0, parent, len(u) // 2) + u

def main(src, dst):
    s = open(src).read()
    offs = [int(x) for x in re.search(r'hfs_blank_off\[\]=\{([^}]*)\}', s).group(1).split(',')]
    pages = re.findall(r'\{([0-9,]+)\}', s.split('hfs_blank_dat[][4096]=')[1])
    pg = {o: bytearray(int(x) for x in p.split(',')) for o, p in zip(offs, pages)}
    hdr = pg[CAT_OFF]
    leaf0 = pg[CAT_OFF + NODE]
    # existing root folder record: take its dates
    n = struct.unpack('>H', leaf0[10:12])[0]
    o = [struct.unpack('>H', leaf0[NODE - 2 * (i + 1):NODE - 2 * i])[0] for i in range(n + 1)]
    r0 = bytes(leaf0[o[0]:o[1]]); klen = struct.unpack('>H', r0[:2])[0]
    rec = r0[2 + klen:]; dates = struct.unpack('>5I', rec[12:32])
    rootname = 'Data'
    cn = {'': 2}; nxt = 16; kids = {'': 0}; info = {}
    for line in DIRS:
        path, ow, gr, md = line.rsplit(' ', 3)
        parent = path.rsplit('/', 1)[0] if '/' in path else ''
        assert parent in cn, path
        cn[path] = nxt; nxt += 1; kids[path] = 0; kids[parent] += 1; info[path] = (int(ow), int(gr), int(md, 8))
    recs = []   # (sortkey, keybytes, data)
    recs.append(((1, fold(rootname)), key(1, rootname), folder_rec(2, kids[''], 0, 0, 0o755, dates)))
    recs.append(((2, b''), key(2, ''), thread_rec(1, rootname)))
    for path, c in cn.items():
        if not path: continue
        name = path.rsplit('/', 1)[-1]; parent = cn[path.rsplit('/', 1)[0] if '/' in path else '']
        ow, gr, md = info[path]
        recs.append(((parent, fold(name)), key(parent, name), folder_rec(c, kids[path], ow, gr, md, dates)))
        recs.append(((c, b''), key(c, ''), thread_rec(parent, name)))
    recs.sort(key=lambda r: r[0])
    # leaves
    leaves = []; cur = []; used = 14
    for r in recs:
        b = r[1] + r[2]
        if len(b) & 1: b += b'\0'
        if used + len(b) + 2 * (len(cur) + 2) > NODE:
            leaves.append(cur); cur = []; used = 14
        cur.append((r, b)); used += len(b)
    leaves.append(cur)
    nl = len(leaves)
    def build(kind, height, fl, bl, items):
        nd = bytearray(NODE); struct.pack_into('>IIbBHH', nd, 0, fl, bl, kind, height, len(items), 0)
        p = 14; offs2 = []
        for b in items:
            nd[p:p + len(b)] = b; offs2.append(p); p += len(b)
        offs2.append(p)
        for i, v in enumerate(offs2): struct.pack_into('>H', nd, NODE - 2 * (i + 1), v)
        return nd
    nodes = {}
    for i, lv in enumerate(leaves):
        nodes[1 + i] = build(-1, 1, (2 + i) if i + 1 < nl else 0, i if i else 0, [b for _, b in lv])
    if nl == 1: root, depth = 1, 1
    else:
        idx = []
        for i, lv in enumerate(leaves):
            k = lv[0][0][1]; b = k + struct.pack('>I', 1 + i)
            if len(b) & 1: b += b'\0'
            idx.append(b)
        assert 14 + sum(len(b) + 2 for b in idx) + 2 < NODE, 'index node overflow'
        root, depth = nl + 1, 2
        nodes[root] = build(0, 2, 0, 0, idx)
    used_nodes = 1 + len(nodes)
    assert used_nodes <= TOTAL_NODES
    # header node
    struct.pack_into('>H', hdr, 14, depth); struct.pack_into('>I', hdr, 16, root); struct.pack_into('>I', hdr, 20, len(recs))
    struct.pack_into('>I', hdr, 24, 1); struct.pack_into('>I', hdr, 28, nl); struct.pack_into('>I', hdr, 40, TOTAL_NODES - used_nodes)
    bm = 0xf8
    for i in range(used_nodes): hdr[bm + i // 8] |= 0x80 >> (i % 8)
    for i in range(nl): pass
    # volume headers
    ncnt = len(cn) - 1
    for off in (1024, 134213632 and 0):
        pass
    def patch_vh(page, at):
        struct.pack_into('>I', page, at + 36, ncnt)      # folderCount
        struct.pack_into('>I', page, at + 64, nxt)       # nextCatalogID
    patch_vh(pg[0], 1024); patch_vh(pg[134213632], 3072)
    # write pages
    out = {o: bytes(p) for o, p in pg.items() if not (CAT_OFF + NODE <= o < CAT_OFF + NODE * TOTAL_NODES)}
    out[CAT_OFF] = bytes(hdr)
    for i, nd in nodes.items(): out[CAT_OFF + NODE * i] = bytes(nd)
    ks = sorted(out)
    with open(dst, 'w') as f:
        f.write('/* MODELLED: blank 128 MiB HFS+ volume "Data" (template by mkfs.hfsplus, patched) with the directory skeleton of /private/var, built by tools/gen_hfs_dirs.py; only non-zero 4 KiB pages. */\n')
        f.write('#define HFS_BLANK_BYTES (128u*1024*1024)\n#define HFS_BLANK_NPAGES %d\n' % len(ks))
        f.write('static const unsigned hfs_blank_off[]={%s};\n' % ','.join(str(k) for k in ks))
        f.write('static const unsigned char hfs_blank_dat[][4096]={\n' + ',\n'.join('{' + ','.join(str(b) for b in out[k]) + '}' for k in ks) + '\n};\n')
    print('dirs', ncnt, 'records', len(recs), 'leaves', nl, 'nodes used', used_nodes, 'nextCNID', nxt)
main(sys.argv[1], sys.argv[2])
