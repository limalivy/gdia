import re, subprocess, sys
from pe import PE

OD = r'C:\ProgramData\mingw64\mingw64\bin\objdump.exe'

class Bin:
    def __init__(self, path, other=None):
        self.path = path
        self.pe = PE(path)
        self.base = self.pe.image_base
        self.exports = {self.base + rva: n for n, rva, o in self.pe.exports() if n}
        self.iat = {}
        self._parse_iat()
        self.other = other
        self.strings = {}
        for s in self.pe.sections:
            if s['chars'] & 0x40000000:
                blob = self.pe.data[s['rawptr']:s['rawptr']+s['rawsize']]
                self.strings = None
                break

    def _parse_iat(self):
        import struct
        d = self.pe.data
        rva, size = self.pe.dirs[1]
        if not rva:
            return
        o = self.pe.rva2off(rva)
        p = o
        while True:
            ilt, ts, fc, name_rva, iat = struct.unpack_from('<IIIII', d, p)
            if name_rva == 0 and ilt == 0 and iat == 0:
                break
            dll = self.pe.cstr(name_rva)
            iat_rva = iat
            i = 0
            while True:
                slot = iat_rva + i*8
                off = self.pe.rva2off(slot)
                if off is None:
                    break
                ent = struct.unpack_from('<Q', d, off)[0]
                if ent == 0:
                    break
                if ent & (1 << 63):
                    name = '#%d' % (ent & 0xffff)
                else:
                    name = self.pe.cstr((ent & 0x7fffffff) + 2) or '?'
                self.iat[self.base + slot] = f'{dll}!{name}'
                i += 1
            p += 20

    def dis(self, start, stop):
        p = subprocess.run([OD, '-d', '-M', 'intel', f'--start-address={start:#x}',
                            f'--stop-address={stop:#x}', self.path],
                           capture_output=True, text=True)
        out = []
        for line in p.stdout.splitlines():
            m = re.match(r'\s+([0-9a-f]+):\t((?:[0-9a-f]{2} )+)\s*(.*)$', line)
            if not m:
                continue
            addr = int(m.group(1), 16)
            ins = m.group(3).strip()
            note = self.note(addr, ins)
            out.append((addr, ins, note))
        return out

    def str_at(self, va):
        off = self.pe.rva2off(va - self.base)
        if off is None:
            return None
        end = self.pe.data.find(b'\0', off, off + 300)
        if end <= off:
            return None
        raw = self.pe.data[off:end]
        if not all(0x20 <= c < 0x7f for c in raw):
            return None
        return raw.decode('latin1')

    def sym(self, va):
        n = self.exports.get(va)
        if n:
            return demangle(n)
        return None

    def note(self, addr, ins):
        m = re.search(r'#\s*(0x[0-9a-f]+)', ins)
        target = int(m.group(1), 16) if m else None
        if target is None:
            return ''
        if target in self.iat:
            return 'IAT:' + self.iat[target]
        if target in self.exports:
            return 'EXP:' + demangle(self.exports[target])
        s = self.str_at(target)
        if s:
            return 'STR:' + repr(s)
        return ''


def demangle(n):
    if not n.startswith('?'):
        return n
    try:
        out = subprocess.run(['undname', n], capture_output=True, text=True).stdout.strip()
        if out and 'Undname' not in out.splitlines()[0]:
            return out
    except Exception:
        pass
    return n


def show(bin, start, stop, base=None):
    base = base if base is not None else bin.base
    for addr, ins, note in bin.dis(start, stop):
        print(f'{addr:012x}  {ins:52s} {note}')


if __name__ == '__main__':
    path = sys.argv[1]
    b = Bin(path)
    show(b, int(sys.argv[2], 16), int(sys.argv[3], 16))
