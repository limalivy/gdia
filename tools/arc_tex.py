import struct, sys

ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"

def lz4_block_decompress(src, dst_size):
    dst = bytearray()
    i, n = 0, len(src)
    while i < n:
        token = src[i]; i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]; i += lit
        if i >= n:
            break
        offset = src[i] | (src[i + 1] << 8); i += 2
        mlen = token & 0x0F
        if mlen == 15:
            while True:
                b = src[i]; i += 1
                mlen += b
                if b != 255:
                    break
        mlen += 4
        start = len(dst) - offset
        for k in range(mlen):
            dst.append(dst[start + k])
    return bytes(dst[:dst_size])

f = open(ARC, "rb")
unknown, version, num_files, rec_num, rec_size, str_size, rec_offset = struct.unpack("<7i", f.read(28))
f.seek(rec_offset)
parts = [struct.unpack("<3i", f.read(12)) for _ in range(rec_num)]
f.seek(rec_offset + rec_size)
blob = f.read(str_size)
names, off = [], 0
for _ in range(num_files):
    end = blob.index(b"\x00", off)
    names.append(blob[off:end].decode("utf-8", "replace"))
    off = end + 1
f.seek(rec_offset + rec_size + str_size)
tocs = []
for _ in range(num_files):
    raw = f.read(44)
    t, offset, lc, ld, unk = struct.unpack_from("<5i", raw, 0)
    ft, = struct.unpack_from("<q", raw, 20)
    nparts, index, slen, soff = struct.unpack_from("<4i", raw, 28)
    tocs.append(dict(offset=offset, len_comp=lc, len_decomp=ld, num_parts=nparts, index=index))

def extract(i):
    t = tocs[i]
    out = bytearray()
    for p in range(t["index"], t["index"] + t["num_parts"]):
        poff, plc, pld = parts[p]
        f.seek(poff)
        raw = f.read(plc)
        if plc == pld:
            out += raw
        else:
            out += lz4_block_decompress(raw, pld)
    return bytes(out[:t["len_decomp"]])

# 找我们那件装备的贴图
target = "items/gearweapons/swords1h/a12_sword001.tex"
cands = [i for i, n in enumerate(names) if n == target]
print("精确命中:", cands)
if not cands:
    near = [(i, n) for i, n in enumerate(names) if "a12_sword" in n]
    print("近似条目:", near[:10])
    if near:
        target = near[0][1]
        cands = [near[0][0]]

if cands:
    data = extract(cands[0])
    print(f"{target}: {len(data)} 字节")
    print("前 96 字节 hex:", " ".join(f"{b:02x}" for b in data[:96]))
    print("magic ascii:", data[:4], data[:12])
