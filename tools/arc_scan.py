import struct, os, sys

ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"

f = open(ARC, "rb")
unknown, version, num_files, rec_num, rec_size, str_size, rec_offset = struct.unpack("<7i", f.read(28))
print(f"version={version} num_files={num_files} rec_num={rec_num} rec_size={rec_size} str_size={str_size} rec_offset={rec_offset}")

# parts
f.seek(rec_offset)
parts = [struct.unpack("<3i", f.read(12)) for _ in range(rec_num)]

# strings
f.seek(rec_offset + rec_size)
blob = f.read(str_size)
names = []
off = 0
for _ in range(num_files):
    end = blob.index(b"\x00", off)
    names.append(blob[off:end].decode("utf-8", "replace"))
    off = end + 1
print("names:", len(names), "first:", names[0])

# TOC
f.seek(rec_offset + rec_size + str_size)
tocs = []
for _ in range(num_files):
    raw = f.read(44)
    t, offset, lc, ld, unk = struct.unpack_from("<5i", raw, 0)
    ft, = struct.unpack_from("<q", raw, 20)
    nparts, index, slen, soff = struct.unpack_from("<4i", raw, 28)
    tocs.append(dict(type=t, offset=offset, len_comp=lc, len_decomp=ld,
                     num_parts=nparts, index=index, str_len=slen, str_offset=soff))
print("toc[0]:", tocs[0], " name:", names[0])

# 统计压缩情况
comp = sum(1 for t in tocs if t["len_comp"] != t["len_decomp"] and t["len_decomp"] > 0)
print("有压缩(comp!=decomp)的条目:", comp, "/", len(tocs))

# 找剑
hits = [n for n in names if "sword" in n.lower() and n.endswith(".tex")]
print("含 sword 的 tex:", len(hits))
for h in hits[:8]:
    print("   ", h)
