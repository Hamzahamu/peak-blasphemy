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
// Test3 defect: bake archive hits=5485 misses=7605 added=0 saved=0
// write_failed=1, checkpoint invalidated, whole set rebaked next launch.
// The single-archive flush failed at bake size (8,708 canonical + warm +
// compute) while a 263-pipeline runtime archive saved fine, and the failure
// reset added=saved=0 with no stage/size/free-space logged. This copy shards
// the archive 8 ways by function-name hash (each shard own file and size
// cap, reset only the failing shard) and logs the exact failure stage,
// serialized bytes and free space. Eligibility rules are unchanged:
// fragment/vertex-less descriptors are never archived, specialized
// functions bypass on pre-iOS18, a cache failure never changes a descriptor.
#define PCLOG(...) do { fprintf(stderr, "[pipeline-cache] " __VA_ARGS__); fputc('\n', stderr); } while (0)
// Bump only when descriptor generation or utility shader semantics change.
#define CACHE_ABI "nvn-ios17-pso-11"   // pso-11: stage-guarded, round-robin shards (test4: name-hash put all main0 pipelines in 2 shards, serialize poisoned)
#define CACHE_SHARDS 8
#define CACHE_MAX_BYTES (256ull << 20)        // per shard
#define CACHE_RESERVE_BYTES (128ull << 20)    // free-space floor, not cap+reserve
static pthread_mutex_t cache_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    id<MTLBinaryArchive> archive;
    uint64_t added, saved;
    int loaded, write_failed;
} cache_shard;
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
    BOOL eligible = archive && desc.vertexFunction && desc.fragmentFunction && desc.vertexFunction.functionType == MTLFunctionTypeVertex && desc.fragmentFunction.functionType == MTLFunctionTypeFragment && can_archive(desc.vertexFunction) && can_archive(desc.fragmentFunction);
    if (archive && (!desc.vertexFunction || !desc.fragmentFunction) && fragmentless_logged < 4) {
        fragmentless_logged++;
        PCLOG("fragment/vertex-less render descriptor not archived (depth-only/TF): vertex=%d fragment=%d rasterization=%d", !!desc.vertexFunction, !!desc.fragmentFunction, (int)desc.rasterizationEnabled);
    }
    if (specialized) {
        if (@available(iOS 18.0, macOS 15.0, *)) { /* Device serialization supported. */ }
        else eligible = NO;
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
            shards[shard].added++; aggregate_locked(); schedule_save_locked();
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
    BOOL eligible = archive && function.functionType == MTLFunctionTypeKernel && can_archive(function);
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
            shards[shard].added++; aggregate_locked(); schedule_save_locked();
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
        int fd = open(cache_dir.fileSystemRepresentation, O_RDONLY);
        if (fd >= 0) { fsync(fd); close(fd); }
        PCLOG("saved shard=%d added=%llu bytes=%llu free=%lluMB flush_failures=%d%s",
              i, sh->saved, bytes, free_bytes >> 20, flush_failures,
              flush_failures ? " (recovered after reset)" : "");
    } else {
        // Never poison persistence for the whole process and never lose the
        // other shards: keep this shard's previous file, reset only this
        // shard's in-memory archive so later pipelines persist.
        // write_failed stays set this process so the bake checkpoint is
        // invalidated and rebaked next launch (honest, not silent).
        sh->write_failed = 1; flush_failures++;
        PCLOG("persistence failed shard=%d stage=%s (#%d) added=%llu bytes=%llu cap=%lluMB free=%lluMB reserve=%lluMB: %s; previous shard file retained, shard reset",
              i, stage, flush_failures, sh->added, bytes,
              CACHE_MAX_BYTES >> 20, free_bytes >> 20, CACHE_RESERVE_BYTES >> 20,
              error ? error.localizedDescription.UTF8String : "no NSError (space/size/fsync/rename check)");
        NSError *reset_error = nil;
        sh->archive = cache_device ? [cache_device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&reset_error] : nil;
        sh->added = 0; sh->saved = 0; sh->loaded = 0;
        if (!sh->archive) PCLOG("shard %d archive reset failed: %s", i,
                                reset_error.localizedDescription.UTF8String);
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
            PCLOG("saved total added=%llu saved=%llu hits=%llu misses=%llu bypassed=%llu write_failed=%d",
                  stats.added, stats.saved, stats.hits, stats.misses,
                  stats.bypassed, stats.write_failed);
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
