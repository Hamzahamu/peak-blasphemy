// dm_peak_log.inc — peak blasphemy advanced logs. Included by the
// classic-engine overlay in nvn_mtl_legacy.inc just before mtl_set_frame
// (bp_now / g_dev / MLOG are already declared there). Cheap aggregates
// only: one timestamp + ring store per frame, one summary line per 300
// frames from mtl_mem_stat, spike lines capped at 1/s, input edges are
// logged by DmGamepad ([peak-input], capped 300). DM_PEAK_LOG=0 turns all
// of it off (one cached getenv check per frame).
//
// [peak] frame= fps= ft_ms p50/p95/max spikes>50ms footprint/avail/gpu MB
//      thermal bc_tex_mb archive hit/miss/added deltas input
//      samples/presses/camera_drags deltas draws delta
//      cond_skip/cond_draw (conditional-render blocks) prim_fail
// [peak-spike] frame= ft_ms= (max 1/s)
// [peak-black] first pipeline failure vs first gameplay frame timestamps,
//      conditional-render summary. No brightness/gamma faking anywhere.

static uint64_t g_stat_draw, g_stat_pass;   // tentative; defined below

__attribute__((weak)) extern volatile uint64_t dm_peak_input_samples;
__attribute__((weak)) extern volatile uint64_t dm_peak_input_presses;
__attribute__((weak)) extern volatile uint64_t dm_peak_cam_drags;

static int dm_peak_ramlog_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_PEAK_RAMLOG"); on = !(e && !strcmp(e, "0")); }
    return on;
}
// Render-target tag set: textures actually used as pass attachments
// (overlay hook at attach sites), never the usage bit (tex_desc gives
// RenderTarget usage to almost every ordinary texture; test3 watcher
// rt_or_swapchain=495MB swallowed asset textures). Pointer-identity set,
// no retain: a dead pointer can only over-tag a recycled address, which
// the [peak-ram] largest-items list makes visible. Observe only.
static void *g_pk_rt_set_raw;   // void*: ARC forbids modifying an externally-retained CF global
static pthread_mutex_t g_pk_rt_mu = PTHREAD_MUTEX_INITIALIZER;
static void dm_peak_rt_note(id<MTLTexture> mt) {
    if (!mt || !dm_peak_ramlog_on()) return;
    id<MTLTexture> root = mt;   // ARC: parameter is externally-retained, cannot reassign
    while (root.parentTexture) root = root.parentTexture;
    pthread_mutex_lock(&g_pk_rt_mu);
    if (!g_pk_rt_set_raw) g_pk_rt_set_raw = (void *)CFSetCreateMutable(NULL, 0, NULL);
    CFMutableSetRef rt_set = (CFMutableSetRef)g_pk_rt_set_raw;
    if (CFSetGetCount(rt_set) > 8192) CFSetRemoveAllValues(rt_set);
    CFSetAddValue(rt_set, (__bridge const void *)root);
    pthread_mutex_unlock(&g_pk_rt_mu);
}
// True when this texture (or its parent root) has actually been used as
// a pass attachment. Texcache uses it as an evict/registration guard: a
// hash-proven asset that later becomes a render target must never be
// evicted back to its asset bytes. Observe-only set, same as the note.
static int dm_peak_rt_tagged(id<MTLTexture> mt) {
    if (!mt) return 0;
    id<MTLTexture> root = mt;
    while (root.parentTexture) root = root.parentTexture;
    pthread_mutex_lock(&g_pk_rt_mu);
    int r = g_pk_rt_set_raw &&
        CFSetContainsValue((CFMutableSetRef)g_pk_rt_set_raw,
                           (__bridge const void *)root);
    pthread_mutex_unlock(&g_pk_rt_mu);
    return r;
}
static int dm_peak_log_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_PEAK_LOG"); on = !(e && !strcmp(e, "0")); }
    return on;
}
#define PK_FT_RING 300
static uint32_t pk_ft_us[PK_FT_RING];
static uint64_t pk_last_frame_ns, pk_frame_seen;
static uint64_t pk_spikes, pk_last_spike_log_ns;
static uint64_t pk_prev_draw, pk_prev_hit, pk_prev_miss, pk_prev_added;
static uint64_t pk_prev_samples, pk_prev_presses, pk_prev_drags;
static uint64_t pk_first_fail_ns, pk_first_gameplay_ns, pk_prim_fails;
static uint64_t pk_cond_unknown;   // pk_cond_skip/draw declared at the mtl_set_frame hook
static uint64_t pk_prev_cond_skip, pk_prev_cond_draw;
static uint64_t pk_prev_pkg_uploads;
static int pk_draw_regime = -1;

