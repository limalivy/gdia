"""GDIA 装备库压力测试数据生成器（只读模板、只写 %LOCALAPPDATA%\\GDIA\\items）。

做法：把库里现有的每件装备当作模板，复制成 N 份（新 id、等级在 1..100 之间铺开、
入库时间递减、seed 变化），直到总数超过目标件数。原始装备文件不动。

用法：python gdia/tools/stress_make.py [目标件数=1200]
"""
import glob
import os
import struct
import sys

STORE = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
STRS = ("baseRecord", "prefixRecord", "suffixRecord", "modifierRecord", "materiaRecord",
        "relicBonus", "enchantmentRecord", "transmuteRecord", "ascendant1", "ascendant2")


def read_str(b, p):
    n = struct.unpack_from("<H", b, p)[0]
    return b[p + 2:p + 2 + n].decode("utf-8", "replace"), p + 2 + n


def write_str(out, s):
    raw = s.encode("utf-8")
    out += struct.pack("<H", len(raw)) + raw


def read_item(path):
    b = open(path, "rb").read()
    if b[:4] != b"GDIA":
        return None
    p = 4
    ver = struct.unpack_from("<I", b, p)[0]
    p += 4
    r = {"version": ver}
    for name in ("id", "level"):
        r[name] = struct.unpack_from("<I", b, p)[0]
        p += 4
    r["timeMs"] = struct.unpack_from("<Q", b, p)[0]
    p += 8
    for name in ("itemId", "seed", "relicSeed", "enchantmentLevel", "enchantmentSeed", "var1"):
        r[name] = struct.unpack_from("<I", b, p)[0]
        p += 4
    r["velocity"] = struct.unpack_from("<III", b, p)
    p += 12
    for name in ("owner", "unknownDropData", "stackSize", "seedRerolls", "affixRerolls",
                 "unknownFoa1", "unknownFoa2"):
        r[name] = struct.unpack_from("<I", b, p)[0]
        p += 4
    for name in STRS:
        r[name], p = read_str(b, p)
    lines = []
    if ver >= 3:
        n = struct.unpack_from("<I", b, p)[0]
        p += 4
        for _ in range(min(n, 400)):
            cls = struct.unpack_from("<I", b, p)[0]
            p += 4
            text, p = read_str(b, p)
            lines.append((cls, text))
    r["lines"] = lines
    r["bitmapName"] = read_str(b, p)[0] if ver >= 4 else ""
    return r


def write_item(r):
    out = bytearray(b"GDIA")
    out += struct.pack("<I", 4)
    out += struct.pack("<I", r["id"])
    out += struct.pack("<I", r["level"])
    out += struct.pack("<Q", r["timeMs"])
    for name in ("itemId", "seed", "relicSeed", "enchantmentLevel", "enchantmentSeed", "var1"):
        out += struct.pack("<I", r[name])
    out += struct.pack("<III", *r["velocity"])
    for name in ("owner", "unknownDropData", "stackSize", "seedRerolls", "affixRerolls",
                 "unknownFoa1", "unknownFoa2"):
        out += struct.pack("<I", r[name])
    for name in STRS:
        write_str(out, r[name])
    out += struct.pack("<I", len(r["lines"]))
    for cls, text in r["lines"]:
        out += struct.pack("<I", cls)
        write_str(out, text)
    write_str(out, r["bitmapName"])
    path = os.path.join(STORE, "%05u.gdi" % r["id"])
    open(path, "wb").write(out)


def main():
    target = int(sys.argv[1]) if len(sys.argv) > 1 else 1200
    files = sorted(glob.glob(os.path.join(STORE, "*.gdi")))
    templates = [read_item(f) for f in files]
    templates = [t for t in templates if t]
    if not templates:
        print("库里没有模板装备，先往共享仓库里放几件")
        return 1
    for t in templates:
        print("模板 id=%-5u lv=%-3u lines=%-3d name=%s" %
              (t["id"], t["level"], len(t["lines"]), t["baseRecord"]))
    next_id = max(t["id"] for t in templates) + 1
    made = 0
    i = 0
    while len(templates) + made < target:
        t = dict(templates[i % len(templates)])
        t["id"] = next_id
        next_id += 1
        # 等级在 1..100 铺开，时间戳递减（让"最近入库"排序有区分度）
        t["level"] = 1 + (i * 37) % 100
        t["timeMs"] = 1700000000000 - i * 60000
        t["seed"] = (t["seed"] * 1103515245 + 12345) & 0xFFFFFFFF
        t["itemId"] = (t["itemId"] + i) & 0xFFFFFFFF
        t["lines"] = list(t["lines"])
        write_item(t)
        made += 1
        i += 1
    print("已生成 %d 件，总数 %d" % (made, len(templates) + made))
    return 0


if __name__ == "__main__":
    sys.exit(main())
