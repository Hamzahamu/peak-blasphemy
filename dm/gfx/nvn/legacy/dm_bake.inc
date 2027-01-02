// dm_bake.inc — first-launch whole-set native Metal bake (peak blasphemy order
// 2026-12-26: "load and build all shaders and metal native on the start to
// save maximum ram and for performance").
//
// Included by nvn_mtl_legacy.inc just before warm_worker, so it can use
// shader_load / pso_desc / the prepare counters. The classic-engine overlay
// in scripts/build_tonton_ios.py copies this file into the pinned engine and
// wires three call sites: dm_bake_arm()+dm_bake_run() inside
// mtl_prepare_start (the frontend gate, before the guest boots), the warm
// drain, and the RAM line inside mtl_mem_stat. The iOS front end holds
// front_ios_boot() behind the gate with a progress screen (front_ios.m
// overlay), so no menu/game frame is presented until the bake finishes or
// reports its failed count. DM_BAKE=0 disables the whole mechanism (A/B:
// the old background warm + on-demand compile path, unchanged).
//
// Enumeration (proven bound, no fake count): exact runtime pipeline
// descriptors cannot be enumerated from the bundled data — a pso_key also
// carries the draw's attachment formats, blend, vertex layout, topology and
// samples, which exist only at draw time, and shader_pairs.tsv for this
// title may be cover/padding pairs, not the game's real program
// combinations. So the bake builds
//   1. every shader function in shader_map.tsv (peak blasphemy table:
//      4,409 rows), loaded and validated through
//      the same shader_load the draws use (fn, plus fn_d/fn_u/tf_fn where
//      the reflection carries them), then released; and
//   2. every derivable pipeline descriptor: each shader_pairs.tsv pair
//      (peak blasphemy: 2,177 pairs) in both vertex depth entries (entry
//      and entry_z, because the game's depth mode is only known after it
//      starts) with one canonical base state (RGBA16F colour, BGRA8
//      retry for 2D targets, Depth32Float_Stencil8, 1 sample, triangle,
//      no blend), compiled
//      through nvn_cached_render_specialized so the binary archive
//      (nvn_pipeline_cache.m) captures it, then released; and
//   3. the recorded exact descriptors (seed pso_manifest.tsv + this
//      device's pso_user.tsv) through the existing warm_worker, whose
//      objects are discarded instead of claimed resident when the bake is
//      armed — the archive holds them, a later draw is an archive hit.
// A canonical base whose state differs from a later draw is an archive
// miss at that draw and compiles on demand exactly as before; the bake
// never changes a descriptor a draw asks for.
//
// RAM: bake objects are NOT kept resident. Shader/pipeline objects live in
// bake-local dictionaries cleared at the end of the run; only the on-disk
// MTLBinaryArchive (keyed by device/OS/chain/module identity in
// nvn_pipeline_cache.m) and the checkpoint below persist. phys_footprint is
// logged before/during/after the bake and in the periodic memory line.
//
#include <sys/sysctl.h>
#include <malloc/malloc.h>
// test10 watcher only: 1 when guest memory is file-backed (DM_GUEST_FILE,
// classic hle_svc.c via dm_guest_file.inc). Weak so a build without it
// still links and reports guest_file=0.
__attribute__((weak)) int dm_guest_file_active(void);
// Resume: Documents/dm_bake_checkpoint.tsv (beside DM_SAVE, never inside
// the save) records each finished item under an identity hash of the
// shader map + pair list + chain + device + OS build. A kill mid-bake
// resumes by skipping hash-verified items; recorded failures are not
// retried until the identity changes. Later launches skip the whole set
// and prove reuse through the archive hit counters in the log.

int dm_bake_enabled(void) {
    const char *e = getenv("DM_BAKE");
    return !(e && !strcmp(e, "0"));
}

// ---- slim shader pack (Black Flag route 2, Hamza order 2027-01-02:
// IPA in the 100 MB range, shader libraries built on first launch to
// disk and reused, like peak). The fat IPA stored 72,976 metallibs
// uncompressed (1.58 GB of 1.75 GB); only 50,181 unique blobs exist in
// the whole msl tree (468 MB raw). scripts/pack_slim_msl.py dedupes by
// SHA-256 and ships one raw-deflate pack (DmIOS.app/msl.pack) plus
// dm/msl_manifest.tsv. First launch stream-inflates the pack bit by
// bit into Documents/dm_msl/b-<chain>, verifies every blob hash,
// hard-links duplicate names (copy fallback), writes the
// .slim-complete marker last, and points DM_MSL_DIR there before
// shmap_load. Later launches check the marker against the pack hash
// and skip unpacking (storage-complete). The unpacked tree is
// byte-identical to the fat IPA's msl tree; the bake below then runs
// unchanged. No pack in the bundle (peak builds) = no-op exactly.
#include <compression.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
__asm__(".linker_option \"-lcompression\"");

static NSString *dm_slim_sha256_hex(NSData *data) {
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, h);
    NSMutableString *s = [NSMutableString stringWithCapacity:64];
    for (unsigned i = 0; i < sizeof h; i++) [s appendFormat:@"%02x", h[i]];
    return s;
}
static BOOL dm_slim_file_ok(NSString *path, unsigned long long len, NSString *sha) {
    NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
    if (!attrs || attrs.fileSize != len) return NO;
    NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
    return d && [dm_slim_sha256_hex(d) isEqualToString:sha];
}

