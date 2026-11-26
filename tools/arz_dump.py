import struct, sys

ARZ = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\database\database.arz"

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

f = open(ARZ, 'rb')
u0, ver, recStart, recSize, recCount, strStart, strSize = struct.unpack('<HHIIIII', f.read(24))
print(f"ver={ver} recStart={recStart} recSize={recSize} recCount={recCount} strStart={strStart} strSize={strSize}")

# 字符串表
f.seek(strStart); blob = f.read(strSize)
strings = []; off = 0
while off + 4 <= len(blob):
    cnt, = struct.unpack_from('<I', blob, off); off += 4
    if cnt > 1_000_000: break
    for _ in range(cnt):
        if off + 4 > len(blob): break
        ln, = struct.unpack_from('<I', blob, off); off += 4
        if off + ln > len(blob) or ln > 4096: off = len(blob); break
        strings.append(blob[off:off+ln].decode('utf-8', 'replace')); off += ln
print("strings:", len(strings))

# 记录表
f.seek(recStart)
recs = {}
entries = 0
while entries < recCount:
    p = f.tell()
    if p >= strStart: break
    raw = f.read(4)
    if len(raw) < 4: break
    strIdx, = struct.unpack('<I', raw)
    lnb = f.read(4)
    if len(lnb) < 4: break
    ln, = struct.unpack('<I', lnb)
    if ln > 4096: break
    typ = f.read(ln).decode('ascii', 'replace')
    tail = f.read(20)
    if len(tail) < 20: break
    offset, compSize, uncompSize = struct.unpack_from('<III', tail, 0)
    entries += 1
    if strIdx < len(strings):
        recs.setdefault(strings[strIdx], (offset, compSize, uncompSize, typ))
print("entries parsed:", entries, "records:", len(recs))

target = "records/items/gearweapons/swords1h/a12_sword001.dbr"
print("\n目标记录存在:", target in recs)
if target not in recs:
    cands = [k for k in recs if 'a12_sword001' in k or 'a12_axe2h001' in k]
    print("近似:", cands[:5])
    sys.exit()

offset, compSize, uncompSize, typ = recs[target]
print(f"offset={offset} comp={compSize} uncomp={uncompSize} type={typ}")
f.seek(offset + 24)
comp = f.read(compSize)
data = lz4(comp, uncompSize)
print("解压后:", len(data))

off = 0
shown = 0
fields = []
while off + 8 <= len(data) and shown < 400:
    t, n = struct.unpack_from('<hh', data, off)
    nameIdx, = struct.unpack_from('<I', data, off + 4)
    vals = off + 8
    if vals + n*4 > len(data): break
    name = strings[nameIdx] if nameIdx < len(strings) else f"<{nameIdx}>"
    if t == 2 and n > 0:
        si, = struct.unpack_from('<I', data, vals)
        val = strings[si] if si < len(strings) else f"<{si}>"
    elif t == 1 and n > 0:
        val = struct.unpack_from('<f', data, vals)[0]
    else:
        val = struct.unpack_from('<i', data, vals)[0] if n > 0 else None
    fields.append((name, t, val))
    if name in ('bitmap',) or 'bitmap' in name.lower():
        print("  >>> 命中:", name, t, val)
    off = vals + n*4
    shown += 1
print("字段总数(前400):", len(fields))
print("前 12 个字段:")
for x in fields[:12]: print("   ", x)
bitmaps = [x for x in fields if 'bitmap' in x[0].lower()]
print("含 bitmap 的字段:", bitmaps)
