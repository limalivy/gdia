import os, io
d = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
out = io.open(r"G:\workspace\aigdn\gdia\tools\hex_name2.txt", "w", encoding="utf-8")
for name in ["00004.gdi"]:
    b = open(os.path.join(d, name), "rb").read()
    for needle in ["灵束".encode(), "崇高".encode()]:
        i = b.find(needle)
        out.write("%s 找 %r -> %d\n" % (name, needle, i))
        if i >= 0:
            lo = max(0, i - 40); hi = min(len(b), i + 40)
            seg = b[lo:hi]
            out.write("hex : %s\n" % seg.hex(" "))
            out.write("repr: %r\n\n" % seg.decode("utf-8", "backslashreplace"))
out.close()
print("ok")
