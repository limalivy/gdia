import struct, glob, os, sys
d = os.path.expandvars(r"%LOCALAPPDATA%\GDIA\items")
for f in sorted(glob.glob(os.path.join(d, "*.gdi"))):
    b = open(f,'rb').read()
    print("==", os.path.basename(f), len(b), "magic:", b[:4])
    # 简易扫描：找所有 UTF-8 文本段，打印含 '?' 的行及其上下文十六进制
    i = 0
    print("  前 200 字节 hex:", b[:200].hex())
