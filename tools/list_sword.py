import struct
ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"
f = open(ARC,'rb')
u,v,nf,rn,rs,ss,ro = struct.unpack('<7i', f.read(28))
f.seek(ro+rs); blob=f.read(ss)
names=[]; off=0
for _ in range(nf):
    e=blob.index(b'\x00',off); names.append(blob[off:e].decode('utf-8','replace')); off=e+1
hits=[n for n in names if 'sword001' in n]
print('sword001 全部条目:', len(hits))
for h in hits: print('   ', h)
print()
print('a12_ 相关:', [n for n in names if 'a12_' in n and 'sword' in n])
