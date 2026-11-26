import struct
ARZ = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\database\database.arz"
f=open(ARZ,'rb'); u0,ver,recStart,recSize,recCount,strStart,strSize=struct.unpack('<HHIIIII', f.read(24))
f.seek(strStart); blob=f.read(strSize)
strings=[]; off=0
while off+4<=len(blob):
    cnt,=struct.unpack_from('<I',blob,off); off+=4
    if cnt>1_000_000: break
    for _ in range(cnt):
        if off+4>len(blob): break
        ln,=struct.unpack_from('<I',blob,off); off+=4
        if off+ln>len(blob) or ln>4096: off=len(blob); break
        strings.append(blob[off:off+ln].decode('utf-8','replace')); off+=ln
recs=[]; f.seek(recStart); n=0
while n<recCount:
    raw=f.read(4)
    if len(raw)<4: break
    strIdx,=struct.unpack('<I',raw)
    ln,=struct.unpack('<I',f.read(4)); f.read(ln); f.read(20)
    if strIdx<len(strings): recs.append(strings[strIdx])
    n+=1
print("总数:", len(recs))
items=[r for r in recs if r.startswith('records/items/')]
print("records/items/:", len(items))
print("样例:"); 
for r in items[:8]: print("   ", r)
print("含 sword:", len([r for r in recs if 'sword' in r]))
print(" sword 样例:")
for r in [x for x in recs if 'sword' in x][:8]: print("   ", r)
