import struct, sys, bisect
from pe import PE
from callers import parse_pdata, func_of

def direct_calls(pe, target_rva):
    res = []
    for s in pe.sections:
        if not (s['chars'] & 0x20000000):
            continue
        blob = pe.data[s['rawptr']:s['rawptr']+s['rawsize']]
        base = s['vaddr']
        i = 0
        n = len(blob)
        while i < n - 5:
            if blob[i] == 0xE8:
                disp = int.from_bytes(blob[i+1:i+5], 'little', signed=True)
                if base + i + 5 + disp == target_rva:
                    res.append(base + i)
            i += 1
    return res

if __name__ == '__main__':
    path = sys.argv[1]
    pe = PE(path)
    funcs = parse_pdata(pe)
    ex = {r: n for n, r, o in pe.exports() if n}
    for t in sys.argv[2:]:
        tgt = int(t, 16)
        sites = direct_calls(pe, tgt)
        print(f'== target {tgt:#x}: {len(sites)} direct calls')
        for s in sites:
            f = func_of(funcs, s)
            name = ex.get(f[0]) if f else None
            print(f'   site {s:#x}  func {f[0]:#x}-{f[1]:#x}  {name or ""}' if f else f'   site {s:#x} (no func)')
