#!/usr/bin/env python3
"""Build and verify complete iOS IPAs with an explicit, isolated deployment target.

16/17 use the coherent classic engine/translator revision below, never a modern
shader cache with a legacy ABI. 26 uses this checkout. No inputs or saves move.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

REPO = Path(__file__).resolve().parents[1]
CLASSIC = 'b5ac83de5c3c01ab30b3e0dbac8eaf32fe2f9b14'
TARGETS = ('16.1', '17.0', '26.0')
OVERLAY_VERSION = 42  # v42: slim shader pack first-launch unpack to Documents (DM_SLIM_MSL, deduped deflate pack, hard links, storage-complete marker), v41: classic gen_embed fixups header parse (ALIAS_CUT rows), v39: test18 editor long-press moved MENU to map icon (edit-trigger-map), v38: test17 B1 literal touch sprites+geometry private inputs dm/touch-icons no drawn substitute dpad hidden unless editing, v37: test16 B1 drawn gold icons (sword/arrow/plus/door/bag/map/hands/shield/swirl/dash, names only MENU, dpad arrows), v36: test15 B1 iOS layout default (fractions, gold ring/fill, editor/per-button/light kept), v35: test14 touch editor v2 (per-button/dpad/stick resize 0.5-1.8, ALL global slider, LIGHT opacity 0.15-1 saved, layout v2 backward compatible), v34: test13 long-play plateau guard (stale-LRU texcache trim to 75% cap, 32MB/stat budget, periodic ghost/spare/staging purge, [peak-plateau] counters, DM_PEAK_PLATEAU=0 off), v33: test12 touch cast fix ((NSString *)t.string).length, v32: configurable touch editor (long-press MENU, drag/resize/reset, Documents/peak_touch_layout.txt, default exact), v31: test11 flush-unlocked (pipeline-cache flush never holds cache_mu; serialize/probe/bisect on rebuilt archives, commit-only lock), v30 guest_file + v29 capture + v28 storage-complete skip kept


def say(message):
    print(json.dumps({'ev': 'say', 'msg': message}), flush=True)


def classic_engine(cache):
    """Export an engine as one transaction; incomplete exports are never reused."""
    cache.mkdir(parents=True, exist_ok=True)
    target = cache / f'classic-{CLASSIC[:12]}-v{OVERLAY_VERSION}'
    with (cache / '.classic.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        stamp = target / '.tonton-engine.json'
        if stamp.is_file():
            saved = json.loads(stamp.read_text())
            if saved.get('commit') != CLASSIC or any(
                    hashlib.sha256((target / path).read_bytes()).hexdigest() != digest
                    for path, digest in saved['overlays'].items()):
                raise ValueError(f'Compatibility engine was modified: {target}; choose a new cache directory')
            return target
        if target.exists():
            raise ValueError(f'Incomplete engine directory: {target}; choose a new cache directory')
        with tempfile.TemporaryDirectory(prefix='.classic-', dir=cache) as tmp:
            root = Path(tmp)
            archive = root / 'engine.tar'
            with archive.open('wb') as output:
                subprocess.run(['git', '-C', str(REPO), 'archive', CLASSIC], stdout=output, check=True)
            with tarfile.open(archive) as tar:
                tar.extractall(root / 'engine', filter='data')
            archive.unlink()
            engine = root / 'engine'
            # Use the pinned engine and translator together. The target-independent
            # 16.1 legacy shader libraries also run on 17.
            gen = engine / 'dm/ios/tools/gen_build.py'
            text = gen.read_text()
            text = text.replace("minimum = '16.1' if renderer == 'legacy' else '26.0'",
                                "minimum = os.environ.get('DM_IOS_DEPLOYMENT_TARGET', '16.1') if renderer == 'legacy' else '26.0'")
            text = text.replace("('26.0' if renderer == 'metal4' else '16.1')", 'minimum')
            text = text.replace("'MSL_MIN_iphoneos=' + minimum", "'MSL_MIN_iphoneos=16.1'")
            gen.write_text(text)
            pack = engine / 'dm/ios/tools/build_ipa.sh'
            pack_text = pack.read_text().replace('legacy) export DM_IOS_DEPLOYMENT_TARGET=16.1 ;;',
                'legacy) export DM_IOS_DEPLOYMENT_TARGET=${DM_IOS_DEPLOYMENT_TARGET:-16.1} ;;')
            # Record the exact profile and passed inputs, including synthesized
            # profiles; never guess the most recent patched directory.
            # peak blasphemy texture manifest (private inputs
            # texture/texture_manifest.tsv staged into the profile by CI):
            # pack it beside shader_map.tsv as dm/texture_manifest.tsv,
            # where dm_texcache.inc reads it. MAPS/$P/$GD are in scope at
            # the proven pack marker below.
            hook = ('\nif [ -f "$GD/texture_manifest.tsv" ]; then\n'
                    '  MAPS+=("$P/dm/texture_manifest.tsv=$GD/texture_manifest.tsv")\n'
                    '  t "texture manifest packed: $(wc -l < "$GD/texture_manifest.tsv") lines"\n'
                    'elif [ "${DM_PROFILE_MANIFESTS:-0}" = 1 ]; then t "[RED] no texture manifest in profile: texture build gate will fail"; fi\n'
                    'if [ -f "$GD/bundle_manifest.tsv" ]; then\n'
                    '  MAPS+=("$P/dm/bundle_manifest.tsv=$GD/bundle_manifest.tsv")\n'
                    '  t "bundle manifest packed: $(wc -l < "$GD/bundle_manifest.tsv") lines"\n'
                    'elif [ "${DM_PROFILE_MANIFESTS:-0}" = 1 ]; then t "[RED] no bundle manifest in profile: coverage gate will fail"; fi\n'
                    'if [ -d "$GD/touch-icons" ]; then\n'
                    '  for f in "$GD/touch-icons"/*.png; do MAPS+=("$P/dm/touch-icons/$(basename "$f")=$f"); done\n'
                    '  t "touch icons packed: $(ls "$GD/touch-icons" | wc -l)"\n'
                    'elif [ "${DM_PROFILE_TOUCH_ICONS:-0}" = 1 ]; then t "[RED] no touch icons in profile: touch icon gate will fail"; fi\n')
            hook += '\nif [ -n "${TONTON_SHARED_HOOK:-}" ]; then\n' + (
                '  "${TONTON_SHARED_PYTHON}" "$TONTON_SHARED_HOOK" build-framework'
                ' "$IOS_SOURCE/../.." "$PATCHED" "$W" "$GAME" "$DM_IOS_DEPLOYMENT_TARGET"'
                ' "$DM_DISPLAY_NAME" "$DM_APP_VERSION" "$PKG" "$ROMFS" $MODS || die "shared framework"\nfi\n')
            marker = 't "pack IPA (already-compressed game files stored, everything else deflated)"'
            if pack_text.count(marker) != 1:
                raise ValueError('Classic checkout packaging hook moved')
            companion_call = 'python3 tools/validate_shader_companions.py "$GD/$COMPANION_REQUIREMENTS" "$MSL_IOS/b-$V" "$V"'
            if pack_text.count(companion_call) != 1:
                raise ValueError('Classic profile companion check moved')
            pack_text = pack_text.replace(companion_call,
                'companion_audit=()\n'
                '    if [ "${DM_IOS_RENDERER:-legacy}" = legacy ]; then companion_audit=(--legacy-audit "$W/legacy-resource-audit.json"); fi\n'
                '    ' + companion_call + ' ${companion_audit[@]+"${companion_audit[@]}"}')
            # peak blasphemy slim IPA: ROMFS is a shader-marker folder, so
            # the classic script writes no romfs.id and verify fails
            # (run 52150711194). Pack the privately supplied identity file
            # (DM_ROMFS_ID_FILE) instead, exactly as this repo's
            # dm/ios/tools/build_ipa.sh already does.
            romfs_id_anchor = ('    MAPS=("$P/romfs.id=$O/romfs.id"); t "game files identity: $(cat "$O/romfs.id")"\n'
                               '  fi\n')
            if pack_text.count(romfs_id_anchor) != 1:
                raise ValueError('Classic romfs.id packaging moved')
            pack_text = pack_text.replace(romfs_id_anchor,
                '    MAPS=("$P/romfs.id=$O/romfs.id"); t "game files identity: $(cat "$O/romfs.id")"\n'
                '  elif [ -n "${DM_ROMFS_ID_FILE:-}" ] && [ -f "$DM_ROMFS_ID_FILE" ]; then\n'
                '    MAPS=("$P/romfs.id=$DM_ROMFS_ID_FILE"); t "game files identity: $(cat "$DM_ROMFS_ID_FILE")"\n'
                '  fi\n')
            pack.write_text(pack_text.replace(marker, hook + marker))
            # The fixture compiles the production project without proprietary data.
            fixture = engine / 'dm/ios/tools/build_smoke.py'
            shutil.copyfile(REPO / 'dm/ios/tools/build_smoke.py', fixture)
            # The classic host and its translator need the same proof and
            # layout for Z-A's array image atomic. Regenerate the chain header;
            # the unchanged MSL can still use the content-addressed Metal cache.
            additions = []
            def replace(rel, old, new):
                dst = engine / rel
                body = dst.read_text()
                if body.count(old) != 1:
                    raise ValueError(f'Classic engine overlay moved: {rel}')
                dst.write_text(body.replace(old, new))
                additions.append(dst)

            # Classic gen_embed parses every fixups line as key/value;
            # ALIAS_CUT header rows carry extra fields (Black Flag sdk).
            # Parse header lines only, value is the rest of the line,
            # exactly as this repo's gen_embed_legacy layout() does.
            gen_embed = engine / 'dm/ios/tools/gen_embed.py'
            gen_body = gen_embed.read_text()
            gen_old = "hdr = dict(l[2:].split() for l in open(f'{out}/{n}.fixups.tsv'))"
            if gen_body.count(gen_old) != 2:
                raise ValueError('Classic engine overlay moved: dm/ios/tools/gen_embed.py')
            gen_embed.write_text(gen_body.replace(gen_old,
                "hdr = dict(l[2:].split(maxsplit=1) for l in open(f'{out}/{n}.fixups.tsv') if l.startswith('# '))"))
            additions.append(gen_embed)

            # Runtime-only backport: older Metal releases otherwise clear D16
            # into a different quantization bin than an equal fragment depth.
            legacy_renderer = 'dm/gfx/nvn/nvn_mtl_legacy.inc'
            replace(legacy_renderer, '#include "nvn_mtl.h"\n',
                    '#include "nvn_mtl.h"\n#include "nvn_depth_clear.h"\n')
            replace(legacy_renderer, 'pd.depthAttachment.clearDepth = R.cd;',
                    'pd.depthAttachment.clearDepth = pd.depthAttachment.texture.pixelFormat == MTLPixelFormatDepth16Unorm ? nvn_depth16_clear_value(R.cd) : R.cd;')
            replace(legacy_renderer, 'rp.depthAttachment.clearDepth = c->c.f[0];',
                    'rp.depthAttachment.clearDepth = pf == MTLPixelFormatDepth16Unorm ? nvn_depth16_clear_value(c->c.f[0]) : c->c.f[0];')

            # First-launch whole-set native Metal bake (dm_bake.inc): every
            # shader function + every derivable pipeline descriptor built
            # behind the frontend prepare gate before the guest boots,
            # captured by the binary archive, then released (not resident).
            # DM_BAKE=0 restores the old warm/on-demand path exactly.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/dm_bake.inc',
                            engine / 'dm/gfx/nvn/dm_bake.inc')
            additions.append(engine / 'dm/gfx/nvn/dm_bake.inc')
            replace(legacy_renderer, '#include "nvn_prepare.h"\n',
                    '#include "nvn_prepare.h"\n'
                    'int dm_bake_enabled(void);\n'
                    'static void dm_bake_arm(void);\n'
                    'static void dm_bake_run(void);\n'
                    'static void dm_bake_warm_drain(void);\n'
                    'static void dm_bake_ram_log(unsigned long long frame);\n')
            replace(legacy_renderer,
                    'static void warm_worker(NSArray<NSString *> *paths) {',
                    '#include "dm_bake.inc"\n'
                    'static void warm_worker(NSArray<NSString *> *paths) {')
            replace(legacy_renderer,
                    'atomic_store(&g_prepare_total, (uint32_t)rows.count);',
                    'atomic_fetch_add(&g_prepare_total, (uint32_t)rows.count);')
            replace(legacy_renderer,
                    'if (!rows.count) atomic_fetch_add(&g_prepare_failed, 1);',
                    'if (!rows.count && !dm_bake_enabled()) atomic_fetch_add(&g_prepare_failed, 1);')
            replace(legacy_renderer,
                    'if (atomic_load(&g_prepare_frontend) && done % 64 == 0) warm_claim();',
                    'if (atomic_load(&g_prepare_frontend) && done % 64 == 0) dm_bake_warm_drain();')
            replace(legacy_renderer,
                    'mtl_init(); shmap_load(); // warm_start runs synchronously on this worker.\n            warm_claim();',
                    'mtl_init(); dm_bake_arm(); shmap_load(); // warm_start runs synchronously on this worker.\n'
                    '            dm_bake_run();\n'
                    '            dm_bake_warm_drain();')
            replace(legacy_renderer,
                    '    tex_format_stat();\n    if (g_allocprof > 0) {',
                    '    tex_format_stat();\n    dm_bake_ram_log(frame);\n    if (g_allocprof > 0) {')
            # iOS front end: hold the guest boot behind the bake gate with
            # the existing front_progress screen (title carries the
            # failed/skipped counts; the bar carries done/total).
            replace('dm/ios/Sources/front_ios.m',
                    'void front_ios_boot(void);\nint front_ios_boot_ok(void);',
                    'void front_ios_boot(void);\nint front_ios_boot_ok(void);\n'
                    'int dm_bake_enabled(void);\n'
                    'void dm_bake_gate_start(void);\n'
                    'int dm_bake_gate_poll(uint32_t *, uint32_t *, uint32_t *, uint32_t *);\n'
                    'static void dm_bake_gate_then_boot(void) {\n'
                    '    if (!dm_bake_enabled()) { front_ios_boot(); return; }\n'
                    '    dm_bake_gate_start();\n'
                    '    __block NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:0.1 repeats:YES block:^(NSTimer *t) {\n'
                    '        uint32_t total = 0, done = 0, failed = 0, skipped = 0;\n'
                    '        int state = dm_bake_gate_poll(&total, &done, &failed, &skipped);\n'
                    '        if (state >= 4) {   // NVN_PREP_READY / PARTIAL / FAILED\n'
                    '            [t invalidate]; timer = nil;\n'
                    '            front_progress(NULL, (long)done, (long)total);\n'
                    '            NSLog(@"[bake] gate open state=%d total=%u done=%u failed=%u skipped=%u", state, total, done, failed, skipped);\n'
                    '            front_ios_boot();\n'
                    '            return;\n'
                    '        }\n'
                    '        char title[128];\n'
                    '        snprintf(title, sizeof title, "Building game (failed %u, skipped %u)", failed, skipped);\n'
                    '        front_progress(title, (long)done, (long)(total ? total : 1));\n'
                    '    }];\n'
                    '    (void)timer;\n'
                    '}')
            replace('dm/ios/Sources/front_ios.m',
                    '    tv_attach();   // a TV connected while the launcher showed\n    front_ios_boot();',
                    '    tv_attach();   // a TV connected while the launcher showed\n'
                    '    dm_bake_gate_then_boot();   // bake gate: guest/menu held until the whole set is built or failures are reported')


            # ---- peak blasphemy: phone controls, advanced logs, black-scene
            # notes, English pre-settings (2026-12-27, Hamza order).
            # Controls: dm_peak_touch.inc inside DmGamepad (DM_PEAK_TOUCH=0 =
            # stock pad exactly). Logs: dm_peak_log.inc ([peak] per 300
            # frames, [peak-spike] 1/s, [peak-black]; DM_PEAK_LOG=0 off).
            # Black: primitive_id-free fragment entry main0_p retried
            # only when Metal rejects [[primitive_id]] (A13). No frame
            # timing cuts for this game: its own timing stays untouched.
            def replace_all(rel, old, new):
                dst = engine / rel
                body = dst.read_text()
                if old not in body:
                    raise ValueError(f'Classic engine overlay moved: {rel}: {old[:60]}')
                dst.write_text(body.replace(old, new))
                if dst not in additions: additions.append(dst)
            for src_rel, dst_rel in (
                    ('dm/ios/Sources/dm_peak_touch.inc', 'dm/ios/Sources/dm_peak_touch.inc'),
                    ('dm/gfx/nvn/legacy/dm_texcache.inc', 'dm/gfx/nvn/dm_texcache.inc'),
                    ('dm/gfx/nvn/legacy/dm_peak_log.inc', 'dm/gfx/nvn/dm_peak_log.inc')):
                shutil.copyfile(REPO / src_rel, engine / dst_rel)
                additions.append(engine / dst_rel)
            # ---- peak blasphemy test10: file-backed guest memory, ONE
            # lever. Test9 capture worked (432 registered, root_tex
            # 476 -> 303 MB) and the game still died at footprint
            # 2,330 MB / avail 17 MB frame 9,300: pool backing 914 MB +
            # unnamed non-Metal 1,031 MB, mostly touched guest pages.
            # dm_guest_file.inc (backport of the newer tree's
            # DM_GUEST_FILE) maps sparse unlinked files MAP_SHARED over
            # the same reservation at the same addresses, moving guest
            # pages out of phys_footprint; kernel writes back/evicts
            # instead of jetsam. No quality cut. DM_GUEST_FILE=0 (or any
            # setup failure, incl. under 1 GB free) = anonymous exactly.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/dm_guest_file.inc',
                            engine / 'dm/host/dm_guest_file.inc')
            additions.append(engine / 'dm/host/dm_guest_file.inc')
            svc = 'dm/host/hle_svc.c'
            replace(svc,
                    'static void *alias_windows_thread(void *arg);\n'
                    'static void *regions_thread(void *arg);\n'
                    'static void mem_init_once(void) {',
                    '#include "dm_guest_file.inc"   // test10 DM_GUEST_FILE backport; needs g_as/g_reserve/g_heap above\n'
                    'static void *alias_windows_thread(void *arg);\n'
                    'static void *regions_thread(void *arg);\n'
                    'static void mem_init_once(void) {')
            replace(svc,
                    '            (unsigned long long)(RESERVE - DM_GAME_MEM_ALIAS), error, strerror(error));\n'
                    '    }\n',
                    '            (unsigned long long)(RESERVE - DM_GAME_MEM_ALIAS), error, strerror(error));\n'
                    '    }\n'
                    '    dm_guest_file_init();   // test10: re-map the reservation over sparse files when DM_GUEST_FILE=1, else anonymous untouched\n')
            replace(svc,
                    'static int guest_release(uintptr_t lo, uintptr_t hi) {\n'
                    '    if (mmap((void *)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED) return 1;',
                    'static int guest_release(uintptr_t lo, uintptr_t hi) {\n'
                    '    if (g_gf_n) return dm_guest_file_release(lo, hi);   // test10: PROT_NONE + punch, backing stays file-backed\n'
                    '    if (mmap((void *)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED) return 1;')
            replace(svc,
                    '        g_heap_cur = size;\n',
                    '        dm_guest_file_heap_grow(size);   // test10: grow-back over the files reads 0 (wired pages keep bytes through a punch)\n'
                    '        g_heap_cur = size;\n')
            replace('dm/ios/Sources/main.m',
                    '    setenv("DM_TEMP", [doc stringByAppendingPathComponent:@"temp"].fileSystemRepresentation, 0);\n',
                    '    setenv("DM_TEMP", [doc stringByAppendingPathComponent:@"temp"].fileSystemRepresentation, 0);\n'
                    '    setenv("DM_GUEST_FILE_DIR", NSTemporaryDirectory().fileSystemRepresentation, 0);   // test10 DM_GUEST_FILE keeps the guest memory files there\n')
            pad = 'dm/ios/Sources/DmGamepad.m'
            # Xcode 26 SDK (weak macos-15) lacks the iOS 27 deviceMotionBody
            # property: set it by KVC under the same @available guard.
            replace(pad, 'g_motion.deviceMotionBody = body;',
                    '[g_motion setValue:body forKey:@"deviceMotionBody"];')
            replace(pad, '@implementation DmGamepad {',
                    '@interface DmGamepad (PeakTouch)\n'
                    '- (CGRect)corner; - (CGRect)safe; - (CGFloat)u;\n'
                    '- (BOOL)peakEnabled; - (void)peakLayout; - (void)peakRefresh; - (void)peakApplyLayout;\n'
                    '- (CGRect)pkPanelRect; - (CGRect)pkSliderRect; - (CGRect)pkDoneRect; - (CGRect)pkResetRect;\n'
                    '- (void)pkSetEditing:(BOOL)on; - (void)pkSliderTo:(CGPoint)p;\n'
                    '- (void)peakTick; - (void)peakResetState;\n'
                    '- (void)peakTouchesBegan:(NSSet<UITouch *> *)ts;\n'
                    '- (void)peakTouchesMoved:(NSSet<UITouch *> *)ts;\n'
                    '- (void)peakEndTouches:(NSSet<UITouch *> *)ts;\n'
                    '@end\n'
                    'static CGFloat dist(CGPoint a, CGPoint b);\n'
                    '@implementation DmGamepad {')
            replace(pad, '- (void)applyLayout {   // show / hide the controls for the current layout',
                    '#include "dm_peak_touch.inc"\n'
                    '- (void)applyLayout {   // show / hide the controls for the current layout\n'
                    '    if ([self peakEnabled]) { [self peakApplyLayout]; return; }')
            replace(pad, '- (void)layoutSubviews {\n    [super layoutSubviews];',
                    '- (void)layoutSubviews {\n    [super layoutSubviews];\n'
                    '    if ([self peakEnabled]) { [self peakLayout]; return; }')
            replace(pad, '- (void)refresh {   // pressed state',
                    '- (void)refresh { if ([self peakEnabled]) { [self peakRefresh]; return; }   // pressed state')
            replace(pad, '- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {',
                    '- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {\n'
                    '    if ([self peakEnabled] && !_padOff) { [self peakTouchesBegan:ts]; return; }')
            replace(pad, '- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {',
                    '- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {\n'
                    '    if ([self peakEnabled] && !_padOff) { [self peakTouchesMoved:ts]; return; }')
            replace(pad, '- (void)endTouches:(NSSet<UITouch *> *)ts tapped:(BOOL)ended {',
                    '- (void)endTouches:(NSSet<UITouch *> *)ts tapped:(BOOL)ended {\n'
                    '    if ([self peakEnabled]) { [self peakEndTouches:ts]; return; }')
            replace(pad, '- (void)reset { _hoverValid = NO;',
                    '- (void)reset { [self peakResetState]; _hoverValid = NO;')
            replace(pad, '[weakSelf updateSkillFaceLayout];   // the main run loop owns geometry and touch routing together',
                    '[weakSelf updateSkillFaceLayout]; [weakSelf peakTick];   // the main run loop owns geometry and touch routing together')
            # Renderer: [peak] logs + conditional-render counters + black notes
            replace(legacy_renderer,
                    'void mtl_set_frame(uint64_t f) { atomic_store(&g_cur_frame, f); if (g_ub_n) ub_frame(f); }',
                    'static void dm_peak_log_frame(uint64_t); static void dm_peak_log_stat(unsigned long long, unsigned long long);\n'
                    'static void dm_peak_watch_stat(unsigned long long);   // watcher, defined in dm_bake.inc\n'
                    'static void dm_peak_black_note(const char *, const char *); static void dm_peak_cond_note(int, int);\n'
                    'static uint64_t pk_cond_skip, pk_cond_draw;\n'
                    'void mtl_set_frame(uint64_t f) { atomic_store(&g_cur_frame, f); if (g_ub_n) ub_frame(f); dm_peak_log_frame(f); }')
            replace(legacy_renderer,
                    'void mtl_mem_stat(unsigned long long frame, unsigned long long rss_mb) {',
                    '#include "dm_peak_log.inc"\n'
                    'void mtl_mem_stat(unsigned long long frame, unsigned long long rss_mb) {\n'
                    '    dm_peak_log_stat(frame, rss_mb);   // [peak] per-300-frames line (DM_PEAK_LOG=0 off)')
            replace(legacy_renderer,
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    PD("E %llu render enable %d", g_stat_pass, rc->mode == 2);',
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    dm_peak_cond_note(would_skip, 1);\n'
                    '                    PD("E %llu render enable %d", g_stat_pass, rc->mode == 2);')
            replace(legacy_renderer,
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    PD("E %llu conditional render %s addr=%#llx values %llu / %llu%s%s", g_stat_pass,',
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    dm_peak_cond_note(would_skip, known);\n'
                    '                    PD("E %llu conditional render %s addr=%#llx values %llu / %llu%s%s", g_stat_pass,')
            # ---- peak blasphemy whole-game bit-by-bit build + RAM cap
            # + watcher (Hamza order 2026-12-28, audit §7-§11):
            # dm_texcache.inc decompresses UnityFS bundles on device in
            # capped batches into a lossless disk cache (only 17 of 4,211
            # manifest rows have a contiguous romfs offset; the rest are
            # LZ4HC bundle payload), page-warms every bundle, and caps
            # resident cache-proven textures with an LRU. DM_BAKE=0 or
            # DM_TEXCACHE=0 restores today's game exactly. Small wins:
            # spare cap, staging slot cap + pressure release, drawable
            # capped to panel-native pixels.
            replace(legacy_renderer,
                    'static id<MTLTexture> tex_mtl_(const tex_t *ct);',
                    'static int dm_texcache_initial(const tex_t *, id<MTLTexture>);\n'
                    'static int dm_texcache_reload(const tex_t *, id<MTLTexture> *);\n'
                    'static void dm_texcache_touch(id<MTLTexture>);\n'
                    'static void dm_texcache_register_packaged(const tex_t *, id<MTLTexture>);\n'
                    'static void dm_texcache_register_resolved(const tex_t *, id, int);\n'
                    'static void dm_texcache_forget(uint64_t);\n'
                    'static int dm_texcache_spare_keep(id<MTLTexture>);\n'
                    'static void dm_texcache_capture_copy(const tex_t *, id<MTLTexture>, const void *, uint64_t, size_t, uint32_t, uint32_t, int32_t, int32_t, int32_t, unsigned, unsigned, int);\n'
                    'static id<MTLTexture> tex_mtl_(const tex_t *ct);')
            replace(legacy_renderer,
                    'static void tex_format_stat(void) {',
                    '#include "dm_texcache.inc"\n'
                    'static void tex_format_stat(void) {')
            replace(legacy_renderer,
                    '        tex_put(t->serial, pk);\n        return pk->tex;',
                    '        tex_put(t->serial, pk);\n'
                    '        dm_texcache_register_packaged(t, pk->tex);   // test3 fix: packaged branch never registered (registered=0)\n'
                    '        return pk->tex;')
            replace(legacy_renderer,
                    '    if (have) return have;',
                    '    if (have) { dm_texcache_register_resolved(t, have, 3); return have; }\n'
                    '    { id<MTLTexture> reloaded = nil;   // evicted cache-proven texture: reload from disk cache\n'
                    '      if (dm_texcache_reload(t, &reloaded)) return reloaded; }')
            replace(legacy_renderer,
                    '    if (shared) { tex_put(t->serial, shared); return shared; }',
                    '    if (shared) { tex_put(t->serial, shared); dm_texcache_register_resolved(t, shared, 2); return shared; }')
            replace(legacy_renderer,
                    '        res_add(mt); if (!legacy_initial_content(t, mt)) { uint32_t apf; tex_zero_fill(mt, bc_astc(t, &apf)); }   // register residency before initialization',
                    '        res_add(mt); if (!dm_texcache_initial(t, mt)) { uint32_t apf; tex_zero_fill(mt, bc_astc(t, &apf)); }   // register residency before initialization; texcache proves cache backing by content hash, else today\'s initial-content path')
            replace(legacy_renderer,
                    '                pk->spare = old; pk->spare_fence = g_fence + 1;',
                    '                if (dm_texcache_spare_keep(old)) { pk->spare = old; pk->spare_fence = g_fence + 1; }'
                    ' else { defer_obj_release(old); pk->spare = nil; pk->spare_fence = 0; }   /* spare cap audit 6-3; no trailing line comment: original line continues */')
            # Test9 copy-source capture: count GPU writes per captured
            # serial (gpu_tex_mark hook) and capture exact upload bytes
            # in copy_b2t after its gpu_tex_mark, before the blit.
            replace(legacy_renderer,
                    'static void gpu_tex_mark(uint64_t serial) {\n    if (!serial) return;',
                    'static void dm_texcache_gpu_write(uint64_t);   // test9 capture dirty tracking, defined in dm_texcache.inc\n'
                    'static void gpu_tex_mark(uint64_t serial) {\n    if (!serial) return;\n    dm_texcache_gpu_write(serial);')
            replace(legacy_renderer,
                    '    gpu_tex_mark(c->tex->serial);\n    uint32_t upf; int ubpp;',
                    '    gpu_tex_mark(c->tex->serial);\n'
                    '    { id<MTLBuffer> cap_src = (__bridge id<MTLBuffer>)mb;   // test9: capture exact uploaded bytes, hash-proven eviction\n'
                    '      if (cap_src.contents) dm_texcache_capture_copy(c->tex, t, (const uint8_t *)cap_src.contents + mo, img * (uint64_t)nz, row, c->r.width, c->r.height, c->r.xoffset, c->r.yoffset, c->r.zoffset, level, layer0, nz); }\n'
                    '    uint32_t upf; int ubpp;')
            replace(legacy_renderer,
                    '        size_t want = UP_SLOT_BLOCK; while (want < need) want <<= 1;',
                    '        size_t want = UP_SLOT_BLOCK; while (want < need && want < (16u << 20)) want <<= 1;   // staging slot cap 16 MiB (audit §6 #4); larger uploads use retired overflow blocks')
            replace(legacy_renderer,
                    'void mtl_tex_release(tex_t *t) {\n    if (!t->serial) return;',
                    'void mtl_tex_release(tex_t *t) {\n    if (!t->serial) return;\n'
                    '    dm_texcache_forget(t->serial);   // guest finalized it: registry must not pin it')
            replace(legacy_renderer,
                    '        attach(pd.colorAttachments[i], R.rt.color[i], &R.rt.cview[i], R.rt.has_cview[i]);',
                    '        attach(pd.colorAttachments[i], R.rt.color[i], &R.rt.cview[i], R.rt.has_cview[i]);\n'
                    '        dm_peak_rt_note(pd.colorAttachments[i].texture);   // RT tag by attachment use, not usage bit')
            replace(legacy_renderer,
                    '        attach(pd.depthAttachment, R.rt.depth, &R.rt.dview, R.rt.has_dview);',
                    '        attach(pd.depthAttachment, R.rt.depth, &R.rt.dview, R.rt.has_dview);\n'
                    '        dm_peak_rt_note(pd.depthAttachment.texture);')
            replace('dm/ios/Sources/front_ios.m',
                    '- (void)layoutSubviews {\n    [super layoutSubviews];\n'
                    '    CAMetalLayer *l = (CAMetalLayer *)self.layer;\n'
                    '    l.drawableSize = CGSizeMake(self.bounds.size.width * l.contentsScale, self.bounds.size.height * l.contentsScale);\n}',
                    '- (void)layoutSubviews {\n    [super layoutSubviews];\n'
                    '    CAMetalLayer *l = (CAMetalLayer *)self.layer;\n'
                    '    CGSize ds = CGSizeMake(self.bounds.size.width * l.contentsScale, self.bounds.size.height * l.contentsScale);\n'
                    '    // Drawable cap to panel-native pixels (audit §6 #5): the\n'
                    '    // 16:9-letterboxed view at scale 2 made a 2000x1125 drawable\n'
                    '    // on the 1792x828 iPhone 11 panel; cap the long side to the\n'
                    '    // panel long side, aspect preserved. Main screen only (TV\n'
                    '    // keeps its own 1080p cap); DM_PEAK_DRAWABLE_CAP=0 off.\n'
                    '    const char *dcap = getenv("DM_PEAK_DRAWABLE_CAP");\n'
                    '    if ((!dcap || strcmp(dcap, "0")) && self.window.screen == UIScreen.mainScreen && ds.width > 0) {\n'
                    '        CGSize nb = UIScreen.mainScreen.nativeBounds.size;\n'
                    '        CGFloat panel_long = MAX(nb.width, nb.height);\n'
                    '        if (panel_long > 0 && ds.width > panel_long) {\n'
                    '            ds.height = floor(ds.height * panel_long / ds.width);\n'
                    '            ds.width = panel_long;\n'
                    '        }\n'
                    '    }\n'
                    '    l.drawableSize = ds;\n}')
            # ---- peak blasphemy fix build (Hamza iPhone 11 test1,
            # 2026-12-28): archive persistence poisoned by a fragment-less
            # pipeline (saved=97 of added=841, write_failed permanent),
            # checkpoint ok without persistence, crash exiting the
            # starting cave at footprint 2343MB/avail ~41MB with no
            # CRASH line (jetsam signature, not proven). Fixes, each
            # guarded so the working game path is unchanged:
            #  - fragment/vertex-less render descriptors (depth-only
            #    warm rows, TF) are never archived; they still build
            #    and draw exactly as before, just unarchived.
            #  - a serialize failure resets the in-memory archive
            #    (previous file retained) instead of permanently
            #    disabling persistence; write_failed stays set for the
            #    process so dm_bake invalidates its checkpoint and the
            #    next launch rebakes honestly. CACHE_ABI bump abandons
            #    the poisoned archive on device.
            #  - warm first-failure reasons logged (87/229 failed in
            #    test1 with no reasons).
            #  - uncaught-exception + memory-warning handlers in
            #    main.m (log + breadcrumb dump + ghost/deferred purge
            #    in dm_peak_log.inc). Log generations already exist in
            #    classic main.m (Logs/previous-1..4 + crash archive).
            # Test3 archive fix: sharded archive copy (8 shards, exact
            # flush-failure stage/size/free log, reset only failing shard).
            # Based on classic+pso-9 overlay, eligibility unchanged.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/nvn_pipeline_cache.m',
                            engine / 'dm/gfx/nvn/nvn_pipeline_cache.m')
            additions.append(engine / 'dm/gfx/nvn/nvn_pipeline_cache.m')
            # Header copy too: quarantined counter + CACHE_ABI accessor
            # (test5 archive quarantine; bake identity folds the ABI in).
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/nvn_pipeline_cache.h',
                            engine / 'dm/gfx/nvn/nvn_pipeline_cache.h')
            additions.append(engine / 'dm/gfx/nvn/nvn_pipeline_cache.h')
            # Single log only (Hamza order, test5): no previous-1..4, no
            # log.prev, no Logs/Crashes archive. Existing old generations
            # are removed idempotently at every boot; freopen("w") below
            # truncates log.txt itself, untouched so the handler-install
            # replace still matches exactly once. A log problem must
            # never block boot (classic returned 0 on archive failure).
            replace('dm/ios/Sources/main.m',
                    '    // Log: the host only writes to stderr; redirect it to Documents/log.txt (the previous one is kept as log.prev.txt), retrieve it from the Files app when something goes wrong\n'
                    '    NSString *log = [doc stringByAppendingPathComponent:@"log.txt"], *prev = [doc stringByAppendingPathComponent:@"log.prev.txt"];\n'
                    '    // Keep a bounded history across repeated launches: the report being\n'
                    '    // investigated must survive the player\'s attempts to reopen the game.\n'
                    '    NSString *history = [doc stringByAppendingPathComponent:@"Logs"];\n'
                    '    [fm createDirectoryAtPath:history withIntermediateDirectories:YES attributes:nil error:nil];\n'
                    '    // Do not rotate away the evidence if a crash archive could not be made.\n'
                    '    if (!dm_archive_crash_log(log, history) || !dm_archive_crash_log(prev, history)) {\n'
                    '        NSLog(@"[RED] boot: cannot preserve crash log; existing reports retained");\n'
                    '        return 0;\n'
                    '    }\n'
                    '    if ([fm fileExistsAtPath:prev]) {\n'
                    '        NSString *last = [history stringByAppendingPathComponent:@"previous-4.txt"];\n'
                    '        [fm removeItemAtPath:last error:nil];\n'
                    '        for (int i = 3; i >= 1; i--) {\n'
                    '            NSString *a = [history stringByAppendingPathComponent:[NSString stringWithFormat:@"previous-%d.txt", i]];\n'
                    '            NSString *b = [history stringByAppendingPathComponent:[NSString stringWithFormat:@"previous-%d.txt", i + 1]];\n'
                    '            [fm moveItemAtPath:a toPath:b error:nil];\n'
                    '        }\n'
                    '        [fm moveItemAtPath:prev toPath:[history stringByAppendingPathComponent:@"previous-1.txt"] error:nil];\n'
                    '    }\n'
                    '    [fm moveItemAtPath:log toPath:prev error:nil];\n',
                    '    // Log: single current log only (peak blasphemy order):\n'
                    '    // Documents/log.txt, truncated each launch. No log.prev,\n'
                    '    // no Logs/previous-1..4, no Logs/Crashes; stale generations\n'
                    '    // from older builds are removed here, idempotently.\n'
                    '    NSString *log = [doc stringByAppendingPathComponent:@"log.txt"];\n'
                    '    [fm removeItemAtPath:[doc stringByAppendingPathComponent:@"log.prev.txt"] error:nil];\n'
                    '    [fm removeItemAtPath:[doc stringByAppendingPathComponent:@"Logs"] error:nil];\n')
            replace(legacy_renderer,
                    '        for (NSString *line in rows) {\n'
                    '            prepare_foreground_wait();\n'
                    '            @autoreleasepool {\n'
                    '                int result = warm_row(line, dict);\n'
                    '                if (result == 1) atomic_fetch_add(&g_prepare_failed, 1);',
                    '        int warm_fail_logged = 0;   // peak: first warm failure reasons (test1: 87 failed, none logged)\n'
                    '        for (NSString *line in rows) {\n'
                    '            prepare_foreground_wait();\n'
                    '            @autoreleasepool {\n'
                    '                int result = warm_row(line, dict);\n'
                    '                if (result == 1) { atomic_fetch_add(&g_prepare_failed, 1);\n'
                    '                    if (warm_fail_logged++ < 8) MLOG("[bake] warm first-failure: %.100s", line.UTF8String); }')
            replace('dm/ios/Sources/main.m', 'static int boot_env(void) {',
                    '#include <os/proc.h>\n'
                    '__attribute__((weak)) extern void dm_peak_breadcrumb_dump(const char *);\n'
                    '__attribute__((weak)) extern void dm_peak_memory_warning(void);\n'
                    'static void dm_peak_exception_handler(NSException *e) {\n'
                    '    fprintf(stderr, "[peak-crash] uncaught exception %s: %s\\n", e.name.UTF8String ?: "-", e.reason.UTF8String ?: "-");\n'
                    '    for (NSString *frame in e.callStackSymbols) fprintf(stderr, "[peak-crash] %s\\n", frame.UTF8String);\n'
                    '    if (&dm_peak_breadcrumb_dump) dm_peak_breadcrumb_dump("exception");\n'
                    '    fflush(stderr); fsync(fileno(stderr));\n'
                    '}\n'
                    'static void dm_peak_install_handlers(void) {\n'
                    '    NSSetUncaughtExceptionHandler(dm_peak_exception_handler);\n'
                    '    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification *n) {\n'
                    '        fprintf(stderr, "[peak-pressure] memory warning avail=%lluMB\\n", (unsigned long long)(os_proc_available_memory() >> 20));\n'
                    '        fflush(stderr);\n'
                    '        if (&dm_peak_memory_warning) dm_peak_memory_warning();\n'
                    '    }];\n'
                    '    fprintf(stderr, "[peak] exception + memory-warning handlers installed\\n");\n'
                    '}\n'
                    'static int boot_env(void) {')
            replace('dm/ios/Sources/main.m',
                    '    if (freopen(log.fileSystemRepresentation, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);\n'
                    '    else NSLog(@"[RED] boot: cannot open Documents log (errno %d)", errno);',
                    '    if (freopen(log.fileSystemRepresentation, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);\n'
                    '    else NSLog(@"[RED] boot: cannot open Documents log (errno %d)", errno);\n'
                    '    fprintf(stderr, "[peak] single-log Documents/log.txt only: no log.prev, no Logs/previous, no crash archive\\n");\n'
                    '    dm_peak_install_handlers();   // peak: exception + memory-warning logging/purge')
            # primitive_id fallback entry (main0_p, built by dmsh_build below)
            replace(legacy_renderer,
                    '@interface NvShader : NSObject { @public id<MTLFunction> fn, tf_fn, fn_d, fn_u;',
                    '@interface NvShader : NSObject { @public id<MTLFunction> fn, tf_fn, fn_d, fn_u, fn_p;')
            replace(legacy_renderer,
                    '        if (j[@"entry_u"]) {',
                    '        if (j[@"entry_p"]) o->fn_p = [lib newFunctionWithName:j[@"entry_p"]];\n'
                    '        if (j[@"entry_u"]) {')
            replace(legacy_renderer,
                    'static id<MTLRenderPipelineState> pso_build(const pso_key *k, NvShader *vs, NvShader *fs, id<MTLFunction> fsfn, int merged, int specialized, NSError **error) {',
                    'static int g_pso_quiet;   // bake canonical phase: failures counted + first 8 logged there, not one RED line each\n'
                    'static void dm_peak_pso_miss_note(const char *, const char *, unsigned long, unsigned long, unsigned long, unsigned long);   // [peak-coverage] runtime archive-miss failure log, defined in dm_bake.inc\n'
                    'static id<MTLRenderPipelineState> pso_build(const pso_key *k, NvShader *vs, NvShader *fs, id<MTLFunction> fsfn, int merged, int specialized, NSError **error) {')
            # Runtime pipeline coverage: archive miss in pso_build after
            # the bake gate logs a [peak-coverage] failure with identity
            # (dm_bake.inc); compile still proceeds, never silent.
            replace(legacy_renderer,
                    '    id<MTLRenderPipelineState> ps = nvn_cached_render_specialized(g_dev, d, specialized, error);',
                    '    nvn_cache_status cov_before; nvn_cache_snapshot(&cov_before);\n'
                    '    id<MTLRenderPipelineState> ps = nvn_cached_render_specialized(g_dev, d, specialized, error);\n'
                    '    { nvn_cache_status cov_after; nvn_cache_snapshot(&cov_after);\n'
                    '      if (cov_after.misses > cov_before.misses)\n'
                    '          dm_peak_pso_miss_note(vs->key, fs ? fs->key : "-",\n'
                    '              (unsigned long)d.colorAttachments[0].pixelFormat,\n'
                    '              (unsigned long)d.depthAttachmentPixelFormat,\n'
                    '              (unsigned long)d.stencilAttachmentPixelFormat,\n'
                    '              (unsigned long)d.inputPrimitiveTopology); }')
            replace(legacy_renderer,
                    '    if (!ps) MLOG("[RED] Pipeline descriptor rejected',
                    '    if (!ps && fs && fs->fn_p && d.fragmentFunction != fs->fn_p &&\n'
                    '        [why containsString:@"primitive_id"]) {\n'
                    '        // A13 rejects [[primitive_id]] in a fragment function. The\n'
                    '        // translator also builds main0_p with primitive_id := 0,\n'
                    '        // exact for a single-primitive (fullscreen) pass; retry\n'
                    '        // only on this rejection, never as the default entry.\n'
                    '        d.fragmentFunction = fs->fn_p;\n'
                    '        NSError *retry = nil;\n'
                    '        ps = nvn_cached_render_specialized(g_dev, d, specialized, &retry);\n'
                    '        if (ps) MLOG("[peak-black] primitive_id fallback main0_p built vs=%s fs=%s topology=%u formats=%lu/%lu/%lu",\n'
                    '                     vs->key, fs->key, k->topology,\n'
                    '                     (unsigned long)d.colorAttachments[0].pixelFormat,\n'
                    '                     (unsigned long)d.depthAttachmentPixelFormat,\n'
                    '                     (unsigned long)d.stencilAttachmentPixelFormat);\n'
                    '        else if (error) *error = retry ?: *error;\n'
                    '    }\n'
                    '    if (!ps && !g_pso_quiet) MLOG("[RED] Pipeline descriptor rejected')
            replace(legacy_renderer,
                    '    if (!ps) { MLOG("[RED] Render pipeline failed vs=%s fs=%s pass=%llu formats=%u/%u/%u depth=%d/%d bound-depth=%llu dt=%d dw=%d topology=%u: %s", vs->key, fs ? fs->key : "-", (unsigned long long)g_pass.serial, k.cfmt[0], k.dfmt, k.sfmt, g_pass.hd, g_pass.hs, (unsigned long long)(R.rt.depth ? R.rt.depth->serial : 0), S.ds.dt, S.ds.dw, k.topology, e.localizedDescription.UTF8String); hm_put_id(&g_pso_fail, &k, NSNull.null);',
                    '    if (!ps) { MLOG("[RED] Render pipeline failed vs=%s fs=%s pass=%llu formats=%u/%u/%u depth=%d/%d bound-depth=%llu dt=%d dw=%d topology=%u: %s", vs->key, fs ? fs->key : "-", (unsigned long long)g_pass.serial, k.cfmt[0], k.dfmt, k.sfmt, g_pass.hd, g_pass.hs, (unsigned long long)(R.rt.depth ? R.rt.depth->serial : 0), S.ds.dt, S.ds.dw, k.topology, e.localizedDescription.UTF8String);\n'
                    '        dm_peak_black_note("pipeline", e.localizedDescription.UTF8String);\n'
                    '        MLOG("[peak-black] pass=%llu target=%ux%u fmt=%u topology=%u vs=%s fs=%s exposure=unknown(not host state) cond_skip=%llu cond_draw=%llu", (unsigned long long)g_pass.serial, R.rt.n && R.rt.color[0] ? R.rt.color[0]->d.width : 0, R.rt.n && R.rt.color[0] ? R.rt.color[0]->d.height : 0, k.cfmt[0], k.topology, vs->key, fs ? fs->key : "-", (unsigned long long)pk_cond_skip, (unsigned long long)pk_cond_draw);\n'
                    '        hm_put_id(&g_pso_fail, &k, NSNull.null);')
            # Translator: primitive_id-free fragment entry main0_p
            replace('dm/gfx/tools/dmsh_build.py', 'def fs_dual(src):',
                    'def fs_primitive(src):\n'
                    '    """A primitive_id-free copy of a fragment main0 as main0_p, with\n'
                    '    primitive_id := 0. Apple A13 rejects [[primitive_id]] in a\n'
                    '    fragment function at pipeline creation; the host retries with\n'
                    '    this entry only on that rejection. Exact for a\n'
                    '    single-primitive (fullscreen) pass, which is the pass that\n'
                    '    failed on device (a 320x180 image pass in another title). Returns the\n'
                    '    extra source or None when the form is not recognised."""\n'
                    '    if "[[primitive_id]]" not in src: return None\n'
                    '    m = re.search(r"^.*\\bfragment\\s+main0_out\\s+main0\\s*\\(", src, re.M)\n'
                    '    if not m: return None\n'
                    '    body = re.sub(r"\\bmain0\\s*\\(", "main0_p(", src[m.start():], count=1)\n'
                    '    struct_p = ""\n'
                    '    pm = re.search(r"\\b(?:uint|int)\\s+(\\w+)\\s*\\[\\[primitive_id\\]\\]", body)\n'
                    '    if pm:\n'
                    '        name = pm.group(1)\n'
                    '        body = re.sub(r",\\s*(?:uint|int)\\s+" + name + r"\\s*\\[\\[primitive_id\\]\\]", "", body, count=1)\n'
                    '        body = re.sub(r"(?:uint|int)\\s+" + name + r"\\s*\\[\\[primitive_id\\]\\]\\s*,\\s*", "", body, count=1)\n'
                    '        if "[[primitive_id]]" in body: return None\n'
                    '    else:\n'
                    '        st = re.search(r"struct\\s+(main0_in)\\s*\\{(.*?)\\};", src, re.S)\n'
                    '        if not st: return None\n'
                    '        mm = re.search(r"\\n\\s*(?:uint|int)\\s+(\\w+)\\s*\\[\\[primitive_id\\]\\];", st.group(2))\n'
                    '        if not mm: return None\n'
                    '        name = mm.group(1)\n'
                    '        struct_p = "struct main0_in_p\\n{" + st.group(2).replace(mm.group(0), "\\n") + "};\\n"\n'
                    '        body = body.replace("main0_in", "main0_in_p", 1)\n'
                    '        body = re.sub(r"\\b\\w+\\." + name + r"\\b", name, body)\n'
                    '    i = body.find("{")\n'
                    '    if i < 0: return None\n'
                    '    body = body[:i + 1] + f"\\n    uint {name} = 0;   // main0_p: primitive_id-free (A13)" + body[i + 1:]\n'
                    '    return "\\n" + struct_p + body\n'
                    '\n'
                    'def fs_dual(src):')
            replace('dm/gfx/tools/dmsh_build.py',
                    "    fu, fmask = fs_uint(src) if j['stage'] == 'ps' else (None, 0)",
                    "    fp = fs_primitive(src) if j['stage'] == 'ps' else None   # primitive_id-free entry (see fs_primitive)\n"
                    "    fu, fmask = fs_uint(src) if j['stage'] == 'ps' else (None, 0)")
            replace('dm/gfx/tools/dmsh_build.py',
                    "    if fu or fd: plain = src; open(msl, 'w').write((fu or src) + (fd or ''))",
                    "    if fu or fd or fp: plain = src; open(msl, 'w').write((fu or src) + (fd or '') + (fp or ''))")
            replace('dm/gfx/tools/dmsh_build.py',
                    "        if not lay and not fu and not fd: return 'metal failed', str(e)[:160], None",
                    "        if not lay and not fu and not fd and not fp: return 'metal failed', str(e)[:160], None")
            replace('dm/gfx/tools/dmsh_build.py',
                    "        open(msl, 'w').write(plain); lay = fu = fd = None",
                    "        open(msl, 'w').write(plain); lay = fu = fd = fp = None")
            replace('dm/gfx/tools/dmsh_build.py',
                    "            **({'entry_layer': 'main0_l', 'entry_layer_z': 'main0_lz', 'layer_from': lay} if lay else {}), **({'entry_u': 'main0_u'} if fu else {}), **({'entry_m': 'main0_m', 'uint_mask_m': fmask} if fu and fmask else {}), **({'entry_d': 'main0_d'} if fd else {}),",
                    "            **({'entry_layer': 'main0_l', 'entry_layer_z': 'main0_lz', 'layer_from': lay} if lay else {}), **({'entry_u': 'main0_u'} if fu else {}), **({'entry_m': 'main0_m', 'uint_mask_m': fmask} if fu and fmask else {}), **({'entry_d': 'main0_d'} if fd else {}), **({'entry_p': 'main0_p'} if fp else {}),")
            # English pre-settings: every user-facing Chinese string in
            # the classic iOS front end, string by string. The launcher
            # dictionary values become their English keys (70 entries);
            # cloud-save, FPS label, alerts and pad labels translated.
            for old, new in (
                    ("\"Game\": \"游戏\"", "\"Game\": \"Game\""),
                    ("\"Frame generation\": \"插帧\"", "\"Frame generation\": \"Frame generation\""),
                    ("\"Off\": \"关闭\"", "\"Off\": \"Off\""),
                    ("\"Optical flow (experimental)\": \"光流插帧（实验性）\"", "\"Optical flow (experimental)\": \"Optical flow (experimental)\""),
                    ("\"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\": \"每两个真实帧之间生成一张中间画面。此模式使用图像光流，不是 Apple MetalFX 原生插帧；开启时真实目标最高 60 帧，争取 120Hz 显示。快速移动的文字、界面可能变形。\"", "\"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\": \"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\""),
                    ("\"Controls\": \"操作\"", "\"Controls\": \"Controls\""),
                    ("\"Performance\": \"性能\"", "\"Performance\": \"Performance\""),
                    ("\"Version\": \"版本\"", "\"Version\": \"Version\""),
                    ("\"Play\": \"开始游戏\"", "\"Play\": \"Play\""),
                    ("\"Reset to tested defaults\": \"恢复已验证的默认设置\"", "\"Reset to tested defaults\": \"Reset to tested defaults\""),
                    ("\"Brings back all settings this game was tested with.\": \"恢复此游戏经过测试的默认设置。\"", "\"Brings back all settings this game was tested with.\": \"Brings back all settings this game was tested with.\""),
                    ("\"Memory available\": \"可用内存\"", "\"Memory available\": \"Memory available\""),
                    ("\"Set at launch\": \"由启动参数设定\"", "\"Set at launch\": \"Set at launch\""),
                    ("\"Set by an env file\": \"由配置文件设定\"", "\"Set by an env file\": \"Set by an env file\""),
                    ("\"Frame rate\": \"目标帧率\"", "\"Frame rate\": \"Frame rate\""),
                    ("\"30 fps\": \"30 帧/秒\"", "\"30 fps\": \"30 fps\""),
                    ("\"60 fps\": \"60 帧/秒\"", "\"60 fps\": \"60 fps\""),
                    ("\"120 fps\": \"120 帧/秒\"", "\"120 fps\": \"120 fps\""),
                    ("\"Experimental engine timing target; actual performance and game speed need device testing.\": \"实验性帧率目标；实际帧率和游戏速度需要实机测试。\"", "\"Experimental engine timing target; actual performance and game speed need device testing.\": \"Experimental engine timing target; actual performance and game speed need device testing.\""),
                    ("\"Original 30 fps\": \"原版 30 帧/秒\"", "\"Original 30 fps\": \"Original 30 fps\""),
                    ("\"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\": \"解除 30 帧限制，并按实际经过时间推进游戏。实际帧率取决于设备性能。\"", "\"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\": \"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\""),
                    ("\"Unavailable pending shader fix\": \"等待着色器修复，暂不可用\"", "\"Unavailable pending shader fix\": \"Unavailable pending shader fix\""),
                    ("\"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\": \"此游戏的双源混合着色器仍需修复，暂时使用已能运行的标准渲染管线。\"", "\"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\": \"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\""),
                    ("\"Dynamic resolution\": \"动态分辨率\"", "\"Dynamic resolution\": \"Dynamic resolution\""),
                    ("\"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\": \"根据负载在 70% 至 100% 之间调整分辨率。关闭后使用所选主机模式的完整分辨率。\"", "\"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\": \"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\""),
                    ("\"Render scale\": \"内部渲染比例\"", "\"Render scale\": \"Render scale\""),
                    ("\"Console mode\": \"主机模式\"", "\"Console mode\": \"Console mode\""),
                    ("\"Docked\": \"底座模式\"", "\"Docked\": \"Docked\""),
                    ("\"Handheld\": \"掌机模式\"", "\"Handheld\": \"Handheld\""),
                    ("\"Upscaling\": \"超分辨率\"", "\"Upscaling\": \"Upscaling\""),
                    ("\"Standard\": \"标准缩放（关闭超分）\"", "\"Standard\": \"Standard\""),
                    ("\"MetalFX\": \"MetalFX 超分辨率\"", "\"MetalFX\": \"MetalFX\""),
                    ("\"Uses more GPU time and can increase heat.\": \"需要额外 GPU 运算，可能增加发热；是否更流畅取决于内部渲染分辨率和设备性能。\"", "\"Uses more GPU time and can increase heat.\": \"Uses more GPU time and can increase heat.\""),
                    ("\"Game language\": \"游戏语言\"", "\"Game language\": \"Game language\""),
                    ("\"Display mode\": \"显示模式\"", "\"Display mode\": \"Display mode\""),
                    ("\"Window\": \"窗口\"", "\"Window\": \"Window\""),
                    ("\"Fullscreen\": \"全屏\"", "\"Fullscreen\": \"Fullscreen\""),
                    ("\"Frame-rate counter\": \"显示实际帧率\"", "\"Frame-rate counter\": \"Frame-rate counter\""),
                    ("\"Touch feedback\": \"触控振动反馈\"", "\"Touch feedback\": \"Touch feedback\""),
                    ("\"Game rumble\": \"游戏振动\"", "\"Game rumble\": \"Game rumble\""),
                    ("\"Rumble strength\": \"振动强度\"", "\"Rumble strength\": \"Rumble strength\""),
                    ("\"Rumble cutoff\": \"振动过滤阈值\"", "\"Rumble cutoff\": \"Rumble cutoff\""),
                    ("\"Frame buffering\": \"帧缓冲\"", "\"Frame buffering\": \"Frame buffering\""),
                    ("\"Up to one frame more display latency.\": \"可能增加最多一帧的显示延迟。\"", "\"Up to one frame more display latency.\": \"Up to one frame more display latency.\""),
                    ("\"Metal 4 pipelines\": \"Metal 4 渲染管线\"", "\"Metal 4 pipelines\": \"Metal 4 pipelines\""),
                    ("\"Keeps a pipeline archive; uses more memory.\": \"保留渲染管线缓存，会占用更多内存。\"", "\"Keeps a pipeline archive; uses more memory.\": \"Keeps a pipeline archive; uses more memory.\""),
                    ("\"Pipeline prebuild\": \"预编译渲染管线\"", "\"Pipeline prebuild\": \"Pipeline prebuild\""),
                    ("\"The first start waits a few minutes for it, once.\": \"首次启动可能需要等待几分钟，完成后不必重复等待。\"", "\"The first start waits a few minutes for it, once.\": \"The first start waits a few minutes for it, once.\""),
                    ("\"Encode thread\": \"独立渲染编码线程\"", "\"Encode thread\": \"Encode thread\""),
                    ("\"Hold frames when late\": \"帧延迟时保持当前画面\"", "\"Hold frames when late\": \"Hold frames when late\""),
                    ("\"Performance HUD\": \"性能监测面板\"", "\"Performance HUD\": \"Performance HUD\""),
                    ("\"American English\": \"英语（美国）\"", "\"American English\": \"American English\""),
                    ("\"British English\": \"英语（英国）\"", "\"British English\": \"British English\""),
                    ("\"Japanese\": \"日语\"", "\"Japanese\": \"Japanese\""),
                    ("\"French\": \"法语\"", "\"French\": \"French\""),
                    ("\"German\": \"德语\"", "\"German\": \"German\""),
                    ("\"Latin American Spanish\": \"西班牙语（拉丁美洲）\"", "\"Latin American Spanish\": \"Latin American Spanish\""),
                    ("\"Spanish\": \"西班牙语\"", "\"Spanish\": \"Spanish\""),
                    ("\"Italian\": \"意大利语\"", "\"Italian\": \"Italian\""),
                    ("\"Dutch\": \"荷兰语\"", "\"Dutch\": \"Dutch\""),
                    ("\"Canadian French\": \"法语（加拿大）\"", "\"Canadian French\": \"Canadian French\""),
                    ("\"Portuguese\": \"葡萄牙语\"", "\"Portuguese\": \"Portuguese\""),
                    ("\"Russian\": \"俄语\"", "\"Russian\": \"Russian\""),
                    ("\"Korean\": \"韩语\"", "\"Korean\": \"Korean\""),
                    ("\"Traditional Chinese\": \"繁体中文\"", "\"Traditional Chinese\": \"Traditional Chinese\""),
                    ("\"Simplified Chinese\": \"简体中文\"", "\"Simplified Chinese\": \"Simplified Chinese\""),
                    ("\"Brazilian Portuguese\": \"葡萄牙语（巴西）\"", "\"Brazilian Portuguese\": \"Brazilian Portuguese\""),
                    ("\"Frame interpolation\": \"插帧\"", "\"Frame interpolation\": \"Frame interpolation\""),
                    ("\"Not available on this device\": \"此设备暂不支持\"", "\"Not available on this device\": \"Not available on this device\""),
                    ("\"Not implemented for this game\": \"此游戏暂未接入\"", "\"Not implemented for this game\": \"Not implemented for this game\""),
                    ):
                replace('dm/ios/Sources/LauncherSettings.swift', old, new)
            for rel, old, new in (
                    ('dm/ios/Sources/Launcher.swift', 'Locale(identifier: "zh_Hans_CN")', 'Locale(identifier: "en_US")'),
                    ('dm/ios/Sources/Launcher.swift', '"iCloud \u5b58\u6863"', '"iCloud saves"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u81ea\u52a8\u540c\u6b65"', '"Automatic sync"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5404\u8bbe\u5907\u4f7f\u7528\u540c\u4e00 iCloud \u8d26\u53f7\u3002\u8fdb\u5165\u6e38\u620f\u65f6\u8bfb\u53d6\u5b58\u6863\uff0c\u4fdd\u5b58\u540e\u81ea\u52a8\u540c\u6b65\u3002"', '"Use the same iCloud account on each device. Saves are read when the game starts and synced after saving."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u9009\u62e9 iCloud \u4e91\u76d8\u6587\u4ef6\u5939\u2026"', '"Choose iCloud Drive folder\u2026"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u9009\u62e9\u5176\u4ed6\u6587\u4ef6\u5939\u2026"', '"Choose another folder\u2026"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5df2\u4fdd\u5b58\u3002\u5f00\u59cb\u6e38\u620f\u540e\u5c06\u4f7f\u7528\u6b64\u6587\u4ef6\u5939\u3002"', '"Saved. This folder will be used when the game starts."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u65e0\u6cd5\u4fdd\u5b58\u6b64\u6587\u4ef6\u5939\uff0c\u8bf7\u9009\u62e9\u5176\u4ed6\u6587\u4ef6\u5939\u3002"', '"Could not save this folder. Please choose another folder."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5173\u95ed\u4e91\u5b58\u6863"', '"Turn off cloud saves"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u8bf7\u9009\u62e9 iCloud \u4e91\u76d8\u6587\u4ef6\u5939\uff0c\u5e76\u5728 Mac \u7aef\u9009\u62e9\u540c\u4e00\u6587\u4ef6\u5939\u3002\u6e38\u620f\u542f\u52a8\u65f6\u8bfb\u53d6\u4e91\u5b58\u6863\uff0c\u4fdd\u5b58\u540e\u540c\u6b65\uff1b\u88ab\u66ff\u6362\u7684\u5b58\u6863\u4fdd\u7559\u5728 save-backups \u4e2d\u3002"', '"Choose an iCloud Drive folder, and choose the same folder on the Mac. Cloud saves are read when the game starts and synced after saving; replaced saves are kept in save-backups."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u4e4b\u524d\u9009\u62e9\u7684\u6587\u4ef6\u5939\u5df2\u65e0\u6cd5\u8bfb\u53d6\uff08\u5e94\u7528\u7b7e\u540d\u5df2\u6539\u53d8\uff09\uff0c\u8bf7\u91cd\u65b0\u9009\u62e9\u3002"', '"The folder chosen before can no longer be read (the app signature changed). Please choose it again."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5173\u95ed"', '"Off"'),
                    ('dm/ios/Sources/Launcher.swift', '\u4e91\u5b58\u6863', 'Cloud saves'),
                    ('dm/ios/Sources/front_ios.m', '@"\u6e32\u67d3 %.0f \u00b7 \u663e\u793a %.0f"', '@"render %.0f - display %.0f"'),
                    ('dm/ios/Sources/main.m', '@"\u5361\u5e26\u6682\u65f6\u65e0\u6cd5\u542f\u52a8"', '@"Game cannot start yet"'),
                    ('dm/ios/Sources/main.m', '@"\u8bf7\u68c0\u67e5\u8be5\u6e38\u620f\u7684\u8d44\u6e90\u662f\u5426\u5df2\u5b8c\u6574\u79fb\u5165\u6e38\u620f\u5323\u3002"', '@"Check that this game\'s files were fully moved into the game box."'),
                    ('dm/ios/Sources/main.m', '@"\u6e38\u620f\u81ea\u5e26\u5f15\u64ce\u672a\u80fd\u542f\u52a8\u3002"', '@"The game\'s built-in engine could not start."'),
                    ('dm/ios/Sources/main.m', '@"\u597d"', '@"OK"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5954\u8dd1"', '@"Run"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u7784\u51c6"', '@"Aim"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u6295\u63b7"', '@"Throw"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5df2\u9501\u6cb9\u95e8"', '@"Throttle locked"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u6cb9\u95e8\u9501"', '@"Throttle lock"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5239\u8f66"', '@"Brake"'),
                    ):
                replace_all(rel, old, new)

            pairs = (
                ('dm/gfx/tools/dmsh_legacy_atomic.py', 'dm/gfx/tools/dmsh_legacy_atomic.py'),
                ('dm/gfx/nvn/legacy/nvn_atomic_image_record.h', 'dm/gfx/nvn/nvn_atomic_image_record.h'),
                ('dm/gfx/nvn/legacy/nvn_zero_image_shadow.h', 'dm/gfx/nvn/nvn_zero_image_shadow.h'),
                ('dm/gfx/nvn/legacy/nvn_zero_image_runtime.h', 'dm/gfx/nvn/nvn_zero_image_runtime.h'),
            )
            for rel, dest in pairs:
                shutil.copyfile(REPO / rel, engine / dest)
                additions.append(engine / dest)
            replace('dm/gfx/nvn/nvn_zero_image_runtime.h',
                    "id<MTLTexture> texture = nil; (void)tex_fast_rid(tid, &texture);",
                    "void *view = NULL; (void)tex_fast_rid(tid, &view); id<MTLTexture> texture = (__bridge id<MTLTexture>)view;")
            replace('dm/gfx/nvn/nvn_refl.m', '[k isEqualToString:@"img_atomic_2d"])',
                    '[k isEqualToString:@"img_atomic_2d"] || [k isEqualToString:@"img_atomic_2d_array"])')
            replace('dm/gfx/nvn/nvn_refl.m', 'r->dtt = MTLTextureType2D; r->dpf = NVN_DPF_UINT;',
                    'r->dtt = [k isEqualToString:@"img_atomic_2d_array"] ? MTLTextureType2DArray : MTLTextureType2D; r->dpf = NVN_DPF_UINT;')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    '        o->zero_image_variant = 3; o->zero_image_aid',
                    '        o->zero_image_variant = [proof[@"kind"] isEqual:@"fragment-uint-max-2d-array-v1"] ? 4 : 3;\n        o->zero_image_aid')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    'if (j[@"legacy_image_atomic"]) {\n        NSData *bytes = [NSData dataWithContentsOfFile:lp options:NSDataReadingMappedIfSafe error:nil];',
                    'if (j[@"legacy_image_atomic"]) {\n        NSData *bytes = nvn_shader_data(g_msl_dir, lp);')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    'if (record && [manifest[@"schema"] isEqual:@1] && [manifest[@"chain"] isEqual:@DMSH_CHAIN]) {\n            NSData *bytes = [NSData dataWithContentsOfFile:lp options:NSDataReadingMappedIfSafe error:nil];',
                    'if (record && [manifest[@"schema"] isEqual:@1] && [manifest[@"chain"] isEqual:@DMSH_CHAIN]) {\n            NSData *bytes = nvn_shader_data(g_msl_dir, lp);')
            replace('dm/ios/tools/prepare_legacy_resources.py',
                    "b.get('kind') == 'img_atomic_2d'", "b.get('kind') in ('img_atomic_2d', 'img_atomic_2d_array')")
            # The current build page accepts NUP alongside NSP and dump folders.
            # Backport only its validated reader; all classic build stages remain pinned.
            for rel in ('scripts/pack_nup.py', 'dm/tools/romfs_image.py', 'dm/ios/tools/validate_shader_companions.py'):
                shutil.copyfile(REPO / rel, engine / rel)
                additions.append(engine / rel)
            pipeline = 'scripts/build_ipa_from_nsp.py'
            replace(pipeline, 'import pack_dump   # a folder of a game\'s files instead of NSPs',
                    'import pack_dump   # a folder of a game\'s files instead of NSPs\nimport pack_nup')
            replace(pipeline, "    if not nsp_dir.is_dir(): raise BuildError(f'not a folder: {nsp_dir}')\n    dump = dump_folder(nsp_dir)",
                    "    nup = nsp_dir if nsp_dir.is_file() and nsp_dir.suffix.lower() == '.nup' else None\n"
                    "    if nup is None and nsp_dir.is_dir():\n"
                    "        packages = [p for p in nsp_dir.iterdir() if p.is_file() and not p.name.startswith('._')]\n"
                    "        nups = [p for p in packages if p.suffix.lower() == '.nup']\n"
                    "        if nups and not any(p.suffix.lower() in ('.nsp', '.xci', '.nsz', '.xcz') for p in packages):\n"
                    "            if len(nups) != 1: raise BuildError('Select one NUP file')\n"
                    "            nup = nups[0]\n"
                    "    if not nsp_dir.is_dir() and nup is None: raise BuildError(f'not a folder or NUP: {nsp_dir}')\n"
                    "    if nup: nsp_dir = nup.parent\n"
                    "    dump = bool(nup) or dump_folder(nsp_dir)")
            replace(pipeline, '    if dump:\n        app, fam = scan_dump(nsp_dir, int(want, 16) if want else None)',
                    "    if nup:\n"
                    "        try:\n"
                    "            n = pack_nup.Nup(nup)\n"
                    "            app, base, updates, add_ons = pack_nup.scan(n)\n"
                    "        except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "        if base is None: raise BuildError('Classic NUP builds need the base package')\n"
                    "        if want and int(want, 16) != app: raise BuildError('Selected title does not match the NUP')\n"
                    "        fam = dict(base=base, updates=sorted(updates.items()), dlc=[(tid, None, package) for tid, package in add_ons.items()], nup=n)\n"
                    "        say(f'NUP: {app:016X}, {len(updates)} update(s), {len(add_ons)} DLC')\n"
                    "    elif dump:\n        app, fam = scan_dump(nsp_dir, int(want, 16) if want else None)")
            replace(pipeline, "gb = (sum(tree_size((u or b) / 'romfs')[1] for b, u in picks.values()) if dump else extract_bytes(picks, False))",
                    "gb = (sum(n.tree_bytes(pack_nup.romfs_of(u or b, b)) for b, u in picks.values()) if nup else sum(tree_size((u or b) / 'romfs')[1] for b, u in picks.values()) if dump else extract_bytes(picks, False))")
            replace(pipeline, "        dirs[ver] = extract_dump(ex, ver, u or b, app) if dump else extract(nx, keys, ex, ver, b, u, None, logs, g, app)",
                    "        if nup:\n"
                    "            PROG.stage(f'unpack {ver}')\n"
                    "            dirs[ver] = ex / ver\n"
                    "            try: how = pack_nup.pack_version(n, u or b, b, app, dirs[ver], say=say)\n"
                    "            except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "            PROG.end(how)\n"
                    "        else: dirs[ver] = extract_dump(ex, ver, u or b, app) if dump else extract(nx, keys, ex, ver, b, u, None, logs, g, app)")
            replace(pipeline, "    if not fam['dlc']: return None\n    if fam.get('dump'):",
                    "    if not fam['dlc']: return None\n"
                    "    if fam.get('nup'):\n"
                    "        PROG.stage('pack DLC')\n"
                    "        try: pack_nup.pack_dlc(fam['nup'], app, {t: k for t, _, k in fam['dlc']}, work / 'aoc', say=say)\n"
                    "        except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "        PROG.end()\n        return work / 'aoc'\n"
                    "    if fam.get('dump'):")
            subprocess.run([sys.executable, str(engine / 'dm/gfx/tools/dmsh_chain.py'), '--header'], check=True, cwd=engine)
            additions.append(engine / 'dm/gfx/nvn/dmsh_chain.h')
            overlays = {str(p.relative_to(engine)): hashlib.sha256(p.read_bytes()).hexdigest()
                        for p in (gen, pack, fixture, *additions)}
            (engine / '.tonton-engine.json').write_text(json.dumps(
                dict(commit=CLASSIC, overlays=overlays, overlay_version=OVERLAY_VERSION), indent=2) + '\n')
            engine.rename(target)
    return target


