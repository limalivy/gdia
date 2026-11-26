import struct, sys, os

ARC = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources\Items.arc"

with open(ARC, "rb") as f:
    head = f.read(28)
    unknown, version, num_files, rec_num, rec_size, str_size, rec_offset = struct.unpack("<7i", head)
    print("unknown=%d version=%d num_files=%d rec_num=%d rec_size=%d str_size=%d rec_offset=%d"
          % (unknown, version, num_files, rec_num, rec_size, str_size, rec_offset))
    print("file size =", os.path.getsize(ARC))

    # 记录（TOC）：按 iagd Record.cs 的字段顺序，44 字节/条
    f.seek(28)
    raw = f.read(num_files * 44)
    recs = []
    for i in range(num_files):
        off = i * 44
        t, offset, len_comp, len_decomp, unk = struct.unpack_from("<5i", raw, off)
        fileTime, = struct.unpack_from("<q", raw, off + 20)
        num_parts, index, str_len, str_offset = struct.unpack_from("<4i", raw, off + 28)
        recs.append((offset, len_comp, len_decomp, num_parts, index, str_len, str_offset))

    print("前 3 条记录:", recs[:3])

    # 字符串表
    f.seek(rec_offset + rec_size)
    strings = f.read(str_size)
    print("字符串表前 300 字节:", strings[:300])
    names = strings.split(b"\x00")
    names = [n for n in names if n]
    print("名字条数(按 NUL 切):", len(names))
    print("前 10 个名字:")
    for n in names[:10]:
        print("   ", n.decode("utf-8", "replace"))
    # 找找剑的贴图
    hits = [n.decode("utf-8", "replace") for n in names if b"a12_sword001" in n]
    print("包含 a12_sword001 的条目:", hits[:10])
    # 统计后缀
    from collections import Counter
    c = Counter(os.path.splitext(n.decode('utf-8','replace'))[1].lower() for n in names)
    print("后缀分布 top10:", c.most_common(10))
