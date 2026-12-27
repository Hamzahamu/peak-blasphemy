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
                    MLOG("[peak-spike] frame=%llu ft=%.1fms draws=%llu footprint=%lluMB",
                         (unsigned long long)frame, dt / 1e6,
                         (unsigned long long)g_stat_draw,
                         (unsigned long long)pk_footprint_mb());
                }
            }
        }
    }
    pk_last_frame_ns = now; pk_frame_seen = frame;
    if (!pk_first_gameplay_ns && g_stat_draw > 200) {
        pk_first_gameplay_ns = now;
        MLOG("[peak-black] first gameplay frame=%llu t=%.3fs draws=%llu first_failure=%s",
             (unsigned long long)frame, (now - g_bp_t0) / 1e9,
             (unsigned long long)g_stat_draw,
             pk_first_fail_ns ? "before gameplay" : "none yet");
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
    MLOG("[peak] frame=%llu fps=%.1f ft_ms p50=%.2f p95=%.2f max=%.2f spikes50=%llu "
         "footprint=%lluMB rss=%lluMB avail=%lluMB gpu=%lluMB thermal=%ld bc_tex=%lluMB "
         "archive dhit=%llu dmiss=%llu dadded=%llu input dsamples=%llu dpress=%llu dcamera=%llu "
         "draws=%llu ddraws=%llu cond dskip=%llu ddraw=%llu unknown=%llu prim_fail=%llu",
         frame, fps, p50, p95, mx, (unsigned long long)pk_spikes,
         (unsigned long long)pk_footprint_mb(), rss_mb, avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (long)NSProcessInfo.processInfo.thermalState,
         (unsigned long long)pk_bc_tex_mb(),
         (unsigned long long)(cs.hits - pk_prev_hit),
         (unsigned long long)(cs.misses - pk_prev_miss),
         (unsigned long long)(cs.added - pk_prev_added),
         (unsigned long long)(samples - pk_prev_samples),
         (unsigned long long)(presses - pk_prev_presses),
         (unsigned long long)(drags - pk_prev_drags),
         (unsigned long long)g_stat_draw,
         (unsigned long long)(g_stat_draw - pk_prev_draw),
         (unsigned long long)(pk_cond_skip - pk_prev_cond_skip),
         (unsigned long long)(pk_cond_draw - pk_prev_cond_draw),
         (unsigned long long)pk_cond_unknown,
         (unsigned long long)pk_prim_fails);
    pk_prev_hit = cs.hits; pk_prev_miss = cs.misses; pk_prev_added = cs.added;
    pk_prev_samples = samples; pk_prev_presses = presses; pk_prev_drags = drags;
    pk_prev_draw = g_stat_draw;
    pk_prev_cond_skip = pk_cond_skip; pk_prev_cond_draw = pk_cond_draw;
}