def version(text):
    return tuple(int(x) for x in text.split('.')) + (0,) * (3 - len(text.split('.')))


def macho_minimum(header):
    """Read LC_BUILD_VERSION / LC_VERSION_MIN_IPHONEOS from an arm64 Mach-O."""
    if header[:4] != b'\xcf\xfa\xed\xfe':
        return None
    if len(header) < 32:
        raise ValueError('Truncated Mach-O header')
    _, cpu, _, kind, count, size, _, _ = struct.unpack_from('<8I', header)
    if cpu != 0x100000C or kind not in (2, 6, 8):
        return None
    if 32 + size > len(header):
        raise ValueError('Truncated Mach-O load commands')
    offset = 32
    for _ in range(count):
        command, length = struct.unpack_from('<II', header, offset)
        if length < 8 or offset + length > 32 + size:
            raise ValueError('Invalid Mach-O load command')
        if command == 0x32:
            platform, minimum = struct.unpack_from('<II', header, offset + 8)
            if platform != 2:
                raise ValueError(f'Not an iOS device binary (platform {platform})')
            return f'{minimum >> 16}.{minimum >> 8 & 255}.{minimum & 255}'
        if command == 0x25:
            minimum = struct.unpack_from('<I', header, offset + 8)[0]
            return f'{minimum >> 16}.{minimum >> 8 & 255}.{minimum & 255}'
        offset += length
    raise ValueError('iOS binary has no minimum deployment command')


