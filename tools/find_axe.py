import struct
ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"
f = open(ARC,'rb')
u,v,nf,rn,rs,ss,ro = struct.unpack('<7i', f.read(28))
f.seek(ro+rs); blob=f.read(ss)
names=[]; off=0
for _ in range(nf):
    e=blob.index(b'\x00',off); names.append(blob[off:e].decode('utf-8','replace')); off=e+1
for kw in ('a12_axe2h','axe2h001','melee2h/bitmaps/a12'):
    hits=[n for n in names if kw in n]
    print(f"== {kw}: {len(hits)}")
    for h in hits[:10]: print("   ", h)