// ---- breadcrumb ring: last 64 events, flushed on low avail / memory
// warning / exception. Cheap: rare events only, one short mutex. ----
#include <stdarg.h>
#define PK_CRUMB_N 64
static struct { uint64_t t_ns; char msg[112]; } pk_crumbs[PK_CRUMB_N];
static unsigned pk_crumb_head;   // next slot to write
static pthread_mutex_t pk_crumb_mu = PTHREAD_MUTEX_INITIALIZER;
void dm_peak_crumb(const char *fmt, ...) {
    char buf[112]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    pthread_mutex_lock(&pk_crumb_mu);
    pk_crumbs[pk_crumb_head].t_ns = bp_now();
    snprintf(pk_crumbs[pk_crumb_head].msg, sizeof pk_crumbs[0].msg, "%s", buf);
    pk_crumb_head = (pk_crumb_head + 1) % PK_CRUMB_N;
    pthread_mutex_unlock(&pk_crumb_mu);
}
static void pk_crumb_dump_locked(const char *reason, unsigned limit) {
    fprintf(stderr, "[peak-crumb] dump reason=%s t=%.3fs\n", reason,
            (bp_now() - g_bp_t0) / 1e9);
    unsigned shown = 0;
    for (unsigned i = 0; i < PK_CRUMB_N; i++) {
        unsigned idx = (pk_crumb_head + i) % PK_CRUMB_N;
        if (!pk_crumbs[idx].t_ns) continue;
        if (limit && PK_CRUMB_N - i > limit && shown == 0) {
            // skip oldest beyond limit: count valid first pass is overkill;
            // ring is dense once wrapped, sparse only at start.
            unsigned valid = 0;
            for (unsigned j = 0; j < PK_CRUMB_N; j++) if (pk_crumbs[j].t_ns) valid++;
            if (valid > limit && i < valid - limit) continue;
        }
        fprintf(stderr, "[peak-crumb] t=%.3fs %s\n",
                (pk_crumbs[idx].t_ns - g_bp_t0) / 1e9, pk_crumbs[idx].msg);
        shown++;
    }
    fflush(stderr);
}
void dm_peak_breadcrumb_dump(const char *reason) {
    pthread_mutex_lock(&pk_crumb_mu);
    pk_crumb_dump_locked(reason ?: "-", 0);
    pthread_mutex_unlock(&pk_crumb_mu);
}
static uint64_t pk_avail_mb(void) {
#if TARGET_OS_IPHONE
    return (uint64_t)(os_proc_available_memory() >> 20);
#else
    return 0;
#endif
}
static uint64_t pk_sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