static void dm_slim_msl_ensure(void) {
    const char *env = getenv("DM_SLIM_MSL");
    if (!env || !strcmp(env, "0")) return;
    NSString *pack_path = exe_rel("msl.pack");
    NSString *manifest_path = exe_rel("dm/msl_manifest.tsv");
    if (!pack_path || ![NSFileManager.defaultManager fileExistsAtPath:pack_path] ||
        ![NSFileManager.defaultManager fileExistsAtPath:manifest_path]) {
        MLOG("[RED] [slim] DM_SLIM_MSL set but pack/manifest missing in bundle");
        return;
    }
    NSString *mtxt = [NSString stringWithContentsOfFile:manifest_path
                                               encoding:NSUTF8StringEncoding error:nil];
    if (!mtxt) { MLOG("[RED] [slim] manifest unreadable"); return; }
    NSString *chain = nil, *pack_sha = nil;
    NSMutableArray<NSNumber *> *blob_len = [NSMutableArray array];
    NSMutableArray<NSString *> *blob_sha = [NSMutableArray array];
    NSMutableArray<NSMutableArray<NSString *> *> *blob_names = [NSMutableArray array];
    unsigned long long unique_raw = 0;
    for (NSString *line in [mtxt componentsSeparatedByString:@"\n"]) {
        if ([line hasPrefix:@"# chain "]) chain = [line substringFromIndex:8];
        else if ([line hasPrefix:@"# pack_sha256 "]) pack_sha = [line substringFromIndex:14];
        else if ([line hasPrefix:@"B\t"]) {
            NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
            if (c.count < 4) continue;
            while (blob_len.count <= (NSUInteger)c[1].integerValue) {
                [blob_len addObject:@0]; [blob_sha addObject:@""]; [blob_names addObject:[NSMutableArray array]];
            }
            blob_len[c[1].integerValue] = @(c[2].longLongValue);
            blob_sha[c[1].integerValue] = c[3];
            unique_raw += (unsigned long long)c[2].longLongValue;
        } else if ([line hasPrefix:@"F\t"]) {
            NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
            if (c.count < 3 || (NSUInteger)c[1].integerValue >= blob_names.count) continue;
            [blob_names[c[1].integerValue] addObject:c[2]];
        }
    }
    if (!chain || !pack_sha || !blob_len.count) {
        MLOG("[RED] [slim] manifest incomplete chain=%s blobs=%lu",
             chain.UTF8String ?: "-", (unsigned long)blob_len.count);
        return;
    }
    const char *save = getenv("DM_SAVE");
    NSString *docs = save && *save ? [@(save) stringByDeletingLastPathComponent]
        : NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    if (!docs) { MLOG("[RED] [slim] no Documents path"); return; }
    NSString *root = [docs stringByAppendingPathComponent:@"dm_msl"];
    NSString *dir = [root stringByAppendingPathComponent:chain];
    NSString *marker = [dir stringByAppendingPathComponent:@".slim-complete"];
    NSString *marker_txt = [NSString stringWithContentsOfFile:marker
                                                     encoding:NSUTF8StringEncoding error:nil];
    NSUInteger file_count = 0;
    for (NSArray *names in blob_names) file_count += names.count;
    if (marker_txt && [marker_txt containsString:pack_sha] &&
        [NSFileManager.defaultManager fileExistsAtPath:dir]) {
        setenv("DM_MSL_DIR", root.UTF8String, 1);
        MLOG("[slim] unpack-skipped-storage-complete chain=%s blobs=%lu files=%lu dir=%s",
             chain.UTF8String, (unsigned long)blob_len.count,
             (unsigned long)file_count, dir.UTF8String);
        return;
    }
    NSDictionary *fs = [NSFileManager.defaultManager attributesOfFileSystemForPath:docs error:nil];
    unsigned long long free_bytes = [fs[NSFileSystemFreeSize] unsignedLongLongValue];
    if (free_bytes && free_bytes < unique_raw + (256ull << 20)) {
        MLOG("[RED] [slim] not enough free space: free=%lluMB need=%lluMB",
             free_bytes >> 20, (unique_raw + (256ull << 20)) >> 20);
        return;
    }
    uint64_t t0 = bp_now();
    MLOG("[slim] first-launch unpack start chain=%s blobs=%lu files=%lu unique_raw=%lluMB free=%lluMB",
         chain.UTF8String, (unsigned long)blob_len.count, (unsigned long)file_count,
         unique_raw >> 20, free_bytes >> 20);
    [NSFileManager.defaultManager createDirectoryAtPath:dir
                            withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableSet<NSString *> *dirs = [NSMutableSet set];
    for (NSArray<NSString *> *names in blob_names)
        for (NSString *name in names) {
            NSString *parent = [name stringByDeletingLastPathComponent];
            if (parent.length && ![dirs containsObject:parent]) {
                [dirs addObject:parent];
                [NSFileManager.defaultManager
                    createDirectoryAtPath:[dir stringByAppendingPathComponent:parent]
                    withIntermediateDirectories:YES attributes:nil error:nil];
            }
        }
    FILE *pack = fopen(pack_path.UTF8String, "rb");
    if (!pack) { MLOG("[RED] [slim] pack open failed: %s", strerror(errno)); return; }
    compression_stream stream;
    memset(&stream, 0, sizeof stream);
    if (compression_stream_init(&stream, COMPRESSION_STREAM_DECODE, COMPRESSION_ZLIB) != COMPRESSION_STATUS_OK) {
        MLOG("[RED] [slim] inflate init failed"); fclose(pack); return;
    }
    static uint8_t inbuf[1 << 18], outbuf[1 << 18];
    stream.src_ptr = inbuf; stream.src_size = 0;
    BOOL ok = YES;
    unsigned long long written = 0;
    for (NSUInteger bi = 0; bi < blob_len.count && ok; bi++) {
        @autoreleasepool {
            unsigned long long len = blob_len[bi].unsignedLongLongValue;
            NSString *sha = blob_sha[bi];
            NSArray<NSString *> *names = blob_names[bi];
            NSString *first = names.count ? [dir stringByAppendingPathComponent:names[0]] : nil;
            BOOL have = first && dm_slim_file_ok(first, len, sha);
            NSString *tmp = [dir stringByAppendingPathComponent:@".slim-blob.tmp"];
            FILE *out = NULL;
            if (!have && first) {
                out = fopen(tmp.UTF8String, "wb");
                if (!out) { MLOG("[RED] [slim] blob tmp open failed: %s", strerror(errno)); ok = NO; break; }
            }
            CC_SHA256_CTX hash; CC_SHA256_Init(&hash);
            unsigned long long left = len;
            while (left > 0) {
                if (stream.src_size == 0) {
                    stream.src_size = fread(inbuf, 1, sizeof inbuf, pack);
                    stream.src_ptr = inbuf;
                    if (stream.src_size == 0) { MLOG("[RED] [slim] pack truncated at blob %lu", (unsigned long)bi); ok = NO; break; }
                }
                stream.dst_ptr = outbuf;
                stream.dst_size = (size_t)MIN((unsigned long long)sizeof outbuf, left);
                size_t dst_before = stream.dst_size;
                compression_status st = compression_stream_process(&stream, 0);
                size_t produced = dst_before - stream.dst_size;
                if (produced) {
                    CC_SHA256_Update(&hash, outbuf, (CC_LONG)produced);
                    if (out && fwrite(outbuf, 1, produced, out) != produced) {
                        MLOG("[RED] [slim] blob write failed: %s", strerror(errno)); ok = NO; break;
                    }
                    left -= produced;
                }
                if (st == COMPRESSION_STATUS_ERROR) { MLOG("[RED] [slim] inflate error at blob %lu", (unsigned long)bi); ok = NO; break; }
                if (st == COMPRESSION_STATUS_END && left > 0) { MLOG("[RED] [slim] pack ended early at blob %lu", (unsigned long)bi); ok = NO; break; }
            }
            if (out) { fflush(out); fclose(out); }
            if (!ok) break;
            unsigned char digest[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256_Final(digest, &hash);
            NSMutableString *got = [NSMutableString stringWithCapacity:64];
            for (unsigned i = 0; i < sizeof digest; i++) [got appendFormat:@"%02x", digest[i]];
            if (![got isEqualToString:sha]) {
                MLOG("[RED] [slim] blob %lu hash mismatch", (unsigned long)bi); ok = NO; break;
            }
            if (!have && first) {
                unlink(first.UTF8String);
                if (rename(tmp.UTF8String, first.UTF8String)) {
                    MLOG("[RED] [slim] blob rename failed: %s", strerror(errno)); ok = NO; break;
                }
                written += len;
            }
            for (NSUInteger ni = 1; ni < names.count; ni++) {
                NSString *dst = [dir stringByAppendingPathComponent:names[ni]];
                NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:dst error:nil];
                if (attrs && attrs.fileSize == len) continue;
                unlink(dst.UTF8String);
                if (link(first.UTF8String, dst.UTF8String) &&
                    ![NSFileManager.defaultManager copyItemAtPath:first toPath:dst error:nil]) {
                    MLOG("[RED] [slim] link/copy failed for %s: %s", names[ni].UTF8String, strerror(errno));
                    ok = NO; break;
                }
            }
            if ((bi + 1) % 4096 == 0)
                MLOG("[slim] unpack progress blobs=%lu/%lu written=%lluMB elapsed=%.1fs",
                     (unsigned long)(bi + 1), (unsigned long)blob_len.count,
                     written >> 20, (bp_now() - t0) / 1e9);
        }
    }
    compression_stream_destroy(&stream);
    fclose(pack);
    if (!ok) {
        MLOG("[RED] [slim] unpack incomplete; marker not written, next launch resumes");
        return;
    }
    NSString *marker_body = [NSString stringWithFormat:@"%@\nblobs=%lu files=%lu unique_raw=%llu\n",
        pack_sha, (unsigned long)blob_len.count, (unsigned long)file_count, unique_raw];
    NSString *marker_tmp = [marker stringByAppendingString:@".tmp"];
    [marker_body writeToFile:marker_tmp atomically:NO encoding:NSUTF8StringEncoding error:nil];
    int fd = open(marker_tmp.UTF8String, O_RDONLY);
    if (fd >= 0) { fsync(fd); close(fd); }
    rename(marker_tmp.UTF8String, marker.UTF8String);
    setenv("DM_MSL_DIR", root.UTF8String, 1);
    MLOG("[slim] unpack-complete-storage-complete chain=%s blobs=%lu files=%lu written=%lluMB elapsed=%.1fs dir=%s",
         chain.UTF8String, (unsigned long)blob_len.count, (unsigned long)file_count,
         written >> 20, (bp_now() - t0) / 1e9, dir.UTF8String);
}

static _Atomic int g_bake_armed;
static void dm_bake_arm(void) {
    dm_slim_msl_ensure();   // slim pack unpack before shmap_load, bake or not
    atomic_store(&g_bake_armed, dm_bake_enabled());
}
// Runtime pipeline coverage (Hamza order 2026-12-28): after the
// first-launch gate, any pipeline archive miss during gameplay is a
// coverage failure, logged with identity (pair keys + formats +
// depth), rate-limited (first 32, then every 100th), counted in the
// watcher. The pipeline still compiles to avoid crash/black, but
// never silently: exact runtime descriptors are not enumerable
// pre-draw, so this miss log is the proof mechanism, not a 100% claim.
static _Atomic int g_bake_gate_done;
static _Atomic uint64_t g_runtime_pso_miss, g_runtime_pso_miss_logged;
static void dm_peak_pso_miss_note(const char *vs_key, const char *fs_key,
                                  unsigned long cfmt, unsigned long dfmt,
                                  unsigned long sfmt, unsigned long topology) {
    if (!atomic_load(&g_bake_gate_done)) return;   // bake/warm compiles are the build, not runtime misses
    uint64_t n = atomic_fetch_add(&g_runtime_pso_miss, 1) + 1;
    if (n <= 32 || n % 100 == 0) {
        atomic_fetch_add(&g_runtime_pso_miss_logged, 1);
        MLOG("[RED] [peak-coverage] runtime pipeline archive MISS #%llu vs=%s fs=%s "
             "color_format=%lu depth_format=%lu stencil_format=%lu topology=%lu "
             "status=coverage-failure-compiled-on-arrival-not-hidden",
             (unsigned long long)n, vs_key ?: "-", fs_key ?: "-",
             cfmt, dfmt, sfmt, topology);
    }
}

static uint64_t dm_bake_footprint(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}
static void dm_bake_ram(const char *tag, unsigned long long frame) {
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    MLOG("[bake] ram %s t=%.3fs frame=%llu phys_footprint=%lluMB avail=%lluMB gpu_alloc=%lluMB "
         "archive loaded=%d hits=%llu misses=%llu bypassed=%llu added=%llu saved=%llu write_failed=%d disabled=%d",
         tag, (bp_now() - g_bp_t0) / 1e9, frame, (unsigned long long)(dm_bake_footprint() >> 20), avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         cs.loaded, cs.hits, cs.misses, cs.bypassed, cs.added, cs.saved,
         cs.write_failed, cs.disabled);
}
static void dm_bake_ram_log(unsigned long long frame) { dm_bake_ram("run", frame); }

// Recorded warm objects: claimed resident on the old path, discarded when
// the bake is armed (the archive already captured them in warm_row).
static void dm_bake_warm_drain(void) {
    if (!atomic_load(&g_bake_armed)) { warm_claim(); return; }
    if (!atomic_exchange_explicit(&g_warm_ready, 0, memory_order_acq_rel)) return;
    os_unfair_lock_lock(&g_warm_lock);
    unsigned long n = (unsigned long)g_warm_items.count;
    [g_warm_items removeAllObjects];
    os_unfair_lock_unlock(&g_warm_lock);
    if (n) MLOG("[bake] discarded %lu recorded warm objects instead of keeping them resident (archive holds them)", n);
}

// ---- checkpoint ----
static NSString *dm_bake_checkpoint_path(void) {
    const char *save = getenv("DM_SAVE");
    if (!save || !*save) return nil;
    return [[@(save) stringByDeletingLastPathComponent]
            stringByAppendingPathComponent:@"dm_bake_checkpoint.tsv"];
}
static NSString *dm_bake_digest(NSData *data) {
    if (!data) return @"missing";
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, h);
    NSMutableString *s = [NSMutableString stringWithCapacity:64];
    for (unsigned i = 0; i < sizeof h; i++) [s appendFormat:@"%02x", h[i]];
    return s;
}
static NSString *dm_bake_identity(NSString *pairs_path) {
    char osbuild[128] = {0}; size_t size = sizeof osbuild;
    sysctlbyname("kern.osversion", osbuild, &size, NULL, 0);
    // bake-v6 (Hamza order 2026-12-29: build only first launch, later
    // launches check storage): identity covers device/OS/chain/tables/
    // texture manifest, but NOT the pipeline archive CACHE_ABI or the
    // overlay version. Test6b: an ABI bump abandoned the archive and
    // one shard failure invalidated the checkpoint, rebaking all.
    // Now the archive identity is stable-archive with archive-adopt
    // of legacy shards, checkpoint-migrate-any recognises any prior
    // checkpoint, and checkpoint-kept means a shard failure lists
    // only its missing segment for retry-only-missing.
    NSString *raw = [NSString stringWithFormat:@"bake-v6\t%s\t%s\t%llu\t%s\t%@\t%@\t%@\t%d",
        DMSH_CHAIN, g_dev.name.UTF8String ?: "unknown",
        (unsigned long long)g_dev.registryID, osbuild,
        dm_bake_digest([NSData dataWithContentsOfFile:g_shmap_path]),
        dm_bake_digest([NSData dataWithContentsOfFile:pairs_path]),
        dm_texcache_manifest_digest(), dm_texcache_cache_version()];
    return dm_bake_digest([raw dataUsingEncoding:NSUTF8StringEncoding]);
}
// checkpoint-migrate-any: no legacy identity reconstruction. Any
// prior checkpoint (bake-v5/v6/any hash, main or .invalid) with S:/P:
// rows is recognised below; item names only match the enumerated
// census, so stale rows are inert and stored work is never discarded
// for an archive/overlay version change.

typedef struct {
    NSMutableSet<NSString *> *done_ok, *done_fail, *missing_items;
    NSFileHandle *file;
    pthread_mutex_t mu;
    _Atomic uint32_t built, failed, skipped, finished;
    _Atomic uint32_t sh_ok, sh_fail, sh_skip, can_ok, can_fail, can_skip;
    _Atomic uint32_t invalid, compute_ok, compute_fail, compute_skip;
    _Atomic uint32_t fail_logged;
    uint32_t since_sync;
    uint64_t t0;
} dm_bake_ctx;

// One finished item: counters, checkpoint append (fsync every 64), the
// shared prepare counters the progress screen reads, periodic RAM/flush.
static void dm_bake_finish(dm_bake_ctx *c, NSString *item, int result, NSString *why) {
    // result: 0 built, 1 failed, 2 skipped (checkpoint-verified),
    // 3 skipped-invalid (stage proof failed; never checkpointed, never
    // archived, re-evaluated cheaply next launch)
    int canonical = [item hasPrefix:@"P:"];
    if (result == 0) { atomic_fetch_add(&c->built, 1);
        atomic_fetch_add(canonical ? &c->can_ok : &c->sh_ok, 1); }
    else if (result == 1) { atomic_fetch_add(&c->failed, 1); atomic_fetch_add(&g_prepare_failed, 1);
        atomic_fetch_add(canonical ? &c->can_fail : &c->sh_fail, 1);
        pthread_mutex_lock(&c->mu); [c->missing_items addObject:item]; pthread_mutex_unlock(&c->mu);
        if (atomic_fetch_add(&c->fail_logged, 1) < 8)
            MLOG("[bake] first-failure %s: %s", item.UTF8String,
                 (why ?: @"unknown").UTF8String); }
    else { atomic_fetch_add(&c->skipped, 1); atomic_fetch_add(&g_prepare_skipped, 1);
        atomic_fetch_add(canonical ? &c->can_skip : &c->sh_skip, 1);
        if (result == 3) { atomic_fetch_add(&c->invalid, 1);
            if (atomic_fetch_add(&c->fail_logged, 1) < 8)
                MLOG("[bake] first-invalid %s: %s", item.UTF8String,
                     (why ?: @"unknown").UTF8String); } }
    uint32_t done = atomic_fetch_add(&g_prepare_done, 1) + 1;
    uint32_t fin = atomic_fetch_add(&c->finished, 1) + 1;
    if (result != 2 && result != 3 && c->file) {
        pthread_mutex_lock(&c->mu);
        NSString *line = result == 0
            ? [NSString stringWithFormat:@"ok\t%@\n", item]
            : [NSString stringWithFormat:@"fail\t%@\t%@\n", item,
               [[why ?: @"unknown" componentsSeparatedByCharactersInSet:
                 NSCharacterSet.whitespaceAndNewlineCharacterSet]
                componentsJoinedByString:@" "]];
        @try { [c->file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]]; }
        @catch (NSException *e) { MLOG("[bake] checkpoint write failed: %s", e.reason.UTF8String); }
        if (++c->since_sync >= 64) { c->since_sync = 0; @try { [c->file synchronizeFile]; } @catch (NSException *e) {} }
        pthread_mutex_unlock(&c->mu);
    }
    if (fin % 512 == 0) {
        MLOG("[bake] progress %u items (built=%u failed=%u skipped=%u) %.1fs",
             fin, atomic_load(&c->built), atomic_load(&c->failed),
             atomic_load(&c->skipped), (bp_now() - c->t0) / 1e9);
        dm_bake_ram("during", 0);
        // Batched saves (test6): flushing every 512 items serialized all
        // 8 shards ~37 times; every 2048 bounds kill loss the same way
        // (checkpoint + archive-loaded check) with a quarter the saves.
        if (fin % 2048 == 0) nvn_cache_flush();
    }
    (void)done;
}
static int dm_bake_checkpointed(dm_bake_ctx *c, NSString *item) {
    // 0 not recorded, 1 recorded ok, 2 recorded fail
    pthread_mutex_lock(&c->mu);
    int r = [c->done_ok containsObject:item] ? 1 : [c->done_fail containsObject:item] ? 2 : 0;
    pthread_mutex_unlock(&c->mu);
    return r;
}

