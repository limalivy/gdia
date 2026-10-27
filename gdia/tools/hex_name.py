import os, io
d = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
out = io.open(r"G:\workspace\aigdn\gdia\tools\hex_name.txt", "w", encoding="utf-8")
for name in ["00002.gdi", "00004.gdi"]:
    b = open(os.path.join(d, name), "rb").read()
    i = b.find("^y".encode())
    if i < 0: i = b.find(b"^")
    seg = b[i:i+64]
    out.write("%s 偏移 %d\n" % (name, i))
    out.write("hex : %s\n" % seg.hex(" "))
    out.write("repr: %r\n\n" % seg.decode("utf-8", "backslashreplace"))
out.close()
print("ok")
