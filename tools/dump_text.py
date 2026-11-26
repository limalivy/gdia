import os, re, sys, unicodedata

d = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
f = os.path.join(d, "00002.gdi")     # 王者之剑：名字里有 ?
b = open(f, "rb").read()

# 把整个文件当 UTF-8 解，非法字节替换掉，再找可读片段
s = b.decode("utf-8", "replace")
runs = re.findall(r"[^\x00-\x1f\x7f]{4,}", s)
print(f"文件 {os.path.basename(f)}，可读片段 {len(runs)} 段\n")
for r in runs[:40]:
    odd = [(ch, "U+%04X" % ord(ch), unicodedata.name(ch, "?")) for ch in r
           if ord(ch) < 0x20 or 0xE000 <= ord(ch) <= 0xF8FF or ord(ch) == 0xFFFD or ch in "?§"]
    print(repr(r[:90]))
    if odd:
        print("   特殊字符:", odd)
