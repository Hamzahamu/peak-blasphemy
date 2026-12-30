#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>
#include "nvn_pipeline_cache.h"
#include "dmsh_chain.h"
#include "game_profile.h"

// Peak blasphemy legacy copy (overlay-copied over the classic engine file).
// Test3 defect: single-archive flush failed at bake size, reset
// added=saved=0, checkpoint invalidated, whole set rebaked. Sharded 8
// ways with exact failure stage/size/free logging.
// Test5 defect (proof): 78 serialize failures, 77x "expecting 'fragment'
// stage", 1x "missing 'vertex' stage", bytes=0, free ~3.2GB, added only
// 31-57 per shard -- poison pipelines pass the functionType guard, enter
// every shard, and the shard-reset + write_failed latch invalidated the
// checkpoint so the next launch rebaked all 18,985. Not size, not disk.
// Fix here: validate beyond functionType before add (slot stage, names,
// rasterizationEnabled, constants/specialized recorded), keep each
// shard's pending (added-since-save) descriptors in small batches, and
// on a serialize failure rebuild that pending segment descriptor by
// descriptor against the retained shard file, quarantining only the
// poison pipeline(s) individually. The rest persist, write_failed does
// not latch for quarantined poison, and the checkpoint is ok only when
// truly persisted (saved>=added, write_failed=0). A quarantined
// pipeline still compiles and draws exactly as before, unarchived.
//
// Test6 defect (proof, log 2026-12-29): that quarantine was O(n^2). Bake
// reached 5120 items in 7.4s, then each poison pipeline (1046 total, all
// depth=260 stencil=260 topo=3 c=115/80, "expecting 'fragment' stage")
// cost a trial serialize of the retained shard file + every accepted
// descriptor, ~1.4s each: 1514.95s total, only 1025 pipelines saved, and
// one "Too many open files" serialize failure (trial archives held by
// the flush autorelease pool) latched write_failed=1 and invalidated
// the checkpoint. Fix here, bulk first, probe last:
//  - bulk class skip before any archive add: a colour attachment whose
//    write mask is none (fragment writes no colour(0); pso_desc zeroes
//    the mask for unwritten outputs) is never archived. It still
//    compiles/draws exactly as before, counted bulk_skipped, honest.
//  - pair-level bulk quarantine: one proven poison pair (label
//    vs/fs/topology) bulk-skips every later variant/shard of that pair
//    with no serialize-retry (test5 keyed exact signature, so the same
//    pair re-poisoned per colour format and per shard: 664 pairs made
//    1046 quarantine serializes).
//  - quarantine rebuild probes each remaining candidate ONCE on an
//    empty trial archive (one pipeline, not retained+accepted), inside
//    its own autorelease pool so trial FDs close immediately; accepted
//    descriptors are added to the rebuilt archive once and the caller
//    serializes once. Probe count/time are logged.
//  - batch flush bound raised and async flushes coalesced, so shard
//    serializes are batched, not per-32-adds.
// Checkpoint rule unchanged and now reachable: ok only when every
// non-quarantined pipeline persisted (saved>=added, write_failed=0);
// quarantined/bulk-skipped are counted missing, never invalidating.
//
// Test6b defect (proof, log-a201aa09): the pso-12->pso-13 CACHE_ABI
// bump changed the archive identity directory, so archive loaded=0
// and all 8708 pipelines rebuilt (shaders/textures in storage were
// kept); then one shard serialize failure (probe accepted=20, combined
// serialize still poisoned) latched write_failed and invalidated the
// whole checkpoint, so the next launch rebaked everything again.
// Fix here, stable-archive:
//  - archive identity never folds in CACHE_ABI/overlay/quarantine
//    changes: a fixed stable-archive tag partitions only by game/
//    chain/device/OS/modules, so builds reuse the same directory.
//  - archive-adopt: legacy identity directories already in storage
//    (any pso-* era) are scanned and the largest shard file per index
//    is copied into the stable directory before archives open, so
//    loaded>0 and a full checkpoint P: set skips pipelines. Legacy
//    directories are never deleted by a flush.
//  - one shard failure never invalidates anything: a serialize
//    failure after single-probe quarantine bisects the accepted
//    segment (probe-ok pipelines can still poison in combination),
//    dropping only the poison subset; a transient IO failure drops
//    only that shard's pending segment, counted archive-missing with
//    its pair labels listed for retry-only-missing next launch. The
//    rest persist and the checkpoint is kept with a missing list.
// Test11 defect (proof, log-83d20167): guest_file=1 fixed RAM
// (footprint 735MB avail 1612MB frame 1500), then the 30s timer flush
// froze the game: shard0 serialize fail, probe_ms=1282, bisect
// attempts=15, shard1 probe 1105ms... frames stopped, inputs kept
// arriving. Root: nvn_cache_flush held cache_mu across all 8 shards'
// serialize/probe/bisect, and nvn_cached_render locks cache_mu per
// pipeline, so save-select's new pipelines blocked for minutes.
// Fix here, flush-unlocked: flush never holds cache_mu across disk or
// serialize work. Per shard it snapshots the pending segment under
// cache_mu (adds during the flush append to the next segment), then
// unlocked, on a flush-owned rebuilt archive only (retained shard
// file + segment descriptors -- the live archive is never serialized
// or mutated by flush, so lookups/adds keep using it), it serializes,
// probes and bisects exactly as before. cache_mu is retaken only to
// commit counters/quarantine/retry labels and swap in the rebuilt
// archive. A separate flush_mu serializes concurrent flushes; they
// queue on flush_mu, never on the pipeline path. Bake flush semantics
// unchanged (caller still waits for persistence), gameplay timer/batch
// flushes can no longer block pipeline creation.
#define PCLOG(...) do { fprintf(stderr, "[pipeline-cache] " __VA_ARGS__); fputc('\n', stderr); } while (0)
// Label only, for logs. NEVER bump this to partition storage and
// never fold it (or overlay/quarantine changes) into the archive
// identity: that abandonment is the test6b whole-rebuild defect.
#define CACHE_ABI "nvn-ios17-pso-13"   // stable-archive: identity tag below is fixed
#define CACHE_STABLE_TAG "stable-archive-v1"   // fixed forever; see archive-adopt
const char *nvn_cache_abi(void) { return CACHE_ABI; }
#define CACHE_SHARDS 8
#define CACHE_MAX_BYTES (256ull << 20)        // per shard
#define CACHE_RESERVE_BYTES (128ull << 20)    // free-space floor, not cap+reserve
#define CACHE_PENDING_BATCH 128               // flush trigger: bounds quarantine probe segment, batches shard serializes
static pthread_mutex_t cache_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    id<MTLBinaryArchive> archive;
    uint64_t added, saved;
    int loaded, write_failed;
    // Descriptors added since the last successful save (render copies /
    // compute descriptors), retained only until that save lands. This
    // is the segment a serialize failure rebuilds + quarantines from.
    NSMutableArray *pending;
} cache_shard;
static NSMutableSet<NSString *> *quarantine_set;   // signatures never re-added
static NSMutableArray<NSString *> *retry_labels;   // transient-drop pair labels, retry-only-missing
static uint64_t archive_missing_total;
static uint64_t quarantined_total;
static uint64_t bulk_skipped_total;   // write-mask-none class + pair-level bulk quarantine, never serialize-retried
static cache_shard shards[CACHE_SHARDS];
static id<MTLDevice> cache_device;   // for shard reset after a serialize failure
static int flush_failures, fragmentless_logged;
static NSString *cache_dir;
static nvn_cache_status stats;       // hits/misses/bypassed/disabled; added/saved/loaded/write_failed aggregated
static int initialized, save_scheduled;

