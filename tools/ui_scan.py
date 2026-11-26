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

def names(path):
    f=open(path,'rb'); head=f.read(28)
    u,v,nf,rn,rs,ss,ro=struct.unpack('<7i',head)
    f.seek(ro+rs); blob=f.read(ss)
    out=[]; off=0
    for _ in range(nf):
        e=blob.find(b'\x00',off)
        if e<0: break
        out.append(blob[off:e].decode('utf-8','replace')); off=e+1
    return f,out,blob

out = io.open(r"G:\workspace\aigdn\gdia\tools\ui_text.txt","w",encoding="utf-8")
for arc in [os.path.join(BASE,"resources","Text_EN.arc"), os.path.join(BASE,"gdx3","resources","Text_EN.arc")]:
    if not os.path.exists(arc): continue
    f,ns,blob = names(arc)
    hit = [n for n in ns if 'ui' in n.lower() and n.lower().endswith('.txt')]
    out.write("== %s : %d 个文件, 候选 %s\n" % (os.path.basename(arc), len(ns), hit[:5]))
    for name in hit[:6]:
        idx = ns.index(name)
        # 读 TOC 取数据（这里只打印名字，正文太大）
        out.write("   %s\n" % name)
out.close()
print("ok")
