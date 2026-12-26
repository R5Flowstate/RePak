"""S30 material writer gate: retail S30 materials (RSX json + uber + retail head as $s30Template)
-> RePak target s30 -> compare against the retail assets.
End-to-end templating of an export tree (multiple paks, inline ubers): add_s30_templates.py.

usage:
  matl_gate.py build <dec retail pak> <rsx export dir> <work dir> [--max N] [--filter substr]
  matl_gate.py check <dec retail pak> <work dir>
On S30 common_mp: 3970/3977 identical; the 7 differ only in a texture guid ref that
the RSX json export leaves 0 (retail binds a texture in that slot).
Compared per material: the 200-byte head with page pointers masked, msnp guid, name, surface props,
texture guid array, cpu block (dataSize + static buffer), asset version and guid refs (uses) by value.
"""
import glob, json, os, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'district'))
from rpak_stream import StreamPak
from string_to_guid import string_to_guid

REPAK = os.environ.get('REPAK_EXE', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'bin', 'Release', 'repak.exe'))
PTRS = (0x18, 0x20, 0x28, 0x60, 0x68)  # name, surface, surface2, textures, streaming textures


def cstr(p, ptr):
    if ptr == (0, 0):
        return None
    raw = p.at(ptr, p.page_size(ptr[0]) - ptr[1])
    return raw[:raw.index(b'\0')].decode('latin1')


def mat_facts(p, a, ntex):
    h = bytearray(p.at(a.head, 200))
    name = cstr(p, struct.unpack_from('<II', h, 0x18))
    surf = cstr(p, struct.unpack_from('<II', h, 0x20))
    surf2 = cstr(p, struct.unpack_from('<II', h, 0x28))
    tp = struct.unpack_from('<II', h, 0x60)
    tex = [struct.unpack_from('<Q', p.at(tp, 8 * ntex), 8 * i)[0] for i in range(ntex)] if ntex and tp != (0, 0) else []
    for o in PTRS:
        h[o:o + 8] = b'\0' * 8
    cpu = p.at(a.cpu, 16)
    dsz = struct.unpack_from('<I', cpu, 8)[0]
    data = p.at(struct.unpack_from('<II', cpu, 0), dsz) if dsz else b''
    uses = sorted(p.u64_at(u) for u in a.uses)
    return {'head': bytes(h).hex(), 'name': name, 'surf': surf, 'surf2': surf2, 'tex': ['%016X' % t for t in tex],
            'cpu_hdr_tail': cpu[8:16].hex(), 'uber': data.hex(), 'version': a.version, 'uses': ['%016X' % u for u in uses]}


def build(retail, export, work, maxn, filt):
    p = StreamPak(retail)
    bg = p.by_guid()
    files = []
    jsons = sorted(glob.glob(os.path.join(export, 'material', '**', '*.json'), recursive=True))
    truth = {}
    for j in jsons:
        rel = os.path.relpath(j, export).replace('\\', '/')
        if filt and filt not in rel:
            continue
        path = rel[:-5] + '.rpak'
        g = string_to_guid(path)
        if g not in bg:
            continue
        a = bg[g]
        if a.cpu[0] >= len(p.page_hdrs):
            continue
        doc = json.load(open(j))
        ntex = len(doc.get('$textures', {}))
        doc['$s30Template'] = p.at(a.head, 200).hex()
        doc['$s30CpuVersion'] = struct.unpack_from('<I', p.at(a.cpu, 16), 12)[0]
        out_json = os.path.join(work, 'assets', rel)
        os.makedirs(os.path.dirname(out_json), exist_ok=True)
        json.dump(doc, open(out_json, 'w'), indent=1)
        uber = j[:-5] + '.uber'
        if os.path.exists(uber):
            open(out_json[:-5] + '.uber', 'wb').write(open(uber, 'rb').read())
        files.append({'_type': 'matl', '_path': path})
        truth['%016X' % g] = mat_facts(p, a, ntex)
        if len(files) >= maxn:
            break
    man = {'version': 8, 'name': 'matlgate', 'assetsDir': os.path.join(work, 'assets'), 'outputDir': work,
           'headerFlags': 0, 'compressLevel': 0, 'target': 's30', 'files': files}
    json.dump(man, open(os.path.join(work, 'matlgate.json'), 'w'), indent=1)
    json.dump(truth, open(os.path.join(work, 'truth.json'), 'w'))
    r = subprocess.run([REPAK, os.path.join(work, 'matlgate.json')], capture_output=True, text=True)
    open(os.path.join(work, 'repak.log'), 'w').write(r.stdout + r.stderr)
    print('materials', len(files), 'repak exit', r.returncode)


def check(work):
    truth = json.load(open(os.path.join(work, 'truth.json')))
    p = StreamPak(os.path.join(work, 'matlgate.rpak'))
    bg = p.by_guid()
    bad = {}
    ok = 0
    for gs, t in truth.items():
        g = int(gs, 16)
        if g not in bg:
            bad.setdefault('missing', []).append(gs)
            continue
        f = mat_facts(p, bg[g], len(t['tex']))
        diff = [k for k in t if t[k] != f[k]]
        if 'head' in diff:
            hb, ha = bytes.fromhex(t['head']), bytes.fromhex(f['head'])
            diff[diff.index('head')] = 'head@' + ','.join('%#x' % i for i in range(200) if hb[i] != ha[i])[:80]
        if diff:
            for k in diff:
                bad.setdefault(k.split('@')[0] if k.startswith('head') else k, []).append((gs, k))
        else:
            ok += 1
    print('identical %d / %d' % (ok, len(truth)))
    for k, v in bad.items():
        print(k, len(v), v[:3])
    return 0 if ok == len(truth) else 1


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[0] == 'build':
        maxn = int(a[a.index('--max') + 1]) if '--max' in a else 10**9
        filt = a[a.index('--filter') + 1] if '--filter' in a else None
        a[3] = os.path.abspath(a[3]); os.makedirs(a[3], exist_ok=True)
        build(a[1], a[2], a[3], maxn, filt)
    else:
        sys.exit(check(a[2]))
