"""把 PE 导出表导出成 `rva 修饰名` 文本。

维护用：游戏更新后对新 DLL 重新生成一份，和旧表对比就能找出缺失/改名的符号。
用法：
    python tools/dump_exports.py "<GD>\\x64\\Game.dll" > research/game_exports_new.txt
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "research"))
from pe import PE  # noqa: E402  （research/pe.py）


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 1
    pe = PE(sys.argv[1])
    rows = sorted(((rva, name) for name, rva, _ in pe.exports() if name), key=lambda t: t[0])
    for rva, name in rows:
        print(f"{rva:08x} {name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
