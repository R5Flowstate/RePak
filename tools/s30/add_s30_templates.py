#!/usr/bin/env python3
"""Add `$s30Template` / `$s30CpuVersion` to retail S30 material JSONs for RePak target s30.

Without a template RePak's S30 matl writer resolves the normal-texture bind slot from the
material's shaderset (Material_NormalSlotS30), so the retail `shds` + pixel `shdr` must be in
the pak or it errors:
  Material shaderset 0x... is not in this pak; an S30 build ships every shaderset it uses.

This pass reads each material's own 200-byte S30 head from the retail pak that ships it and
writes the two keys the material writer consumes:
  $s30Template    the 200-byte head as 400 hex chars (retail snapshot guid at +0x08 and the
                  S30-only fields, incl. +0x8D normal slot, +0x8E bindless bit, +0x9F uber flags)
  $s30CpuVersion  u32 at CPU head +0x0C (inline-uber flag 4: CPU head pointer is head +0xB8)
The JSON supplies identity, name, surfaces, pass materials, shaderset, texture slots, sizes and
samplers, plus texture animation; the `.uber` must sit next to the JSON.

usage:
  add_s30_templates.py <rsx export dir> <dec retail pak> [<dec retail pak> ...] [--dry-run] [--strict]

  <rsx export dir>  RSX export root containing material/**/*.json (+ .uber), exported with
                    --texturenames guid so $textures are GUIDs
  <dec retail pak>  uncompressed retail S30 pak(s) that ship the materials (rsx -decompresspak),
                    in load order: the first pak wins when a guid exists in several
  --dry-run         report only, leave JSONs untouched
  --strict          exit 1 when any material JSON is not found in the retail paks

Named materials match by full relative path: StringToGuid(material/.../name.rpak), not by stem.
Material JSONs absent from the retail paks (converted/authored materials, extra_matl, ...) are
left untouched and reported; those need the shaderset + pixel shader staged in the pak instead,
or a template copied from a retail material with the same shaderset and dxState.

A templated material keeps the retail snapshot guid; RePak does not synthesize an `msnp` in the
pak for it, so the snapshot/shader/texture refs must resolve from loaded paks. If the retail map
pak (e.g. mp_rr_desertlands_mu5.rpak) is loaded that is automatic; on another map pack the
map-local closure too, or author on common-resident templates, and gate with gate_s30_pak.py.
"""
import argparse
import glob
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'district'))
from rpak_stream import StreamPak
from string_to_guid import string_to_guid

S30_HEAD_SIZE = 200
S30_UBER_FLAGS = 0x9F
S30_INLINE_CPU = 0xB8
S30_UBER_INLINE = 4
CPU_HEAD_SIZE = 16
CPU_VERSION_OFF = 12


def add_templates(export_dir, pak_paths, dry_run=False):
    paks = [StreamPak(p) for p in pak_paths]
    idx = {}
    for p in paks:
        for g, a in p.by_guid().items():
            idx.setdefault(g, (p, a))

    jsons = sorted(glob.glob(os.path.join(export_dir, 'material', '**', '*.json'), recursive=True))
    templated = inline = 0
    missing = []
    try:
        for j in jsons:
            rel = os.path.relpath(j, export_dir).replace('\\', '/')
            guid = string_to_guid(rel[:-5] + '.rpak')
            hit = idx.get(guid)
            if hit is None:
                missing.append(rel)
                continue
            p, a = hit
            head = p.at(a.head, S30_HEAD_SIZE)
            if head[S30_UBER_FLAGS] == S30_UBER_INLINE:
                cpu = struct.unpack_from('<II', head, S30_INLINE_CPU)
                inline += 1
            else:
                cpu = a.cpu
            with open(j, encoding='utf-8') as f:
                doc = json.load(f)
            doc['$s30Template'] = head.hex()
            if cpu[0] < len(p.page_hdrs):
                doc['$s30CpuVersion'] = struct.unpack_from('<I', p.at(cpu, CPU_HEAD_SIZE), CPU_VERSION_OFF)[0]
            if not dry_run:
                with open(j, 'w', encoding='utf-8', newline='\n') as f:
                    json.dump(doc, f, indent=1)
                    f.write('\n')
            templated += 1
    finally:
        for p in paks:
            p.f.close()
    return len(jsons), templated, inline, missing


def main():
    ap = argparse.ArgumentParser(description='Add $s30Template/$s30CpuVersion to retail S30 material JSONs')
    ap.add_argument('export_dir')
    ap.add_argument('paks', nargs='+')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--strict', action='store_true')
    args = ap.parse_args()
    if not os.path.isdir(os.path.join(args.export_dir, 'material')):
        print('no material/ directory under', args.export_dir, file=sys.stderr)
        return 2
    total, templated, inline, missing = add_templates(args.export_dir, args.paks, args.dry_run)
    print('materials %d, templated %d (inline uber %d), missing %d%s' % (
        total, templated, inline, len(missing), ' (dry run)' if args.dry_run else ''))
    for rel in missing[:20]:
        print('  missing:', rel)
    if len(missing) > 20:
        print('  ... %d more' % (len(missing) - 20))
    return 1 if (args.strict and missing) else 0


if __name__ == '__main__':
    sys.exit(main())
