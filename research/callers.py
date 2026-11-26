import re, struct, subprocess, sys
from pe import PE

def parse_pdata(pe):
    rva, size = pe.dirs[3]
    out = []
    if not rva:
        return out
    o = pe.rva2off(rva)
    for i in range(size // 12):
        b, e, u = struct.unpack_from('<III', pe.data, o + i*12)
        out.append((b, e))
    out.sort()
    return out

def func_of(funcs, rva):
    import bisect
    i = bisect.bisect_right(funcs, (rva, 1 << 32)) - 1
    if i >= 0 and funcs[i][0] <= rva < funcs[i][1]:
        return funcs[i]
    return None

def call_sites(pe, iat_va):
    """Find call/jmp [rip+disp] to iat_va. Returns rvas."""
    pat = None
    res = []
    for s in pe.sections:
        if not (s['chars'] & 0x20000000):
            continue
        blob = pe.data[s['rawptr']:s['rawptr']+s['rawsize']]
        base = s['vaddr']
        for i in range(len(blob) - 6):
            if blob[i] != 0xFF or blob[i+1] not in (0x15, 0x25):
                continue
            disp = int.from_bytes(blob[i+2:i+6], 'little', signed=True)
            tgt = pe.image_base + base + i + 6 + disp
            if tgt == iat_va:
                res.append(base + i)
    return res

if __name__ == '__main__':
    path, iat = sys.argv[1], int(sys.argv[2], 16)
    pe = PE(path)
    funcs = parse_pdata(pe)
    ex = {pe.image_base + r: n for n, r, o in pe.exports() if n}
    sites = call_sites(pe, iat)
    print(f'{path}: {len(sites)} call sites to {iat:#x}, {len(funcs)} functions')
    for s in sites:
        f = func_of(funcs, s)
        name = ex.get(pe.image_base + f[0]) if f else None
        print(f'  site {s:#x} in func {f[0]:#x}-{f[1]:#x} {name or ""}')
