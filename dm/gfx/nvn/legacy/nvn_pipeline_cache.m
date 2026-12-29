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
// or empty when no file exists yet. Caller holds cache_mu.
static id<MTLBinaryArchive> archive_from_file_locked(int i) {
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
// Drop only this shard's pending segment, counted archive-missing.
// Transient IO drops list their pair labels for retry-only-missing
// next launch; poison/size drops are permanent honest missing. The
// retained shard file and every other shard persist untouched, the
// checkpoint is kept, and write_failed never latches for a segment.
static void drop_pending_locked(int i, BOOL retry, const char *reason) {
    cache_shard *sh = &shards[i];
    NSUInteger n = sh->pending.count;
    if (retry && n) {
        if (!retry_labels) retry_labels = [NSMutableArray array];
        for (id descriptor in sh->pending) [retry_labels addObject:descriptor_label(descriptor)];
    }
    archive_missing_total += n;
    sh->added = sh->added >= n ? sh->added - n : sh->saved;
    [sh->pending removeAllObjects];
    sh->archive = archive_from_file_locked(i);
    PCLOG("archive-missing shard=%d dropped_segment=%lu reason=%s retry-only-missing=%d "
          "archive_missing=%llu checkpoint-kept whole_rebake=0",
          i, (unsigned long)n, reason, (int)retry, archive_missing_total);
    aggregate_locked();
}
NSArray<NSString *> *nvn_cache_retry_labels(void) {
    pthread_mutex_lock(&cache_mu);
    NSArray<NSString *> *out = retry_labels ? [retry_labels copy] : @[];
    pthread_mutex_unlock(&cache_mu);
    return out;
}
// Serialize retained-file + descriptors to temp. Returns the archive
// on success (temp then holds exactly that archive), nil on failure.
// EMFILE is FD pressure, not poison: one retry after pools drain.
static id<MTLBinaryArchive> try_serialize_locked(int i, NSArray *descriptors,
                                                 NSString *temp, NSString **why) {
    for (int attempt = 0; attempt < 2; attempt++) {
        @autoreleasepool {
            id<MTLBinaryArchive> a = archive_from_file_locked(i);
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
static void bisect_serialize_locked(int i, NSArray *chunk, NSMutableArray *good,
                                    NSString *temp, id<MTLBinaryArchive> *out_archive,
                                    unsigned *attempts, unsigned *dropped) {
    cache_shard *sh = &shards[i];
    if (!chunk.count) return;
    if (*attempts >= 96) {
        for (id descriptor in chunk) {
            if (!quarantine_set) quarantine_set = [NSMutableSet set];
            [quarantine_set addObject:descriptor_pair_key(descriptor)];
            quarantined_total++; (*dropped)++;
            if (sh->added) sh->added--;
        }
        PCLOG("archive-missing shard=%d bisect attempt cap: dropped=%lu checkpoint-kept whole_rebake=0",
              i, (unsigned long)chunk.count);
        return;
    }
    NSMutableArray *trial = [good mutableCopy];
    [trial addObjectsFromArray:chunk];
    (*attempts)++;
    NSString *why = nil;
    id<MTLBinaryArchive> a = try_serialize_locked(i, trial, temp, &why);
    if (a) { [good addObjectsFromArray:chunk]; *out_archive = a; return; }
    if (chunk.count == 1) {
        id descriptor = chunk[0];
        if (!quarantine_set) quarantine_set = [NSMutableSet set];
        [quarantine_set addObject:descriptor_pair_key(descriptor)];
        [quarantine_set addObject:descriptor_signature(descriptor)];
        quarantined_total++; (*dropped)++;
        if (sh->added) sh->added--;
        PCLOG("archive quarantine shard=%d bisect-dropped pair=%s signature=%s error=%s checkpoint-kept",
              i, descriptor_pair_key(descriptor).UTF8String,
              descriptor_signature(descriptor).UTF8String, why.UTF8String ?: "-");
        return;
    }
    NSUInteger half = chunk.count / 2;
    bisect_serialize_locked(i, [chunk subarrayWithRange:NSMakeRange(0, half)],
                            good, temp, out_archive, attempts, dropped);
    bisect_serialize_locked(i, [chunk subarrayWithRange:NSMakeRange(half, chunk.count - half)],
                            good, temp, out_archive, attempts, dropped);
}
// Serialize-failure quarantine, bulk first (test6): pending descriptors
// whose pair is already quarantined are dropped in bulk with no
// serialize-retry. Each remaining candidate is probed ONCE on an empty
// trial archive inside its own autorelease pool. Probe-accepted
// descriptors go to the caller, which bisects if the combined
// serialize still fails (test6b). Caller holds cache_mu.
static NSArray *quarantine_probe_locked(int i) {
    cache_shard *sh = &shards[i];
    NSArray *pending = sh->pending ? [sh->pending copy] : @[];
    NSMutableArray *accepted = [NSMutableArray array];
    unsigned dropped = 0, bulk_dropped = 0, probes = 0;
    uint64_t probe_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSString *probe = [cache_dir stringByAppendingPathComponent:
                       [NSString stringWithFormat:@"pipelines-%d.probe", i]];
    for (id descriptor in pending) {
        NSString *pair = descriptor_pair_key(descriptor);
        if (quarantine_set && [quarantine_set containsObject:pair]) {
            bulk_dropped++; bulk_skipped_total++; dropped++;
            if (sh->added) sh->added--;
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
            if (!quarantine_set) quarantine_set = [NSMutableSet set];
            [quarantine_set addObject:pair];
            [quarantine_set addObject:sig];
            quarantined_total++; dropped++;
            if (sh->added) sh->added--;
            PCLOG("archive quarantine shard=%d dropped=%u quarantined_total=%llu pair=%s signature=%s error=%s",
                  i, dropped, quarantined_total, pair.UTF8String,
                  sig.UTF8String, why.UTF8String ?: "-");
        }
    }
    [NSFileManager.defaultManager removeItemAtPath:probe error:nil];
    PCLOG("archive quarantine rebuild shard=%d pending=%lu accepted=%lu dropped=%u bulk_dropped=%u probes=%u probe_ms=%llu added=%llu saved=%llu bulk_skipped=%llu",
          i, (unsigned long)pending.count, (unsigned long)accepted.count,
          dropped, bulk_dropped, probes,
          (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - probe_t0) / 1000000),
          sh->added, sh->saved, bulk_skipped_total);
    return accepted;
}
// Flush one dirty shard. Caller holds cache_mu. One shard failure
// drops only its segment (archive-missing / quarantine bisect); it
// never latches write_failed and never invalidates the checkpoint.
static void flush_shard_locked(int i) {
    cache_shard *sh = &shards[i];
    if (!sh->archive || sh->added == sh->saved) return;
    NSString *file = shard_file(i);
    NSString *temp = [cache_dir stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"pipelines-%d.pending", i]];
    struct statvfs space; NSError *error = nil;
    uint64_t free_bytes = 0;
    BOOL space_ok = !statvfs(cache_dir.fileSystemRepresentation, &space);
    if (space_ok) free_bytes = (uint64_t)space.f_bavail * space.f_frsize;
    if (!space_ok || free_bytes <= CACHE_RESERVE_BYTES) {
        flush_failures++;
        PCLOG("persistence failed shard=%d stage=space free=%lluMB reserve=%lluMB; segment dropped, previous shard file retained",
              i, free_bytes >> 20, CACHE_RESERVE_BYTES >> 20);
        drop_pending_locked(i, YES, "space");
        return;
    }
    BOOL ok = [sh->archive serializeToURL:[NSURL fileURLWithPath:temp] error:&error];
    const char *stage = "serialize";
    if (!ok) {
        PCLOG("persistence failed shard=%d stage=serialize added=%llu pending=%lu free=%lluMB: %s; archive quarantine probe+bisect",
              i, sh->added, (unsigned long)sh->pending.count, free_bytes >> 20,
              error ? error.localizedDescription.UTF8String : "-");
        NSArray *accepted = quarantine_probe_locked(i);
        // Combined serialize, bisecting on failure: probe-accepted is
        // not proof (test6b accepted=20, serialize still poisoned).
        NSMutableArray *good = [NSMutableArray array];
        id<MTLBinaryArchive> rebuilt = nil;
        unsigned attempts = 0, bisect_dropped = 0;
        NSString *why = nil;
        rebuilt = try_serialize_locked(i, accepted, temp, &why);
        if (rebuilt) {
            [good addObjectsFromArray:accepted];
        } else if (accepted.count) {
            PCLOG("archive-missing shard=%d probe accepted=%lu but combined serialize failed (%s); bisecting segment, checkpoint-kept",
                  i, (unsigned long)accepted.count, why.UTF8String ?: "-");
            bisect_serialize_locked(i, accepted, good, temp, &rebuilt,
                                    &attempts, &bisect_dropped);
            if (!rebuilt)   // every descriptor dropped: retained alone
                rebuilt = try_serialize_locked(i, @[], temp, &why);
            PCLOG("archive quarantine bisect shard=%d accepted=%lu kept=%lu bisect_dropped=%u attempts=%u checkpoint-kept whole_rebake=0",
                  i, (unsigned long)accepted.count, (unsigned long)good.count,
                  bisect_dropped, attempts);
        } else {
            rebuilt = try_serialize_locked(i, @[], temp, &why);
        }
        if (!rebuilt) {
            // Retained file itself will not serialize: keep it untouched
            // on disk, drop only the pending segment for retry.
            flush_failures++;
            sh->pending = [accepted mutableCopy];
            PCLOG("persistence failed shard=%d stage=serialize-retained error=%s; previous shard file retained untouched",
                  i, why.UTF8String ?: "-");
            drop_pending_locked(i, YES, "serialize-retained");
            [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
            return;
        }
        sh->archive = rebuilt;
        sh->pending = [good mutableCopy];
        ok = YES; stage = "serialize-after-quarantine";
    }
    NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:temp error:nil];
    uint64_t bytes = attr ? [attr fileSize] : 0;
    if (ok && (!bytes || bytes > CACHE_MAX_BYTES)) {
        flush_failures++;
        PCLOG("persistence failed shard=%d stage=size-cap bytes=%llu cap=%lluMB; segment dropped, previous shard file retained",
              i, bytes, CACHE_MAX_BYTES >> 20);
        drop_pending_locked(i, NO, "size-cap");
        [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
        return;
    }
    if (ok) {
        stage = "fsync";
        int fd = open(temp.fileSystemRepresentation, O_RDONLY);
        ok = fd >= 0 && fsync(fd) == 0;
        if (fd >= 0) close(fd);
    }
    if (ok) { stage = "rename"; ok = rename(temp.fileSystemRepresentation, file.fileSystemRepresentation) == 0; }
    if (ok) {
        sh->saved = sh->added;
        sh->loaded = 1;
        [sh->pending removeAllObjects];   // segment persisted; release descriptors
        int fd = open(cache_dir.fileSystemRepresentation, O_RDONLY);
        if (fd >= 0) { fsync(fd); close(fd); }
        PCLOG("saved shard=%d added=%llu bytes=%llu free=%lluMB flush_failures=%d quarantined=%llu stage=%s",
              i, sh->saved, bytes, free_bytes >> 20, flush_failures,
              quarantined_total, stage);
    } else {
        flush_failures++;
        PCLOG("persistence failed shard=%d stage=%s (#%d) added=%llu bytes=%llu free=%lluMB: %s; previous shard file retained, segment dropped for retry",
              i, stage, flush_failures, sh->added, bytes, free_bytes >> 20,
              error ? error.localizedDescription.UTF8String : "no NSError (fsync/rename check)");
        drop_pending_locked(i, YES, stage);
    }
    [NSFileManager.defaultManager removeItemAtPath:temp error:nil];
    aggregate_locked();
}
void nvn_cache_flush(void) {
    @autoreleasepool {
        pthread_mutex_lock(&cache_mu);
        if (!cache_dir || stats.disabled) { pthread_mutex_unlock(&cache_mu); return; }
        int any_saved = 0;
        for (int i = 0; i < CACHE_SHARDS; i++) {
            uint64_t before = shards[i].saved;
            flush_shard_locked(i);
            if (shards[i].saved != before) any_saved = 1;
        }
        aggregate_locked();
        if (any_saved)
            PCLOG("saved total added=%llu saved=%llu hits=%llu misses=%llu bypassed=%llu write_failed=%d quarantined=%llu bulk_skipped=%llu archive_missing=%llu loaded_shards=%d",
                  stats.added, stats.saved, stats.hits, stats.misses,
                  stats.bypassed, stats.write_failed, stats.quarantined,
                  stats.bulk_skipped, stats.archive_missing, stats.loaded_shards);
        // Legacy identity directories are never deleted here: they are
        // the archive-adopt source and Hamza's stored build. The stable
        // identity means no new directories accumulate per build.
        pthread_mutex_unlock(&cache_mu);
    }
}
void nvn_cache_flush_async(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ nvn_cache_flush(); });
}
