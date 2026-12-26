#!/usr/bin/env python3
"""Gate for a compiled S30 shader container: signed, SM 6.0, validator 1.9, CBV-only bindings.

usage: dxil_gate_s30.py <dxc.exe> <shader.dxil> [--stage vs|ps]
"""
import argparse
import re
import struct
import subprocess
import sys


def read_parts(data):
    if data[:4] != b"DXBC":
        raise ValueError("not a DXBC container")
    count = struct.unpack_from("<I", data, 28)[0]
    offsets = struct.unpack_from("<%dI" % count, data, 32)
    parts = {}
    for off in offsets:
        fourcc = data[off:off + 4].decode("ascii")
        size = struct.unpack_from("<I", data, off + 4)[0]
        parts.setdefault(fourcc, []).append(data[off + 8:off + 8 + size])
    return parts


def dump_listing(dxc, path):
    result = subprocess.run([dxc, "-dumpbin", path], capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("dxc -dumpbin failed: " + result.stderr.strip())
    return result.stdout


def bindings(listing):
    rows = []
    in_table = False
    for line in listing.splitlines():
        if line.startswith("; Resource Bindings:"):
            in_table = True
            continue
        if not in_table:
            continue
        if not line.startswith(";") or not line[1:].strip():
            if rows:
                break
            continue
        fields = line[1:].split()
        if len(fields) >= 2 and fields[0] != "Name" and not set(fields[0]) <= {"-"}:
            rows.append((fields[0], fields[1]))
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dxc")
    parser.add_argument("shader")
    parser.add_argument("--stage", choices=["vs", "ps"])
    args = parser.parse_args()

    with open(args.shader, "rb") as f:
        data = f.read()
    parts = read_parts(data)
    problems = []

    digest = parts.get("HASH", [b""])[0][4:20]
    if not any(digest):
        problems.append("HASH digest is empty (container is not signed)")
    for needed in ("DXIL", "ISG1", "OSG1", "PSV0", "STAT", "SFI0"):
        if needed not in parts:
            problems.append("missing part " + needed)
    if "RDEF" in parts:
        problems.append("unexpected RDEF part (reflection is read from the DXIL module)")

    listing = dump_listing(args.dxc, args.shader)
    valver = re.search(r"!dx\.valver = !\{!(\d+)\}", listing)
    shader_model = re.search(r"!dx\.shaderModel = !\{!(\d+)\}", listing)
    if not valver or not shader_model:
        problems.append("no dx.valver / dx.shaderModel metadata")
    else:
        ver = re.search(r"!%s = !\{i32 (\d+), i32 (\d+)\}" % valver.group(1), listing)
        if not ver or (int(ver.group(1)), int(ver.group(2))) > (1, 9):
            problems.append("validator version above 1.9: %s" % (ver.group(0) if ver else "unknown"))
        sm = re.search(r"!%s = !\{!\"(\w+)\", i32 (\d+), i32 (\d+)\}" % shader_model.group(1), listing)
        if not sm or (int(sm.group(2)), int(sm.group(3))) != (6, 0):
            problems.append("shader model is not SM 6.0")
        elif args.stage and sm.group(1) != args.stage:
            problems.append("shader stage %s, expected %s" % (sm.group(1), args.stage))

    for name, kind in bindings(listing):
        if kind != "cbuffer":
            problems.append("binding %s is a %s; authored S30 shaders bind constant buffers only" % (name, kind))

    print("parts: " + " ".join("%s(%d)" % (k, len(v[0])) for k, v in parts.items()))
    print("signed: %s" % ("yes" if any(digest) else "NO"))
    for name, kind in bindings(listing):
        print("  bind %-32s %s" % (name, kind))
    for problem in problems:
        print("FAIL: " + problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