static NSString *digest(NSData *data) {
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, hash);
    NSMutableString *s = [NSMutableString string];
    for (unsigned i = 0; i < sizeof hash; ++i) [s appendFormat:@"%02x", hash[i]];
    return s;
}
static NSString *file_digest(NSString *path) {
    NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
    return d ? digest(d) : @"missing";
}
static void aggregate_locked(void) {
    uint64_t added = 0, saved = 0;
    int loaded = 0, loaded_shards = 0, write_failed = 0;
    for (int i = 0; i < CACHE_SHARDS; i++) {
        added += shards[i].added;
        saved += shards[i].saved;
        loaded |= shards[i].loaded;
        loaded_shards += shards[i].loaded ? 1 : 0;
        write_failed |= shards[i].write_failed;
    }
    stats.added = added;
    stats.saved = saved;
    stats.loaded = loaded;
    stats.loaded_shards = loaded_shards;
    stats.write_failed = write_failed;
    stats.quarantined = quarantined_total;
    stats.bulk_skipped = bulk_skipped_total;
    stats.archive_missing = archive_missing_total;
}
static int shard_for(NSString *a, NSString *b) {
    uint64_t h = 1469598103934665603ull;
    for (NSString *s in @[a ?: @"-", b ?: @"-"]) {
        const char *c = s.UTF8String ?: "-";
        for (; *c; c++) { h ^= (uint8_t)*c; h *= 1099511628211ull; }
        h ^= 0xff; h *= 1099511628211ull;
    }
    return (int)(h % CACHE_SHARDS);
}
static _Atomic unsigned shard_rr;
static int shard_next(void) { return (int)(atomic_fetch_add(&shard_rr, 1) % CACHE_SHARDS); }
static NSArray *all_archives_locked(void) {
    NSMutableArray *a = [NSMutableArray array];
    for (int i = 0; i < CACHE_SHARDS; i++) if (shards[i].archive) [a addObject:shards[i].archive];
    return a;
}
static NSString *shard_file(int i) {
    return [cache_dir stringByAppendingPathComponent:
            [NSString stringWithFormat:@"pipelines-%d.metalarc", i]];
}
// Called under cache_mu. The IPA build number is deliberately absent: compatible
// updates reuse binaries. Game modules, shader tables, GPU and OS partition them.
static void cache_init(id<MTLDevice> device) {
    if (initialized) return;
    initialized = 1; cache_device = device;
    const char *override = getenv("DM_PIPELINE_CACHE_DIR");
    const char *enabled = getenv("DM_PIPELINE_CACHE");
    if (enabled && !strcmp(enabled, "off")) { stats.disabled = 1; return; }
#if !TARGET_OS_IPHONE
    if (!override) { stats.disabled = 1; return; } // Host fixtures opt in explicitly.
#endif
    const char *shmap = getenv("DM_NVN_SHMAP");
    NSString *dm = shmap ? [@(shmap) stringByDeletingLastPathComponent] : nil;
    NSString *game = [NSString stringWithUTF8String:DM_GAME_ID];
    if (!dm || !game) { stats.disabled = 1; return; }
    char osbuild[128] = {0}; size_t size = sizeof osbuild;
    sysctlbyname("kern.osversion", osbuild, &size, NULL, 0);
    // stable-archive identity: game/chain/device/OS/modules only.
    // CACHE_ABI and overlay version are deliberately absent, so a
    // quarantine/overlay change reuses the same archive directory.
    NSMutableArray *identity = [NSMutableArray arrayWithArray:@[@CACHE_STABLE_TAG, game, @DMSH_CHAIN,
        device.name ?: @"unknown", @(device.registryID), @(osbuild) ?: @"unknown",
        NSProcessInfo.processInfo.operatingSystemVersionString]];
    NSArray *files = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dm error:nil] sortedArrayUsingSelector:@selector(compare:)];
    BOOL has_main = NO;
    for (NSString *name in files) if ([name hasSuffix:@".fixups.tsv"] || [@[@"shader_map.tsv", @"c1_full.tsv"] containsObject:name]) {
        [identity addObject:name]; [identity addObject:file_digest([dm stringByAppendingPathComponent:name])];
        if ([name isEqualToString:@"main.fixups.tsv"]) has_main = YES;
    }
#if TARGET_OS_IPHONE
    if (!has_main) { stats.disabled = 1; PCLOG("missing module identity; persistence disabled"); return; }
#else
    (void)has_main;
