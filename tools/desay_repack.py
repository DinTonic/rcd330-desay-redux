#!/usr/bin/env python3
"""Rebuild a Desay update image, preserving stock component order and the gaps between components.
usage: python3 -I desay_repack.py STOCK.bin OUT.bin [component=replacement ...]
With no replacements the output must be byte-identical to STOCK.bin."""
import hashlib, os, struct, sys
MAGIC, HDR, STEP = 0x81488148, 0x200000, 0x200
stock, out, repl = sys.argv[1], sys.argv[2], dict(x.split('=', 1) for x in sys.argv[3:])
data = open(stock, 'rb').read(); hdr = bytearray(data[:HDR]); recs = []
for i in range(1, HDR // STEP):
    b = i * STEP
    if struct.unpack_from('<I', hdr, b)[0] != MAGIC: break
    name = bytes(hdr[b + 8:b + 0x48]).split(b'\0')[0].decode()
    recs.append((b, name, struct.unpack_from('<I', hdr, b + 4)[0], struct.unpack_from('<I', hdr, b + 0x28)[0]))
if set(repl) - {r[1] for r in recs}: sys.exit('unknown component')
body, pos = bytearray(), HDR
for n, (b, name, off, size) in enumerate(recs):
    if off < pos: sys.exit('components overlap')
    gap_start = HDR if n == 0 else recs[n - 1][2] + recs[n - 1][3]
    body += data[gap_start:off]; new_off = HDR + len(body)
    comp = open(repl[name], 'rb').read() if name in repl else data[off:off + size]
    struct.pack_into('<I', hdr, b + 4, new_off); struct.pack_into('<I', hdr, b + 0x28, len(comp)); body += comp; pos = off + size
body += data[pos:]; result = bytes(hdr) + bytes(body); open(out, 'wb').write(result)
lines = open(stock + '.md5').read().split('\n'); lines[0] = '%s  .//%s' % (hashlib.md5(result).hexdigest(), os.path.basename(out))
open(out + '.md5', 'w').write('\n'.join(lines)); print('wrote', out, len(result), hashlib.md5(result).hexdigest())
