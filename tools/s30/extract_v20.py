"""Extract retail S30 mdl_ v20 bodies + their stored VG slices (+ .phy) from an uncompressed pak.

usage: extract_v20.py <dec pak> <starpak> <out dir> [--multi] [--max N] [--guids g1,g2]
Writes <out>/<guid>.rmdl, .vg (raw starpak slice, per-group Oodle), .vg_static (permanent copy), .phy, .json (head facts).
"""
import json, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rpak_stream import StreamPak

args = sys.argv[1:]
pak, star, out = args[:3]
multi = '--multi' in args
mx = int(args[args.index('--max') + 1]) if '--max' in args else 10**9
want = None
if '--guids' in args:
    want = {int(g, 16) for g in args[args.index('--guids') + 1].split(',')}
os.makedirs(out, exist_ok=True)
p = StreamPak(pak)
bg = p.by_guid()
sf = open(star, 'rb')
n = 0
for a in p.assets:
    if a.fourcc() != 'mdl_':
        continue
    if want is not None and a.guid not in want:
        continue
    h = p.at(a.head, 96)
    dp = struct.unpack_from('<II', h, 0)
    cpu = p.at(a.cpu, 16)
    phy_sz, mdl_sz = struct.unpack_from('<ii', cpu, 8)
    body = p.at(dp, mdl_sz)
    nb = struct.unpack_from('<H', body, 116)[0]
    if multi and nb < 2:
        continue
    base = '%s/%016X' % (out, a.guid)
    open(base + '.rmdl', 'wb').write(body)
    vsz = struct.unpack_from('<I', h, 0x2C)[0]
    stat = struct.unpack_from('<II', h, 0x18)
    if stat != (0, 0) and vsz:
        open(base + '.vg_static', 'wb').write(p.at(stat, vsz))
    if a.star != 0xFFFFFFFFFFFFFFFF and vsz:
        sf.seek(a.star & ~0xFFF)
        open(base + '.vg', 'wb').write(sf.read(vsz))
    if phy_sz > 0:
        open(base + '.phy', 'wb').write(p.at(struct.unpack_from('<II', cpu, 0), phy_sz))
    uses = []
    for u in a.uses:
        g = p.u64_at((u[0], u[1]))
        uses.append({'off': (u[1] - dp[1]) if u[0] == dp[0] else None, 'guid': '%016X' % g,
                     'type': bg[g].fourcc() if g in bg else None})
    nm = struct.unpack_from('<II', h, 8)
    name = p.at(nm, 260).split(b'\0')[0].decode('latin1')
    json.dump({'name': name, 'head': h.hex(), 'nb': nb, 'uses': uses, 'star': a.star}, open(base + '.json', 'w'), indent=1)
    n += 1
    if n >= mx:
        break
print('extracted', n)
