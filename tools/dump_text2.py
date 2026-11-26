import os, re, unicodedata, io
d = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
out = io.open(r"G:\workspace\aigdn\gdia\tools\dump_text.txt", "w", encoding="utf-8")
for name in ["00001.gdi", "00002.gdi", "00004.gdi"]:
    f = os.path.join(d, name)
    b = open(f, "rb").read()
    s = b.decode("utf-8", "replace")
    runs = re.findall(r"[^\x00-\x1f\x7f]{4,}", s)
    out.write("==== %s: %d 段 ====\n" % (name, len(runs)))
    for r in runs:
        odd = [(ch, "U+%04X" % ord(ch), unicodedata.name(ch, "UNKNOWN")) for ch in r
               if ord(ch) < 0x20 or 0xE000 <= ord(ch) <= 0xF8FF or ord(ch) == 0xFFFD
               or ord(ch) in (0xA7, 0x3F)]
        out.write(repr(r) + "\n")
        if odd:
            out.write("   ODD: %s\n" % odd)
    out.write("\n")
out.close()
print("dumped")