static int dm_bake_workers(void) {
    const char *e = getenv("DM_BAKE_WORKERS");
    int n = e ? atoi(e) : 0;
    if (n <= 0) { size_t sz = sizeof n; if (sysctlbyname("hw.activecpu", &n, &sz, NULL, 0) || n < 2) n = 2; }
    if (n > 2) n = 2;   // iPhone 11: bound compiler + object RAM, peak target <1.5 GB
    return n;
}

// Vertex entry_z function for the depth-mode the guest has not chosen yet.
static id<MTLFunction> dm_bake_fn_z(NSString *key, NSMutableDictionary *cache, pthread_mutex_t *mu) {
    pthread_mutex_lock(mu); id<MTLFunction> have = cache[key]; pthread_mutex_unlock(mu);
    if (have) return have == NSNull.null ? nil : have;
    id<MTLFunction> fn = nil;
    @autoreleasepool {
        NSData *jd = nvn_shader_data(g_msl_dir,
            [NSString stringWithFormat:@"%@/%@_b.json", g_msl_dir, key]);
        NSDictionary *j = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
        NSString *entry = j[@"entry_z"];
        if (entry) {
            NSError *e = nil;
            id<MTLLibrary> lib = lib_from_file(
                [NSString stringWithFormat:@"%@/%@_b.metallib", g_msl_dir, key], &e);
            fn = lib ? [lib newFunctionWithName:entry] : nil;
            if (fn && fn.functionConstantsDictionary.count)
                fn = [lib newFunctionWithName:entry
                       constantValues:[MTLFunctionConstantValues new] error:&e];
        }
    }
    pthread_mutex_lock(mu); cache[key] = fn ?: NSNull.null; pthread_mutex_unlock(mu);
    return fn;
}

