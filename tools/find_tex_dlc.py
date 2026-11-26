import struct, glob, os
BASE = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn"
def names_of(path):
    try:
        f=open(path,'rb'); head=f.read(28)
        u,v,nf,rn,rs,ss,ro=struct.unpack('<7i',head)
        if v!=3 or nf<=0 or ss<=0 or ss>50_000_000: return []
        f.seek(ro+rs); blob=f.read(ss)
        out=[]; off=0
        for _ in range(nf):
            e=blob.find(b'\x00',off)
            if e<0: break
            out.append(blob[off:e].decode('utf-8','replace')); off=e+1
        return out
    except Exception: return []
targets = ['a12_sword001.tex','a12_axe2h001.tex','b001_sword.tex']
for arc in sorted(glob.glob(os.path.join(BASE,'resources','*.arc')) + glob.glob(os.path.join(BASE,'gdx*','resources','*.arc'))):
    ns = names_of(arc)
    hits = [n for n in ns if any(t in n for t in targets)]
    if hits:
        print(os.path.relpath(arc, BASE), len(ns))
        for h in hits: print("    ", h)