#endif
    NSString *key = digest([NSJSONSerialization dataWithJSONObject:identity options:0 error:nil]);
    NSString *root = override ? @(override) : [[NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES) firstObject] stringByAppendingPathComponent:@"NXPipelineCache"];
    if (!root) { stats.disabled = 1; return; }
    cache_dir = [[root stringByAppendingPathComponent:game] stringByAppendingPathComponent:key];
    NSError *error = nil;
    if (![NSFileManager.defaultManager createDirectoryAtPath:cache_dir withIntermediateDirectories:YES attributes:nil error:&error]) {
        stats.disabled = 1;
        for (int i = 0; i < CACHE_SHARDS; i++) shards[i].write_failed = 1;
        aggregate_locked();
        PCLOG("directory unavailable: %s", error.localizedDescription.UTF8String);
        return;
    }
    [[NSURL fileURLWithPath:root] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    // archive-adopt: legacy identity directories (any pso-* era, e.g.
    // the pso-12 archive test6b abandoned and the partial pso-13 one)
    // already hold serialized shard files in storage. Copy the largest
    // file per shard index into the stable directory when it beats
    // what is there; a serialized archive file is valid by
    // construction, and lookup checks every shard, so combining the
    // largest per index can only add hits. Legacy dirs stay untouched.
    {
        NSString *parent = cache_dir.stringByDeletingLastPathComponent;
        NSArray<NSString *> *siblings =
            [NSFileManager.defaultManager contentsOfDirectoryAtPath:parent error:nil];
        int adopted = 0;
        for (int i = 0; i < CACHE_SHARDS; i++) {
            NSString *name = [NSString stringWithFormat:@"pipelines-%d.metalarc", i];
            NSString *dest = [cache_dir stringByAppendingPathComponent:name];
            uint64_t dest_bytes = [[NSFileManager.defaultManager
                attributesOfItemAtPath:dest error:nil] fileSize];
            NSString *best = nil; uint64_t best_bytes = dest_bytes;
            for (NSString *sib in siblings) {
                if ([sib isEqualToString:cache_dir.lastPathComponent]) continue;
                NSString *cand = [[parent stringByAppendingPathComponent:sib]
                                  stringByAppendingPathComponent:name];
                uint64_t bytes = [[NSFileManager.defaultManager
                    attributesOfItemAtPath:cand error:nil] fileSize];
                if (bytes > best_bytes && bytes <= CACHE_MAX_BYTES) {
                    best = cand; best_bytes = bytes;
                }
            }
            if (best) {
                NSString *tmp = [dest stringByAppendingString:@".adopt"];
                [NSFileManager.defaultManager removeItemAtPath:tmp error:nil];
                if ([NSFileManager.defaultManager copyItemAtPath:best toPath:tmp error:nil] &&
                    rename(tmp.fileSystemRepresentation, dest.fileSystemRepresentation) == 0) {
                    adopted++;
                    PCLOG("archive-adopt shard=%d bytes=%llu stable-archive from legacy identity dir=%s",
                          i, best_bytes, best.stringByDeletingLastPathComponent.lastPathComponent.UTF8String);
                } else {
                    [NSFileManager.defaultManager removeItemAtPath:tmp error:nil];
                    PCLOG("archive-adopt shard=%d copy failed; legacy file kept, shard rebuilds only its missing pipelines", i);
                }
            }
        }
        if (adopted) PCLOG("archive-adopt adopted_shards=%d stable-archive loaded from storage, no pipeline rebuild for stored set", adopted);
    }
    int live = 0;
    for (int i = 0; i < CACHE_SHARDS; i++) {
        MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new];
        NSString *file = shard_file(i);
        NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:file error:nil];
        if (attr && [attr fileSize] <= CACHE_MAX_BYTES) d.url = [NSURL fileURLWithPath:file];
        error = nil;
        shards[i].archive = [device newBinaryArchiveWithDescriptor:d error:&error];
        if (!shards[i].archive && d.url) {
            PCLOG("shard %d archive rejected; rebuilding safely: %s", i, error.localizedDescription.UTF8String);
            d.url = nil; error = nil;
            shards[i].archive = [device newBinaryArchiveWithDescriptor:d error:&error];
        } else if (shards[i].archive && d.url) shards[i].loaded = 1;
        if (shards[i].archive) live++;
        else PCLOG("shard %d archive unavailable: %s", i, error.localizedDescription.UTF8String);
    }
    if (!live) stats.disabled = 1;
    aggregate_locked();
    PCLOG("identity=%s stable-archive abi=%s shards=%d live=%d loaded=%d loaded_shards=%d disabled=%d",
          key.UTF8String, CACHE_ABI, CACHE_SHARDS, live, stats.loaded,
          stats.loaded_shards, stats.disabled);
}

