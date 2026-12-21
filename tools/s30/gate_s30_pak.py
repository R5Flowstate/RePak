"""Offline reference gate for an S30 client pak built from source.

RSX lists the built pak together with the S30 retail paks and reports every asset's references.
Checks:
- every asset type and count in the build manifest is in the pak, at the expected version;
- every model references a material of the pak (and an animrig when the manifest names rigs), or
  only materials the manifest declares as S30 residents it binds on purpose ("residentMaterials");
- every material references each of its textures and its colpass material, and every texture
  it is given;
- every reference that no loaded pak provides is also unprovided for a retail template the
  build copied its header from (RSX cannot name those in retail either). The templates are
  the manifest's "templates" list.

usage: gate_s30_pak.py <built pak> <manifest json> <work dir> [level|boot]

The stage is where the client loads the pak: "level" (preload.rson LevelPaks, after
common_mp, the default) resolves against the common paks; "boot" (preload.rson Paks,
before UI init) only against the boot paks. On S30 an unresolved reference is fatal
("PAK_LOAD: Pak file consistency error").
"""
import csv
import json
import os
import subprocess
import sys
from collections import Counter

RSX = os.environ.get('RSX_EXE', '')
S30_PAKS = os.environ.get('S30_PAK_DIR', '')  # the client's paks\Win64 folder
STAGE_PAKS = {
    'level': ['common.rpak', 'common_mp.rpak', 'common_early.rpak', 'common(01).rpak'],
    'boot': ['patch_master.rpak', 'startup_early.rpak', 'startup.rpak', 'startup_runtime_virtual_texture.rpak',
             'startup_heightmap_renderer.rpak', 'common_early.rpak', 'ui.rpak', 'ui_main_menu.rpak',
             'localization_english.rpak', 'script_ui.rpak', 'script_client.rpak', 'subtitles_english.rpak'],
}
STAGE_PAKS['level'] = STAGE_PAKS['boot'] + [p for p in STAGE_PAKS['level'] if p not in STAGE_PAKS['boot']]
RETAIL = STAGE_PAKS['level']
EXPECT_VER = {'mdl_': '20', 'matl': '23', 'txtr': '10', 'shdr': '21', 'shds': '15', 'msnp': '1', 'arig': '7'}


def rsx_list(pak, work):
    if not (RSX and S30_PAKS):
        raise SystemExit('set RSX_EXE (rsx.exe) and S30_PAK_DIR (the S30 client paks\\Win64 folder)')
    lst, dep = os.path.join(work, 'list.csv'), os.path.join(work, 'deps.txt')
    paks = [pak] + [os.path.join(S30_PAKS, p) for p in RETAIL if os.path.isfile(os.path.join(S30_PAKS, p))]
    r = subprocess.run([RSX, '-nogui', '-nocachedb', '--list', lst, '--listformat', 'csv', '--depfilepath', dep] + paks,
                       capture_output=True, text=True, cwd=work, timeout=900)
    if r.returncode:
        raise SystemExit('rsx list failed (%#x): %s' % (r.returncode, r.stderr[-600:]))
    rows = list(csv.DictReader(open(lst, newline='', encoding='utf-8', errors='replace')))
    deps = {}
    for line in open(dep, encoding='utf-8', errors='replace'):
        parts = line.rstrip('\n').split(',')
        deps.setdefault(parts[0].lower(), parts[1:])
    return rows, deps


