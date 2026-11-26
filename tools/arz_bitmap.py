import struct, glob, os, sys

BASE = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn"
TARGETS = [
    "records/items/gearweapons/melee2h/a12_axe2h001.dbr",
    "records/items/gearweapons/swords1h/a12_sword001.dbr",
    "records/items/gearweapons/swords1h/b001f_sword.dbr",
]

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

def load(path):
    f = open(path, 'rb')
    u0, ver, recStart, recSize, recCount, strStart, strSize = struct.unpack('<HHIIIII', f.read(24))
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
    recs = {}
    f.seek(recStart)
    for _ in range(recCount):
        raw = f.read(4)
        if len(raw) < 4: break
        strIdx, = struct.unpack('<I', raw)
        ln, = struct.unpack('<I', f.read(4))
        f.read(ln)
        tail = f.read(20)
        if len(tail) < 20: break
        offset, compSize, uncompSize = struct.unpack_from('<III', tail, 0)
        if strIdx < len(strings):
            recs.setdefault(strings[strIdx], (offset, compSize, uncompSize))
    return f, strings, recs

for arz in sorted(glob.glob(os.path.join(BASE, 'database', '*.arz')) +
                  glob.glob(os.path.join(BASE, 'gdx*', 'database', '*.arz'))):
    f, strings, recs = load(arz)
    hits = [t for t in TARGETS if t in recs]
    print(f"{os.path.basename(arz):16s} 记录 {len(recs):6d}  命中 {len(hits)}")
    for t in hits:
        offset, comp, uncomp = recs[t]
        f.seek(offset + 24)
        data = lz4(f.read(comp), uncomp)
        off = 0
        bitmap = None
        while off + 8 <= len(data):
            ty, n = struct.unpack_from('<hh', data, off)
            nameIdx, = struct.unpack_from('<I', data, off + 4)
            vals = off + 8
            if vals + n * 4 > len(data): break
            name = strings[nameIdx] if nameIdx < len(strings) else '?'
            if name == 'bitmap' and ty == 2 and n > 0:
                si, = struct.unpack_from('<I', data, vals)
                bitmap = strings[si] if si < len(strings) else '?'
            off = vals + n * 4
        print(f"    {t}\n        bitmap = {bitmap}")
    f.close()
