import re, sys, bisect
import subprocess
from pe import PE
from annotate import Bin

def summarize(b, start, stop):
    ex = b.exports
    calls = []
    for addr, ins, note in b.dis(start, stop):
        if ins.startswith(('call', 'rex.W jmp', 'jmp')) and note:
            calls.append((addr, ins, note))
        elif note.startswith('STR:'):
            calls.append((addr, ins, note))
    return calls

if __name__ == '__main__':
    path = sys.argv[1]
    b = Bin(path)
    start, stop = int(sys.argv[2], 16), int(sys.argv[3], 16)
    for addr, ins, note in summarize(b, start, stop):
        print(f'{addr:012x}  {ins:40s} {note}')
