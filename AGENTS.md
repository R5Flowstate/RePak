# RePak — agent notes

Human overview: `README.md`. Pipeline pairing: RSX extract → this packer.

Writes **S21-native** asset versions by default and **S30-native** versions with
`"target": "s30"`. `"dedi": true` routes mdl_ / aseq / arig to **S3** versions.

## Build

`RePak.sln`, Release x64, toolset **v145**. Output: `bin/Release/repak.exe`.

```
repak <buildMap.json | build_list.json>
repak -pakguid <string>
repak -compress <pak> [level] [workers]
repak -decompress <pak>
```

## Manifest

```json
{ "version": 8, "name": "map", "assetsDir": "./assets/", "outputDir": "./out/",
  "headerFlags": 32, "files": [ { "_type": "mdl_", "_path": "mdl/..." } ] }
```

- `_path` is the canonical asset name. `$guid` pins the GUID; else StringToGuid.
- Build list: top-level `{ "paks": [ "a.json", "b.json" ], "dedi": true }`.
  `dedi` / `keepClientOnly` / `outputDir` are read from the **list**, not
  the per-pak file. Per-pak `assetsDir` is relative to the list’s directory.
- Per-entry `$assetsDir` overrides the pak's `assetsDir` for that one file,
  so one pak can merge entries from several asset trees.

## S21 writers (default)

| 4cc | ver | notes |
|-----|-----|--------|
| mdl_ | 17 | field-relative LOD groups; rewrite compressed VG offsets to raw `.vg` |
| aseq | 11 | `.rseq` blob is a **v16 seqdesc** (FIX_OFFSET), not v7 |
| arig | 6 | u16 seqCount @ 0x12; `.rrig` is v16 skeleton, no IDST |
| matl | 23 | WriteToBuffer gate is `>= 15` |
| shdr | 15 | child shaders: `$parentShader`, no CPU |
| shds | 12 | VS/PS GUIDs @ 0x40 / 0x48 |
| txtr | 10 | synth `$hdrTail` when streamed mips omit it |
| txtx | 2 | raw container |
| stgs | 2 | client header 80B (uniqueId @0x28); dedi builds write v1. Only `stgs -> stlt` refs are load-order dependencies; other guid refs are plain fixups |
| uiia | 2 | raw `[hdr][tiles]`, not a decoded PNG |
| rmap | 4 | 104B stub; geometry is in wrap/BSP |
| wrap | 7 | BSP lump wrapper; align 64, 256 for lump `0x69` |
| efct | 16 | `.efct_def` + child/asset GUID sidecars |
| rui | — | RUIP v2 `pointerFixups` when `defaultStringOffsets` empty |

`"dedi": true`: mdl_ **v10**, aseq **v7**, arig **v4**; skip VG/materials.
Dedi 4cc universe is mdl_ aseq arig stgs stlt dtbl txls Ptch. Dedi paks are
**zstd** (`compressLevel` 6), not oodle.

## S30 writers (`"target": "s30"`)

| 4cc | ver | notes |
|-----|-----|-------|
| mdl_ | 20 | input is an S30 v20 body (rmdlconv -targetversion 20); hull bounds from the header |
| aseq | 14 | v13 seqdesc/animdesc, payload in `.asqd` (asqd v1) |
| arig | 7 | |
| matl | 23 | S30 200-byte header + snapshot block; `$s30Template` (retail hex header), `$s30CpuVersion` |
| shdr | 21 | authored HLSL via `s30Dxc` (signed, constant buffers only) or converted DXIL from `s30ShaderDir` |
| shds | 15 | |
| efct | 35 | S30 baked ParticleDefinition |

- Build settings: `"target": "s21" | "s30"`, `s30ShaderDir`, `s30Dxc` (env `R5F_S30_DXC`).
- A dedi build cannot target S30.
- S30 shader errors are loud: missing `s30ShaderDir`, S21 dims 2/3 set, non-CBV bindings.

### Retail S30 materials (`$s30Template`)

- Run `python tools/s30/add_s30_templates.py <rsx export dir> <dec retail pak>...`
  (paks in load order) on a `--texturenames guid` export (JSON + `.uber` beside it)
  before packing `"target": "s30"`. It writes `$s30Template` (the material's own
  200-byte head as 400 hex chars) and `$s30CpuVersion`.
- Without a template the matl writer needs the material's `shds` v15 + pixel `shdr` v21
  in the pak (`Material_NormalSlotS30`), else `Material shaderset 0x... is not in this
  pak`. Do not solve it by packing retail shaders: template the material.
- Match by full relative path, `StringToGuid(material/.../name.rpak)` (not by stem).
- Inline uber (`head +0x9F == 4`): no asset cpu; the CPU head pointer is `head +0xB8`
  and its version is normally 2. The tool handles both forms.
- A template keeps the retail snapshot guid and does not synthesize `msnp` in the pak:
  map-local refs (`msnp`, colpass material, `shds` + `shdr`, map-local textures) must
  resolve from loaded paks. On the retail map pak that is automatic; on another map
  pack the closure too and gate with `tools/s30/gate_s30_pak.py` (`templates` in the
  manifest).
- The template is that material's own head (same shaderset/dxState), not a lookalike.
  Materials absent from the retail paks are reported and left untouched: stage their
  `shds` + `shdr` in the pak or author on a matching retail template.

## Do

- Extract with RSX in **re-packable** mode (`-exportfullpaths`, materials
  `--texturenames guid` or `stored`). imgui.ini `[AssetSettings]` is **GUI
  only**; `-nogui` uses code defaults.
- **Asset order is load-bearing.** Models first, then
  dtbl/shdr/shds/txan/txtr/txtx/matl/aseq/arig/rmap/uiia. Wrong order AVs
  in pak-load pointer relocation.
- Header pages are append-only. Do not back-fill a late header into an
  earlier page.
- `Pak file consistency error` = a guidDesc to a GUID not in the loaded
  registry (including `0x0`). Fix refs; do not patch the client.
- StringToGuid: textures hash **with** `.rpak`; named matl/mdl **without**.
- uiia on-disk name can be doubled (`ui_image/ui_image/...`). Open path is
  `assetsDir + assetName`.
- Per-map starpak name (`<map>.starpak`). A shared name regenerated by one
  map clobbers every other map’s offsets.

## Do not

- Use synthetic material texture paths (default RSX text names). They
  StringToGuid to the wrong GUID.
- Index guid-mode materials by **filename stem**. Two materials can share a
  stem. Match by full relative path.
- Treat RSX `--exporttypes uiia` PNG/DDS as the RePak input. Need the raw
  `.uiia` container.
- Pack a second copy of an arig that already lives in `common.rpak`.
- Run a per-pak manifest from the wrong cwd (assetsDir resolves from the
  build-list directory).