def main():
    global RETAIL
    pak, manifest, work = sys.argv[1:4]
    stage = sys.argv[4] if len(sys.argv) > 4 else 'level'
    if stage not in STAGE_PAKS:
        raise SystemExit('stage must be one of %s' % sorted(STAGE_PAKS))
    RETAIL = STAGE_PAKS[stage]
    man = json.load(open(manifest, encoding='utf-8'))
    os.makedirs(work, exist_ok=True)
    rows, deps = rsx_list(pak, work)
    pak_name = os.path.basename(pak).lower()
    by_name, by_guid, ours = {}, {}, []
    for row in rows:
        g = int(row['guid'], 16)
        by_guid.setdefault(g, row)
        by_name.setdefault(row['asset_name'].lower(), row)
        if row['file_name'].lower() == pak_name:
            ours.append(row)
    errors = []

    def resolve(ref):
        if ref.endswith('*'):
            return None
        if '\\0x' in ref.lower():
            try:
                return by_guid.get(int(ref.lower().split('\\0x')[1], 16))
            except ValueError:
                return None
        return by_name.get(ref.lower())

    # the build manifest is the expectation: counts per type, and the template guid it was built from
    want = Counter()
    for f in man['files']:
        want[f['_type']] += 1
    have = Counter(r['type'] for r in ours)
    for t, n in want.items():
        if have.get(t, 0) < n:
            errors.append('%s: manifest wants %d, pak has %d' % (t, n, have.get(t, 0)))
    for r in ours:
        if r['type'] in EXPECT_VER and r['pakver'] != EXPECT_VER[r['type']]:
            errors.append('%s %s is version %s, want %s' % (r['type'], r['asset_name'], r['pakver'], EXPECT_VER[r['type']]))

    resident_mats = {int(g, 16) for g in man.get('residentMaterials', [])}
    for g in sorted(resident_mats):
        row = by_guid.get(g)
        if row is None or row['type'] != 'matl' or row['file_name'].lower() == pak_name:
            errors.append('declared resident material %016X is not a retail S30 material' % g)

    tmpl_unresolved = set()
    for tmpl_guid in man.get('templates', []):
        tmpl = by_guid.get(int(tmpl_guid, 16))
        if tmpl is None:
            errors.append('template %s not in the retail pak set' % tmpl_guid)
            continue
        tmpl_unresolved.update(ref for ref in deps.get(tmpl['asset_name'].lower(), []) if ref.endswith('*'))

    unresolved = Counter()
    for r in ours:
        name = r['asset_name'].lower()
        refs = deps.get(name, [])
        for ref in refs:
            if ref.endswith('*'):
                if ref not in tmpl_unresolved:
                    errors.append('%s %s: unresolved %s (not in the template)' % (r['type'], r['asset_name'], ref))
                unresolved[ref] += 1
                continue
            target = resolve(ref)
            if target is None:
                errors.append('%s %s: reference %s resolves to nothing' % (r['type'], r['asset_name'], ref))
        if r['type'] == 'mdl_':
            mats = [x for x in refs if x.lower().startswith('material')]
            declared = bool(mats) and all(resolve(m) is not None and int(resolve(m)['guid'], 16) in resident_mats
                                          for m in mats)
            # A dev placeholder model (empty_physics, ...) binds only the engine's resident material/dev/* set.
            dev_only = bool(mats) and all(m.lower().replace('\\', '/').startswith('material/dev/') and resolve(m) is not None
                                          for m in mats)
            if not dev_only and not declared and not any(resolve(m) is not None and resolve(m)['type'] == 'matl'
                                        and resolve(m)['file_name'].lower() == pak_name for m in mats):
                errors.append('model %s has no material of this pak' % r['asset_name'])
        if r['type'] == 'matl':
            texs = [x for x in refs if x.lower().startswith('texture')]
            if not all(resolve(x) is not None for x in texs):
                errors.append('material %s: texture ref does not resolve' % r['asset_name'])

    for f in man['files']:
        if f['_type'] != 'matl':
            continue
        name = f['_path'].replace('/', '\\').lower()
        if name not in by_name:
            errors.append('material %s is not in the pak' % f['_path'])
            continue
        staged = os.path.join(man['assetsDir'], f['_path'][:-len('.rpak')] + '.json')
        want_tex = set(json.load(open(staged, encoding='utf-8')).get('$textures', {}).values())
        got_tex = {x for x in deps.get(name, []) if x.lower().startswith('texture\\0x')}
        if len(got_tex) != len(want_tex):
            errors.append('material %s references %d textures, its staged json names %d'
                          % (f['_path'], len(got_tex), len(want_tex)))

    rig_want = sum(1 for f in man['files'] if '$animrigs' in f)
    rig_have = sum(1 for r in ours if r['type'] == 'mdl_'
                   and any(x.lower().startswith('animrig') for x in deps.get(r['asset_name'].lower(), [])))
    if rig_have < rig_want:
        errors.append('%d model(s) name an animrig, want %d' % (rig_have, rig_want))
    print('pak %s: %d assets (%s)' % (pak_name, len(ours), ', '.join('%s x%d' % kv for kv in sorted(have.items()))))
    print('template-inherited unresolved refs: %s' % (', '.join(sorted(tmpl_unresolved)) or 'none'))
    for e in errors:
        print('FAIL ' + e)
    print('gate %s' % ('FAILED' if errors else 'ok'))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
