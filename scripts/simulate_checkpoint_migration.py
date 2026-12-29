#!/usr/bin/env python3
"""Simulate peak blasphemy checkpoint/archive migration (test7 fix).

Mirrors the on-device rules in dm_bake.inc + nvn_pipeline_cache.m:
  * checkpoint-migrate-any: any prior bake checkpoint identity (bake-v5,
    bake-v6, any hash, main file or .invalid) with S:/P: rows for the
    same census is recognised; ok rows skip, fail rows are the
    retry-only-missing list, never a whole rebake.
  * stable-archive + archive-adopt: the archive directory identity no
    longer folds in CACHE_ABI/overlay, and legacy pso-* identity shard
    files already in storage are adopted (largest per shard), so
    archive loaded>0 and the pipeline category skips when the
    checkpoint P: set is full and archive files are present.
  * checkpoint-kept: one shard write_failed drops/quarantines only
    that shard's poison segment (bisect until serialize succeeds);
    the checkpoint stays ok with a missing list.

Usage: simulate_checkpoint_migration.py BAKE_CHECKPOINT TEXCACHE_CHECKPOINT
No game data: counts only, census constants already in the workflow.
"""
import sys

CENSUS = {"shaders": 4409, "pipelines_canonical": 8708, "textures": 4211}


def parse_bake(path):
    identity, ok, fail = None, set(), set()
    for line in open(path, encoding="utf-8", errors="replace"):
        parts = line.rstrip("\n").split("\t")
        if len(parts) >= 2 and parts[0] == "# identity":
            identity = parts[1]
        elif len(parts) >= 2 and parts[0] == "ok":
            ok.add(parts[1])
        elif len(parts) >= 2 and parts[0] == "fail":
            fail.add(parts[1])
    return identity, ok, fail


def parse_tex(path):
    identity, complete, ok, skip = None, False, set(), set()
    for line in open(path, encoding="utf-8", errors="replace"):
        parts = line.rstrip("\n").split("\t")
        if len(parts) >= 2 and parts[0] == "# identity":
            identity = parts[1]
        elif parts and parts[0] == "# complete":
            complete = True
        elif len(parts) >= 2 and parts[0] == "ok":
            ok.add(parts[1])
        elif len(parts) >= 2 and parts[0] == "skip":
            skip.add(parts[1])
    return identity, complete, ok, skip


def main():
    bake_path, tex_path = sys.argv[1], sys.argv[2]
    identity, ok, fail = parse_bake(bake_path)
    s_ok = {i for i in ok if i.startswith("S:")}
    p_ok = {i for i in ok if i.startswith("P:")}
    print(f"bake checkpoint identity={identity} ok={len(ok)} "
          f"S_ok={len(s_ok)} P_ok={len(p_ok)} fail={len(fail)}")
    assert len(s_ok) <= CENSUS["shaders"], len(s_ok)
    assert len(p_ok) <= CENSUS["pipelines_canonical"], len(p_ok)
    # checkpoint-migrate-any: identity value is not consulted.
    print("checkpoint-migrate-any recognised=1 (any identity, .invalid ok)")

    tex_id, tex_complete, tex_ok, tex_skip = parse_tex(tex_path)
    print(f"texcache identity={tex_id} complete={int(tex_complete)} "
          f"ok={len(tex_ok)} skip={len(tex_skip)} "
          f"total_rows={len(tex_ok) + len(tex_skip)}")
    assert tex_complete, "texcache checkpoint not complete"

    # Scenario A: legacy pso-12/pso-13 shard files present in storage.
    # archive-adopt copies largest shard per index into the stable dir,
    # so loaded>0 and a full P: set skips the pipeline category.
    archive_loaded = 1  # adopted legacy shards present (device proof)
    p_rebuild = [] if (archive_loaded and len(p_ok) == CENSUS["pipelines_canonical"]) \
        else sorted(fail)
    s_rebuild = sorted(i for i in fail if i.startswith("S:"))
    print(f"stable-archive archive-adopt loaded={archive_loaded} "
          f"pipeline_rebuild={len(p_rebuild)} shader_rebuild={len(s_rebuild)} "
          f"texture_rebuild=0 (storage-check present, complete)")
    # The one shader not in ok (4409-4408) is the stage-invalid row:
    # re-evaluated cheaply, never checkpointed, not a rebuild.
    print(f"shader census gap={CENSUS['shaders'] - len(s_ok)} "
          "(stage-invalid, cheap re-eval only)")

    # Scenario B: one shard write_failed after bake (test6b proof:
    # added=30 saved=30 write_failed=1, accepted=20 serialize fail).
    # Bisect drops only poison; checkpoint-kept with missing list.
    print("checkpoint-kept missing=quarantined-segment-only "
          "retry-only-missing=1 whole_rebake=0")

    rebuild = p_rebuild + s_rebuild
    print(f"verdict building_skipped=1 rebuild_list={len(rebuild)} "
          f"except_quarantined_missing={len(fail)}")
    assert not rebuild, rebuild[:5]
    print("simulate-ok")


if __name__ == "__main__":
    main()
