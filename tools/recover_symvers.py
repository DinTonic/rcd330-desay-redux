#!/usr/bin/env python3
"""Recover a Module.symvers for the Desay kernel (SW0317; SW0318 the same way) from firmware alone.
usage: python3 -I recover_symvers.py kernel.decompressed modules_dir module-import-crcs.json output"""
import bisect, json, os, re, struct, sys

kp, moddir, jp, out = sys.argv[1:5]
b = open(kp, 'rb').read()
J = {k: int(v, 16) for k, v in json.load(open(jp)).items()}
BASE = 0xc0008000
words = struct.unpack('<%dI' % (len(b) // 4), b[:len(b) - len(b) % 4])
m = max(re.finditer(rb'(?:[A-Za-z_][A-Za-z0-9_.$]{1,120}\x00){500,}', b), key=lambda x: x.end() - x.start())
ss, se = m.span()
starts, p = set(), ss
for x in b[ss:se].split(b'\0')[:-1]:
    starts.add(p); p += len(x) + 1
count = len(starts)
crc_at = ss // 4 - count                 # CRC tables sit directly before the strings
tab = crc_at - 2 * count                 # ksymtab pairs sit directly before the CRCs
ents = []
for i in range(count):
    a, n = words[tab + 2 * i], words[tab + 2 * i + 1]
    o = n - BASE
    if o not in starts:
        sys.exit(f'layout check failed at entry {i}')
    ents.append((b[o:b.index(b'\0', o)].decode(), a, words[crc_at + i]))
# Sections are each name-sorted, so a drop in order marks the EXPORT -> GPL boundary.
breaks = [i for i in range(1, count) if ents[i][0] < ents[i - 1][0]]
kinds = ['EXPORT_SYMBOL', 'EXPORT_SYMBOL_GPL', 'EXPORT_UNUSED_SYMBOL', 'EXPORT_UNUSED_SYMBOL_GPL', 'EXPORT_SYMBOL_GPL_FUTURE']
sym = {}
for i, (n, a, c) in enumerate(ents):
    sym[n] = (c, 'vmlinux', kinds[bisect.bisect_right(breaks, i)])
print('vmlinux exports', count, 'section breaks', breaks, 'zero CRCs', sum(c == 0 for _, _, c in ents))

def elf_exports(path):
    d = open(path, 'rb').read()
    if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 1: return {}
    shoff, shes, shn, shstr = struct.unpack_from('<I', d, 32)[0], *struct.unpack_from('<HHH', d, 46)
    sh = [struct.unpack_from('<10I', d, shoff + i * shes) for i in range(shn)]
    nm = lambda t, o: d[t + o:d.index(b'\0', t + o)].decode()
    secname = lambda i: nm(sh[shstr][4], sh[i][0]) if 0 < i < shn else ''
    crcs, kind = {}, {}
    for s in sh:
        if s[1] != 2: continue
        st = sh[s[6]][4]
        for o in range(s[4], s[4] + s[5], 16):
            n, v, _, _, _, idx = struct.unpack_from('<IIIBBH', d, o)
            n = nm(st, n)
            if n.startswith('__crc_'): crcs[n[6:]] = v
            elif n.startswith('__ksymtab_'):
                kind[n[10:]] = {'__ksymtab': 'EXPORT_SYMBOL', '__ksymtab_gpl': 'EXPORT_SYMBOL_GPL'}.get(secname(idx), secname(idx))
    return {k: (v, kind.get(k, 'EXPORT_SYMBOL')) for k, v in crcs.items()}

mods = 0
dups = []
for r, _, fs in os.walk(moddir):
    for f in fs:
        if not f.endswith('.ko'): continue
        p = os.path.join(r, f); mods += 1
        rel = os.path.relpath(p, moddir)[:-3]
        rel = rel[7:] if rel.startswith('kernel/') else rel
        for n, (c, k) in elf_exports(p).items():
            if n in sym and sym[n][0] != c: dups.append((n, sym[n][1], rel))
            sym.setdefault(n, (c, rel, k))
with open(out, 'w') as f:
    for n in sorted(sym):
        c, o, k = sym[n]; f.write(f'0x{c:08x}\t{n}\t{o}\t{k}\n')
have = [k for k in J if k in sym]
print('modules', mods, 'total symbols', len(sym), 'conflicts', dups[:5])
print('imports covered', len(have), '/', len(J), 'mismatches', [k for k in have if sym[k][0] != J[k]][:10], 'unresolved', [k for k in J if k not in sym][:20])
print('zero CRC sample', sorted(n for n, _, c in ents if c == 0)[:25])