static BOOL can_archive(id<MTLFunction> function) {
    if (!function) return YES;
    // Device serialization of specialized functions is only supported from iOS18/
    // macOS15. Conservatively bypass functions declaring constants on older OSes.
    if (@available(iOS 18.0, macOS 15.0, *)) return YES;
    return function.functionConstantsDictionary.count == 0;
}
// Descriptor signature for quarantine identity + logging: label (vs/fs
// keys), function names (dual main0_d / uint main0_u / primitive
// main0_p variants visible), rasterization, constants, formats,
// topology, samples. Same signature = same pipeline class instance.
static NSString *render_signature(MTLRenderPipelineDescriptor *d, int specialized) {
    (void)specialized;   // identity must match at add time and quarantine rebuild
    NSMutableString *s = [NSMutableString stringWithFormat:
        @"%@|v=%@|f=%@|rast=%d|vconst=%lu|fconst=%lu|topo=%lu|samples=%lu|depth=%lu|stencil=%lu|c=",
        d.label ?: @"-", d.vertexFunction.name ?: @"-",
        d.fragmentFunction.name ?: @"-", (int)d.rasterizationEnabled,
        (unsigned long)d.vertexFunction.functionConstantsDictionary.count,
        (unsigned long)d.fragmentFunction.functionConstantsDictionary.count,
        (unsigned long)d.inputPrimitiveTopology,
        (unsigned long)d.rasterSampleCount,
        (unsigned long)d.depthAttachmentPixelFormat,
        (unsigned long)d.stencilAttachmentPixelFormat];
    for (int i = 0; i < 8; i++)
        [s appendFormat:@"%lu,", (unsigned long)d.colorAttachments[i].pixelFormat];
    [s appendString:@"w="];
    for (int i = 0; i < 8; i++)
        [s appendFormat:@"%lu,", (unsigned long)d.colorAttachments[i].writeMask];
    return s;
}
static NSString *compute_signature(id<MTLFunction> fn) {
    return [NSString stringWithFormat:@"compute|%@|const=%lu",
            fn.name ?: @"-",
            (unsigned long)fn.functionConstantsDictionary.count];
}
// Pair-level bulk-quarantine identity: the descriptor label carries
// vs/fs keys + topology. One proven poison pair bulk-skips all its
// colour/depth variants in every shard, no serialize-retry per variant.
static NSString *render_pair_key(MTLRenderPipelineDescriptor *d) {
    return [@"pair|" stringByAppendingString:d.label ?: @"-"];
}
static NSString *descriptor_pair_key(id descriptor) {
    if ([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]])
        return render_pair_key(descriptor);
    if ([descriptor isKindOfClass:[MTLComputePipelineDescriptor class]])
        return compute_signature(((MTLComputePipelineDescriptor *)descriptor).computeFunction);
    return @"unknown";
}
// Validation beyond functionType, before any archive add. Returns a
// reason string when the descriptor must not be archived (it still
// builds/draws unarchived), nil when archivable. Slot stage is checked
// against the descriptor slot, not just presence: a fragment function
// in the vertex slot (or vice versa) is exactly the serialize poison
// class test5 proved ("expecting 'fragment' stage").
static const char *render_archive_reject(MTLRenderPipelineDescriptor *desc,
                                         int specialized) {
    if (!desc.vertexFunction) return "vertex-missing";
    if (!desc.fragmentFunction) return "fragment-missing";
    if (desc.vertexFunction.functionType != MTLFunctionTypeVertex)
        return "vertex-slot-wrong-stage";
    if (desc.fragmentFunction.functionType != MTLFunctionTypeFragment)
        return "fragment-slot-wrong-stage";
    if (!desc.vertexFunction.name.length) return "vertex-name-missing";
    if (!desc.fragmentFunction.name.length) return "fragment-name-missing";
    if (desc.vertexFunction == desc.fragmentFunction) return "same-function-both-slots";
    // Depth-only / transform-feedback style: fragment present but
    // rasterization off serializes as a fragment-less pipeline.
    if (!desc.rasterizationEnabled) return "rasterization-disabled";
    // Bulk-quarantine class (test6): colour attachment present but its
    // write mask is none -- the fragment writes no colour(0) (pso_desc
    // zeroes the mask for unwritten outputs; depth/stencil-only and
    // MRT-offset fragments). This is the serialize-poison class proven
    // on device (depth=260 stencil=260 topo=3 c=115/80, "expecting
    // 'fragment' stage", 1046 pipelines). Never archived, never
    // serialize-retried; still compiles and draws exactly as before.
    if (desc.colorAttachments[0].pixelFormat != MTLPixelFormatInvalid &&
        desc.colorAttachments[0].writeMask == MTLColorWriteMaskNone)
        return "bulk-quarantine-color-write-mask-none";
    if (!can_archive(desc.vertexFunction) || !can_archive(desc.fragmentFunction))
        return "function-constants-pre-ios18";
    if (specialized) {
        if (@available(iOS 18.0, macOS 15.0, *)) { /* supported */ }
        else return "specialized-pre-ios18";
    }
    return NULL;
}
static void pending_add_locked(int shard, id descriptor) {
    if (!shards[shard].pending) shards[shard].pending = [NSMutableArray array];
    [shards[shard].pending addObject:descriptor];
}
// Flush soon when a shard's pending segment reaches the batch bound, so
// a serialize failure rebuilds at most ~batch descriptors. Async: the
// add path holds cache_mu and must not serialize inline.
static _Atomic int flush_queued;
static void maybe_batch_flush_locked(int shard) {
    if (shards[shard].pending.count >= CACHE_PENDING_BATCH &&
        !atomic_exchange(&flush_queued, 1))
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            nvn_cache_flush();
            atomic_store(&flush_queued, 0);
        });
}
static void schedule_save_locked(void) {
    if (save_scheduled) return;
    save_scheduled = 1;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        nvn_cache_flush();
        pthread_mutex_lock(&cache_mu); save_scheduled = 0; pthread_mutex_unlock(&cache_mu);
    });
}

