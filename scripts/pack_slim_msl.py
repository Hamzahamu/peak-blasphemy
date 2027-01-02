#!/usr/bin/env python3
"""Repack a fat DmIOS IPA into the slim route-2 IPA.

The fat IPA stores every compiled shader library uncompressed under
Payload/DmIOS.app/msl/b-<chain>/ (Black Flag: 128,497 entries, mostly
duplicate metallib/json/metal content). This script dedupes that tree by
SHA-256, packs the unique blobs into one raw-deflate stream
(DmIOS.app/msl.pack) plus a manifest (DmIOS.app/dm/msl_manifest.tsv),
and copies every non-msl entry unchanged in content. First launch
unpacks the pack to Documents/dm_msl/b-<chain> (dm_bake.inc slim
section), hard-linking duplicate names, then the existing bake runs
exactly as before. No shader, texture, or quality change: the unpacked
tree is byte-identical to the fat IPA's msl tree.

Usage: pack_slim_msl.py <fat.ipa> <slim.ipa>
Prints one JSON stats line. Source-only tool; reads/writes only the
two IPA paths given.
"""
import hashlib
import json
import sys
import zipfile
import zlib

MSL_PREFIX = "Payload/DmIOS.app/msl/"
PACK_NAME = "Payload/DmIOS.app/msl.pack"
MANIFEST_NAME = "Payload/DmIOS.app/dm/msl_manifest.tsv"


def main() -> int:
    fat_path, slim_path = sys.argv[1], sys.argv[2]
    zin = zipfile.ZipFile(fat_path)
    msl = [i for i in zin.infolist()
           if i.filename.startswith(MSL_PREFIX) and not i.filename.endswith("/")]
    if not msl:
        print("no msl entries in fat IPA", file=sys.stderr)
        return 1
    # Chain dir is the first component under msl/ (b-<chain>).
    chains = {i.filename[len(MSL_PREFIX):].split("/", 1)[0] for i in msl}
    if len(chains) != 1:
        print(f"expected one chain dir, got {sorted(chains)}", file=sys.stderr)
        return 1
    chain = chains.pop()

    # Dedupe by content. Text first so the deflate dictionary warms on
    # json/metal before the metallib blobs.
    msl.sort(key=lambda i: (i.filename.endswith(".metallib"), i.filename))
    blobs = []          # (sha256 hex, raw bytes)
    blob_index = {}     # sha256 hex -> index
    files = []          # (relative name, blob index)
    raw_total = 0
    for info in msl:
        data = zin.read(info.filename)
        raw_total += len(data)
        digest = hashlib.sha256(data).hexdigest()
        idx = blob_index.get(digest)
        if idx is None:
            idx = len(blobs)
            blob_index[digest] = idx
            blobs.append((digest, data))
        rel = info.filename[len(MSL_PREFIX) + len(chain) + 1:]
        files.append((rel, idx))

    comp = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
    pack_parts = []
    for _digest, data in blobs:
        pack_parts.append(comp.compress(data))
    pack_parts.append(comp.flush())
    pack = b"".join(pack_parts)
    pack_sha = hashlib.sha256(pack).hexdigest()
    unique_raw = sum(len(d) for _h, d in blobs)

    lines = [
        "# dm-slim-msl v1",
        f"# chain {chain}",
        f"# pack_sha256 {pack_sha}",
        f"# pack_bytes {len(pack)}",
        f"# blobs {len(blobs)}",
        f"# files {len(files)}",
        f"# raw_bytes {raw_total}",
        f"# unique_raw_bytes {unique_raw}",
    ]
    for idx, (digest, data) in enumerate(blobs):
        lines.append(f"B\t{idx}\t{len(data)}\t{digest}")
    for rel, idx in sorted(files):
        lines.append(f"F\t{idx}\t{rel}")
    manifest = ("\n".join(lines) + "\n").encode()

    kept = 0
    with zipfile.ZipFile(slim_path, "w", zipfile.ZIP_DEFLATED,
                         compresslevel=6) as zout:
        for info in zin.infolist():
            if info.filename.startswith(MSL_PREFIX):
                continue
            data = zin.read(info.filename)
            zi = zipfile.ZipInfo(info.filename, date_time=info.date_time)
            zi.external_attr = info.external_attr
            zi.compress_type = (zipfile.ZIP_STORED if info.filename.endswith("/")
                                else zipfile.ZIP_DEFLATED)
            zout.writestr(zi, data)
            kept += 1
        zi = zipfile.ZipInfo(PACK_NAME)
        zi.external_attr = 0o644 << 16
        zi.compress_type = zipfile.ZIP_STORED  # already deflated
        zout.writestr(zi, pack)
        zi = zipfile.ZipInfo(MANIFEST_NAME)
        zi.external_attr = 0o644 << 16
        zi.compress_type = zipfile.ZIP_DEFLATED
        zout.writestr(zi, manifest)

    import os
    stats = {
        "chain": chain,
        "msl_files": len(files),
        "unique_blobs": len(blobs),
        "msl_raw_bytes": raw_total,
        "unique_raw_bytes": unique_raw,
        "pack_bytes": len(pack),
        "pack_sha256": pack_sha,
        "manifest_bytes": len(manifest),
        "kept_entries": kept,
        "fat_bytes": os.path.getsize(fat_path),
        "slim_bytes": os.path.getsize(slim_path),
    }
    print(json.dumps(stats))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
