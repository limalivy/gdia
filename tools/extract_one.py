import struct
ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"
def lz4(src, n):
    dst = bytearray(); i = 0; L = len(src)
    while i < L:
        t = src[i]; i += 1
        lit = t >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1; lit += b
                if b != 255: break
        dst += src[i:i+lit]; i += lit
        if i >= L: break
        off = src[i] | (src[i+1] << 8); i += 2
        ml = t & 15
        if ml == 15:
            while True:
                b = src[i]; i += 1; ml += b
                if b != 255: break
        ml += 4
        s = len(dst) - off
        for k in range(ml): dst.append(dst[s+k])
    return bytes(dst[:n])
f = open(ARC,'rb')
u,v,nf,rn,rs,ss,ro = struct.unpack('<7i', f.read(28))
f.seek(ro); parts=[struct.unpack('<3i', f.read(12)) for _ in range(rn)]
f.seek(ro+rs); blob=f.read(ss)
names=[]; off=0
for _ in range(nf):
    e=blob.index(b'\x00',off); names.append(blob[off:e].decode('utf-8','replace')); off=e+1
f.seek(ro+rs+ss); tocs=[]
for _ in range(nf):
    raw=f.read(44); t,o,lc,ld,uk=struct.unpack_from('<5i',raw,0)
    ft,=struct.unpack_from('<q',raw,20); np,ix,sl,so=struct.unpack_from('<4i',raw,28)
    tocs.append((o,lc,ld,np,ix))
target='gearweapons/swords1h/bitmaps/a00_sword001.tex'
i=names.index(target)
o,lc,ld,np,ix=tocs[i]
out=bytearray()
for p in range(ix,ix+np):
    po,plc,pld=parts[p]
    f.seek(po); raw=f.read(plc)
    out += raw if plc==pld else lz4(raw,pld)
data=bytes(out[:ld])
print(f'{target}: {len(data)} 字节')
print('前 128 字节 hex:', ' '.join(f'{b:02x}' for b in data[:128]))
print('前 16 字节 ascii:', data[:16])
open(r'G:\workspace\aigdn\gdia\tools\a00_sword001.tex','wb').write(data)

