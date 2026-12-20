"""从只读旧版模板向全新临时目录生成合成压力库。"""

import argparse
import os
from pathlib import Path
import struct
import sys
import tempfile

from migrate_gdi import read_gdi

STRS = ("baseRecord", "prefixRecord", "suffixRecord", "modifierRecord", "materiaRecord",
        "relicBonus", "enchantmentRecord", "transmuteRecord", "ascendant1", "ascendant2")


def write_str(out, s):
    raw = s.encode("utf-8")
    out += struct.pack("<H", len(raw)) + raw


def write_item(r, directory):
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
    with (directory / ("%05u.gdi" % r["id"])).open("xb") as output:
        output.write(out)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("target", nargs="?", type=int, default=1200)
    parser.add_argument("--store", type=Path, default=Path(os.environ["LOCALAPPDATA"]) / "GDIA")
    args = parser.parse_args()
    target = args.target
    if not 1 <= target <= 500000:
        parser.error("件数应在 1 到 500000 之间")
    try:
        templates = [read_gdi(p) for p in sorted((args.store / "items").glob("*.gdi"))]
    except (OSError, ValueError, struct.error) as error:
        parser.error(str(error))
    if not templates:
        print("库里没有模板装备，先往共享仓库里放几件")
        return 1
    if len({t["id"] for t in templates}) != len(templates):
        parser.error("重复的模板编号")
    root = Path(tempfile.mkdtemp(prefix="gdib-stress-"))
    with tempfile.TemporaryDirectory(dir=root) as work:
        for i in range(target):
            t = dict(templates[i % len(templates)])
            t["id"] = i + 1
            # 等级在 1..100 铺开，时间戳递减（让"最近入库"排序有区分度）
            t["level"] = 1 + (i * 37) % 100
            t["timeMs"] = 1700000000000 - i * 60000
            t["seed"] = (t["seed"] * 1103515245 + 12345) & 0xFFFFFFFF
            t["itemId"] = (t["itemId"] + i) & 0xFFFFFFFF
            write_item(t, Path(work))
        Path(work).rename(root / "items")
    print("已在 %s 生成 %d 件压力数据" % (root, target))
    return 0


if __name__ == "__main__":
    sys.exit(main())
