"""把 GD 存档文件（transfer.gst 等）解密成明文并导出，只用于压力测试取装备样本。

算法来自公开的 decryptstash.cc（作者读取文件头里的 key，用滚动异或解密）：
  key = u32(head) ^ 0x55555555
  table[i] = ((k >> 1) | (k << 31)) * 39916801  逐字节推进 256 次
  每个 int/byte：明文 = 密文 ^ key，之后 key ^= table[密文字节]
用法：python gst_decrypt.py <in> <out>
"""
import sys


def make_table(key):
    table = []
    k = key
    for _ in range(256):
        k = ((k >> 1) | (k << 31)) & 0xFFFFFFFF
        k = (k * 39916801) & 0xFFFFFFFF
        table.append(k)
    return table


def decrypt(data):
    key = int.from_bytes(data[0:4], "little") ^ 0x55555555
    table = make_table(key)
    out = bytearray()
    for byte in data[4:]:
        out.append(byte ^ (key & 0xFF))
        key ^= table[byte]
    return bytes(out)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    data = open(src, "rb").read()
    plain = decrypt(data)
    open(dst, "wb").write(plain)
    print("in=%d out=%d" % (len(data), len(plain)))
    print("head:", plain[:24].hex(" "))
    print("records/ count:", plain.count(b"records/"))


if __name__ == "__main__":
    main()
