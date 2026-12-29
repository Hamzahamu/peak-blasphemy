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
    int loaded, write_failed, disabled;
} nvn_cache_status;
void nvn_cache_snapshot(nvn_cache_status *out);
const char *nvn_cache_abi(void);   // CACHE_ABI, folded into bake identity
void nvn_cache_flush(void); // Worker-thread only; atomic replacement preserves the last good file.
void nvn_cache_flush_async(void);
#if defined(DM_CLASSIC_SHELF_LIFECYCLE)
int nvn_cache_stop_for_shell(uint64_t timeout_ns);
#endif
#ifdef __OBJC__
#import <Metal/Metal.h>
id<MTLRenderPipelineState> nvn_cached_render(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, NSError **error);
id<MTLRenderPipelineState> nvn_cached_render_specialized(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, int specialized, NSError **error);
id<MTLComputePipelineState> nvn_cached_compute(id<MTLDevice> device, id<MTLFunction> function, NSError **error);
#endif
