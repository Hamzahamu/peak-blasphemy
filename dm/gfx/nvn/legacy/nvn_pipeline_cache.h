// Traditional Metal binary archives. No Metal 4 APIs or game-state serialization.
#pragma once
#include <stdint.h>
typedef struct {
    uint64_t hits, misses, bypassed, added, saved;
    // Pipelines proven poison at serialize time and quarantined
    // individually (test5: 78 serialize failures poisoned every shard).
    // Quarantined pipelines still compile/draw, just unarchived; they
    // do not latch write_failed and do not invalidate the checkpoint.
    uint64_t quarantined;
    // Bulk-quarantine skips (test6): write-mask-none class + proven
    // poison pairs, skipped before archive add with no serialize-retry.
    // Counted honest missing; never latch write_failed/checkpoint.
    uint64_t bulk_skipped;
    // Pipelines dropped by a shard flush failure (poison bisect or
    // transient IO): counted honest missing, checkpoint kept, never a
    // whole-set rebake (test6b: one shard write_failed invalidated all).
    uint64_t archive_missing;
    int loaded, loaded_shards, write_failed, disabled;
} nvn_cache_status;
void nvn_cache_snapshot(nvn_cache_status *out);
const char *nvn_cache_abi(void);   // CACHE_ABI label only; stable-archive identity never folds it in
void nvn_cache_flush(void); // Worker-thread only; atomic replacement preserves the last good file.
void nvn_cache_flush_async(void);
#if defined(DM_CLASSIC_SHELF_LIFECYCLE)
int nvn_cache_stop_for_shell(uint64_t timeout_ns);
#endif
#ifdef __OBJC__
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
// Pair labels (vs/fs) dropped by a transient flush failure this run:
// dm_bake removes exactly those P: rows so the next launch retries
// only the missing pipelines, never the whole set. Poison/quarantine
// drops are permanent honest missing and are not listed here.
NSArray<NSString *> *nvn_cache_retry_labels(void);
// Force archive load (adopt + open shards) before any storage check.
// Test8: snapshot before first pipeline lookup read loaded=0 and the
// bake discarded 8708 stored pipeline records, then loaded_shards=8.
void nvn_cache_ensure_loaded(id<MTLDevice> device);
id<MTLRenderPipelineState> nvn_cached_render(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, NSError **error);
id<MTLRenderPipelineState> nvn_cached_render_specialized(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, int specialized, NSError **error);
id<MTLComputePipelineState> nvn_cached_compute(id<MTLDevice> device, id<MTLFunction> function, NSError **error);
#endif
