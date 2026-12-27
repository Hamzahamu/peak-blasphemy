# peak blasphemy texture translation hardening

Target: iPhone 11 (A13, no hardware BC), RAM peak under 1.5 GB proven by
device log, no resolution/quality cut without Hamza's order. This file is
source/notes only; no game data.

## Proven format route (source)

- BC1/BC2/BC3 (NVN 0x41-0x48): transcoded block-for-block to ASTC 4x4,
  sRGB variant kept sRGB, linear kept linear (`dm/gfx/tex/nvn_bc2astc.h`,
  GPU kernel + CPU fallback in legacy renderer). Compressed residency kept:
  8 bits/texel instead of RGBA8 32 bits/texel. 3D/multisample keep the
  decompression path. Toggle: `DM_NO_BC_ASTC=all|bc1|0`.
- BC4/BC5/BC6H/BC7: decompressed (`nvn_bc_unpacked`). BC6H HDR defaults to
  RGBA16Float (range preserved); `DM_BC6H_RGB9E5=1` halves memory but
  clamps negatives and loses mantissa, so it stays OFF unless logs prove
  HDR textures are the RAM problem and Hamza accepts the trade.
- Unknown format: texture creation fails with a counted RED log line,
  never a silent black/magenta substitution.
- Zero-fill uses a valid ASTC zero block (all-zero ASTC is invalid).

## Risks pre-thought, and the guard for each

- BC1 punch-through alpha vs opaque: kind is carried per format; visual
  test sprite edges/alpha. If edges go opaque/black, A/B with
  `DM_NO_BC_ASTC=0` (decompress) to prove which path is wrong.
- sRGB double gamma (washed/dark): sRGB and linear are never conflated in
  the format map; visual test dark area + bright area. No extra decode is
  added anywhere in this port.
- Premultiplied vs straight alpha, atlas bleeding, transparent-texel mip
  bleed: mip chain is uploaded as the game ships it, never regenerated
  here, so no new bleed is introduced. Guard = visual tests, not a guess fix.
- NPOT, mip completeness, pitch/block alignment, array/cube layers,
  swizzle: handled by the proven legacy descriptor/upload path (cube as
  6-layer array + view, 1D as one-row 2D, Metal size limits checked with
  a RED log instead of an abort). No Y-flip is added (unproven = not done).
- Sampler wrap/filter/anisotropy/LOD: guest sampler state is preserved by
  the legacy path; nothing here overrides it.
- ASTC 4x4 artifacts on text/UI/small sprites/normal maps: 4x4 is the
  highest-quality ASTC block, same block size as BC. If a sprite class
  proves bad on device, the fix is per-class decompression toggle, not a
  global quality cut.
- Cache correctness: shader/pipeline bake cache is keyed by chain +
  device + OS build + table hashes, checkpointed per item, resumable,
  failures recorded not retried until identity changes. Texture transcode
  happens at upload (GPU/CPU) with compressed residency; a pretranslated
  disk texture cache is NOT claimed until enumeration counts exist.
- RAM: bake workers capped at 2, bake shader cache batch-released every
  128, objects released before guest start, archive on disk. Staging is
  released after transcode by the upload path.

## Logs that prove it

- `[peak] frame=... footprint= rss= avail= gpu= thermal= bc_tex=` per 300
  frames; peak footprint must stay under 1536 MiB.
- `texture memory by format:` per-format resident counts/MB split
  BC1/2/3/4/5/6H/7/non-BC x as-is/native-BC/ASTC/decompressed.
- `[bake] done total= shaders ok/failed/skipped canonical ok/failed/skipped`
  plus archive hits/misses/added and RAM before/during/after.
- First pipeline/texture failures are RED lines with format and reason.

## Visual tests (Hamza, numbered)

1. Menu text sharp, no block artifacts.
2. Character sprite edges and alpha clean, no black/magenta fringe.
3. Dark area not washed out and not crushed black.
4. Bright/HDR area not clipped flat.
5. Background parallax: no mip shimmer or swimming.
6. UI icons crisp.
7. Weapon swing effect transparency smooth, no square edges.