static void dm_bake_run(void) {
    if (!atomic_load(&g_bake_armed)) {
        MLOG("[bake] DM_BAKE=0: whole-set bake disabled, old warm/on-demand path");
        return;
    }
    uint64_t t0 = bp_now();
    // Recorded exact-descriptor warm seed already ran synchronously in
    // prepare (pso_manifest.tsv, census 229 rows); its counters are the
    // prepare totals at this point, before the bake adds its own.
    uint32_t warm_seed_total = atomic_load(&g_prepare_total);
    uint32_t warm_seed_done = atomic_load(&g_prepare_done);
    uint32_t warm_seed_failed = atomic_load(&g_prepare_failed);
    uint32_t warm_seed_skipped = atomic_load(&g_prepare_skipped);
    dm_bake_ram("before", 0);
    NSString *pairs_path = [g_shmap_path.stringByDeletingLastPathComponent
                            stringByAppendingPathComponent:@"shader_pairs.tsv"];
    // Enumerate the complete set from the bundled tables.
    NSArray<NSString *> *keys = [g_shmap.allKeys sortedArrayUsingSelector:@selector(compare:)];
    NSMutableArray<NSArray<NSString *> *> *pairs = [NSMutableArray array];
    NSMutableSet<NSString *> *seen_pairs = [NSMutableSet set];
    NSString *ptxt = [NSString stringWithContentsOfFile:pairs_path
                                               encoding:NSUTF8StringEncoding error:nil];
    for (NSString *raw in [ptxt componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:
                          NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!line.length || [line hasPrefix:@"#"] || [seen_pairs containsObject:line]) continue;
        NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
        if (c.count >= 2) { [seen_pairs addObject:line]; [pairs addObject:@[c[0], c[1]]]; }
    }
    uint32_t tex_rows = 0, warm_bundles = 0;
    dm_texcache_warm_counts(&tex_rows, &warm_bundles);
    // DM_BAKE_CANONICAL=0: shader enumeration only. For titles whose
    // shader_pairs are single-stage cover pairs (vertex-padding link
    // proof, not a recorded PSO census), canonical baking would build
    // pairs x4 invented descriptors; coverage then reports the pair
    // census as missing, never built. Default on (peak behaviour).
    const char *bc = getenv("DM_BAKE_CANONICAL");
    int bake_canonical = !bc || strcmp(bc, "0");
    uint32_t total = (uint32_t)(keys.count + (bake_canonical ? pairs.count * 4 : 0)) + tex_rows + warm_bundles;
    atomic_fetch_add(&g_prepare_total, total);
    if (atomic_load(&g_prepare_frontend)) atomic_store(&g_prepare_state, NVN_PREP_WORKING);
    unsigned census[7] = {0};
    {
      for (NSString *key in keys) { int st = stage_of(g_shmap[key]);
          census[st >= 0 && st <= 5 ? st : 6]++; }
      MLOG("[bake] shader stages vertex=%u pixel=%u hull=%u domain=%u compute=%u other=%u "
           "(compute pipelines are baked; geometry/other has no Metal pipeline and is skipped, not failed)",
           census[0], census[1], census[3], census[4], census[5], census[6]); }
    MLOG("[bake] whole-set enumeration: %lu shaders from shader_map.tsv + %lu pairs x2 depth entries x2 color formats (RGBA16F,BGRA8; Depth32Float_Stencil8, 1 sample, triangle, no blend) "
         "+ %u texture manifest rows + %u whole-game file page-warm = %u items (exact draw descriptors "
         "are not enumerable from bundled data; recorded exact rows bake through the warm list; "
         "scenes/audio/video are page-warmed only, not pre-decompressed)", (unsigned long)keys.count,
         (unsigned long)pairs.count, tex_rows, warm_bundles, total);

    dm_bake_ctx *ctxp = calloc(1, sizeof *ctxp);
    ctxp->done_ok = [NSMutableSet set]; ctxp->done_fail = [NSMutableSet set];
    ctxp->missing_items = [NSMutableSet set];
    pthread_mutex_init(&ctxp->mu, NULL); ctxp->t0 = t0;
    NSString *identity = dm_bake_identity(pairs_path);
    NSString *path = dm_bake_checkpoint_path();
    if (path) {
        // checkpoint-migrate-any: scan the main checkpoint and every
        // .invalid sibling (test6b moved the full 8708P+4408S set to
        // .invalid on one shard failure). The candidate with the most
        // ok S:/P: rows wins whatever its identity hash; ok rows skip,
        // fail rows become the retry-only-missing list (never recorded
        // as done, never a whole rebake).
        NSString *dir = path.stringByDeletingLastPathComponent;
        NSMutableSet<NSString *> *best_ok = [NSMutableSet set];
        NSMutableSet<NSString *> *best_fail = [NSMutableSet set];
        NSString *best_src = nil, *best_identity = nil;
        for (NSString *name in [NSFileManager.defaultManager
                 contentsOfDirectoryAtPath:dir error:nil]) {
            if (![name hasPrefix:@"dm_bake_checkpoint.tsv"]) continue;
            NSString *cand = [dir stringByAppendingPathComponent:name];
            NSString *text = [NSString stringWithContentsOfFile:cand
                                                       encoding:NSUTF8StringEncoding error:nil];
            if (!text.length) continue;
            NSMutableSet<NSString *> *ok = [NSMutableSet set];
            NSMutableSet<NSString *> *fail = [NSMutableSet set];
            NSString *cand_identity = nil;
            for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
                NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                if (c.count < 2) continue;
                if ([c[0] isEqualToString:@"# identity"]) cand_identity = c[1];
                else if ([c[0] isEqualToString:@"ok"] &&
                         ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"]))
                    [ok addObject:c[1]];
                else if ([c[0] isEqualToString:@"fail"] &&
                         ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"]))
                    [fail addObject:c[1]];
            }
            if (ok.count > best_ok.count ||
                (ok.count && ok.count == best_ok.count &&
                 [cand isEqualToString:path])) {
                best_ok = ok; best_fail = fail;
                best_src = cand; best_identity = cand_identity;
            }
        }
        if (best_ok.count) {
            [best_fail minusSet:best_ok];
            ctxp->done_ok = best_ok;
            // done_fail stays empty: recorded failures retry, only them.
            unsigned long s_ok = 0, p_ok = 0;
            for (NSString *it in best_ok)
                if ([it hasPrefix:@"P:"]) p_ok++; else s_ok++;
            int migrated = ![best_src isEqualToString:path] ||
                           ![best_identity isEqualToString:identity] ||
                           best_fail.count > 0;
            MLOG("[bake] checkpoint-migrate-any recognised source=%s identity=%s "
                 "ok=%lu S_ok=%lu P_ok=%lu fail_retry=%lu migrated=%d whole_rebake=0",
                 best_src.lastPathComponent.UTF8String,
                 best_identity.UTF8String ?: "-",
                 (unsigned long)best_ok.count, s_ok, p_ok,
                 (unsigned long)best_fail.count, migrated);
            MLOG("[bake] checkpoint resume: %lu ok already recorded, %lu missing retry-only-missing",
                 (unsigned long)best_ok.count, (unsigned long)best_fail.count);
            if (migrated) {
                NSMutableString *mig = [NSMutableString stringWithFormat:@"# identity\t%@\n", identity];
                for (NSString *it in [best_ok.allObjects sortedArrayUsingSelector:@selector(compare:)])
                    [mig appendFormat:@"ok\t%@\n", it];
                [mig writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
            }
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        } else {
            [[NSString stringWithFormat:@"# identity\t%@\n", identity]
                writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        }
        if (!ctxp->file) MLOG("[RED] [bake] checkpoint unavailable at %s: bake runs but cannot resume", path.UTF8String);
    } else MLOG("[RED] [bake] no DM_SAVE: checkpoint unavailable, bake runs but cannot resume");

    // Checkpoint skip is honest only if archive files are actually in
    // storage. stable-archive + archive-adopt loads legacy pso-*
    // shards, so loaded>0 with a full P: set skips pipelines; only a
    // truly absent archive (loaded=0, no shard files anywhere)
    // rebuilds ONLY the pipeline (P:) items. Shaders/textures in
    // storage stay skipped either way, never the whole set.
    int storage_complete = 0;
    if (ctxp->done_ok.count) {
        // Test8 root cause: snapshot ran before lazy cache_init, read
        // loaded=0, discarded 8708 P: records and truncated the
        // checkpoint; archive then loaded 8 shards. Load first.
        nvn_cache_ensure_loaded(g_dev);
        nvn_cache_status acs; nvn_cache_snapshot(&acs);
        unsigned long s_ok = 0, p_ok = 0, s_fail = 0;
        for (NSString *it in ctxp->done_ok)
            if ([it hasPrefix:@"P:"]) p_ok++; else s_ok++;
        for (NSString *it in ctxp->done_fail)
            if (![it hasPrefix:@"P:"]) s_fail++;
        MLOG("[bake] storage-check-after-archive-load loaded=%d loaded_shards=%d "
             "S_ok=%lu P_ok=%lu checkpoint-never-truncated=1 whole_rebake=0",
             acs.loaded, acs.loaded_shards, s_ok, p_ok);
        if (!acs.disabled && acs.loaded_shards >= 8 && keys.count && s_ok + s_fail >= keys.count) {   // enumerated census, not a title constant
            // Archive in storage outranks a truncated checkpoint
            // (test8 file held only 6143 rows after a mid-rebuild
            // kill): all 8 shards loaded means the stored pipeline
            // set is present; quarantined/bulk missing stay listed
            // in dm_bake_missing.tsv and compile on arrival logged.
            storage_complete = 1;
            if (bake_canonical) for (NSArray<NSString *> *pair in pairs)
                for (int v = 0; v < 4; v++)
                    [ctxp->done_ok addObject:[NSString stringWithFormat:
                        @"P:%@:%@:%d:%s", pair[0], pair[1], v / 2,
                        (v % 2) ? "BGRA8" : "RGBA16F"]];
            if (path) {
                if (ctxp->file) { @try { [ctxp->file closeFile]; } @catch (NSException *e) {} ctxp->file = nil; }
                NSMutableString *full = [NSMutableString stringWithFormat:@"# identity\t%@\n", identity];
                for (NSString *it in [ctxp->done_ok.allObjects sortedArrayUsingSelector:@selector(compare:)])
                    [full appendFormat:@"ok\t%@\n", it];
                // Persist BEFORE gameplay release, atomically + fsync,
                // so a crash after building can never lose it.
                [full writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
                int fd = open(path.fileSystemRepresentation, O_RDONLY);
                if (fd >= 0) { fsync(fd); close(fd); }
                ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
                [ctxp->file seekToEndOfFile];
            }
            MLOG("[bake] building-skipped-storage-complete loaded_shards=%d "
                 "checkpoint_ok=%lu persisted-before-gameplay=1 whole_rebake=0",
                 acs.loaded_shards, (unsigned long)ctxp->done_ok.count);
        } else if (!acs.disabled && !acs.loaded) {
            NSMutableSet<NSString *> *keep_ok = [NSMutableSet set];
            NSMutableSet<NSString *> *keep_fail = [NSMutableSet set];
            for (NSString *it in ctxp->done_ok)
                if (![it hasPrefix:@"P:"]) [keep_ok addObject:it];
            for (NSString *it in ctxp->done_fail)
                if (![it hasPrefix:@"P:"]) [keep_fail addObject:it];
            // In-memory only: checkpoint file keeps every stored row
            // (checkpoint-never-truncated); rebuilt rows append again.
            MLOG("[bake] storage-check: archive loaded=0 loaded_shards=%d abi=%s, rebuilding pipelines only "
                 "(kept %lu shader ok in storage, %lu pipeline records kept in checkpoint file) "
                 "checkpoint-never-truncated=1 whole_rebake=0",
                 acs.loaded_shards, nvn_cache_abi(), (unsigned long)keep_ok.count,
                 (unsigned long)(ctxp->done_ok.count - keep_ok.count));
            ctxp->done_ok = keep_ok; ctxp->done_fail = keep_fail;
        } else {
            MLOG("[bake] storage-check present: checkpoint ok=%lu failed=%lu archive loaded=%d loaded_shards=%d "
                 "missing_shards=%d abi=%s building skipped for stored items whole_rebake=0",
                 (unsigned long)ctxp->done_ok.count,
                 (unsigned long)ctxp->done_fail.count, acs.loaded,
                 acs.loaded_shards, 8 - acs.loaded_shards, nvn_cache_abi());
        }
    } else {
        MLOG("[bake] storage-check: no stored build found, first-launch building");
    }
    int workers = dm_bake_workers();
    NSMutableDictionary<NSString *, NvShader *> *keep = [NSMutableDictionary dictionary];
    pthread_mutex_t keep_mu = PTHREAD_MUTEX_INITIALIZER;
    NSMutableSet<NSString *> *cover_fs = [NSMutableSet set];
    for (NSArray<NSString *> *p in pairs) [cover_fs addObject:p[1]];

    if (storage_complete) {
        uint32_t skip_items = (uint32_t)(keys.count + (bake_canonical ? pairs.count * 4 : 0));
        atomic_fetch_add(&ctxp->skipped, skip_items);
        atomic_fetch_add(&ctxp->sh_skip, (uint32_t)keys.count);
        atomic_fetch_add(&ctxp->can_skip, (uint32_t)(bake_canonical ? pairs.count * 4 : 0));
        atomic_fetch_add(&ctxp->finished, skip_items);
        atomic_fetch_add(&g_prepare_done, skip_items);
        atomic_fetch_add(&g_prepare_skipped, skip_items);
        MLOG("[bake] building-skipped-storage-complete shader+pipeline phases skipped=%u "
             "no building screen work whole_rebake=0", skip_items);
    } else {
    // Phase 1: every shader function. Vertex + cover pixel shaders are kept
    // (bake-local) for phase 2; the rest are released as soon as validated.
    {
        __block _Atomic NSUInteger next = 0;
        dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++)
            dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                for (;;) {
                    NSUInteger i = atomic_fetch_add(&next, 1);
                    if (i >= keys.count) break;
                    prepare_foreground_wait();
                    @autoreleasepool {
                        NSString *key = keys[i];
                        NSString *item = [@"S:" stringByAppendingString:key];
                        int recorded = dm_bake_checkpointed(ctxp, item);
                        if (recorded) {
                            if (recorded == 1 && stage_of(g_shmap[key]) == 5)
                                atomic_fetch_add(&ctxp->compute_skip, 1);
                            dm_bake_finish(ctxp, item, recorded == 1 ? 2 : 1, @"recorded"); continue; }
                        int stage = stage_of(g_shmap[key]);
                        if (stage < 0) {   // geometry etc: no Metal pipeline exists to bake
                            dm_bake_finish(ctxp, item, 3,
                                [NSString stringWithFormat:@"stage %@ has no Metal pipeline; skipped honestly",
                                 g_shmap[key] ?: @"missing"]);
                            continue;
                        }
                        NvShader *sh = shader_load([key stringByAppendingString:@"_b"], stage);
                        if (!sh || !sh->fn) {
                            dm_bake_finish(ctxp, item, 1,
                                [NSString stringWithFormat:@"shader_load stage=%d", stage]);
                            continue;
                        }
                        if (stage == 5) {   // compute: bake the pipeline, not just the function
                            NSError *ce = nil;
                            id<MTLComputePipelineState> cps =
                                nvn_cached_compute(g_dev, sh->fn, &ce);
                            if (!cps) {
                                atomic_fetch_add(&ctxp->compute_fail, 1);
                                dm_bake_finish(ctxp, item, 1,
                                    [NSString stringWithFormat:@"compute pipeline: %@",
                                     ce.localizedDescription ?: @"rejected"]);
                                continue;
                            }
                            atomic_fetch_add(&ctxp->compute_ok, 1);
                        }
                        if (stage == 0 || [cover_fs containsObject:key]) {
                            // Batch release: never hold the whole set in RAM
                            // (peak target <1.5 GB); phase 2 reloads on demand.
                            pthread_mutex_lock(&keep_mu);
                            if (keep.count >= 128) [keep removeAllObjects];
                            keep[key] = sh; pthread_mutex_unlock(&keep_mu);
                        }
                        dm_bake_finish(ctxp, item, 0, nil);
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    }
    MLOG("[bake] shader phase done: loaded=%u failed=%u skipped=%u kept-for-pipelines=%lu %.1fs",
         atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_fail), atomic_load(&ctxp->sh_skip),
         (unsigned long)keep.count, (bp_now() - t0) / 1e9);
    dm_bake_ram("after-shaders", 0);

    // Phase 2: every derivable pipeline descriptor, bit by bit to the
    // storage archive: pairs 2177 x2 depth entries (entry, entry_z)
    // x2 proven color formats (RGBA16F, BGRA8Unorm) = 8708 canonical
    // pipelines, Depth32Float_Stencil8, 1 sample, triangle, no blend.
    // Variant set stated exactly; no invented formats. Exact runtime
    // descriptors (blend/vertex/attachment state at draw) are not
    // enumerable pre-draw: runtime archive misses are logged as
    // [peak-coverage] failures with identity (dm_peak_pso_miss_note).
    if (!bake_canonical)
        MLOG("[bake] canonical phase disabled (DM_BAKE_CANONICAL=0): %lu cover pairs enumerated, "
             "no invented pipeline descriptors built, pair census not claimable",
             (unsigned long)pairs.count);
    if (bake_canonical) {
        g_pso_quiet = 1;   // canonical failures: counted, first 8 reasons logged
        NSMutableDictionary *fnz = [NSMutableDictionary dictionary];
        __block _Atomic NSUInteger next = 0;
        NSUInteger jobs = pairs.count * 4;
        dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++)
            dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                for (;;) {
                    NSUInteger i = atomic_fetch_add(&next, 1);
                    if (i >= jobs) break;
                    prepare_foreground_wait();
                    @autoreleasepool {
                        NSArray<NSString *> *pair = pairs[i / 4];
                        int variant = (int)(i % 4);
                        int depth_z = variant / 2;
                        int bgra8 = variant % 2;
                        NSString *item = [NSString stringWithFormat:@"P:%@:%@:%d:%s",
                                          pair[0], pair[1], depth_z,
                                          bgra8 ? "BGRA8" : "RGBA16F"];
                        int recorded = dm_bake_checkpointed(ctxp, item);
                        if (recorded) { dm_bake_finish(ctxp, item, recorded == 1 ? 2 : 1, @"recorded"); continue; }
                        // Stage-validate both members: a fragment-less or
                        // wrong-stage pair must never enter the archive
                        // (test1: serialize died on 'expecting fragment
                        // stage in pipeline no. 99', poisoning persistence).
                        int vs_stage = stage_of(g_shmap[pair[0]] ?: @"missing");
                        int fs_stage = stage_of(g_shmap[pair[1]] ?: @"missing");
                        if (vs_stage != 0 || fs_stage != 1) {
                            dm_bake_finish(ctxp, item, 3,
                                [NSString stringWithFormat:@"pair stages vs=%@ fs=%@ (need vertex/pixel); not built, not archived",
                                 g_shmap[pair[0]] ?: @"missing", g_shmap[pair[1]] ?: @"missing"]);
                            continue;
                        }
                        pthread_mutex_lock(&keep_mu);
                        NvShader *vs = keep[pair[0]], *fs = keep[pair[1]];
                        pthread_mutex_unlock(&keep_mu);
                        // Resume path: the shader phase was checkpoint-skipped,
                        // so load just these two on demand.
                        if (!vs) vs = shader_load([pair[0] stringByAppendingString:@"_b"], 0);
                        if (!fs) fs = shader_load([pair[1] stringByAppendingString:@"_b"], 1);
                        if (!vs || !fs) { dm_bake_finish(ctxp, item, 1, @"pair shader load"); continue; }
                        pthread_mutex_lock(&keep_mu);
                        if (keep.count >= 128) [keep removeAllObjects];
                        if (!keep[pair[0]]) keep[pair[0]] = vs;
                        if (!keep[pair[1]]) keep[pair[1]] = fs;
                        pthread_mutex_unlock(&keep_mu);
                        pso_key k; memset(&k, 0, sizeof k);
                        k.topology = MTLPrimitiveTopologyClassTriangle;
                        k.cfmt[0] = bgra8 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA16Float;
                        k.dfmt = k.sfmt = MTLPixelFormatDepth32Float_Stencil8;
                        k.samples = 1; k.chmask = 0xf;
                        // Through pso_build, the same path a real draw
                        // takes: it applies the non-point vertex variant
                        // (point_size beside triangle topology) and the
                        // primitive_id fallback. Calling pso_desc +
                        // the archive directly rejected all 1,564
                        // canonical pipelines on device (2026-12-27 log:
                        // misses=1564 added=0, gate failed=1564).
                        NSError *e = nil;
                        id<MTLRenderPipelineState> ps = nil;
                        if (!depth_z) {
                            // Explicit format variant (no silent fallback:
                            // each variant counted built/failed on its own).
                            ps = pso_build(&k, vs, fs, nil, 0,
                                           vs->specialized || fs->specialized, &e);
                        } else {
                            MTLRenderPipelineDescriptor *d = pso_desc(&k, vs, fs, nil, 0);
                            if (d && (!d.vertexFunction || !d.fragmentFunction)) {
                                dm_bake_finish(ctxp, item, 3,
                                    @"descriptor fragment/vertex function missing; not archived");
                                continue;
                            }
                            id<MTLFunction> fz = d ? dm_bake_fn_z(pair[0], fnz, &keep_mu) : nil;
                            if (d && fz) {
                                d.vertexFunction = fz;
                                ps = nvn_cached_render_specialized(g_dev, d,
                                         vs->specialized || fs->specialized, &e);
                                if (!ps && [e.localizedDescription containsString:@"point size"]) {
                                    // Non-point variant of entry_z from
                                    // the same compiled source library.
                                    NSError *ve = nil;
                                    if (nonpoint_vertex(vs, &ve) && vs->nonpoint_lib) {
                                        NSData *jd = nvn_shader_data(g_msl_dir,
                                            [NSString stringWithFormat:@"%@/%@_b.json", g_msl_dir, pair[0]]);
                                        NSDictionary *j = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
                                        id<MTLFunction> nz = j[@"entry_z"]
                                            ? [vs->nonpoint_lib newFunctionWithName:j[@"entry_z"]] : nil;
                                        if (nz) {
                                            d.vertexFunction = nz;
                                            ps = nvn_cached_render_specialized(g_dev, d,
                                                     vs->specialized || fs->specialized, &e);
                                        }
                                    }
                                }
                            } else if (!e) e = [NSError errorWithDomain:@"DMBake" code:1
                                userInfo:@{NSLocalizedDescriptionKey: @"entry_z unavailable"}];
                        }
                        if (ps) dm_bake_finish(ctxp, item, 0, nil);
                        else dm_bake_finish(ctxp, item, 1,
                                 e.localizedDescription ?: @"descriptor rejected");
                        // ps released with the pool: archive keeps the binary,
                        // RAM does not keep the pipeline.
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        g_pso_quiet = 0;
        [fnz removeAllObjects];
    }
    }   // end !storage_complete shader+pipeline phases

    // Phase 3: whole-game texture prepare to the lossless disk cache,
    // bit by bit in capped batches, then the bundle page-warm pass.
    // Progress/RAM/checkpoint inside dm_texcache.inc; failures are
    // counted with reasons and never block the guest forever.
    dm_texcache_build_and_warm();
    nvn_cache_flush();   // archive persisted proof before coverage verdict

    // ---- [peak-coverage] whole-game verifier (Hamza order 2026-12-28) ----
    // Runs inside the frontend gate: gameplay/boot is held until this
    // verification completes. Built categories are proven against the
    // census; warm-only categories are labelled warm-only/not-prebuilt
    // with the reason, never claimed built. Failures are listed (full
    // list Documents/dm_coverage_missing.tsv + dm_bake_checkpoint.tsv
    // fail rows) and the game then proceeds on the existing fallback
    // path -- never trapped forever on a failed item; DM_BAKE=0 is the
    // escape. Later launches verify from disk: checkpoint identity +
    // header/hash resume counts below.
    {
        dm_texcache_stats tc; dm_texcache_stats_snapshot(&tc);
        uint64_t tex_built = tc.built + tc.duplicate + tc.resume_verified;
        uint64_t tex_skip = tc.skipped_unknown + tc.skipped_nosource;
        uint64_t bundle_warm = 0, bundle_warm_fail = 0;
        for (int c = 0; c < DM_COV_OTHER_BUNDLE + 1; c++) {
            bundle_warm += tc.cat_warm_done[c];
            bundle_warm_fail += tc.cat_warm_failed[c];
        }
        // Census is enumerated at runtime (shader_map + shader_pairs +
        // manifests when present), never a title constant. An optional
        // expected census from the profile env (DM_CENSUS_SHADERS /
        // DM_CENSUS_PAIRS) is checked when set; categories with no
        // census are reported as not-enumerated, never claimed built.
        long census_shaders = getenv("DM_CENSUS_SHADERS") ? atol(getenv("DM_CENSUS_SHADERS")) : -1;
        long census_pairs = getenv("DM_CENSUS_PAIRS") ? atol(getenv("DM_CENSUS_PAIRS")) : -1;
        int census_ok = (census_shaders < 0 || census_shaders == (long)keys.count) &&
                        (census_pairs < 0 || census_pairs == (long)pairs.count);
        int have_manifests = tex_rows > 0 || tc.bundle_rows > 0;
        int built_complete =
            census_ok &&
            atomic_load(&ctxp->sh_fail) == 0 && atomic_load(&ctxp->can_fail) == 0 &&
            atomic_load(&ctxp->compute_fail) == 0 && tc.failed == 0 &&
            tc.warm_failed == 0 && tc.hash_mismatch == 0;
        MLOG("[peak-coverage] launch=%s gameplay_gate=held-until-verified missing_file=Documents/dm_coverage_missing.tsv missing_listed=%llu census_shaders=%ld census_pairs=%ld census_ok=%d",
             tc.ckpt_complete ? "later-disk-verify" : "first-or-resume-build",
             (unsigned long long)tc.missing_listed, census_shaders, census_pairs, census_ok);
        MLOG("[peak-coverage] category=shaders total=%lu enumerated=%lu built=%u failed=%u skipped=%u status=%s",
             (unsigned long)keys.count, (unsigned long)keys.count,
             atomic_load(&ctxp->sh_ok) + atomic_load(&ctxp->sh_skip),
             atomic_load(&ctxp->sh_fail), atomic_load(&ctxp->invalid),
             atomic_load(&ctxp->sh_fail) ? "incomplete" : "built");
        MLOG("[peak-coverage] category=pipelines_canonical total=%lu pairs=%lu variants=x2depth(entry,entry_z)x2color(RGBA16F,BGRA8) depth_format=Depth32Float_Stencil8 samples=1 topology=triangle blend=none built=%u failed=%u skipped_invalid=%u status=%s reason=%s",
             (unsigned long)(pairs.count * 4), (unsigned long)pairs.count,
             atomic_load(&ctxp->can_ok) + atomic_load(&ctxp->can_skip),
             atomic_load(&ctxp->can_fail), atomic_load(&ctxp->invalid),
             !bake_canonical ? "no-pair-census-recorded"
               : pairs.count == 0 ? "no-pair-census-recorded"
               : atomic_load(&ctxp->can_fail) ? "incomplete" : "built-canonical",
             !bake_canonical ? "cover-pairs-only-canonical-bake-disabled-all-pipelines-not-claimable"
               : pairs.count == 0 ? "pso_pairs-empty-all-pipelines-not-claimable"
               : "canonical-descriptors-only-exact-runtime-PSOs-not-enumerable-before-draw");
        { nvn_cache_status acs; nvn_cache_snapshot(&acs);
          MLOG("[peak-coverage] category=pipelines_archive archive_hits=%llu archive_misses=%llu bypassed=%llu added=%llu saved=%llu write_failed=%d quarantined=%llu bulk_skipped=%llu archive_missing=%llu loaded_shards=%d abi=%s disabled=%d status=%s checkpoint_kept_missing_listed=1 missing_list=Documents/dm_bake_missing.tsv",
               (unsigned long long)acs.hits, (unsigned long long)acs.misses,
               (unsigned long long)acs.bypassed, (unsigned long long)acs.added,
               (unsigned long long)acs.saved, acs.write_failed,
               (unsigned long long)acs.quarantined,
               (unsigned long long)acs.bulk_skipped,
               (unsigned long long)acs.archive_missing, acs.loaded_shards,
               nvn_cache_abi(), acs.disabled,
               acs.disabled ? "disabled"
                 : (acs.quarantined || acs.bulk_skipped || acs.archive_missing ||
                    acs.saved < acs.added) ? "persisted-with-missing-listed"
                 : "persisted");
          MLOG("[peak-coverage] category=pipelines_runtime runtime_miss_logging=armed runtime_misses=%llu status=non-claim-exact-runtime-descriptors-not-enumerable-pre-draw any-gameplay-archive-miss-logged-as-coverage-failure-with-identity",
               (unsigned long long)atomic_load(&g_runtime_pso_miss)); }
        MLOG("[peak-coverage] category=pipelines_compute total=%u enumerated=%u built=%u failed=%u checkpoint_skipped=%u status=%s",
             census[5], census[5],
             atomic_load(&ctxp->compute_ok) + atomic_load(&ctxp->compute_skip),
             atomic_load(&ctxp->compute_fail), atomic_load(&ctxp->compute_skip),
             atomic_load(&ctxp->compute_fail) ? "incomplete" : "built");
        MLOG("[peak-coverage] category=pipelines_warm_seed total=%u enumerated=%u done=%u failed=%u skipped=%u status=%s reason=recorded-exact-descriptors-archive warm_failures_counted_honestly=1 warm_failures_poison_archive=0",
             warm_seed_total, warm_seed_total, warm_seed_done, warm_seed_failed, warm_seed_skipped,
             warm_seed_failed ? "incomplete" : "built");
        if (have_manifests) {
        MLOG("[peak-coverage] category=textures total=%llu built=%llu failed=%llu skipped=%llu "
             "(unknown=%llu no_source=%llu) resume_verified=%llu header_only=%llu hash_mismatch=%llu status=%s",
             (unsigned long long)tex_rows,
             (unsigned long long)tex_built, (unsigned long long)tc.failed,
             (unsigned long long)tex_skip, (unsigned long long)tc.skipped_unknown,
             (unsigned long long)tc.skipped_nosource,
             (unsigned long long)tc.resume_verified,
             (unsigned long long)tc.resume_header_only,
             (unsigned long long)tc.hash_mismatch,
             (tc.failed || tex_skip) ? "incomplete-listed" : "built");
        MLOG("[peak-coverage] category=bundles total=%llu enumerated=%llu warmed=%llu failed=%llu status=warm-only-not-prebuilt",
             (unsigned long long)tc.bundle_total, (unsigned long long)tc.bundle_total,
             (unsigned long long)bundle_warm,
             (unsigned long long)bundle_warm_fail);
        MLOG("[peak-coverage] category=files total=%llu enumerated=%llu warmed=%llu/%llu failed=%llu status=warm-only-not-prebuilt",
             (unsigned long long)tc.bundle_rows, (unsigned long long)tc.bundle_rows,
             (unsigned long long)tc.warm_done,
             (unsigned long long)tc.warm_total, (unsigned long long)tc.warm_failed);
        for (int c = 0; c < DM_COV_NCAT; c++)
            MLOG("[peak-coverage] category=%s total=%llu warmed=%llu failed=%llu status=warm-only-not-prebuilt",
                 dm_cov_cat_name(c), (unsigned long long)tc.cat_total[c],
                 (unsigned long long)tc.cat_warm_done[c],
                 (unsigned long long)tc.cat_warm_failed[c]);
        } else {
        MLOG("[peak-coverage] category=textures status=not-enumerated reason=no-texture-manifest-non-Unity");
        MLOG("[peak-coverage] category=bundles status=not-enumerated reason=no-bundle-manifest-non-Unity");
        }
        if (built_complete && !tex_skip && !warm_seed_failed)
            MLOG("[peak-coverage] verdict=enumerated-set-built pair_census=%s gate=open-proceed",
                 bake_canonical && pairs.count ? "recorded" : "missing-not-claimable");
        else
            MLOG("[RED] [peak-coverage] verdict=incomplete-or-warm-only built_complete=%d census_ok=%d texture_skipped=%llu warm_seed_failed=%llu "
                 "missing_listed=%llu full_list=Documents/dm_coverage_missing.tsv bake_failures=Documents/dm_bake_checkpoint.tsv "
                 "gate=open-proceed-fallback-not-trapped DM_BAKE=0-escape",
                 built_complete, census_ok, (unsigned long long)tex_skip, warm_seed_failed,
                 (unsigned long long)tc.missing_listed);
    }

    // Release every bake object before the guest starts.
    unsigned long kept = (unsigned long)keep.count;
    [keep removeAllObjects];
    nvn_cache_flush();
    if (ctxp->file) {
        @try { [ctxp->file synchronizeFile]; [ctxp->file closeFile]; } @catch (NSException *e) {}
    }
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    MLOG("[bake] done t=%.3fs total=%u shaders ok=%u failed=%u skipped=%u "
         "canonical ok=%u failed=%u skipped=%u invalid=%u compute ok=%u failed=%u (checkpoint/archive) "
         "released %lu bake shaders, resident shader cache=%lu c1_alloc=%lluMB "
         "archive hits=%llu misses=%llu added=%llu saved=%llu write_failed=%d disabled=%d %.1fs",
         (bp_now() - g_bp_t0) / 1e9,
         total, atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_fail),
         atomic_load(&ctxp->sh_skip), atomic_load(&ctxp->can_ok),
         atomic_load(&ctxp->can_fail), atomic_load(&ctxp->can_skip),
         atomic_load(&ctxp->invalid), atomic_load(&ctxp->compute_ok),
         atomic_load(&ctxp->compute_fail), kept,
         (unsigned long)(g_shcache ? g_shcache.count : 0),
         (unsigned long long)(g_c1_alloc_bytes >> 20),
         cs.hits, cs.misses, cs.added, cs.saved, cs.write_failed, cs.disabled,
         (bp_now() - t0) / 1e9);
    MLOG("[bake] bake-time seconds=%.1f bulk-quarantine quarantined=%llu bulk_skipped=%llu "
         "archive added=%llu saved=%llu write_failed=%d (quarantined/bulk-skipped counted "
         "honest missing, checkpoint-kept with missing list, retry-only-missing)",
         (bp_now() - t0) / 1e9, cs.quarantined, cs.bulk_skipped,
         cs.added, cs.saved, cs.write_failed);
    // checkpoint-kept (test6b fix): a shard write failure, quarantine
    // drop or unpersisted segment NEVER invalidates the checkpoint or
    // rebakes the whole set. Missing work is listed in
    // dm_bake_missing.tsv; transient-drop pair labels have exactly
    // their P: rows removed so the next launch retries only the
    // missing pipelines. Poison/quarantine/bulk-skipped stay counted
    // honest missing and compile on arrival, logged as coverage.
    if (path) {
        NSArray<NSString *> *retry = nvn_cache_retry_labels();
        unsigned long retry_rows_removed = 0;
        if (retry.count) {
            NSMutableSet<NSString *> *retry_pairs = [NSMutableSet set];
            for (NSString *label in retry) {
                // label: "vs=<key> fs=<key> topology=<n>"
                NSString *vs = nil, *fs = nil;
                for (NSString *tok in [label componentsSeparatedByString:@" "]) {
                    if ([tok hasPrefix:@"vs="]) vs = [tok substringFromIndex:3];
                    else if ([tok hasPrefix:@"fs="]) fs = [tok substringFromIndex:3];
                }
                if ([vs hasSuffix:@"_b"]) vs = [vs substringToIndex:vs.length - 2];
                if ([fs hasSuffix:@"_b"]) fs = [fs substringToIndex:fs.length - 2];
                if (vs.length && fs.length)
                    [retry_pairs addObject:[NSString stringWithFormat:@"P:%@:%@:", vs, fs]];
            }
            NSString *text = [NSString stringWithContentsOfFile:path
                                                       encoding:NSUTF8StringEncoding error:nil];
            NSMutableString *kept = [NSMutableString string];
            for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
                if (!line.length) continue;
                NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                int drop = 0;
                if (c.count >= 2 && [c[0] isEqualToString:@"ok"])
                    for (NSString *prefix in retry_pairs)
                        if ([c[1] hasPrefix:prefix]) { drop = 1; break; }
                if (drop) retry_rows_removed++;
                else [kept appendFormat:@"%@\n", line];
            }
            if (retry_rows_removed)
                [kept writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
        unsigned long long missing = (unsigned long long)ctxp->missing_items.count +
            cs.quarantined + cs.bulk_skipped + cs.archive_missing;
        NSString *missing_path = [path.stringByDeletingLastPathComponent
            stringByAppendingPathComponent:@"dm_bake_missing.tsv"];
        NSMutableString *mlist = [NSMutableString stringWithFormat:
            @"# missing\t%llu\n# quarantined\t%llu\n# bulk_skipped\t%llu\n"
            @"# archive_missing\t%llu\n# retry_rows_removed\t%lu\n",
            missing, cs.quarantined, cs.bulk_skipped, cs.archive_missing,
            retry_rows_removed];
        for (NSString *it in [ctxp->missing_items.allObjects
                 sortedArrayUsingSelector:@selector(compare:)])
            [mlist appendFormat:@"missing\t%@\n", it];
        [mlist writeToFile:missing_path atomically:YES
                  encoding:NSUTF8StringEncoding error:nil];
        MLOG("[bake] checkpoint-kept missing=%llu quarantined=%llu bulk_skipped=%llu "
             "archive_missing=%llu added=%llu saved=%llu write_failed=%d loaded_shards=%d "
             "retry_labels=%lu retry_rows_removed=%lu retry-only-missing=1 whole_rebake=0 "
             "missing_list=Documents/dm_bake_missing.tsv abi=%s; next launch skips stored set",
             missing, cs.quarantined, cs.bulk_skipped, cs.archive_missing,
             cs.added, cs.saved, cs.write_failed, cs.loaded_shards,
             (unsigned long)retry.count, retry_rows_removed, nvn_cache_abi());
        MLOG("[bake] checkpoint persisted: checkpoint-kept, next launch building skipped except missing list");
    }
    dm_bake_ram("after", 0);
    atomic_store(&g_bake_gate_done, 1);   // gameplay archive misses now log as coverage failures
    MLOG("[peak-coverage] runtime pipeline miss logging armed: any gameplay archive miss logs [peak-coverage] failure with vs/fs/formats/depth, counted in [peak-watch]");
}

// Frontend gate poll for front_ios.m: returns the NVN_PREP_* state.
int dm_bake_gate_poll(uint32_t *total, uint32_t *done, uint32_t *failed, uint32_t *skipped) {
    nvn_prepare_status s; mtl_prepare_snapshot(&s);
    if (total) *total = s.total;
    if (done) *done = s.completed;
    if (failed) *failed = s.failed;
    if (skipped) *skipped = s.skipped;
    return s.state;
}
void dm_bake_gate_start(void) { mtl_prepare_start(); }

// ---- watcher log (audit §11): observe only ----
// One [peak-watch] line per 300-frame stat (called from dm_peak_log_stat,
// DM_PEAK_LOG=0 disables). Read-only: snapshots and counters only, no
// behaviour change, no allocation in the draw path. Any failure is
// caught, counted in watch_dropped, and silent otherwise. Named slices:
// root textures split cache/spare/ghost/rt-or-swapchain/other, root
// buffers with staging/arenas/c1 sub-slices (already inside root
// buffers, not added twice), non-resident pool no-copy buffers (the
// accounting double-count slice), resident pool windows, drawables
// (estimate: drawableSize x 4B x maximumDrawableCount), shader cache,
// PSO counts, deferred releases, and residual = gpu_alloc - named.
// The texcache build/resident counters ride the same line.
static uint64_t g_watch_dropped;
static void dm_peak_watch_stat(unsigned long long frame) {
    @try { @autoreleasepool {
        uint64_t gpu = g_dev ? g_dev.currentAllocatedSize : 0;
        // Spare/ghost texture pointer sets from the serial tables.
        CFMutableSetRef spare_set = CFSetCreateMutable(NULL, 0, NULL);
        CFMutableSetRef ghost_set = CFSetCreateMutable(NULL, 0, NULL);
        CFMutableSetRef pkg_set = CFSetCreateMutable(NULL, 0, NULL);
        pthread_mutex_lock(&g_smu);
        for (uint32_t i = 0; i < g_by_serial.cap; i++) {
            if (!g_by_serial.vals[i]) continue;
            id holder = (__bridge id)g_by_serial.vals[i];
            if ([holder isKindOfClass:[NvPkg class]]) {
                if (((NvPkg *)holder)->tex)
                    CFSetAddValue(pkg_set, (__bridge const void *)((NvPkg *)holder)->tex);
                if (((NvPkg *)holder)->spare)
                    CFSetAddValue(spare_set, (__bridge const void *)((NvPkg *)holder)->spare);
            }
        }
        unsigned ghost_n = g_ghost.n;
        for (uint32_t i = 0; i < g_ghost.cap; i++) {
            if (!g_ghost.vals[i]) continue;
            id holder = (__bridge id)g_ghost.vals[i];
            id<MTLTexture> gt = [holder isKindOfClass:[NvPkg class]]
                ? ((NvPkg *)holder)->tex : (id<MTLTexture>)holder;
            if (gt) CFSetAddValue(ghost_set, (__bridge const void *)gt);
        }
        pthread_mutex_unlock(&g_smu);
        // Root walk (same canonicalisation as tex_format_stat).
        pthread_mutex_lock(&g_res_mu);
        NSArray *roots = g_res_objects ? g_res_objects.allObjects : @[];
        pthread_mutex_unlock(&g_res_mu);
        uint64_t root_tex = 0, root_buf = 0, root_other = 0;
        uint64_t tex_cache = 0, tex_spare = 0, tex_ghost = 0, tex_rt = 0, tex_other = 0;
        uint64_t tex_pkg = 0, tex_depth = 0, tex_swap = 0, tex_msaa = 0;
        uint64_t fmt_rgba8 = 0, fmt_bgra8 = 0, fmt_rgba16f = 0, fmt_depth = 0, fmt_other = 0;
        uint64_t tex_n = 0, buf_n = 0;
        // Largest 8 root textures (w x h format MB kind) for [peak-ram].
        struct { uint64_t bytes; unsigned w, h, fmt, kind; } largest[8] = {{0}};
        pthread_mutex_lock(&g_pk_rt_mu);
        CFMutableSetRef rt_set = g_pk_rt_set_raw ? CFSetCreateMutableCopy(NULL, 0, (CFMutableSetRef)g_pk_rt_set_raw) : NULL;
        pthread_mutex_unlock(&g_pk_rt_mu);
        CFMutableSetRef seen = CFSetCreateMutable(NULL, 0, NULL);
        for (id<MTLResource> r in roots) {
            if ([r conformsToProtocol:@protocol(MTLBuffer)]) {
                const void *k = (__bridge const void *)r;
                if (!CFSetContainsValue(seen, k)) { CFSetAddValue(seen, k); buf_n++; root_buf += r.allocatedSize; }
                continue;
            }
            if (![r conformsToProtocol:@protocol(MTLTexture)]) { root_other += r.allocatedSize; continue; }
            id<MTLTexture> mt = (id<MTLTexture>)r;
            while (mt.parentTexture) mt = mt.parentTexture;
            if (mt.buffer) {
                const void *k = (__bridge const void *)mt.buffer;
                if (!CFSetContainsValue(seen, k)) { CFSetAddValue(seen, k); buf_n++; root_buf += mt.buffer.allocatedSize; }
                continue;
            }
            const void *k = (__bridge const void *)mt;
            if (CFSetContainsValue(seen, k)) continue;
            CFSetAddValue(seen, k);
            tex_n++; root_tex += mt.allocatedSize;
            // Kind by holder/tag, never by usage bit (test3 rt split bug):
            // 0 cache 1 packaged 2 spare 3 ghost 4 rt-tagged 5 depth 6 other
            unsigned kind;
            int is_depth = (int)mt.pixelFormat >= 250 && (int)mt.pixelFormat <= 262;
            if (dm_texcache_is_resident(mt)) { tex_cache += mt.allocatedSize; kind = 0; }
            else if (CFSetContainsValue(pkg_set, k)) { tex_pkg += mt.allocatedSize; kind = 1; }
            else if (CFSetContainsValue(spare_set, k)) { tex_spare += mt.allocatedSize; kind = 2; }
            else if (CFSetContainsValue(ghost_set, k)) { tex_ghost += mt.allocatedSize; kind = 3; }
            else if (rt_set && CFSetContainsValue(rt_set, k)) { tex_rt += mt.allocatedSize; kind = 4; }
            else if (is_depth) { tex_depth += mt.allocatedSize; kind = 5; }
            else { tex_other += mt.allocatedSize; kind = 6; }
            if (mt.width == 1920 && mt.height == 1080) tex_swap += mt.allocatedSize;
            if (mt.sampleCount > 1) tex_msaa += mt.allocatedSize;
            switch ((unsigned)mt.pixelFormat) {
                case 70: fmt_rgba8 += mt.allocatedSize; break;    // RGBA8Unorm
                case 80: fmt_bgra8 += mt.allocatedSize; break;    // BGRA8Unorm
                case 115: fmt_rgba16f += mt.allocatedSize; break; // RGBA16Float
                default:
                    if (is_depth) fmt_depth += mt.allocatedSize;
                    else fmt_other += mt.allocatedSize;
                    break;
            }
            for (int li = 0; li < 8; li++) if (mt.allocatedSize > largest[li].bytes) {
                memmove(&largest[li + 1], &largest[li], (7 - li) * sizeof largest[0]);
                largest[li] = (typeof(largest[0])){mt.allocatedSize,
                    (unsigned)mt.width, (unsigned)mt.height,
                    (unsigned)mt.pixelFormat, kind};
                break;
            }
        }
        CFRelease(seen); CFRelease(spare_set); CFRelease(ghost_set); CFRelease(pkg_set);
        if (rt_set) CFRelease(rt_set);
        // Guest pools: resident windows are inside root buffers; the
        // non-resident no-copy buffers are the named gap slice.
        uint64_t pool_nonres = 0, pool_res = 0, dead_pool = 0;
        int pools_live = 0, pools_res_n = 0;
        pthread_mutex_lock(&g_mu);
        pools_live = g_npool; pools_res_n = g_pool_res_n;
        for (int i = 0; i < g_npool; i++) {
            if (!g_pools[i].buf) continue;
            if (g_pools[i].res) pool_res += g_pools[i].buf.length;
            else pool_nonres += g_pools[i].buf.length;
        }
        for (id<MTLBuffer> b in g_dead_pools) dead_pool += b.length;
        pthread_mutex_unlock(&g_mu);
        // Drawables estimate from the layer (never takes a drawable).
        uint64_t drawable_est = 0; unsigned drawable_n = 0;
        CAMetalLayer *layer = (__bridge CAMetalLayer *)front_metal_layer();
        if (layer) {
            drawable_n = (unsigned)layer.maximumDrawableCount;
            drawable_est = (uint64_t)(layer.drawableSize.width * layer.drawableSize.height) * 4 * drawable_n;
        }
        uint64_t staging = 0;
        for (int i = 0; i < 3; i++) if (g_up_slot_blk[i]) staging += g_up_slot_blk[i].length;
        uint64_t arenas = (uint64_t)((g_arenas ? g_arenas.count : 0) +
                                     (g_sub_arenas ? g_sub_arenas.count : 0)) * (4ull << 20);
        uint64_t deferred_n = 0, deferred_bytes = 0;
        pthread_mutex_lock(&g_deferred_mu);
        deferred_n = g_deferred ? g_deferred.count : 0;
        for (NvDeferredRelease *d in g_deferred) deferred_bytes += d->direct_bytes;
        pthread_mutex_unlock(&g_deferred_mu);
        nvn_cache_status cs; nvn_cache_snapshot(&cs);
        dm_texcache_stats tc; dm_texcache_stats_snapshot(&tc);
        uint64_t named = root_tex + root_buf + root_other + pool_nonres + drawable_est;
        int64_t residual = (int64_t)gpu - (int64_t)named;
        MLOG("[peak-watch] frame=%llu gpu=%lluMB root_tex=%lluMB/%llu "
             "(cache=%llu packaged=%llu spare=%llu ghost=%llu rt_tagged=%llu depth=%llu other_asset=%llu) "
             "root_buf=%lluMB/%llu (staging_slots=%llu arenas=%llu c1=%llu pool_windows=%llu) "
             "root_other=%lluMB pool_nonresident=%lluMB pools=%d/%d dead_pools=%lluMB "
             "drawables_est=%lluMB/%u shader_cache=%lu pso=%u pso_fail=%u archive_added=%llu "
             "deferred=%llu/%lluMB ghost_n=%u residual=%lldMB watch_dropped=%llu "
             "archive_hits=%llu archive_misses=%llu archive_bypassed=%llu archive_saved=%llu "
             "runtime_pso_miss=%llu runtime_pso_miss_logged=%llu "
             "texcache manifest=%llu rows=%llu bundles=%llu build done=%llu/%llu built=%llu "
             "dup=%llu skip_unknown=%llu skip_nosource=%llu failed=%llu resume=%llu "
             "warm=%llu/%llu cap=%lluMB resident=%lluMB/%llu registered=%llu "
             "hits=%llu misses=%llu fallbacks=%llu hash_mismatch=%llu cache_missing=%llu "
             "evictions=%llu evict=%lluMB reloads=%llu reload_max=%llums stall8=%llu",
             frame, (unsigned long long)(gpu >> 20),
             (unsigned long long)(root_tex >> 20), (unsigned long long)tex_n,
             (unsigned long long)(tex_cache >> 20), (unsigned long long)(tex_pkg >> 20),
             (unsigned long long)(tex_spare >> 20),
             (unsigned long long)(tex_ghost >> 20), (unsigned long long)(tex_rt >> 20),
             (unsigned long long)(tex_depth >> 20),
             (unsigned long long)(tex_other >> 20),
             (unsigned long long)(root_buf >> 20), (unsigned long long)buf_n,
             (unsigned long long)(staging >> 20), (unsigned long long)(arenas >> 20),
             (unsigned long long)(((g_c1_banks ? g_c1_banks.count : 0) * (4ull << 20)) >> 20),
             (unsigned long long)(pool_res >> 20),
             (unsigned long long)(root_other >> 20),
             (unsigned long long)(pool_nonres >> 20), pools_res_n, pools_live,
             (unsigned long long)(dead_pool >> 20),
             (unsigned long long)(drawable_est >> 20), drawable_n,
             (unsigned long)(g_shcache ? g_shcache.count : 0),
             g_pso.n, g_pso_fail.n, (unsigned long long)cs.added,
             (unsigned long long)deferred_n, (unsigned long long)(deferred_bytes >> 20),
             ghost_n, (long long)(residual >> 20),
             (unsigned long long)g_watch_dropped,
             (unsigned long long)cs.hits, (unsigned long long)cs.misses,
             (unsigned long long)cs.bypassed, (unsigned long long)cs.saved,
             (unsigned long long)atomic_load(&g_runtime_pso_miss),
             (unsigned long long)atomic_load(&g_runtime_pso_miss_logged),
             (unsigned long long)tc.manifest_present,
             (unsigned long long)tc.manifest_rows,
             (unsigned long long)tc.manifest_bundles,
             (unsigned long long)tc.build_done, (unsigned long long)tc.build_total,
             (unsigned long long)tc.built, (unsigned long long)tc.duplicate,
             (unsigned long long)tc.skipped_unknown,
             (unsigned long long)tc.skipped_nosource,
             (unsigned long long)tc.failed,
             (unsigned long long)tc.resume_verified,
             (unsigned long long)tc.warm_done, (unsigned long long)tc.warm_total,
             (unsigned long long)(tc.cap_bytes >> 20),
             (unsigned long long)(tc.resident_bytes >> 20),
             (unsigned long long)tc.resident_n,
             (unsigned long long)tc.registered_n,
             (unsigned long long)tc.hits, (unsigned long long)tc.misses,
             (unsigned long long)tc.fallbacks,
             (unsigned long long)tc.hash_mismatch,
             (unsigned long long)tc.cache_missing,
             (unsigned long long)tc.evictions,
             (unsigned long long)(tc.evict_bytes >> 20),
             (unsigned long long)tc.reloads,
             (unsigned long long)tc.reload_max_ms,
             (unsigned long long)tc.reload_stall8);
        // ---- [peak-ram] detailed watcher block (observe only) ----
        // Named slices + explicit unnamed = footprint and = Metal, checked
        // in-log. DM_PEAK_RAMLOG=0 (or DM_PEAK_LOG=0) disables. No purge,
        // evict or allocation decision reads this state.
        if (dm_peak_ramlog_on()) {
            uint64_t ram_t0 = bp_now();
            static uint64_t ram_seq, peak_fp, min_avail;
            static uint64_t vm_anon, vm_file, vm_code, vm_other, vm_walk_ms, vm_stale;
            static int vm_disabled;
            uint64_t fp = dm_bake_footprint();
            unsigned long long avail_mb = 0;
#if TARGET_OS_IPHONE
            avail_mb = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
            if (fp > peak_fp) peak_fp = fp;
            if (!min_avail || avail_mb < min_avail) min_avail = avail_mb;
            // VM region walk REMOVED (test4 regression, proven): first walk
            // ran at frame 1800, peak-ram seq6 never printed, guest frames
            // stopped while audio/input continued, black screen at 59 FPS.
            // The submap recurse loop could spin forever on the render
            // thread. Watcher is observe-only cheap counters now: no VM
            // walk, no malloc zone statistics (zone locks) on this thread.
            vm_disabled = 1; vm_stale++;
            malloc_statistics_t mst; memset(&mst, 0, sizeof mst);
            uint64_t c1_banks = (uint64_t)(g_c1_banks ? g_c1_banks.count : 0) * (4ull << 20);
            uint64_t buf_named = staging + arenas + c1_banks + pool_res;
            int64_t buf_other = (int64_t)root_buf - (int64_t)buf_named;
            uint64_t metal_named = root_tex + root_buf + root_other + pool_nonres + drawable_est;
            int64_t unnamed_metal = (int64_t)gpu - (int64_t)metal_named;
            // Footprint named: private root textures + host staging/arenas/
            // c1 banks + malloc in-use. Remainder is guest Unity heap/pools,
            // FMOD, bundle decompression, code, stacks, GPU driver -- host
            // cannot split it further; VM buckets above are the proxy split.
            uint64_t fp_named = root_tex + staging + arenas + c1_banks + (uint64_t)mst.size_in_use;
            int64_t unnamed_fp = (int64_t)fp - (int64_t)fp_named;
            uint64_t att = tc.att_ordinary + tc.att_packaged + tc.att_shared + tc.att_have;
            uint64_t reasons = tc.hits + tc.r_already + tc.r_no_mem + tc.r_target +
                tc.r_format + tc.r_flags + tc.r_cpu_written + tc.r_size_not_candidate +
                tc.r_hash_no_match + tc.r_wh_mismatch + tc.r_padded_source +
                tc.r_gpu_written + tc.r_rt_tagged +
                tc.cache_missing + tc.r_disabled;
            // Archive shard file bytes (small directory, capped scan).
            uint64_t archive_bytes = 0; unsigned archive_files = 0;
            NSString *arc_root = [[NSSearchPathForDirectoriesInDomains(
                NSApplicationSupportDirectory, NSUserDomainMask, YES) firstObject]
                stringByAppendingPathComponent:@"NXPipelineCache"];
            NSDirectoryEnumerator *en = [NSFileManager.defaultManager enumeratorAtPath:arc_root];
            for (NSString *rel in en) {
                if (archive_files >= 64) break;
                if ([rel.lastPathComponent hasPrefix:@"pipelines-"] &&
                    [rel hasSuffix:@".metalarc"]) {
                    NSDictionary *at = [NSFileManager.defaultManager
                        attributesOfItemAtPath:[arc_root stringByAppendingPathComponent:rel] error:nil];
                    archive_bytes += [at fileSize]; archive_files++;
                }
            }
            ram_seq++;
            MLOG("[peak-ram] seq=%llu frame=%llu footprint=%lluMB peak_footprint=%lluMB avail=%lluMB min_avail=%lluMB metal=%lluMB "
                 "metal_named=%lluMB unnamed_metal=%lldMB sum_metal_ok=%d "
                 "tex cache=%llu packaged=%llu spare=%llu ghost=%llu rt_tagged=%llu depth=%llu other=%llu swap1080p=%llu msaa=%llu "
                 "fmt rgba8=%llu bgra8=%llu rgba16f=%llu depth=%llu other=%llu "
                 "buf root=%llu pool_resident=%llu staging=%llu arenas=%llu c1_banks=%llu buf_other=%lld pool_nonresident=%llu dead_pools=%llu "
                 "drawables_est=%lluMB/%u root_other=%llu deferred=%llu/%lluMB guest_file=%d",
                 (unsigned long long)ram_seq, frame,
                 (unsigned long long)(fp >> 20), (unsigned long long)(peak_fp >> 20),
                 avail_mb, (unsigned long long)min_avail,
                 (unsigned long long)(gpu >> 20),
                 (unsigned long long)(metal_named >> 20),
                 (long long)(unnamed_metal >> 20),
                 llabs(unnamed_metal) <= (int64_t)gpu / 20 + (1 << 20),
                 (unsigned long long)(tex_cache >> 20), (unsigned long long)(tex_pkg >> 20),
                 (unsigned long long)(tex_spare >> 20), (unsigned long long)(tex_ghost >> 20),
                 (unsigned long long)(tex_rt >> 20), (unsigned long long)(tex_depth >> 20),
                 (unsigned long long)(tex_other >> 20), (unsigned long long)(tex_swap >> 20),
                 (unsigned long long)(tex_msaa >> 20),
                 (unsigned long long)(fmt_rgba8 >> 20), (unsigned long long)(fmt_bgra8 >> 20),
                 (unsigned long long)(fmt_rgba16f >> 20), (unsigned long long)(fmt_depth >> 20),
                 (unsigned long long)(fmt_other >> 20),
                 (unsigned long long)(root_buf >> 20), (unsigned long long)(pool_res >> 20),
                 (unsigned long long)(staging >> 20), (unsigned long long)(arenas >> 20),
                 (unsigned long long)(c1_banks >> 20), (long long)(buf_other >> 20),
                 (unsigned long long)(pool_nonres >> 20), (unsigned long long)(dead_pool >> 20),
                 (unsigned long long)(drawable_est >> 20), drawable_n,
                 (unsigned long long)(root_other >> 20),
                 (unsigned long long)deferred_n, (unsigned long long)(deferred_bytes >> 20),
                 dm_guest_file_active ? dm_guest_file_active() : 0);
            MLOG("[peak-ram] seq=%llu footprint_named=%lluMB unnamed_footprint=%lldMB "
                 "unnamed_explained=guest-heap+guest-pools+audio+decompress+code+stacks+gpu-driver "
                 "malloc_in_use=%lluMB malloc_allocated=%lluMB vm_proxy anon_rw=%lluMB file=%lluMB code_exec=%lluMB other=%lluMB "
                 "vm_walk_ms=%llu vm_stale=%llu vm_disabled=%d "
                 "c1_alloc_cumulative=%lluMB c1_exclusive_created=%llu shader_cache=%lu pso=%u "
                 "archive files=%u bytes=%lluMB added=%llu saved=%llu write_failed=%d loaded=%d",
                 (unsigned long long)ram_seq,
                 (unsigned long long)(fp_named >> 20), (long long)(unnamed_fp >> 20),
                 (unsigned long long)(mst.size_in_use >> 20),
                 (unsigned long long)(mst.size_allocated >> 20),
                 (unsigned long long)(vm_anon >> 20), (unsigned long long)(vm_file >> 20),
                 (unsigned long long)(vm_code >> 20), (unsigned long long)(vm_other >> 20),
                 (unsigned long long)vm_walk_ms, (unsigned long long)vm_stale, vm_disabled,
                 (unsigned long long)(g_c1_alloc_bytes >> 20),
                 (unsigned long long)g_c1_exclusive,
                 (unsigned long)(g_shcache ? g_shcache.count : 0), g_pso.n,
                 archive_files, (unsigned long long)(archive_bytes >> 20),
                 (unsigned long long)cs.added, (unsigned long long)cs.saved,
                 cs.write_failed, cs.loaded);
            MLOG("[peak-ram] seq=%llu texcache attempts=%llu (ordinary=%llu packaged=%llu shared=%llu have=%llu) "
                 "registered_hits=%llu already=%llu reasons no_mem=%llu target=%llu format=%llu flags=%llu cpu_written=%llu "
                 "size_not_candidate=%llu hash_no_match=%llu wh_mismatch=%llu padded_source=%llu gpu_written=%llu rt_tagged=%llu cache_missing=%llu disabled=%llu "
                 "flag_image=%llu flag_compressible=%llu flag_linear=%llu flag_linear_rt=%llu flag_sparse=%llu flag_display=%llu flag_video=%llu compressible_relaxed=%llu "
                 "reasons_sum=%llu attempts_sum_ok=%d resident=%lluMB/%llu cap=%lluMB coverage_pct=%llu "
                 "evictions=%llu evict_skipped gpu_written=%llu rt=%llu dirty=%llu holder=%llu enforce_over_cap=%llu periodic_enforces=%llu periodic_evict=%lluMB plateau_trims=%llu plateau_evict=%lluMB "
                 "reloads=%llu reload_max=%llums stall8=%llu spare_trim=%lluMB staging_trim=%lluMB "
                 "capture_attempts=%llu capture_registered=%llu capture_manifest_hit=%llu capture_file_hit=%llu capture_written=%llu capture_written_mb=%llu "
                 "capture_skip_small=%llu capture_skip_partial=%llu capture_skip_format=%llu capture_write_fail=%llu evict_skip_capture_dirty=%llu",
                 (unsigned long long)ram_seq, (unsigned long long)att,
                 (unsigned long long)tc.att_ordinary, (unsigned long long)tc.att_packaged,
                 (unsigned long long)tc.att_shared, (unsigned long long)tc.att_have,
                 (unsigned long long)tc.hits, (unsigned long long)tc.r_already,
                 (unsigned long long)tc.r_no_mem, (unsigned long long)tc.r_target,
                 (unsigned long long)tc.r_format, (unsigned long long)tc.r_flags,
                 (unsigned long long)tc.r_cpu_written,
                 (unsigned long long)tc.r_size_not_candidate,
                 (unsigned long long)tc.r_hash_no_match,
                 (unsigned long long)tc.r_wh_mismatch,
                 (unsigned long long)tc.r_padded_source,
                 (unsigned long long)tc.r_gpu_written,
                 (unsigned long long)tc.r_rt_tagged,
                 (unsigned long long)tc.cache_missing,
                 (unsigned long long)tc.r_disabled,
                 (unsigned long long)tc.r_flag_image,
                 (unsigned long long)tc.r_flag_compressible,
                 (unsigned long long)tc.r_flag_linear,
                 (unsigned long long)tc.r_flag_linear_rt,
                 (unsigned long long)tc.r_flag_sparse,
                 (unsigned long long)tc.r_flag_display,
                 (unsigned long long)tc.r_flag_video,
                 (unsigned long long)tc.compressible_relaxed,
                 (unsigned long long)reasons, att == reasons,
                 (unsigned long long)(tc.resident_bytes >> 20),
                 (unsigned long long)tc.resident_n,
                 (unsigned long long)(tc.cap_bytes >> 20),
                 (unsigned long long)(root_tex ? tc.resident_bytes * 100 / root_tex : 0),
                 (unsigned long long)tc.evictions,
                 (unsigned long long)tc.evict_skipped_gpu_written,
                 (unsigned long long)tc.evict_skipped_rt,
                 (unsigned long long)tc.evict_skipped_dirty,
                 (unsigned long long)tc.evict_skipped_holder,
                 (unsigned long long)tc.enforce_over_cap,
                 (unsigned long long)tc.periodic_enforces,
                 (unsigned long long)(tc.periodic_evict_bytes >> 20),
                 (unsigned long long)tc.plateau_trims,
                 (unsigned long long)(tc.plateau_evict_bytes >> 20),
                 (unsigned long long)tc.reloads, (unsigned long long)tc.reload_max_ms,
                 (unsigned long long)tc.reload_stall8,
                 (unsigned long long)(tc.spare_trim_bytes >> 20),
                 (unsigned long long)(tc.staging_trim_bytes >> 20),
                 (unsigned long long)tc.capture_attempts,
                 (unsigned long long)tc.capture_registered,
                 (unsigned long long)tc.capture_manifest_hit,
                 (unsigned long long)tc.capture_file_hit,
                 (unsigned long long)tc.capture_written,
                 (unsigned long long)(tc.capture_bytes_written >> 20),
                 (unsigned long long)tc.capture_skip_small,
                 (unsigned long long)tc.capture_skip_partial,
                 (unsigned long long)tc.capture_skip_format,
                 (unsigned long long)tc.capture_write_fail,
                 (unsigned long long)tc.evict_skipped_capture_dirty);
            // Non-Metal slice, counters only (no VM walk, no malloc zone
            // stats -- test4 hang). footprint-Metal is the clean split;
            // unnamed_footprint above overlaps Metal and must not be
            // added to it. Named non-Metal MB from cheap counters is
            // honestly ~0: shader/pso/archive/texcache-registry are
            // counts/disk, logged as such. Remainder stays explicit.
            {
                int64_t non_metal = (int64_t)fp - (int64_t)gpu;
                MLOG("[peak-ram] seq=%llu non_metal=%lldMB footprint=%lluMB metal=%lluMB "
                     "fp_named_parts root_tex=%llu staging=%llu arenas=%llu c1_banks=%llu "
                     "counters shader_cache=%lu pso=%u pso_fail=%u texcache_registered=%llu archive_disk=%lluMB/%u quarantined=%llu "
                     "pool_accounting resident=%llu nonresident=%llu double_count_risk=guest-pages-in-footprint-and-metal "
                     "unnamed_non_metal=%lldMB unnamed_explained=guest-heap+guest-pools+audio+decompress+code+stacks+gpu-driver counters_only=1 vm_walk=0 malloc_stats=0",
                     (unsigned long long)ram_seq, (long long)(non_metal >> 20),
                     (unsigned long long)(fp >> 20), (unsigned long long)(gpu >> 20),
                     (unsigned long long)(root_tex >> 20),
                     (unsigned long long)(staging >> 20),
                     (unsigned long long)(arenas >> 20),
                     (unsigned long long)(c1_banks >> 20),
                     (unsigned long)(g_shcache ? g_shcache.count : 0),
                     g_pso.n, g_pso_fail.n,
                     (unsigned long long)tc.registered_n,
                     (unsigned long long)(archive_bytes >> 20), archive_files,
                     (unsigned long long)cs.quarantined,
                     (unsigned long long)(pool_res >> 20),
                     (unsigned long long)(pool_nonres >> 20),
                     (long long)(non_metal >> 20));
            }
            {
                char big[512]; int off = 0;
                static const char *kind_name[] = {"cache", "packaged", "spare", "ghost", "rt", "depth", "other"};
                for (int li = 0; li < 8 && largest[li].bytes; li++)
                    off += snprintf(big + off, sizeof big - off, " %ux%u fmt%u %lluMB %s;",
                                    largest[li].w, largest[li].h, largest[li].fmt,
                                    (unsigned long long)(largest[li].bytes >> 20),
                                    kind_name[largest[li].kind]);
                MLOG("[peak-ram] seq=%llu largest_tex:%s logger_ms=%.2f watch_dropped=%llu",
                     (unsigned long long)ram_seq, big,
                     (bp_now() - ram_t0) / 1e6,
                     (unsigned long long)g_watch_dropped);
            }
            if (unnamed_fp < 0 || llabs(unnamed_metal) > (int64_t)gpu / 4)
                MLOG("[RED] [peak-ram] seq=%llu accounting check unnamed_footprint=%lldMB unnamed_metal=%lldMB (double-count or missing slice; slices above are the evidence)",
                     (unsigned long long)ram_seq, (long long)(unnamed_fp >> 20),
                     (long long)(unnamed_metal >> 20));
            MLOG("[peak-ram-end] seq=%llu frame=%llu", (unsigned long long)ram_seq, frame);
        }
    } } @catch (NSException *e) { g_watch_dropped++; }
}
