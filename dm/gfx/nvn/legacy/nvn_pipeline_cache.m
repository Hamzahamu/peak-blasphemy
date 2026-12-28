#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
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
#define PCLOG(...) do { fprintf(stderr, "[pipeline-cache] " __VA_ARGS__); fputc('\n', stderr); } while (0)
// Bump only when descriptor generation or utility shader semantics change.
#define CACHE_ABI "nvn-ios17-pso-12"   // pso-12: archive quarantine (test5 serialize poison), validation beyond functionType
const char *nvn_cache_abi(void) { return CACHE_ABI; }
#define CACHE_SHARDS 8
#define CACHE_MAX_BYTES (256ull << 20)        // per shard
#define CACHE_RESERVE_BYTES (128ull << 20)    // free-space floor, not cap+reserve
#define CACHE_PENDING_BATCH 32                // flush trigger: bounds quarantine rebuild segment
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
static uint64_t quarantined_total;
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
    int loaded = 0, write_failed = 0;
    for (int i = 0; i < CACHE_SHARDS; i++) {
        added += shards[i].added;
        saved += shards[i].saved;
        loaded |= shards[i].loaded;
        write_failed |= shards[i].write_failed;
    }
    stats.added = added;
    stats.saved = saved;
    stats.loaded = loaded;
    stats.write_failed = write_failed;
    stats.quarantined = quarantined_total;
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
    NSMutableArray *identity = [NSMutableArray arrayWithArray:@[@CACHE_ABI, game, @DMSH_CHAIN,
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
    PCLOG("identity=%s shards=%d live=%d loaded=%d disabled=%d", key.UTF8String,
          CACHE_SHARDS, live, stats.loaded, stats.disabled);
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
    return s;
}
static NSString *compute_signature(id<MTLFunction> fn) {
    return [NSString stringWithFormat:@"compute|%@|const=%lu",
            fn.name ?: @"-",
            (unsigned long)fn.functionConstantsDictionary.count];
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
static void maybe_batch_flush_locked(int shard) {
    if (shards[shard].pending.count >= CACHE_PENDING_BATCH)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
                       ^{ nvn_cache_flush(); });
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
                       [quarantine_set containsObject:signature];
    BOOL eligible = archive && !reject && !quarantined;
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
// Serialize-failure quarantine (test5): rebuild this shard's pending
// segment descriptor by descriptor on top of the retained shard file.
// Each candidate is serialize-tested; only the poison pipeline(s) are
// dropped + signature-quarantined, the rest stay in the archive and
// persist. Returns YES when the rebuilt archive is in place and ready
// to flush (added adjusted for quarantined drops). Caller holds cache_mu.
static BOOL quarantine_rebuild_locked(int i, NSString *temp) {
    cache_shard *sh = &shards[i];
    NSArray *pending = sh->pending ? [sh->pending copy] : @[];
    NSMutableArray *accepted = [NSMutableArray array];
    unsigned dropped = 0;
    for (id descriptor in pending) {
        id<MTLBinaryArchive> trial = archive_from_file_locked(i);
        if (!trial) return NO;
        BOOL ok = YES;
        for (id prior in accepted)
            if (!archive_add_descriptor(trial, prior)) { ok = NO; break; }
        if (ok && !archive_add_descriptor(trial, descriptor)) ok = NO;
        NSError *error = nil;
        if (ok) ok = [trial serializeToURL:[NSURL fileURLWithPath:temp] error:&error];
        if (ok) {
            [accepted addObject:descriptor];
        } else {
            // Poison pipeline: quarantine individually, never the shard.
            NSString *sig = descriptor_signature(descriptor);
            if (!quarantine_set) quarantine_set = [NSMutableSet set];
            [quarantine_set addObject:sig];
            quarantined_total++; dropped++;
            if (sh->added) sh->added--;
            PCLOG("archive quarantine shard=%d dropped=%u quarantined_total=%llu signature=%s error=%s",
                  i, dropped, quarantined_total, sig.UTF8String,
                  error ? error.localizedDescription.UTF8String : "add-rejected");
        }
    }
    id<MTLBinaryArchive> rebuilt = archive_from_file_locked(i);
    if (!rebuilt) return NO;
    for (id descriptor in accepted)
        if (!archive_add_descriptor(rebuilt, descriptor)) return NO;
    sh->archive = rebuilt;
    sh->pending = [accepted mutableCopy];
    PCLOG("archive quarantine rebuild shard=%d pending=%lu accepted=%lu dropped=%u added=%llu saved=%llu",
          i, (unsigned long)pending.count, (unsigned long)accepted.count,
          dropped, sh->added, sh->saved);
    return YES;
}
// Flush one dirty shard. Caller holds cache_mu. Exact failure stage logged.
static void flush_shard_locked(int i) {
    cache_shard *sh = &shards[i];
    if (!sh->archive || sh->added == sh->saved) return;
    NSString *file = shard_file(i);
    NSString *temp = [cache_dir stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"pipelines-%d.pending", i]];
    struct statvfs space; NSError *error = nil;
    uint64_t free_bytes = 0;
    const char *stage = "space";
    BOOL ok = !statvfs(cache_dir.fileSystemRepresentation, &space);
    if (ok) free_bytes = (uint64_t)space.f_bavail * space.f_frsize;
    ok = ok && free_bytes > CACHE_RESERVE_BYTES;
    if (ok) { stage = "serialize"; ok = [sh->archive serializeToURL:[NSURL fileURLWithPath:temp] error:&error]; }
    if (!ok && !strcmp(stage, "serialize")) {
        // Poison in the pending segment: quarantine it individually and
        // retry the flush once with the rebuilt archive. Only if the
        // rebuild itself fails does write_failed latch (below).
        PCLOG("persistence failed shard=%d stage=serialize added=%llu pending=%lu free=%lluMB: %s; archive quarantine rebuild",
              i, sh->added, (unsigned long)sh->pending.count, free_bytes >> 20,
              error ? error.localizedDescription.UTF8String : "-");
        error = nil;
        if (quarantine_rebuild_locked(i, temp)) {
            ok = [sh->archive serializeToURL:[NSURL fileURLWithPath:temp] error:&error];
            if (ok) stage = "serialize-after-quarantine";
        }
    }
    NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:temp error:nil];
    uint64_t bytes = attr ? [attr fileSize] : 0;
    if (ok && (!bytes || bytes > CACHE_MAX_BYTES)) { stage = "size-cap"; ok = NO; }
    if (ok) {
        stage = "fsync";
        int fd = open(temp.fileSystemRepresentation, O_RDONLY);
        ok = fd >= 0 && fsync(fd) == 0;
        if (fd >= 0) close(fd);
    }
    if (ok) { stage = "rename"; ok = rename(temp.fileSystemRepresentation, file.fileSystemRepresentation) == 0; }
    if (ok) {
        sh->saved = sh->added;
        [sh->pending removeAllObjects];   // segment persisted; release descriptors
        int fd = open(cache_dir.fileSystemRepresentation, O_RDONLY);
        if (fd >= 0) { fsync(fd); close(fd); }
        PCLOG("saved shard=%d added=%llu bytes=%llu free=%lluMB flush_failures=%d quarantined=%llu",
              i, sh->saved, bytes, free_bytes >> 20, flush_failures,
              quarantined_total);
    } else {
        // Non-serialize failure (space/size/fsync/rename) or quarantine
        // rebuild failure: keep the previous file, reset only this
        // shard, latch write_failed so the bake checkpoint invalidates
        // honestly instead of skipping on an unpersisted archive.
        sh->write_failed = 1; flush_failures++;
        PCLOG("persistence failed shard=%d stage=%s (#%d) added=%llu bytes=%llu cap=%lluMB free=%lluMB reserve=%lluMB quarantined=%llu: %s; previous shard file retained, shard reset",
              i, stage, flush_failures, sh->added, bytes,
              CACHE_MAX_BYTES >> 20, free_bytes >> 20, CACHE_RESERVE_BYTES >> 20,
              quarantined_total,
              error ? error.localizedDescription.UTF8String : "no NSError (space/size/fsync/rename check)");
        sh->archive = archive_from_file_locked(i);
        sh->added = 0; sh->saved = 0; sh->loaded = 0;
        [sh->pending removeAllObjects];
        if (!sh->archive) PCLOG("shard %d archive reset failed", i);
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
            PCLOG("saved total added=%llu saved=%llu hits=%llu misses=%llu bypassed=%llu write_failed=%d quarantined=%llu",
                  stats.added, stats.saved, stats.hits, stats.misses,
                  stats.bypassed, stats.write_failed, stats.quarantined);
        // Retain at most the current and most recent previous identity. Only
        // our fixed archive/temp filenames in hash-named directories qualify.
        NSString *parent = cache_dir.stringByDeletingLastPathComponent;
        NSMutableArray<NSString *> *old = [NSMutableArray array];
        NSCharacterSet *nonhex = [[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"] invertedSet];
        for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:parent error:nil])
            if (name.length == 64 && [name rangeOfCharacterFromSet:nonhex].location == NSNotFound && ![name isEqual:cache_dir.lastPathComponent]) [old addObject:[parent stringByAppendingPathComponent:name]];
        [old sortUsingComparator:^NSComparisonResult(NSString *a, NSString *b) {
            NSDate *da = [[NSFileManager.defaultManager attributesOfItemAtPath:[a stringByAppendingPathComponent:@"pipelines-0.metalarc"] error:nil] fileModificationDate] ?: NSDate.distantPast;
            NSDate *db = [[NSFileManager.defaultManager attributesOfItemAtPath:[b stringByAppendingPathComponent:@"pipelines-0.metalarc"] error:nil] fileModificationDate] ?: NSDate.distantPast;
            return [db compare:da];
        }];
        for (NSUInteger i = 1; i < old.count; ++i) {
            for (int s = 0; s < CACHE_SHARDS; s++)
                for (NSString *fmt in @[@"pipelines-%d.metalarc", @"pipelines-%d.pending"])
                    [NSFileManager.defaultManager removeItemAtPath:
                        [old[i] stringByAppendingPathComponent:[NSString stringWithFormat:fmt, s]] error:nil];
            [NSFileManager.defaultManager removeItemAtPath:[old[i] stringByAppendingPathComponent:@"pipelines.metalarc"] error:nil];
            rmdir(old[i].fileSystemRepresentation); // Never recursively delete unknown content.
        }
        pthread_mutex_unlock(&cache_mu);
    }
}
void nvn_cache_flush_async(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ nvn_cache_flush(); });
}
