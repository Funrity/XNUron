import sys,zipfile,struct,plistlib,re
z=zipfile.ZipFile('ipsw.zip')
big=sorted(z.infolist(),key=lambda i:-i.file_size)[:12]
for i in big: print("%12d %12d %s comp=%d"%(i.file_size,i.compress_size,i.filename,i.compress_type))
bm=plistlib.loads(z.read('BuildManifest.plist'))
for b in bm['BuildIdentities'][:2]:
    print('identity',b.get('Info',{}).get('Variant'),b['Info'].get('DeviceClass'))
    for k,v in b['Manifest'].items():
        if 'Info' in v and v['Info'].get('Path','').endswith('.dmg') or k in('OS','RestoreRamDisk','StaticTrustCache','RestoreTrustCache'):
            print('  ',k,v.get('Info',{}).get('Path'))
for i in big:
    if i.filename.endswith('.dmg') and i.file_size>1e9:
        with z.open(i) as f:
            print('==',i.filename); h=f.read(4096); print(h[:16].hex(), h[:8])
        break
# trailer: need seek; zipfile stored? read via extraction of tail
name=[i for i in big if i.filename.endswith('.dmg')][0]
print('largest dmg',name.filename,name.file_size)
with z.open(name) as f:
    f.seek(name.file_size-512) if name.compress_type==0 else None
    t=f.read(512) if name.compress_type==0 else b''
    if t[:4]==b'koly':
        v=struct.unpack('>4sIIIQQQQII',t[:56]); print('koly',v[1:3],'xmloff',v[7:9] if False else '')
        xo,xl=struct.unpack('>QQ',t[216:232]); print('xml',xo,xl)
        f.seek(xo); x=plistlib.loads(f.read(xl)); 
        for b in x['resource-fork']['blkx']: print(b['Name'],b['ID'])
    else: print('compressed zip entry or no koly', name.compress_type)

import subprocess,os
n=name
lho=n.header_offset; f=open('ipsw.zip','rb'); f.seek(lho); h=f.read(30); import struct as S
data=lho+30+S.unpack('<H',h[26:28])[0]+S.unpack('<H',h[28:30])[0]
print('dmg data offset',data,'size',n.file_size)
r=subprocess.run(['gcc','-O2','-Iapp/src/main/cpp','-o','dmg_cli','tools/dmg_cli.c','app/src/main/cpp/dmg.c','app/src/main/cpp/lzfse/lzfse_decode.c','app/src/main/cpp/lzfse/lzfse_decode_base.c','app/src/main/cpp/lzfse/lzfse_fse.c','app/src/main/cpp/lzfse/lzvn_decode_base.c','-lz'],capture_output=True,text=True); print(r.stderr[-800:])
print(subprocess.run(['./dmg_cli','ipsw.zip',str(data),str(n.file_size)],capture_output=True,text=True).stdout)