def binary_minima(entry):
    """Inspect a device image or all slices of a universal executable."""
    def thin(offset):
        entry.seek(offset)
        base = entry.read(32)
        if base[:4] != b'\xcf\xfa\xed\xfe' or len(base) != 32:
            raise ValueError('Expected a 64-bit Mach-O slice')
        commands = struct.unpack_from('<I', base, 20)[0]
        if commands > 16 * 1024 * 1024:
            raise ValueError('Invalid Mach-O load command size')
        return macho_minimum(base + entry.read(commands))

    magic = entry.read(4)
    if magic == b'\xcf\xfa\xed\xfe':
        minimum = thin(0)
        return [minimum] if minimum else []
    if magic not in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        return []
    count, = struct.unpack('>I', entry.read(4))
    if not 1 <= count <= 16:
        raise ValueError('Invalid Mach-O universal slice count')
    wide = magic.endswith(b'\xbf')
    size = 32 if wide else 20
    offsets = []
    for _ in range(count):
        row = entry.read(size)
        cpu, = struct.unpack_from('>I', row)
        if cpu == 0x100000C:
            offsets.append(struct.unpack_from('>Q' if wide else '>I', row, 8)[0])
    return [minimum for offset in offsets if (minimum := thin(offset))]


def verify_ipa(ipa, minimum):
    """Check both bundle metadata and every embedded arm64 binary, not just plist."""
    with zipfile.ZipFile(ipa) as archive:
        names = archive.namelist()
        plists = [n for n in names if n.startswith('Payload/') and n.count('/') == 2 and n.endswith('/Info.plist')]
        if len(plists) != 1:
            raise ValueError('Expected exactly one top-level iOS application')
        info = plistlib.loads(archive.read(plists[0]))
        if version(info.get('MinimumOSVersion', '0')) != version(minimum):
            raise ValueError(f'MinimumOSVersion is {info.get("MinimumOSVersion")}, expected {minimum}')
        prefix = plists[0].removesuffix('Info.plist')
        binaries = {}
        for name in names:
            if name.endswith('/') or not name.startswith(prefix):
                continue
            with archive.open(name) as entry:
                minima = binary_minima(entry)
            if minima:
                deployed = max(minima, key=version)
                if version(deployed) > version(minimum):
                    raise ValueError(f'{name} needs iOS {deployed}, above selected {minimum}')
                binaries[name] = deployed
        main = prefix + info['CFBundleExecutable']
        if main not in binaries or version(binaries[main]) != version(minimum):
            raise ValueError('Main executable deployment target does not match selection')
        return dict(minimum_ios=minimum, bundle_id=info['CFBundleIdentifier'], binaries=binaries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--minimum-ios', choices=TARGETS, required=True)
    parser.add_argument('--engine-cache', type=Path)
    parser.add_argument('--legacy-target', choices=('a10x', 'm2'), default='a10x')
    parser.add_argument('--smoke-output', type=Path, help='compile/link fixture only; no game data or playable game')
    parser.add_argument('--existing-gamebox', type=Path, help='sign and update an existing TonTon library using this local device configuration')
    args, forwarded = parser.parse_known_args()
    # Validate before exporting a source tree or doing any long compilation.
    if args.smoke_output:
        if args.existing_gamebox:
            parser.error('smoke builds do not update devices')
        work = args.smoke_output.resolve()
    else:
        if '--work-dir' not in forwarded or '-o' not in forwarded:
            parser.error('complete IPA builds require --work-dir and -o')
        work = Path(forwarded[forwarded.index('--work-dir') + 1]).resolve()
        if '--shell-framework' in forwarded or '--framework' in forwarded:
            parser.error('use --existing-gamebox to install via the TonTon independent-host ABI')
    if args.existing_gamebox:
        from tonton_compatible_install import load_config
        retained = load_config(args.existing_gamebox)
        if 'retained_kart' in retained:
            from tonton_retained_kart import TITLE, deliver
            from tonton_compatible_install import preflight
            if (args.minimum_ios != '16.1' or args.legacy_target != 'm2'
                    or '--title-id' not in forwarded
                    or forwarded[forwarded.index('--title-id') + 1].upper() != TITLE
                    or any(flag.split('=', 1)[0] in ('--update', '--dlc', '--romfs', '--base')
                           for flag in forwarded)):
                parser.error('the retained Kart configuration only builds the installed v0 cartridge for M2 / iPadOS 16.1')
            preflight(retained, args.minimum_ios, args.legacy_target)
            work.mkdir(parents=True, exist_ok=True)
            with (work / 'install.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                deliver(retained, work, Path(forwarded[forwarded.index('-o') + 1]))
            return 0
    cache = args.engine_cache or work.parent / '.tonton-engines'
    engine = REPO if args.minimum_ios == '26.0' else classic_engine(cache.resolve())
    renderer = 'metal4' if args.minimum_ios == '26.0' else 'legacy'
    env = dict(os.environ, DM_IOS_RENDERER=renderer, DM_IOS_DEPLOYMENT_TARGET=args.minimum_ios,
               DM_FULL_ROMFS='1', DM_COPY_ROMFS='YES', DM_LEGACY_TARGET=args.legacy_target, PYTHONUNBUFFERED='1')
    # A previously exported engine cannot silently change halfway through a resume.
    identity = dict(engine=CLASSIC if renderer == 'legacy' else str(engine), minimum_ios=args.minimum_ios,
                    renderer=renderer, legacy_target=args.legacy_target, overlay_version=OVERLAY_VERSION)
    conf = None
    if args.existing_gamebox:
        if renderer != 'legacy':
            parser.error('shared compatibility installation is for iOS 16.1 and 17')
        from tonton_compatible_install import load_config, preflight
        conf = load_config(args.existing_gamebox)
        preflight(conf, args.minimum_ios, args.legacy_target)
        if '--romfs' in forwarded:
            parser.error('--existing-gamebox already selects a separate RomFS')
        # Do not include the game body a second time in the intermediate IPA.
        if '--keep-extracted' not in forwarded:
            forwarded.append('--keep-extracted')
        forwarded += ['--romfs', 'separate']
        env.update(TONTON_SHARED_HOOK=str(REPO / 'scripts/tonton_compatible_install.py'),
                   TONTON_SHARED_PYTHON=sys.executable, DM_PACK_SHADER_IMAGE='1')
    if not args.smoke_output:
        work.mkdir(parents=True, exist_ok=True)
        stamp = work / 'tonton-ios-target.json'
        if stamp.exists():
            old = json.loads(stamp.read_text())
            if old.get('overlay_version') in (2, 3, 4, 5, 7):
                old['overlay_version'] = OVERLAY_VERSION  # Reuse work; chain and MSL cache keys control shader invalidation.
            if old != identity:
                raise ValueError('Build target changed; select a separate work directory')
        stamp.write_text(json.dumps(identity, indent=2) + '\n')
    say(f'iOS {args.minimum_ios}: {renderer}; engine {engine}; isolated work {work}')
    if args.smoke_output:
        command = [sys.executable, '-u', str(engine / 'dm/ios/tools/build_smoke.py'), '--output', str(work)]
    else:
        if renderer == 'legacy' and '--gpu' not in forwarded:
            forwarded += ['--gpu', 'none']
        command = [sys.executable, '-u', str(engine / 'scripts/build_ipa_from_nsp.py'), *forwarded]
    # Profile headers, built-in shaders and Xcode's generated source live in
    # the engine tree; serialize only jobs sharing that classic engine.
    if renderer == 'legacy':
        with (engine / '.tonton-build.lock').open('a') as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                say('Waiting for the active build using this compatibility engine')
                fcntl.flock(lock, fcntl.LOCK_EX)
            result = subprocess.run(command, cwd=engine, env=env)
    else:
        result = subprocess.run(command, cwd=engine, env=env)
    if result.returncode:
        return result.returncode
    if not args.smoke_output:
        ipa = Path(forwarded[forwarded.index('-o') + 1])
        report = verify_ipa(ipa, args.minimum_ios)
        report.update(identity, ipa=str(ipa.resolve()), game_runtime_tested=False)
        if conf:
            from tonton_compatible_install import load_built_framework, prepare_shader_resources, install, stage_signed_update
            framework, romfs_sha = load_built_framework(work)
            delivery = work / 'tonton-shared-install'
            delivery.mkdir(exist_ok=True)
            with (delivery / 'install.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                signed = stage_signed_update(framework, conf, delivery, args.minimum_ios)
                resources = prepare_shader_resources(ipa, framework, delivery, romfs_sha)
                report['library_install'] = install(signed, resources, conf, delivery)
                say(f"TonTon gamebox updated and verified: {report['library_install']['app_version']}")
        ipa.with_suffix('.build-report.json').write_text(json.dumps(report, indent=2) + '\n')
        say(f'Verified iOS {args.minimum_ios} IPA and embedded binaries: {ipa}')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (ValueError, OSError, KeyError, RuntimeError, struct.error, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        print(f'[RED] {error}', file=sys.stderr)
        sys.exit(1)
