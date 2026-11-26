import struct, os, glob, sys

RES = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\resources"

def names_of(path):
    try:
        with open(path, "rb") as f:
            head = f.read(28)
            if len(head) < 28:
                return []
            unknown, version, num_files, rec_num, rec_size, str_size, rec_offset = struct.unpack("<7i", head)
            if version != 3 or num_files <= 0 or str_size <= 0 or str_size > 50_000_000:
                return []
            f.seek(rec_offset + rec_size)
            blob = f.read(str_size)
            out, off = [], 0
            for _ in range(num_files):
                end = blob.find(b"\x00", off)
                if end < 0:
                    break
                out.append(blob[off:end].decode("utf-8", "replace"))
                off = end + 1
            return out
    except Exception as e:
        return []

needles = ["a12_sword", "sword001"]
for arc in sorted(glob.glob(os.path.join(RES, "*.arc"))):
    ns = names_of(arc)
    hits = [n for n in ns if any(k in n.lower() for k in needles)]
    print(f"{os.path.basename(arc):22s} 条目 {len(ns):6d}  命中 {len(hits)}")
    for h in hits[:6]:
        print("      ", h)
