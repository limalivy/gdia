#!/usr/bin/env python3
# 一次性迁移：把旧的 items\<id>.gdi 转成 items.gsv + items.desc.db（格式见 gdia/docs/store-format.md）。
# 旧目录原样保留，确认新库能用后再手动删。
#
#   python gdia\tools\migrate_gdi.py --dry-run
#   python gdia\tools\migrate_gdi.py
import argparse
import glob
import os
import sqlite3
import struct
import sys
import zlib

MAGIC = b"GDIASV01"
VERSION = 1
BLOCK = 2048
HEADER = 64
MAXSTR = 128
GAME_DEFAULT = r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn"


# ---------------------------------------------------------------- 旧 .gdi
def read_gdi(path):
    d = open(path, "rb").read()
    if len(d) < 16 or d[:4] != b"GDIA":
        raise ValueError("magic 不对")
    o = 4
    ver = struct.unpack_from("<I", d, o)[0]
    o += 4
    if not (2 <= ver <= 4):
        raise ValueError("版本 %d 不支持" % ver)
    r = {"_ver": ver}
    r["id"] = struct.unpack_from("<I", d, o)[0]; o += 4
    r["level"] = struct.unpack_from("<I", d, o)[0]; o += 4
    r["timeMs"] = struct.unpack_from("<Q", d, o)[0]; o += 8
    for k in ("itemId", "seed", "relicSeed", "enchantmentLevel", "enchantmentSeed", "var1"):
        r[k] = struct.unpack_from("<I", d, o)[0]; o += 4
    r["velocity"] = struct.unpack_from("<3I", d, o); o += 12
    for k in ("owner", "unknownDropData", "stackSize", "seedRerolls", "affixRerolls",
              "unknownFoa1", "unknownFoa2"):
        r[k] = struct.unpack_from("<I", d, o)[0]; o += 4

    def rdstr():
        nonlocal o
        n = struct.unpack_from("<H", d, o)[0]; o += 2
        s = d[o:o + n]; o += n
        return s.decode("utf-8", "replace")

    for k in ("baseRecord", "prefixRecord", "suffixRecord", "modifierRecord", "materiaRecord",
              "relicBonus", "enchantmentRecord", "transmuteRecord", "ascendant1", "ascendant2"):
        r[k] = rdstr()
    lines = []
    if ver >= 3:
        cnt = struct.unpack_from("<I", d, o)[0]; o += 4
        for _ in range(min(cnt, 400)):
            cls = struct.unpack_from("<I", d, o)[0]; o += 4
            lines.append((cls, rdstr()))
    r["lines"] = lines
    r["bitmapName"] = rdstr() if ver >= 4 else ""
    r["name"] = ""
    for cls, text in lines:            # 和 C++ 侧 isNameClass 一致
        if (2 <= cls <= 6) or cls in (9, 0xD):
            r["name"] = text
            break
    return r


# ---------------------------------------------------------------- items.gsv
def put32(v, x):
    v += struct.pack("<I", x & 0xFFFFFFFF)


def put64(v, x):
    v += struct.pack("<Q", x & 0xFFFFFFFFFFFFFFFF)


def putstr(buf, s):
    b = s.encode("utf-8")
    if len(b) > MAXSTR:
        raise ValueError("字段超长 %d > %d: %s" % (len(b), MAXSTR, s[:40]))
    buf.append(len(b))
    buf += b


def encode_payload(it):
    p = bytearray()
    put32(p, it["id"])
    put32(p, 1 if it.get("hardcore") else 0)
    for k in ("seed", "seedRerolls", "affixRerolls", "relicSeed", "enchantmentSeed",
              "enchantmentLevel", "var1", "stackSize", "materiaCombines", "prefixRarity"):
        put32(p, it.get(k, 0))
    put64(p, it["timeMs"])
    put32(p, 0)
    put32(p, 0)
    for k in ("baseRecord", "prefixRecord", "suffixRecord", "modifierRecord", "materiaRecord",
              "relicBonus", "enchantmentRecord", "transmuteRecord", "ascendant1", "ascendant2"):
        putstr(p, it.get(k, ""))
    putstr(p, it.get("mod", ""))
    putstr(p, it.get("cloudId", ""))
    return bytes(p)


def make_block(it):
    payload = encode_payload(it)
    if len(payload) > BLOCK - 12:
        raise ValueError("payload %d 超出一块" % len(payload))
    blk = bytearray(BLOCK)
    struct.pack_into("<I", blk, 0, 1)              # state = 占用
    struct.pack_into("<I", blk, 4, len(payload))
    blk[12:12 + len(payload)] = payload
    struct.pack_into("<I", blk, 8, zlib.crc32(bytes(blk)) & 0xFFFFFFFF)
    return bytes(blk)


def write_gsv(path, items):
    buf = bytearray()
    buf += MAGIC
    put32(buf, VERSION)
    put32(buf, BLOCK)
    put32(buf, len(items))
    put32(buf, zlib.crc32(bytes(buf[:20])) & 0xFFFFFFFF)   # headerCrc（覆盖 0..19）
    put64(buf, 0)                                          # createTimeMs
    buf += bytes(32)
    assert len(buf) == HEADER
    for it in items:
        buf += make_block(it)
    open(path, "wb").write(buf)