id<MTLRenderPipelineState> nvn_cached_render(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, NSError **error) {
    return nvn_cached_render_specialized(device, desc, 0, error);
}
id<MTLRenderPipelineState> nvn_cached_render_specialized(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, int specialized, NSError **error) {
    pthread_mutex_lock(&cache_mu); cache_init(device);
    int shard = shard_next(); (void)shard_for;
    id<MTLBinaryArchive> archive = shards[shard].archive;
    const char *reject = archive ? render_archive_reject(desc, specialized)
                                 : "archive-unavailable";
    NSString *signature = (!reject || archive)
        ? render_signature(desc, specialized) : nil;
    BOOL quarantined = signature && quarantine_set &&
                       ([quarantine_set containsObject:signature] ||
                        [quarantine_set containsObject:render_pair_key(desc)]);
    BOOL eligible = archive && !reject && !quarantined;
    if (archive && (quarantined ||
        (reject && !strcmp(reject, "bulk-quarantine-color-write-mask-none")))) {
        bulk_skipped_total++;   // bulk-quarantine: counted, never retried
        if (bulk_skipped_total == 1 || bulk_skipped_total % 512 == 0)
            PCLOG("bulk-quarantine skipped=%llu quarantined=%llu reason=%s signature=%s",
                  bulk_skipped_total, quarantined_total,
                  quarantined ? "pair-quarantined" : reject,
                  signature ? signature.UTF8String : "-");
        aggregate_locked();
    }
    if (archive && reject && fragmentless_logged < 8) {
        fragmentless_logged++;
        PCLOG("render descriptor not archived reason=%s vertex=%d fragment=%d rasterization=%d signature=%s",
              reject, !!desc.vertexFunction, !!desc.fragmentFunction,
              (int)desc.rasterizationEnabled,
              signature ? signature.UTF8String : "-");
    }
    MTLRenderPipelineDescriptor *d = eligible ? [desc copy] : nil;
    id<MTLRenderPipelineState> result = nil;
    if (eligible) {
        d.binaryArchives = all_archives_locked(); NSError *miss = nil;
        result = [device newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&miss];
        if (result) stats.hits++; else stats.misses++;
    } else stats.bypassed++;
    pthread_mutex_unlock(&cache_mu);
    if (result) { if (error) *error = nil; return result; }
    // Ordinary compilation stays outside the archive mutex so prediction retains
    // its parallelism. A cache/storage failure never changes the actual descriptor.
    result = [device newRenderPipelineStateWithDescriptor:desc error:error];
    if (result && eligible) {
        pthread_mutex_lock(&cache_mu); NSError *add_error = nil;
        d.binaryArchives = nil;
        // The shard may have been reset by a flush while compiling; add to
        // the shard's current archive, never a stale one.
        id<MTLBinaryArchive> cur = shards[shard].archive;
        if (cur && [cur addRenderPipelineFunctionsWithDescriptor:d error:&add_error]) {
            shards[shard].added++;
            pending_add_locked(shard, d);   // quarantine segment until saved
            aggregate_locked(); schedule_save_locked();
            maybe_batch_flush_locked(shard);
        } else {
            stats.bypassed++;
            if (stats.bypassed < 5) PCLOG("render archive fallback shard=%d: %s", shard,
                                          add_error ? add_error.localizedDescription.UTF8String : "shard unavailable");
        }
        pthread_mutex_unlock(&cache_mu);
    }
    return result;
}
id<MTLComputePipelineState> nvn_cached_compute(id<MTLDevice> device, id<MTLFunction> function, NSError **error) {
    pthread_mutex_lock(&cache_mu); cache_init(device);
    int shard = shard_next();
    id<MTLBinaryArchive> archive = shards[shard].archive;
    NSString *signature = compute_signature(function);
    BOOL eligible = archive && function.functionType == MTLFunctionTypeKernel &&
                    function.name.length && can_archive(function) &&
                    !(quarantine_set && [quarantine_set containsObject:signature]);
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new]; d.computeFunction = function;
    id<MTLComputePipelineState> result = nil;
    if (eligible) {
        d.binaryArchives = all_archives_locked(); NSError *miss = nil;
        result = [device newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&miss];
        if (result) stats.hits++; else stats.misses++;
    } else stats.bypassed++;
    pthread_mutex_unlock(&cache_mu);
    if (result) { if (error) *error = nil; return result; }
    result = [device newComputePipelineStateWithFunction:function error:error];
    if (result && eligible) {
        pthread_mutex_lock(&cache_mu); NSError *add_error = nil; d.binaryArchives = nil;
        id<MTLBinaryArchive> cur = shards[shard].archive;
        if (cur && [cur addComputePipelineFunctionsWithDescriptor:d error:&add_error]) {
            shards[shard].added++;
            pending_add_locked(shard, d);
            aggregate_locked(); schedule_save_locked();
            maybe_batch_flush_locked(shard);
        } else {
            stats.bypassed++;
            if (stats.bypassed < 5) PCLOG("compute archive fallback shard=%d: %s", shard,
                                          add_error ? add_error.localizedDescription.UTF8String : "shard unavailable");
        }
        pthread_mutex_unlock(&cache_mu);
    }
    return result;
}
void nvn_cache_ensure_loaded(id<MTLDevice> device) {
    if (!device) return;
    pthread_mutex_lock(&cache_mu); cache_init(device); pthread_mutex_unlock(&cache_mu);
}
void nvn_cache_snapshot(nvn_cache_status *out) {
    // UI polling must never wait behind a compiler or a disk serialization.
    static _Thread_local nvn_cache_status last;
    if (!pthread_mutex_trylock(&cache_mu)) { aggregate_locked(); last = stats; pthread_mutex_unlock(&cache_mu); }
    *out = last;
}
// Fresh archive seeded from the shard's retained file (last good save),
// or empty when no file exists yet. Flush-owned object: called unlocked
// under flush_mu only (cache_device/cache_dir are set once in
// cache_init under cache_mu before any flush snapshot can see them,
// and flush_mu is the only renamer of shard files, so the retained
// file cannot change under this read).
static id<MTLBinaryArchive> archive_from_file(int i) {
    if (!cache_device) return nil;
    MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new];
    NSString *file = shard_file(i);
    NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:file error:nil];
    if (attr && [attr fileSize] <= CACHE_MAX_BYTES) d.url = [NSURL fileURLWithPath:file];
    NSError *error = nil;
    id<MTLBinaryArchive> a = [cache_device newBinaryArchiveWithDescriptor:d error:&error];
    if (!a && d.url) {
        d.url = nil; error = nil;
        a = [cache_device newBinaryArchiveWithDescriptor:d error:&error];
    }
    return a;
}
static BOOL archive_add_descriptor(id<MTLBinaryArchive> a, id descriptor) {
    NSError *error = nil;
    if ([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]])
        return [a addRenderPipelineFunctionsWithDescriptor:descriptor error:&error];
    if ([descriptor isKindOfClass:[MTLComputePipelineDescriptor class]])
        return [a addComputePipelineFunctionsWithDescriptor:descriptor error:&error];
    return NO;
}
static NSString *descriptor_signature(id descriptor) {
    if ([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]])
        return render_signature(descriptor, 0);
    if ([descriptor isKindOfClass:[MTLComputePipelineDescriptor class]])
        return compute_signature(((MTLComputePipelineDescriptor *)descriptor).computeFunction);
    return @"unknown";
}
static NSString *descriptor_label(id descriptor) {
    if ([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]])
        return ((MTLRenderPipelineDescriptor *)descriptor).label ?: descriptor_pair_key(descriptor);
    return descriptor_signature(descriptor);
}
// Drops collected unlocked during one shard flush, committed under
// cache_mu in one short critical section. Nothing in the unlocked
// phase touches quarantine_set, retry_labels, counters or shard
// fields directly.
typedef struct {
    NSMutableArray<NSString *> *quarantine_keys;  // pairs/signatures to union in
    NSMutableArray<NSString *> *retry;            // transient-drop pair labels
    unsigned quarantined, bulk, missing;
} flush_drops;
static void drops_init(flush_drops *d) {
    d->quarantine_keys = [NSMutableArray array];
    d->retry = [NSMutableArray array];
    d->quarantined = d->bulk = d->missing = 0;
}
// Caller holds cache_mu. segment_dropped = segment descriptors not
// persisted (quarantined + bulk + missing); added is decremented by
// exactly that, so added - pending.count stays the persisted count.
static void commit_drops_locked(int i, flush_drops *d, unsigned segment_dropped) {
    if (d->quarantine_keys.count) {
        if (!quarantine_set) quarantine_set = [NSMutableSet set];
        [quarantine_set addObjectsFromArray:d->quarantine_keys];
    }
    quarantined_total += d->quarantined;
    bulk_skipped_total += d->bulk;
    archive_missing_total += d->missing;
    if (d->retry.count) {
        if (!retry_labels) retry_labels = [NSMutableArray array];
        [retry_labels addObjectsFromArray:d->retry];
    }
    cache_shard *sh = &shards[i];
    sh->added = sh->added >= segment_dropped ? sh->added - segment_dropped : sh->saved;
    aggregate_locked();
}
NSArray<NSString *> *nvn_cache_retry_labels(void) {
    pthread_mutex_lock(&cache_mu);
    NSArray<NSString *> *out = retry_labels ? [retry_labels copy] : @[];
    pthread_mutex_unlock(&cache_mu);
    return out;
}
// Serialize retained-file + descriptors to temp on a flush-owned
// rebuilt archive (never the live archive). Returns the rebuilt
// archive on success (temp then holds exactly that archive), nil on
// failure. EMFILE is FD pressure, not poison: one retry after pools
// drain. Unlocked; caller holds flush_mu.
static id<MTLBinaryArchive> try_serialize(int i, NSArray *descriptors,
                                          NSString *temp, NSString **why) {
    for (int attempt = 0; attempt < 2; attempt++) {
        @autoreleasepool {
            id<MTLBinaryArchive> a = archive_from_file(i);
            if (!a) { if (why) *why = @"archive-unavailable"; return nil; }
            for (id descriptor in descriptors)
                if (!archive_add_descriptor(a, descriptor)) {
                    if (why) *why = @"add-rejected"; return nil;
                }
            NSError *error = nil;
            if ([a serializeToURL:[NSURL fileURLWithPath:temp] error:&error])
                return a;
            NSString *msg = error ? error.localizedDescription : @"serialize-failed";
            if (why) *why = msg;
            if (attempt == 0 && [msg containsString:@"Too many open files"]) continue;
            return nil;
        }
    }
    return nil;
}
// Bisect an accepted segment whose combined serialize failed even
// though every single-pipeline probe passed (test6b accepted=20):
// the probe is insufficient, so split until the poison subset is
// isolated and dropped individually; everything else persists.
// good accumulates proven-serializable descriptors; *out_archive is
// the last successful serialize (temp holds it). Attempts are capped:
// past the cap the remaining chunk drops as honest missing.
// Unlocked; drops are collected, not committed.
static void bisect_serialize(int i, NSArray *chunk, NSMutableArray *good,
                             NSString *temp, id<MTLBinaryArchive> *out_archive,
                             unsigned *attempts, flush_drops *drops) {
    if (!chunk.count) return;
    if (*attempts >= 96) {
        for (id descriptor in chunk) {
            [drops->quarantine_keys addObject:descriptor_pair_key(descriptor)];
            drops->quarantined++;
        }
        PCLOG("archive-missing shard=%d bisect attempt cap: dropped=%lu checkpoint-kept whole_rebake=0",
              i, (unsigned long)chunk.count);
        return;
    }
    NSMutableArray *trial = [good mutableCopy];
    [trial addObjectsFromArray:chunk];
    (*attempts)++;
    NSString *why = nil;
    id<MTLBinaryArchive> a = try_serialize(i, trial, temp, &why);
    if (a) { [good addObjectsFromArray:chunk]; *out_archive = a; return; }
    if (chunk.count == 1) {
        id descriptor = chunk[0];
        [drops->quarantine_keys addObject:descriptor_pair_key(descriptor)];
        [drops->quarantine_keys addObject:descriptor_signature(descriptor)];
        drops->quarantined++;
        PCLOG("archive quarantine shard=%d bisect-dropped pair=%s signature=%s error=%s checkpoint-kept",
              i, descriptor_pair_key(descriptor).UTF8String,
              descriptor_signature(descriptor).UTF8String, why.UTF8String ?: "-");
        return;
    }
    NSUInteger half = chunk.count / 2;
    bisect_serialize(i, [chunk subarrayWithRange:NSMakeRange(0, half)],
                     good, temp, out_archive, attempts, drops);
    bisect_serialize(i, [chunk subarrayWithRange:NSMakeRange(half, chunk.count - half)],
                     good, temp, out_archive, attempts, drops);
}
// Serialize-failure quarantine, bulk first (test6): segment descriptors
// whose pair is already quarantined are dropped in bulk with no
// serialize-retry. Each remaining candidate is probed ONCE on an empty
// trial archive inside its own autorelease pool. Probe-accepted
// descriptors go to the caller, which bisects if the combined
// serialize still fails (test6b). Unlocked; `known` is the quarantine
// snapshot taken under cache_mu, extended locally as pairs prove
// poison so later variants bulk-drop exactly as before.
static NSArray *quarantine_probe(int i, NSArray *segment,
                                 NSMutableSet<NSString *> *known,
                                 flush_drops *drops,
                                 uint64_t snapshot_added, uint64_t snapshot_saved) {
    NSMutableArray *accepted = [NSMutableArray array];
    unsigned dropped = 0, bulk_dropped = 0, probes = 0;
    uint64_t probe_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSString *probe = [cache_dir stringByAppendingPathComponent:
                       [NSString stringWithFormat:@"pipelines-%d.probe", i]];
    for (id descriptor in segment) {
        NSString *pair = descriptor_pair_key(descriptor);
        if ([known containsObject:pair]) {
            bulk_dropped++; drops->bulk++; dropped++;
            continue;
        }
        BOOL ok = NO; NSString *why = nil;
        for (int attempt = 0; attempt < 2 && !ok; attempt++) {
            @autoreleasepool {
                NSError *error = nil;
                MTLBinaryArchiveDescriptor *td = [MTLBinaryArchiveDescriptor new];
                id<MTLBinaryArchive> trial =
                    [cache_device newBinaryArchiveWithDescriptor:td error:&error];
                if (trial && archive_add_descriptor(trial, descriptor))
                    ok = [trial serializeToURL:[NSURL fileURLWithPath:probe]
                                         error:&error];
                why = error ? error.localizedDescription : @"add-rejected";
                if (!ok && attempt == 0 &&
                    [why containsString:@"Too many open files"]) continue;
                break;
            }
        }
        probes++;
        if (ok) {
            [accepted addObject:descriptor];
        } else {
            NSString *sig = descriptor_signature(descriptor);
            [known addObject:pair];
            [known addObject:sig];
            [drops->quarantine_keys addObject:pair];
            [drops->quarantine_keys addObject:sig];
            drops->quarantined++; dropped++;
            PCLOG("archive quarantine shard=%d dropped=%u pair=%s signature=%s error=%s",
                  i, dropped, pair.UTF8String,
                  sig.UTF8String, why.UTF8String ?: "-");
        }
    }
    [NSFileManager.defaultManager removeItemAtPath:probe error:nil];
    PCLOG("archive quarantine rebuild shard=%d pending=%lu accepted=%lu dropped=%u bulk_dropped=%u probes=%u probe_ms=%llu added=%llu saved=%llu flush-unlocked",
          i, (unsigned long)segment.count, (unsigned long)accepted.count,
          dropped, bulk_dropped, probes,
          (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - probe_t0) / 1000000),
          snapshot_added, snapshot_saved);
    return accepted;
}
// Flush one dirty shard, flush-unlocked (test11). Caller holds
// flush_mu, never cache_mu across serialize/probe/bisect/disk work.
// Snapshot under cache_mu: the pending segment swaps out (adds during
// the flush append to the next segment and keep using the live
// archive, which flush never touches). All serialize work happens on
// flush-owned rebuilt/trial archives. Commit under cache_mu only:
// counters, quarantine, retry labels, saved, archive swap. One shard
// failure drops only its segment (archive-missing / quarantine
// bisect); it never latches write_failed, never invalidates the
// checkpoint, and the live archive keeps serving the segment's
// pipelines from memory either way. Returns 1 when saved advanced.
static int flush_shard(int i, int *processed) {
    NSArray *segment; uint64_t snapshot_added, snapshot_saved;
    NSMutableSet<NSString *> *known;
    pthread_mutex_lock(&cache_mu);
    cache_shard *sh = &shards[i];
    if (!sh->archive || sh->added == sh->saved) {
        pthread_mutex_unlock(&cache_mu);
        return 0;
    }
    segment = sh->pending ? [sh->pending copy] : @[];
    sh->pending = [NSMutableArray array];   // adds during flush: next segment
    snapshot_added = sh->added;
    snapshot_saved = sh->saved;
    known = quarantine_set ? [quarantine_set mutableCopy] : [NSMutableSet set];
    pthread_mutex_unlock(&cache_mu);
    *processed = 1;

    flush_drops drops; drops_init(&drops);
    NSString *file = shard_file(i);
    NSString *temp = [cache_dir stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"pipelines-%d.pending", i]];
    struct statvfs space;
    uint64_t free_bytes = 0;
    BOOL space_ok = !statvfs(cache_dir.fileSystemRepresentation, &space);
    if (space_ok) free_bytes = (uint64_t)space.f_bavail * space.f_frsize;
    if (!space_ok || free_bytes <= CACHE_RESERVE_BYTES) {
        PCLOG("persistence failed shard=%d stage=space free=%lluMB reserve=%lluMB; segment dropped, previous shard file retained flush-unlocked",
              i, free_bytes >> 20, CACHE_RESERVE_BYTES >> 20);
        drops.missing += (unsigned)segment.count;
        for (id descriptor in segment) [drops.retry addObject:descriptor_label(descriptor)];
        pthread_mutex_lock(&cache_mu);
        flush_failures++;
        commit_drops_locked(i, &drops, (unsigned)segment.count);
        PCLOG("archive-missing shard=%d dropped_segment=%lu reason=space retry-only-missing=1 "
              "archive_missing=%llu checkpoint-kept whole_rebake=0",
              i, (unsigned long)segment.count, archive_missing_total);
        pthread_mutex_unlock(&cache_mu);
        return 0;
    }
    // Primary: retained file + segment on a rebuilt archive. Same
    // content the live archive held, so poison behaviour is identical;
    // the live archive stays in service for lookups/adds throughout.
    NSString *why = nil;
    id<MTLBinaryArchive> rebuilt = try_serialize(i, segment, temp, &why);
    NSArray *candidate = segment;
    const char *stage = "serialize";
    if (!rebuilt) {
        PCLOG("persistence failed shard=%d stage=serialize added=%llu pending=%lu free=%lluMB: %s; archive quarantine probe+bisect flush-unlocked",
              i, snapshot_added, (unsigned long)segment.count, free_bytes >> 20,
              why.UTF8String ?: "-");
        NSArray *accepted = quarantine_probe(i, segment, known, &drops,
                                             snapshot_added, snapshot_saved);
        // Combined serialize, bisecting on failure: probe-accepted is
        // not proof (test6b accepted=20, serialize still poisoned).
        NSMutableArray *good = [NSMutableArray array];
        unsigned attempts = 0;
        unsigned quarantined_before = drops.quarantined;
        rebuilt = try_serialize(i, accepted, temp, &why);
        if (rebuilt) {
            [good addObjectsFromArray:accepted];
        } else if (accepted.count) {
            PCLOG("archive-missing shard=%d probe accepted=%lu but combined serialize failed (%s); bisecting segment, checkpoint-kept flush-unlocked",
                  i, (unsigned long)accepted.count, why.UTF8String ?: "-");
            bisect_serialize(i, accepted, good, temp, &rebuilt,
                             &attempts, &drops);
            if (!rebuilt)   // every descriptor dropped: retained alone
                rebuilt = try_serialize(i, @[], temp, &why);
            PCLOG("archive quarantine bisect shard=%d accepted=%lu kept=%lu bisect_dropped=%u attempts=%u checkpoint-kept whole_rebake=0 flush-unlocked",
                  i, (unsigned long)accepted.count, (unsigned long)good.count,
                  drops.quarantined - quarantined_before, attempts);
        } else {
            rebuilt = try_serialize(i, @[], temp, &why);
        }
        if (!rebuilt) {
            // Retained file itself will not serialize: keep it untouched
            // on disk, drop only the pending segment for retry.
            drops.missing += (unsigned)accepted.count;
            for (id descriptor in accepted) [drops.retry addObject:descriptor_label(descriptor)];
            PCLOG("persistence failed shard=%d stage=serialize-retained error=%s; previous shard file retained untouched flush-unlocked",
                  i, why.UTF8String ?: "-");
            pthread_mutex_lock(&cache_mu);
            flush_failures++;
            commit_drops_locked(i, &drops, (unsigned)segment.count);
            PCLOG("archive-missing shard=%d dropped_segment=%lu reason=serialize-retained retry-only-missing=1 "
                  "archive_missing=%llu checkpoint-kept whole_rebake=0",
                  i, (unsigned long)accepted.count, archive_missing_total);
            pthread_mutex_unlock(&cache_mu);
            [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
            return 0;
        }
        candidate = good;
        stage = "serialize-after-quarantine";
    }
    NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:temp error:nil];
    uint64_t bytes = attr ? [attr fileSize] : 0;
    BOOL ok = YES;
    if (!bytes || bytes > CACHE_MAX_BYTES) {
        PCLOG("persistence failed shard=%d stage=size-cap bytes=%llu cap=%lluMB; segment dropped, previous shard file retained flush-unlocked",
              i, bytes, CACHE_MAX_BYTES >> 20);
        drops.missing += (unsigned)candidate.count;
        pthread_mutex_lock(&cache_mu);
        flush_failures++;
        commit_drops_locked(i, &drops, (unsigned)segment.count);
        PCLOG("archive-missing shard=%d dropped_segment=%lu reason=size-cap retry-only-missing=0 "
              "archive_missing=%llu checkpoint-kept whole_rebake=0",
              i, (unsigned long)candidate.count, archive_missing_total);
        pthread_mutex_unlock(&cache_mu);
        [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
        return 0;
    }
    const char *serialize_stage = stage;
    stage = "fsync";
    int fd = open(temp.fileSystemRepresentation, O_RDONLY);
    ok = fd >= 0 && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    if (ok) { stage = "rename"; ok = rename(temp.fileSystemRepresentation, file.fileSystemRepresentation) == 0; }
    if (!ok) {
        drops.missing += (unsigned)candidate.count;
        for (id descriptor in candidate) [drops.retry addObject:descriptor_label(descriptor)];
        pthread_mutex_lock(&cache_mu);
        flush_failures++;
        commit_drops_locked(i, &drops, (unsigned)segment.count);
        PCLOG("persistence failed shard=%d stage=%s (#%d) added=%llu bytes=%llu free=%lluMB; previous shard file retained, segment dropped for retry flush-unlocked",
              i, stage, flush_failures, snapshot_added, bytes, free_bytes >> 20);
        PCLOG("archive-missing shard=%d dropped_segment=%lu reason=%s retry-only-missing=1 "
              "archive_missing=%llu checkpoint-kept whole_rebake=0",
              i, (unsigned long)candidate.count, stage, archive_missing_total);
        pthread_mutex_unlock(&cache_mu);
        [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
        return 0;
    }
    // Persisted. Merge adds that landed during the flush into the
    // rebuilt archive before the swap, unlocked and bounded, so the
    // swap does not open an archive-miss window for them. They stay
    // in pending (file + pending is the persisted truth); the next
    // flush rebuilds from the file and persists them. Adds past the
    // bound simply miss once and recompile, as any archive miss does.
    NSUInteger merged = 0;
    for (int round = 0; round < 4; round++) {
        pthread_mutex_lock(&cache_mu);
        NSArray *next = shards[i].pending.count > merged
            ? [shards[i].pending subarrayWithRange:
               NSMakeRange(merged, shards[i].pending.count - merged)] : @[];
        pthread_mutex_unlock(&cache_mu);
        if (!next.count) break;
        for (id descriptor in next) archive_add_descriptor(rebuilt, descriptor);
        merged += next.count;
    }
    unsigned segment_dropped = (unsigned)(segment.count - candidate.count);
    pthread_mutex_lock(&cache_mu);
    commit_drops_locked(i, &drops, segment_dropped);
    shards[i].saved = snapshot_added - segment_dropped;
    shards[i].loaded = 1;
    shards[i].archive = rebuilt;
    aggregate_locked();
    uint64_t saved_now = shards[i].saved, quarantined_now = quarantined_total;
    int failures_now = flush_failures;
    pthread_mutex_unlock(&cache_mu);
    int dir_fd = open(cache_dir.fileSystemRepresentation, O_RDONLY);
    if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }
    PCLOG("saved shard=%d added=%llu bytes=%llu free=%lluMB flush_failures=%d quarantined=%llu stage=%s flush-unlocked",
          i, saved_now, bytes, free_bytes >> 20, failures_now,
          quarantined_now, serialize_stage);
    return 1;
}
// Concurrent flushes queue here, never on cache_mu: pipeline creation
// (cache_mu per pipeline) is never blocked by a flush (test11).
static pthread_mutex_t flush_mu = PTHREAD_MUTEX_INITIALIZER;
void nvn_cache_flush(void) {
    @autoreleasepool {
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pthread_mutex_lock(&flush_mu);
        pthread_mutex_lock(&cache_mu);
        int ready = cache_dir && !stats.disabled;
        pthread_mutex_unlock(&cache_mu);
        if (!ready) { pthread_mutex_unlock(&flush_mu); return; }
        int any_saved = 0, processed = 0;
        for (int i = 0; i < CACHE_SHARDS; i++) {
            int shard_processed = 0;
            if (flush_shard(i, &shard_processed)) any_saved = 1;
            processed += shard_processed;
        }
        if (processed) {
            pthread_mutex_lock(&cache_mu);
            aggregate_locked();
            nvn_cache_status s = stats;
            pthread_mutex_unlock(&cache_mu);
            PCLOG("flush-unlocked flush_ms=%llu shards_processed=%d saved total added=%llu saved=%llu hits=%llu misses=%llu bypassed=%llu write_failed=%d quarantined=%llu bulk_skipped=%llu archive_missing=%llu loaded_shards=%d",
                  (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000),
                  processed, s.added, s.saved, s.hits, s.misses,
                  s.bypassed, s.write_failed, s.quarantined,
                  s.bulk_skipped, s.archive_missing, s.loaded_shards);
            (void)any_saved;
        }
        // Legacy identity directories are never deleted here: they are
        // the archive-adopt source and Hamza's stored build. The stable
        // identity means no new directories accumulate per build.
        pthread_mutex_unlock(&flush_mu);
    }
}
void nvn_cache_flush_async(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ nvn_cache_flush(); });
}
