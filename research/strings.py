import re, sys, json
from pe import PE

def scan_strings(pe, minlen=5):
    d = pe.data
    out = []
    for s in pe.sections:
        if not (s['chars'] & 0x40000000):
            continue
        start = s['rawptr']; end = start + s['rawsize']
        blob = d[start:end]
        # ascii
        for m in re.finditer(rb'[\x20-\x7e]{%d,}' % minlen, blob):
            out.append((s['vaddr'] + m.start(), m.group().decode('latin1')))
        # utf16le
        for m in re.finditer(rb'(?:[\x20-\x7e]\x00){%d,}' % (minlen // 2), blob):
            out.append((s['vaddr'] + m.start(), m.group().decode('utf-16le')))
    return out

def code_refs(pe):
    """Scan executable sections for RIP-relative references; return dict target_rva -> [ref_rva]."""
    d = pe.data
    refs = {}
    for s in pe.sections:
        if not (s['chars'] & 0x20000000):
            continue
        start = s['rawptr']; end = start + s['rawsize']
        blob = d[start:end]
        base = s['vaddr']
        for i in range(len(blob) - 7):
            if blob[i] & 0xF0 != 0x40 or blob[i+1] != 0x8D:
                continue
            modrm = blob[i+2]
            if modrm & 0xC7 != 0x05:
                continue
            disp = int.from_bytes(blob[i+3:i+7], 'little', signed=True)
            target = base + i + 7 + disp
            refs.setdefault(target, []).append(base + i)
    return refs

if __name__ == '__main__':
    pe = PE(sys.argv[1])
    out = sys.argv[2] if len(sys.argv) > 2 else None
    strs = scan_strings(pe)
    refs = code_refs(pe)
    print('strings', len(strs), 'refs', len(refs), file=sys.stderr)
    if out:
        json.dump([[r, t, refs.get(r, [])] for r, t in strs], open(out, 'w', encoding='utf-8'))
    for r, t in strs:
        if len(t) < 120 and re.search(r'(save|Save|SAVE|\.gdc|\.gst|\.gsh|\.tmp|player\.|transfer\.)', t):
            print(hex(r), repr(t)[:150], [hex(x) for x in refs.get(r, [])])
