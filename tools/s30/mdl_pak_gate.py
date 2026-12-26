"""RePak S30 model asset gate: writer-built v20 bodies packed with RePak target s30 vs the retail asset heads.

usage: mdl_pak_gate.py <retail dir (extract_v20 output, has .json)> <v20 dir> <work> [--max N]
Compares head +0x28 rig count, rig guids, +0x30 hull min/extent, +0x4A sequence count, the pak asset
version, the body bytes (must equal the v20 file) and the streamed VG (must equal the .vg file).
"""
import glob, json, os, shutil, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rpak_stream import StreamPak

REPAK = os.environ.get('REPAK_EXE', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'bin', 'Release', 'repak.exe'))
retail, ours, work = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3])
mx = int(sys.argv[sys.argv.index('--max') + 1]) if '--max' in sys.argv else 10**9
shutil.rmtree(work, ignore_errors=True)
os.makedirs(work)
files, truth = [], {}
for j in sorted(glob.glob(os.path.join(retail, '*.json'))):
    gid = os.path.basename(j)[:-5]
    body = os.path.join(ours, gid + '.rmdl')
    if not os.path.exists(body):
        continue
    info = json.load(open(j))
    name = info['name']
    dst = os.path.join(work, 'assets', name)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    for ext in ('.rmdl', '.vg', '.vg_static', '.phy'):
        s = os.path.join(ours, gid + ext)
        if os.path.exists(s):
            shutil.copy(s, dst[:-5] + ext)
    head = bytes.fromhex(info['head'])
    nrig = struct.unpack_from('<I', head, 0x28)[0]
    pre = sorted((u['off'], u['guid']) for u in info['uses'] if u['off'] is not None and u['off'] < 0)
    rigs = [g for _, g in pre][:nrig]
    rigs = ['0x' + g for g in rigs]
    e = {'_type': 'mdl_', '_path': name}
    if rigs:
        e['$animrigs'] = rigs
    files.append(e)
    truth[gid] = {'head': info['head'], 'rigs': rigs}
    if len(files) >= mx:
        break
man = {'version': 8, 'name': 'mdlgate', 'assetsDir': os.path.join(work, 'assets'), 'outputDir': work,
       'headerFlags': 0, 'compressLevel': 0, 'target': 's30', 'streamFileMandatory': 'paks/Win64/mdlgate.starpak',
       'files': files}
json.dump(man, open(os.path.join(work, 'mdlgate.json'), 'w'), indent=1)
r = subprocess.run([REPAK, os.path.join(work, 'mdlgate.json')], capture_output=True, text=True)
open(os.path.join(work, 'repak.log'), 'w').write(r.stdout + r.stderr)
if r.returncode:
    print('repak failed', r.stdout[-2000:])
    sys.exit(1)
p = StreamPak(os.path.join(work, 'mdlgate.rpak'))
bg = p.by_guid()
stars = glob.glob(os.path.join(work, '*.starpak'))
star = open(stars[0], 'rb').read() if stars else b''
ok = 0
bad = {}
for gid, t in truth.items():
    a = bg.get(int(gid, 16))
    if not a:
        bad.setdefault('missing', []).append(gid)
        continue
    h = p.at(a.head, 96)
    rh = bytes.fromhex(t['head'])
    errs = []
    if a.version != 20:
        errs.append('version')
    if h[0x28:0x2C] != rh[0x28:0x2C]:
        errs.append('rigcount')
    rp = struct.unpack_from('<II', h, 0x20)
    n = struct.unpack_from('<I', h, 0x28)[0]
    got = ['0x%016X' % struct.unpack_from('<Q', p.at(rp, 8 * n), 8 * i)[0] for i in range(n)] if n else []
    if [g.upper() for g in got] != [g.upper() for g in t['rigs']]:
        errs.append('rigs')
    nb = struct.unpack_from('<H', body_file := open(os.path.join(ours, gid + '.rmdl'), 'rb').read(), 116)[0]
    mine, ret = struct.unpack_from('<6f', h, 0x30), struct.unpack_from('<6f', rh, 0x30)
    cube = abs(mine[0] - mine[1]) < 1e-6 and abs(mine[1] - mine[2]) < 1e-6 and abs(mine[3] + 2 * mine[0]) < 1e-3
    if nb > 1 or cube:
        inside = all(mine[i] <= ret[i] + 1e-3 and ret[i] + ret[i + 3] <= mine[i] + mine[i + 3] + 1e-3 for i in range(3))
        if not inside:
            errs.append('bounds-not-contained')
    elif any(abs(a - b) > 1e-4 * max(1.0, abs(b)) for a, b in zip(mine, ret)):
        inside = all(mine[i] <= ret[i] + 1e-3 and ret[i] + ret[i + 3] <= mine[i] + mine[i + 3] + 1e-3 for i in range(3))
        errs.append('hull-superset(retail is the tight vertex box)' if inside else 'hull-not-contained')
    if h[0x4A:0x4C] != rh[0x4A:0x4C] and struct.unpack_from('<H', rh, 0x4A)[0] != 0:
        errs.append('seqcount(retail lists aseqs)')
    sz = struct.unpack_from('<i', p.at(a.cpu, 16), 12)[0]
    body = p.at(struct.unpack_from('<II', h, 0), sz)
    if body != open(os.path.join(ours, gid + '.rmdl'), 'rb').read():
        errs.append('body')
    vgf = os.path.join(ours, gid + '.vg')
    if os.path.exists(vgf):
        vg = open(vgf, 'rb').read()
        vs = struct.unpack_from('<I', h, 0x2C)[0]
        off = a.star & ~0xFFF if a.star != 0xFFFFFFFFFFFFFFFF else None
        if off is None or vs != len(vg) or star[off:off + len(vg)] != vg:
            errs.append('vg')
    if errs:
        for e in errs:
            bad.setdefault(e, []).append(gid)
    else:
        ok += 1
print('models %d ok %d' % (len(truth), ok))
for k, v in bad.items():
    print(k, len(v), v[:4])
