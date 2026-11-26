import struct, os, io
BASE = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn"

def lz4(src, n):
    dst=bytearray(); i=0; L=len(src)
    while i<L:
        t=src[i]; i+=1
        lit=t>>4
        if lit==15:
            while True:
                b=src[i]; i+=1; lit+=b
                if b!=255: break
        dst+=src[i:i+lit]; i+=lit
        if i>=L: break
        off=src[i]|(src[i+1]<<8); i+=2
        ml=t&15
        if ml==15:
            while True:
                b=src[i]; i+=1; ml+=b
                if b!=255: break
        ml+=4
        s=len(dst)-off
        for k in range(ml): dst.append(dst[s+k])
    return bytes(dst[:n])

def extract(path, want):
    f=open(path,'rb'); head=f.read(28)
    u,v,nf,rn,rs,ss,ro=struct.unpack('<7i',head)
    f.seek(ro); parts=[struct.unpack('<III', f.read(12)) for _ in range(rn)]
    f.seek(ro+rs); blob=f.read(ss)
    names=[]; off=0
    for _ in range(nf):
        e=blob.find(b'\x00',off)
        names.append(blob[off:e].decode('utf-8','replace')); off=e+1
    f.seek(ro+rs+ss)
    tocs=[struct.unpack('<11I', f.read(44)) for _ in range(nf)]
    if want not in names: return None
    i=names.index(want)
    t=tocs[i]
    offset, comp, decomp = t[1], t[2], t[3]
    nparts, start = t[7], t[8]
    out=bytearray()
    for p in range(start, start+nparts):
        po, pc, pd = parts[p]
        f.seek(po); raw=f.read(pc)
        out += raw if pc==pd else lz4(raw, pd)
    return bytes(out[:decomp])

res = io.open(r"G:\workspace\aigdn\gdia\tools\ui_text2.txt","w",encoding="utf-8")
for arc in [os.path.join(BASE,"resources","Text_EN.arc")]:
    for name in ["tags_ui.txt"]:
        data = extract(arc, name)
        if not data:
            res.write("取不到 %s\n" % name); continue
        txt = data.decode("utf-8","replace")
        res.write("=== %s 共 %d 字符 ===\n" % (name, len(txt)))
        for line in txt.splitlines():
            low = line.lower()
            if any(k in low for k in ["fullscreen","borderless","windowed","window mode","screenmode"]):
                res.write(line.strip() + "\n")
res.close()
print("ok")
