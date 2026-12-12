#!/usr/bin/env python3
# 生成 core 层拼音表：src/core/pinyin_data.cpp
#
#   python tools/gen_pinyin.py            # 重新生成（需要 pypinyin）
#
# 表结构（两条静态数据，运行时不分配）：
#   kPool   无声调拼音音节，'\0' 分隔，约 400 项
#   kIndex  CJK 基本区 0x4E00..0x9FA5 每字一个音节下标，0xFFFF = 无拼音
# pypinyin 的多音字默认取第一个读音——搜索用足够，不追求读音正确性。
import sys

try:
    from pypinyin import lazy_pinyin, Style
except ImportError:
    sys.exit("需要 pypinyin：pip install pypinyin -i https://mirrors.tencent.com/pypi/simple/")

BEGIN, END = 0x4E00, 0x9FA5          # CJK 统一表意文字基本区
COUNT = END - BEGIN + 1
NONE = 0xFFFF

syllables = {}                       # 音节 -> 下标
order = []                           # 下标 -> 音节
index = []

for cp in range(BEGIN, END + 1):
    ch = chr(cp)
    try:
        py = lazy_pinyin(ch, style=Style.NORMAL, errors=lambda x: [""])
    except Exception:
        py = [""]
    syl = "".join(c for c in (py[0] if py else "").lower() if "a" <= c <= "z")
    if not syl:
        index.append(NONE)
        continue
    if syl not in syllables:
        syllables[syl] = len(order)
        order.append(syl)
    index.append(syllables[syl])

assert len(index) == COUNT
assert len(order) < NONE, "音节数超出 uint16 表示范围"

pool = "\0".join(order) + "\0"
# 音节只含 a-z 与 '\0'：用 \0 转义。字母都不是八进制数字，不会和 \0 粘连。
esc = "".join("\\0" if c == "\0" else c for c in pool)

out = []
out.append("// ⚠️ 生成文件，勿手改：python tools/gen_pinyin.py")
out.append("// 数据来源 pypinyin（无声调），覆盖 CJK 基本区 0x4E00..0x9FA5。")
out.append('#include "core/pinyin_data.h"')
out.append("")
out.append("namespace gdia {")
out.append("namespace py {")
out.append("namespace {")
out.append("")
out.append("const char kPool[] = \"%s\";" % esc)
out.append("const unsigned short kPoolLen = %d;" % len(pool))
out.append("")
out.append("// 与 0x4E00 同界：下标 i 对应 U+%04X + i 的拼音音节，65535 = 无" % BEGIN)
out.append("const unsigned short kIndex[%d] = {" % COUNT)
for i in range(0, COUNT, 24):
    row = ", ".join(str(v) for v in index[i:i + 24])
    out.append("    " + row + ",")
out.append("};")
out.append("")
out.append("}  // namespace")
out.append("")
out.append("static_assert(sizeof(kIndex) / sizeof(kIndex[0]) == kCharCount, \"拼音表长度与 kCharCount 不一致\");")
out.append("")
out.append("const char* syllablePool(unsigned* len) {")
out.append("    if (len) *len = kPoolLen;")
out.append("    return kPool;")
out.append("}")
out.append("")
out.append("const unsigned short* charTable() { return kIndex; }")
out.append("")
out.append("}  // namespace py")
out.append("}  // namespace gdia")

path = "src/core/pinyin_data.cpp"
with open(path, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(out) + "\n")
print("已写出 %s：%d 字，%d 个音节，池 %d 字节" % (path, COUNT, len(order), len(pool)))
