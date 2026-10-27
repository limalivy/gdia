import struct, json, sys

class PE:
    def __init__(self, path):
        self.path = path
        self.data = open(path, 'rb').read()
        d = self.data
        e_lfanew = struct.unpack_from('<I', d, 0x3c)[0]
        assert d[e_lfanew:e_lfanew+4] == b'PE\0\0'
        coff = e_lfanew + 4
        self.machine, self.nsec = struct.unpack_from('<HH', d, coff)
        opt_size = struct.unpack_from('<H', d, coff + 16)[0]
        opt = coff + 20
        self.magic = struct.unpack_from('<H', d, opt)[0]
        self.is64 = self.magic == 0x20b
        self.image_base = struct.unpack_from('<Q', d, opt + 24)[0] if self.is64 else struct.unpack_from('<I', d, opt + 28)[0]
        self.size_of_image = struct.unpack_from('<I', d, opt + 56)[0]
        self.entry = struct.unpack_from('<I', d, opt + 16)[0]
        self.nrva = struct.unpack_from('<I', d, opt + (108 if self.is64 else 92))[0]
        self.dirs = []
        dd = opt + (112 if self.is64 else 96)
        for i in range(16):
            self.dirs.append(struct.unpack_from('<II', d, dd + i*8))
        sec = opt + opt_size
        self.sections = []
        for i in range(self.nsec):
            o = sec + i*40
            name = d[o:o+8].rstrip(b'\0').decode('latin1')
            vsize, vaddr, rawsize, rawptr = struct.unpack_from('<IIII', d, o + 8)
            chars = struct.unpack_from('<I', d, o + 36)[0]
            self.sections.append(dict(name=name, vaddr=vaddr, vsize=vsize, rawptr=rawptr, rawsize=rawsize, chars=chars))

    def rva2off(self, rva):
        for s in self.sections:
            if s['vaddr'] <= rva < s['vaddr'] + max(s['vsize'], s['rawsize']):
                delta = rva - s['vaddr']
                if delta >= s['rawsize']:
                    return None
                return s['rawptr'] + delta
        return None

    def off2rva(self, off):
        for s in self.sections:
            if s['rawptr'] <= off < s['rawptr'] + s['rawsize']:
                return s['vaddr'] + (off - s['rawptr'])
        return None

    def sect_of(self, rva):
        for s in self.sections:
            if s['vaddr'] <= rva < s['vaddr'] + max(s['vsize'], s['rawsize']):
                return s
        return None

    def is_code(self, rva):
        s = self.sect_of(rva)
        return bool(s and (s['chars'] & 0x20000000))

    def cstr(self, rva, maxlen=400):
        o = self.rva2off(rva)
        if o is None:
            return None
        end = self.data.find(b'\0', o, o + maxlen)
        if end < 0:
            return None
        try:
            return self.data[o:end].decode('latin1')
        except Exception:
            return None

    def exports(self):
        rva, size = self.dirs[0]
        if not rva:
            return []
        o = self.rva2off(rva)
        nfun, nname = struct.unpack_from('<II', self.data, o + 20)
        aof, aon, aoord = struct.unpack_from('<III', self.data, o + 28)
        out = []
        fo = self.rva2off(aof); no = self.rva2off(aon); oo = self.rva2off(aoord)
        for i in range(nname):
            nr = struct.unpack_from('<I', self.data, no + i*4)[0]
            name = self.cstr(nr)
            ordi = struct.unpack_from('<H', self.data, oo + i*2)[0]
            fr = struct.unpack_from('<I', self.data, fo + ordi*4)[0]
            out.append((name, fr, ordi))
        return out

    def imports(self):
        rva, size = self.dirs[1]
        out = {}
        if not rva:
            return out
        o = self.rva2off(rva)
        p = o
        d = self.data
        while True:
            ilt, ts, fc, name_rva, iat = struct.unpack_from('<IIIII', d, p)
            if name_rva == 0 and ilt == 0 and iat == 0:
                break
            dll = self.cstr(name_rva)
            names = []
            t = self.rva2off(ilt or iat)
            i = 0
            while True:
                ent = struct.unpack_from('<Q' if self.is64 else '<I', d, t + i*8 if self.is64 else t + i*4)[0]
                if ent == 0:
                    break
                if self.is64:
                    if ent & (1 << 63):
                        names.append(('ord', ent & 0xffff))
                    else:
                        names.append(self.cstr((ent & 0x7fffffff) + 2))
                else:
                    if ent & (1 << 31):
                        names.append(('ord', ent & 0xffff))
                    else:
                        names.append(self.cstr(ent + 2))
                i += 1
            out[dll] = names
            p += 20
        return out

if __name__ == '__main__':
    pe = PE(sys.argv[1])
    print(pe.machine, pe.magic, hex(pe.image_base), pe.size_of_image, len(pe.sections))
    for s in pe.sections:
        print(s)
    print('exports', len(pe.exports()))