# ---------------------------------------------------------------- 数据指纹（必须和 C++ 侧一致）
def filetime_of(path):
    try:
        st = os.stat(path)
    except OSError:
        return 0
    return 0 if st.st_size == 0 and st.st_mtime_ns == 0 else (st.st_mtime_ns // 100 + 116444736000000000)


def build_stamp(root):
    if not os.path.isdir(root):
        return ""
    rels = ["database\\database.arz", "gdx1\\database\\GDX1.arz", "gdx2\\database\\GDX2.arz",
            "gdx3\\database\\GDX3.arz", "survivalmode1\\database\\SurvivalMode1.arz",
            "survivalmode2\\database\\SurvivalMode2.arz", "survivalmode3\\database\\SurvivalMode3.arz"]
    for p in glob.glob(os.path.join(root, "resources", "Text_*.arc")):
        rels.append("resources\\" + os.path.basename(p))
    for d in glob.glob(os.path.join(root, "mods", "*")):
        if not os.path.isdir(d):
            continue
        name = os.path.basename(d)
        for p in glob.glob(os.path.join(d, "database", "*.arz")):
            rels.append("mods\\%s\\database\\%s" % (name, os.path.basename(p)))
        for p in glob.glob(os.path.join(d, "resources", "Text_*.arc")):
            rels.append("mods\\%s\\resources\\%s" % (name, os.path.basename(p)))
    rels.append("x64\\Game.dll")
    rels.append("x64\\Engine.dll")

    out = []
    for rel in sorted(set(rels)):
        full = os.path.join(root, rel)
        size = os.path.getsize(full) if os.path.isfile(full) else 0
        out.append("%s|%d|%d\n" % (rel, size, filetime_of(full) if size else 0))
    return "".join(out)


# ---------------------------------------------------------------- 描述库
def write_desc(path, items, stamp):
    tmp = path + ".tmp"
    if os.path.exists(tmp):
        os.remove(tmp)
    db = sqlite3.connect(tmp)
    db.execute("PRAGMA journal_mode=OFF")
    db.execute("PRAGMA synchronous=OFF")
    db.execute("CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT)")
    db.execute("CREATE TABLE item_desc(id INTEGER PRIMARY KEY, name TEXT, rarity INTEGER, "
               "level_req INTEGER, bitmap TEXT)")
    db.execute("CREATE TABLE item_line(item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT, "
               "PRIMARY KEY(item_id, ord))")
    with db:
        for it in items:
            db.execute("INSERT INTO item_desc VALUES(?,?,?,?,?)",
                       (it["id"], it["name"], 0, it["level"], it["bitmapName"]))
            for i, (cls, text) in enumerate(it["lines"]):
                db.execute("INSERT INTO item_line VALUES(?,?,?,?)", (it["id"], i, cls, text))
        db.execute("INSERT INTO meta VALUES('schema','1')")
        db.execute("INSERT INTO meta VALUES('data_stamp',?)", (stamp,))
    db.close()
    os.replace(tmp, path)


# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--store", default=os.path.join(os.environ["LOCALAPPDATA"], "GDIA"),
                    help="GDIA 数据目录（默认 %%LOCALAPPDATA%%\\GDIA）")
    ap.add_argument("--game-dir", default=GAME_DEFAULT)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--force", action="store_true", help="允许覆盖已存在的 items.gsv")
    args = ap.parse_args()

    src = os.path.join(args.store, "items")
    files = sorted(glob.glob(os.path.join(src, "*.gdi")))
    if not files:
        print("没有找到 .gdi 文件：%s" % src)
        return 1

    items, bad = [], 0
    for p in files:
        try:
            items.append(read_gdi(p))
        except Exception as e:
            bad += 1
            print("跳过 %s：%s" % (os.path.basename(p), e))
    items.sort(key=lambda x: x["id"])
    print("解析 %d 件（失败 %d）" % (len(items), bad))

    gsv = os.path.join(args.store, "items.gsv")
    desc = os.path.join(args.store, "items.desc.db")
    if os.path.exists(gsv) and not args.force:
        print("已存在 %s；确认要覆盖请加 --force" % gsv)
        return 1

    stamp = build_stamp(args.game_dir)
    if not stamp:
        print("警告：找不到游戏目录 %s，数据指纹留空（进游戏后点一次刷新缓存即可）" % args.game_dir)

    if args.dry_run:
        approx = HEADER + len(items) * BLOCK
        print("将写入 %s：%d 件，约 %.2f MB" % (gsv, len(items), approx / 1048576))
        print("将写入 %s：%d 条文本行" % (desc, sum(len(i["lines"]) for i in items)))
        print("数据指纹 %d 项" % stamp.count("\n"))
        return 0

    write_gsv(gsv, items)
    write_desc(desc, items, stamp)
    print("已写入 %s（%.2f MB）" % (gsv, os.path.getsize(gsv) / 1048576))
    print("已写入 %s（%.2f MB）" % (desc, os.path.getsize(desc) / 1048576))
    print("旧目录保持原样：%s" % src)
    return 0


if __name__ == "__main__":
    sys.exit(main())
