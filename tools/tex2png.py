import struct
from PIL import Image
data = open(r'G:\workspace\aigdn\gdia\tools\a00_sword001.tex','rb').read()
dds = data[12:]
size, flags, height, width, pitch, depth, mips = struct.unpack_from("<7i", dds, 4)
print(f"hdr size={size} flags=0x{flags:x} h={height} w={width} mips={mips}")
pf = dds[76:76+32]
psize, pflags, fourcc, bits, rm, gm, bm, am = struct.unpack("<8i", pf)
print(f"pf size={psize} flags=0x{pflags:x} fourcc=0x{fourcc:x} bits={bits} R={rm:x} G={gm:x} B={bm:x} A={am:x}")
caps = struct.unpack_from("<5i", dds, 108)
print("caps:", [hex(c) for c in caps])
pix = dds[4+124:]
print("pixels:", len(pix))
img = Image.frombytes("RGBA", (width, height), pix[:width*height*4])
img = img.transpose(Image.FLIP_TOP_BOTTOM)
out = r'G:\workspace\aigdn\gdia\tools\a00_sword001.png'
img.resize((width*3, height*3), Image.NEAREST).save(out)
print("saved", out)