static void dm_peak_black_note(const char *what, const char *detail) {
    if (!dm_peak_log_on()) return;
    uint64_t now = bp_now();
    if (!pk_first_fail_ns) {
        pk_first_fail_ns = now;
        MLOG("[peak-black] first failure t=%.3fs %s %s first_gameplay=%s",
             (now - g_bp_t0) / 1e9, what, detail ?: "-",
             pk_first_gameplay_ns ? "already seen" : "not yet");
    }
    pk_prim_fails++;
    dm_peak_crumb("pipeline failure %s %.60s", what, detail ?: "-");
}
// Called from OP_RENDER_COND replay (overlay hook).
static void dm_peak_cond_note(int would_skip, int known) {
    if (!known) pk_cond_unknown++;
    else if (would_skip) pk_cond_skip++;
    else pk_cond_draw++;
}
static int pk_cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static uint64_t pk_footprint_mb(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS)
        return 0;
    return info.phys_footprint >> 20;
}
// ---- RAM guard: purge only reclaimable caches that exist in code.
// Ghost table (dead-serial textures, ring of NGHOST=512, oldest evicted
// on insert in tex_put): pressure purge drops all but the newest 1
// (test5: ghost=36MB/4 constant, keep-64 purged 0 in 25/25 purges),
// same obj_drop the ring eviction uses, under g_smu as tex_put does.
// A purged ghost that resolves again recreates through the normal path;
// purge count + bytes are logged so a recreate stall is visible.
// Deferred releases:
// defer_drain() only frees fence-completed objects, as submission
// begin already does. No shader/texture-quality/gameplay change; the
// shader cache and CPU decode cache have no safe purge owner here
// (programs hold shader pointers; decode cache is upload-owner
// serialized), so they are logged, never cleared blind.
// Ghost purge keep-newest-1, shared by pressure purge and the test13
// plateau guard. Same obj_drop + g_smu discipline as tex_put ring eviction.
static unsigned dm_peak_ghost_purge(uint64_t *bytes_out, unsigned *n0, unsigned *n1) {
    unsigned purged = 0; uint64_t bytes = 0;
    pthread_mutex_lock(&g_smu);
    if (n0) *n0 = g_ghost.n;
    for (unsigned i = 0; i + 1 < NGHOST; i++) {
        unsigned idx = (g_ghost_next + i) % NGHOST;
        uint64_t serial = g_ghost_ring[idx];
        if (!serial) continue;
        id ev = hm_get_id(&g_ghost, &serial);
        if (ev) {
            id<MTLTexture> gt = [ev isKindOfClass:[NvPkg class]]
                ? ((NvPkg *)ev)->tex : (id<MTLTexture>)ev;
            if (gt && [gt conformsToProtocol:@protocol(MTLTexture)])
                bytes += gt.allocatedSize;
            obj_drop(ev);
        }
        hm_del_id(&g_ghost, &serial);
        g_ghost_ring[idx] = 0; purged++;
    }
    if (purged) g_ser_gen++;
    if (n1) *n1 = g_ghost.n;
    pthread_mutex_unlock(&g_smu);
    if (bytes_out) *bytes_out = bytes;
    return purged;
}
static uint64_t pk_last_purge_ns;
static void dm_peak_pressure_purge(const char *reason, int force) {
    uint64_t now = bp_now();
    if (!force && pk_last_purge_ns && now - pk_last_purge_ns < 5000000000ull) return;
    if (force && pk_last_purge_ns && now - pk_last_purge_ns < 2000000000ull) return;
    pk_last_purge_ns = now;
    uint64_t fp0 = pk_footprint_mb(), av0 = pk_avail_mb();
    pthread_mutex_lock(&g_deferred_mu);
    unsigned long def0 = (unsigned long)(g_deferred ? g_deferred.count : 0);
    pthread_mutex_unlock(&g_deferred_mu);
    unsigned ghost0 = 0, ghost1 = 0;
    uint64_t ghost_purged_bytes = 0;
    unsigned purged = dm_peak_ghost_purge(&ghost_purged_bytes, &ghost0, &ghost1);
    defer_drain();
    // Real reclaimable bytes (audit §9): evict cache-proven resident
    // textures to 50% of cap on low avail, 25% on memory warning; drop
    // re-upload spares and idle upload staging slots. Guest-owned live
    // textures are never touched here.
    dm_texcache_pressure(force ? 25 : 50);
    uint64_t spare_bytes = dm_texcache_spare_trim();
    uint64_t staging_bytes = dm_texcache_staging_trim();
    if (spare_bytes || staging_bytes)
        MLOG("[peak-pressure] spare_trim=%lluMB staging_trim=%lluMB",
             (unsigned long long)(spare_bytes >> 20),
             (unsigned long long)(staging_bytes >> 20));
    pthread_mutex_lock(&g_deferred_mu);
    unsigned long def1 = (unsigned long)(g_deferred ? g_deferred.count : 0);
    pthread_mutex_unlock(&g_deferred_mu);
    MLOG("[peak-pressure] t=%.3fs purge reason=%s footprint=%llu->%lluMB avail=%llu->%lluMB "
         "ghost=%u->%u purged=%u ghost_purged=%lluMB ghost_keep=1 deferred=%lu->%lu",
         (now - g_bp_t0) / 1e9, reason, (unsigned long long)fp0,
         (unsigned long long)pk_footprint_mb(), (unsigned long long)av0,
         (unsigned long long)pk_avail_mb(), ghost0, ghost1, purged,
         (unsigned long long)(ghost_purged_bytes >> 20), def0, def1);
    dm_peak_crumb("pressure purge %s ghost %u->%u avail %lluMB", reason,
                  ghost0, ghost1, (unsigned long long)pk_avail_mb());
    fflush(stderr);
}
void dm_peak_memory_warning(void) {
    MLOG("[peak-pressure] t=%.3fs memory warning avail=%lluMB footprint=%lluMB gpu=%lluMB draws=%llu",
         (bp_now() - g_bp_t0) / 1e9, (unsigned long long)pk_avail_mb(),
         (unsigned long long)pk_footprint_mb(),
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (unsigned long long)g_stat_draw);
    dm_peak_crumb("memory warning avail %lluMB", (unsigned long long)pk_avail_mb());
    dm_peak_pressure_purge("memory-warning", 1);
    dm_peak_breadcrumb_dump("memory-warning");
}
// BC/ASTC resident texture MB from the residency set (root textures
// only, views canonicalised). Runs once per 300 frames.
static uint64_t pk_bc_tex_mb(void) {
    uint64_t bytes = 0;
    @autoreleasepool {
        pthread_mutex_lock(&g_res_mu);
        NSArray *roots = g_res_objects ? g_res_objects.allObjects : @[];
        pthread_mutex_unlock(&g_res_mu);
        CFMutableSetRef seen = CFSetCreateMutable(NULL, 0, NULL);
        for (id<MTLResource> r in roots) {
            if (![r conformsToProtocol:@protocol(MTLTexture)]) continue;
            id<MTLTexture> mt = (id<MTLTexture>)r;
            while (mt.parentTexture) mt = mt.parentTexture;
            if (mt.buffer) continue;
            const void *key = (__bridge const void *)mt;
            if (CFSetContainsValue(seen, key)) continue;
            CFSetAddValue(seen, key);
            MTLPixelFormat f = mt.pixelFormat;
            int bc = f >= (MTLPixelFormat)DM_MTL_BC1 && f <= (MTLPixelFormat)DM_MTL_BC7_SRGB;
            int astc = f == (MTLPixelFormat)DM_MTL_ASTC4 || f == (MTLPixelFormat)DM_MTL_ASTC4_SRGB;
            if (bc || astc) bytes += mt.allocatedSize;
        }
        CFRelease(seen);
    }
    return bytes >> 20;
}
// Per-frame hook (mtl_set_frame overlay): frame time + spike + the
// first-gameplay-frame mark (first frame with a real draw count).
static void dm_peak_log_frame(uint64_t frame) {
    if (!dm_peak_log_on()) return;
    uint64_t now = bp_now();
    if (pk_last_frame_ns && frame > pk_frame_seen) {
        uint64_t dt = now - pk_last_frame_ns;
        if (dt < 2000000000ull) {   // ignore background gaps
            pk_ft_us[frame % PK_FT_RING] = (uint32_t)(dt / 1000);
            if (dt > 50000000ull) {
                pk_spikes++;
                if (now - pk_last_spike_log_ns >= 1000000000ull) {
                    pk_last_spike_log_ns = now;
                    MLOG("[peak-spike] t=%.3fs frame=%llu ft=%.1fms draws=%llu footprint=%lluMB avail=%lluMB",
                         (now - g_bp_t0) / 1e9,
                         (unsigned long long)frame, dt / 1e6,
                         (unsigned long long)g_stat_draw,
                         (unsigned long long)pk_footprint_mb(),
                         (unsigned long long)pk_avail_mb());
                    dm_peak_crumb("spike frame %llu ft %.0fms avail %lluMB",
                                  (unsigned long long)frame, dt / 1e6,
                                  (unsigned long long)pk_avail_mb());
                }
            }
        }
    }
    pk_last_frame_ns = now; pk_frame_seen = frame;
    // Low-avail heartbeat: every 60 frames while avail <200MB (test1
    // died with avail 41-43MB and no line in the final ~200 frames).
    if (frame && frame % 60 == 0) {
        uint64_t avail = pk_avail_mb();
        if (avail && avail < 200) {
            nvn_cache_status hcs; nvn_cache_snapshot(&hcs);
            MLOG("[peak-heart] t=%.3fs frame=%llu footprint=%lluMB avail=%lluMB gpu=%lluMB "
                 "draws=%llu archive added=%llu saved=%llu write_failed=%d",
                 (now - g_bp_t0) / 1e9, (unsigned long long)frame,
                 (unsigned long long)pk_footprint_mb(),
                 (unsigned long long)avail,
                 (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
                 (unsigned long long)g_stat_draw, hcs.added, hcs.saved,
                 hcs.write_failed);
            fflush(stderr);
            if (avail < 150) dm_peak_pressure_purge("avail<150MB", 0);
        }
    }
    if (!pk_first_gameplay_ns && g_stat_draw > 200) {
        pk_first_gameplay_ns = now;
        MLOG("[peak-black] first gameplay frame=%llu t=%.3fs draws=%llu first_failure=%s",
             (unsigned long long)frame, (now - g_bp_t0) / 1e9,
             (unsigned long long)g_stat_draw,
             pk_first_fail_ns ? "before gameplay" : "none yet");
        dm_peak_crumb("first gameplay frame %llu", (unsigned long long)frame);
    }
}
// Per-300-frames summary (mtl_mem_stat overlay hook, before its own
// low-frequency early return).
static void dm_peak_log_stat(unsigned long long frame, unsigned long long rss_mb) {
    if (!dm_peak_log_on()) return;
    uint32_t sorted[PK_FT_RING]; int n = 0;
    for (int i = 0; i < PK_FT_RING; i++) if (pk_ft_us[i]) sorted[n++] = pk_ft_us[i];
    qsort(sorted, n, sizeof *sorted, pk_cmp_u32);
    double p50 = n ? sorted[n / 2] / 1000.0 : 0;
    double p95 = n ? sorted[(n * 95) / 100] / 1000.0 : 0;
    double mx = n ? sorted[n - 1] / 1000.0 : 0;
    double fps = p50 > 0 ? 1000.0 / p50 : 0;
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    uint64_t samples = &dm_peak_input_samples ? dm_peak_input_samples : 0;
    uint64_t presses = &dm_peak_input_presses ? dm_peak_input_presses : 0;
    uint64_t drags = &dm_peak_cam_drags ? dm_peak_cam_drags : 0;
    pthread_mutex_lock(&g_smu); unsigned pk_ghost = g_ghost.n; pthread_mutex_unlock(&g_smu);
    pthread_mutex_lock(&g_deferred_mu);
    unsigned long pk_def = (unsigned long)(g_deferred ? g_deferred.count : 0);
    pthread_mutex_unlock(&g_deferred_mu);
    uint64_t pk_ddraws = pk_sat_sub(g_stat_draw, pk_prev_draw);
    int regime = pk_ddraws < 3000 ? 0 : pk_ddraws < 9000 ? 1 : 2;
    if (pk_draw_regime >= 0 && regime != pk_draw_regime)
        dm_peak_crumb("draw regime %d->%d ddraws %llu frame %llu",
                      pk_draw_regime, regime, (unsigned long long)pk_ddraws, frame);
    pk_draw_regime = regime;
    if (cs.added != pk_prev_added || cs.misses != pk_prev_miss)
        dm_peak_crumb("archive dmiss %llu dadded %llu saved %llu write_failed %d frame %llu",
                      (unsigned long long)pk_sat_sub(cs.misses, pk_prev_miss),
                      (unsigned long long)pk_sat_sub(cs.added, pk_prev_added),
                      cs.saved, cs.write_failed, frame);
    if (g_pkg_uploads != pk_prev_pkg_uploads)
        dm_peak_crumb("texture first-uploads +%llu total %llu frame %llu",
                      (unsigned long long)pk_sat_sub(g_pkg_uploads, pk_prev_pkg_uploads),
                      (unsigned long long)g_pkg_uploads, frame);
    pk_prev_pkg_uploads = g_pkg_uploads;
    MLOG("[peak] t=%.3fs frame=%llu fps=%.1f ft_ms p50=%.2f p95=%.2f max=%.2f spikes50=%llu "
         "footprint=%lluMB rss=%lluMB avail=%lluMB gpu=%lluMB thermal=%ld bc_tex=%lluMB "
         "archive dhit=%llu dmiss=%llu dadded=%llu saved=%llu write_failed=%d bypassed=%llu "
         "ghost=%u deferred=%lu input dsamples=%llu dpress=%llu dcamera=%llu "
         "draws=%llu ddraws=%llu cond dskip=%llu ddraw=%llu unknown=%llu prim_fail=%llu",
         (bp_now() - g_bp_t0) / 1e9,
         frame, fps, p50, p95, mx, (unsigned long long)pk_spikes,
         (unsigned long long)pk_footprint_mb(), rss_mb, avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (long)NSProcessInfo.processInfo.thermalState,
         (unsigned long long)pk_bc_tex_mb(),
         (unsigned long long)pk_sat_sub(cs.hits, pk_prev_hit),
         (unsigned long long)pk_sat_sub(cs.misses, pk_prev_miss),
         (unsigned long long)pk_sat_sub(cs.added, pk_prev_added),
         cs.saved, cs.write_failed, cs.bypassed, pk_ghost, pk_def,
         (unsigned long long)(samples - pk_prev_samples),
         (unsigned long long)(presses - pk_prev_presses),
         (unsigned long long)(drags - pk_prev_drags),
         (unsigned long long)g_stat_draw,
         (unsigned long long)pk_ddraws,
         (unsigned long long)(pk_cond_skip - pk_prev_cond_skip),
         (unsigned long long)(pk_cond_draw - pk_prev_cond_draw),
         (unsigned long long)pk_cond_unknown,
         (unsigned long long)pk_prim_fails);
    dm_texcache_periodic();      // cap enforcement between creations (audit §1 hole)
    // Test13 plateau guard, ghost side: every 10th stat (~3000 frames)
    // drop dead-serial ghosts (keep newest 1), re-upload spares and idle
    // staging before they accumulate area by area. Same helpers as the
    // pressure purge, no texcache-to-50% here (that is pressure-only).
    // Guest file pages need no advice: already out of footprint, kernel
    // evicts clean pages; MADV_DONTNEED would zero live guest memory.
    {
        static unsigned pk_stat_n;
        static int plateau_on = -1;
        if (plateau_on < 0) { const char *e = getenv("DM_PEAK_PLATEAU"); plateau_on = !(e && !strcmp(e, "0")); }
        if (plateau_on && (++pk_stat_n % 10) == 0) {
            uint64_t gb = 0; unsigned g0 = 0, g1 = 0;
            unsigned purged = dm_peak_ghost_purge(&gb, &g0, &g1);
            defer_drain();
            uint64_t spare_b = dm_texcache_spare_trim();
            uint64_t staging_b = dm_texcache_staging_trim();
            if (purged || spare_b || staging_b)
                MLOG("[peak-plateau] ghost %u->%u purged=%u ghost_bytes=%lluMB spare_trim=%lluMB staging_trim=%lluMB footprint=%lluMB avail=%lluMB",
                     g0, g1, purged, (unsigned long long)(gb >> 20),
                     (unsigned long long)(spare_b >> 20),
                     (unsigned long long)(staging_b >> 20),
                     (unsigned long long)pk_footprint_mb(),
                     (unsigned long long)pk_avail_mb());
        }
    }
    dm_peak_watch_stat(frame);   // [peak-watch] named GPU slices + texcache counters (observe only)
    pk_prev_hit = cs.hits; pk_prev_miss = cs.misses; pk_prev_added = cs.added;
    pk_prev_samples = samples; pk_prev_presses = presses; pk_prev_drags = drags;
    pk_prev_draw = g_stat_draw;
    pk_prev_cond_skip = pk_cond_skip; pk_prev_cond_draw = pk_cond_draw;
    if (avail && avail < 200) {
        pthread_mutex_lock(&pk_crumb_mu);
        pk_crumb_dump_locked("low-avail stat", 24);
        pthread_mutex_unlock(&pk_crumb_mu);
    }
    fflush(stderr);
}
