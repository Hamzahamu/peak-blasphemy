// dm_texcache.inc — peak blasphemy whole-game bit-by-bit texture build +
// lossless disk cache + capped resident LRU (Hamza order 2026-12-28;
// design: test2/RAM-CODE-AUDIT.md §7.2/§8/§9/§10).
//
// Included by the classic-engine overlay in nvn_mtl_legacy.inc just before
// tex_format_stat, so it can use tex_t / alias_key / g_alias / g_by_serial /
// g_smu / defer_obj_release / tex_desc / nvn_deswizzle. The overlay wires:
//   - dm_texcache_build_and_warm() inside dm_bake_run (first-launch gate,
//     after shaders + canonical pipelines; DM_BAKE=0 skips everything and
//     is today's game exactly),
//   - dm_texcache_initial() at ordinary-texture creation in tex_mtl_,
//   - dm_texcache_touch()/dm_texcache_reload() on tex_mtl_ resolution,
//   - dm_texcache_forget() in mtl_tex_release,
//   - spare/staging trims from the [peak-pressure] purge.
//
// Manifest: texture_manifest.tsv beside shader_map.tsv in the app bundle
// (private inputs texture/texture_manifest.tsv, staged like shader_pairs.tsv;
// generated offline by scripts/peak_texture_manifest.py, never committed).
// Columns are read by header name. Rows whose width/height/format/mips are
// unknown are counted skipped with the reason, never guessed; rows with no
// extractable source (inline/none) are counted skipped with the reason.
//
// Build: each row's exact source bytes are read from Documents/romfs.img by
// pread (absolute offset when the manifest proves one, else UnityFS block
// extraction: stored/LZ4/LZ4HC blocks decompressed here, LZMA counted
// failed with reason), SHA-256 verified against the manifest, and stored
// losslessly (libcompression LZFSE when it shrinks, else stored; the codec
// is in each file header) under Documents/dm_texcache_v1/<sha256>.txc,
// beside DM_SAVE, never inside the save. Batches are <=16 MiB of source or
// <=64 textures; the checkpoint (dm_texcache_checkpoint.tsv, beside the
// save) is fsynced per batch and an item is counted ok only after its
// cache file is written, fsynced and renamed. Resume skips an item only
// after verifying it (full content hash after an interrupted build;
// header+size after a completed build, logged as such). No format
// conversion anywhere: in particular no ASTC conversion of RGBA sprites.
//
// Page-warm + coverage (Hamza order 2026-12-28): after the texture
// build, EVERY romfs file in bundle_manifest.tsv (1,428 files, 1,408
// bundles: scene 718, FMOD bank 79, video 20, font 1, other bundle
// 590, metadata/catalog 8, non-bundle other 12) is read once bit by
// bit so romfs pages enter the OS cache, counted per category for
// the [peak-coverage] verifier in dm_bake.inc. Counted and logged as
// warm, not build: scenes/audio/video/meshes are NOT pre-decompressed
// host-side (guest-visible UnityFS/FMOD/VideoToolbox ownership;
// audit §7.3/§7.5/§12) and coverage says so plainly, never faked.
// Missing/failed/skipped items go to Documents/dm_coverage_missing.tsv
// (full list) with capped first-failure log lines.
//
// Resident cap: only textures PROVEN cache-backed are evictable. Proof at
// ordinary-texture creation: the guest texture's deswizzled linear bytes
// hash (SHA-256) to a manifest row whose cache file exists, with matching
// width/height/mips and a supported Unity format (RGBA32/Alpha8, 2D,
// one image). Anything else (render targets, swapchain, CPU-written /
// packaged-dirty, linear/buffer views, BC, IMAGE/linear/sparse/display/
// video flags, GPU-written or RT-tagged content) is never registered.
// COMPRESSIBLE alone (test5 flags=667/735) is let through to that same
// hash proof only, with GPU-written/RT-tagged evict skips;
// DM_TEXCACHE_FLAGS=old restores the old merged gate.
// and never evicted by this module: guest-owned live textures are not
// dropped on a guess. Eviction removes the alias+serial registrations
// only if they still point at the registered MTLTexture, bumps g_ser_gen
// so view caches re-resolve, and releases through defer_obj_release
// (fence-checked, so in-flight submissions keep the texture). Reload
// re-creates the texture from the disk cache, hash-verified, counted,
// with stalls over 8 ms logged. Cap default 384 MiB of registered root
// textures (DM_TEXCACHE_CAP_MB), pressure evicts to 50% (avail<150 MB)
// / 25% (memory warning). DM_TEXCACHE=0 disables build+cap; DM_BAKE=0
// disables everything here.
//
// Test9 copy-source capture (the ONE RAM lever; test8 log proof:
// attempts=625 registered=0 hash_no_match=578 compressible_relaxed=579,
// root_tex other=368MB resident uncapped, footprint 2257MB/avail 90MB
// at frame 300, movie spike to 2341MB/avail 6MB then silence).
// Root cause of hash_no_match, proven from code order, not padding:
// copy_b2t first calls tex_mtl(tex) -- ordinary creation, where
// dm_texcache_initial hashes the guest texture pool bytes -- and only
// then blits the pixels from the staging buffer into the MTLTexture.
// The guest pool bytes never receive the pixels on this path, so the
// hash was over uninitialized/stale storage; afterwards gpu_tex_mark
// blocks registration and eviction. Manifest sizes for the logged
// dimensions are exact-linear, so padded rows were not the cause.
// Fix: at copy_b2t time, capture the exact staging bytes being
// uploaded (full level-0 single-mip RGBA8/RGBA8_SRGB/R8 only, row
// padding stripped), SHA-256 them, and store them in the same
// hash-verified disk cache (skipping the write when the bake already
// stored that hash; manifest_hit counts how often the captured hash
// is a manifest row). Identity proof: the cache file holds the exact
// bytes uploaded into this MTLTexture, reload re-verifies the full
// SHA-256 before uploading, and any later GPU write (draw/clear/copy/
// image, counted per captured serial via gpu_tex_mark) or render-
// target use makes eviction skip the entry. No texture can be served
// wrong: eviction only drops a texture whose current content is
// proven byte-identical to its hash-verified cache file. Existing
// cap (384 MiB) + pressure eviction (50%/25% of cap) then reclaim
// the previously uncapped other_asset textures. DM_TEXCACHE_CAPTURE=0
// disables capture only (today's game exactly).
#include <compression.h>
__asm__(".linker_option \"-lcompression\"");   // libcompression (LZFSE), same self-link pattern as nvn_capture.c
#include <sys/stat.h>
#include <dirent.h>

#define DM_TEXCACHE_FMT 1
#define DM_TEXCACHE_BATCH_BYTES (16ull << 20)
#define DM_TEXCACHE_BATCH_ROWS 64
#define DM_TEXCACHE_MAX_SOURCE (64ull << 20)

// Coverage categories (bundle_manifest.tsv category column order).
enum { DM_COV_SCENE, DM_COV_AUDIO, DM_COV_VIDEO, DM_COV_FONT,
       DM_COV_OTHER_BUNDLE, DM_COV_METADATA, DM_COV_NONBUNDLE, DM_COV_NCAT };
static const char *dm_cov_cat_name(int c) {
    static const char *names[DM_COV_NCAT] = { "scene", "audio_fmod_bank",
        "video", "font", "other_bundle", "metadata_catalog", "nonbundle_other" };
    return (c >= 0 && c < DM_COV_NCAT) ? names[c] : "unknown";
}
typedef struct {
    uint64_t manifest_present, manifest_rows, manifest_bundles;
    uint64_t bundle_manifest_present, bundle_rows, bundle_total;
    uint64_t cat_total[DM_COV_NCAT], cat_warm_done[DM_COV_NCAT],
             cat_warm_failed[DM_COV_NCAT];
    uint64_t ckpt_complete, missing_listed;
    uint64_t build_total, build_done, built, duplicate, skipped_unknown,
             skipped_nosource, failed, resume_verified, resume_header_only;
    uint64_t source_bytes, cache_bytes_written, batches, fsyncs;
    uint64_t warm_total, warm_done, warm_failed, warm_bytes;
    uint64_t peak_footprint;
    uint64_t hits, misses, fallbacks, hash_mismatch, cache_missing;
    uint64_t evictions, evict_bytes, reloads, reload_max_ms, reload_stall8;
    uint64_t registered_n, resident_n, resident_bytes, cap_bytes;
    uint64_t spare_trimmed, spare_trim_bytes, staging_trimmed, staging_trim_bytes;
    // Registration attempts + miss-reason buckets (test3: registered=0 with
    // hits=misses=fallbacks=0 proved every exit was uncounted). Buckets +
    // hits + already must sum to attempts; the watcher prints the sum check.
    uint64_t att_ordinary, att_packaged, att_shared, att_have;
    uint64_t r_no_mem, r_target, r_format, r_flags, r_cpu_written;
    // Per-flag split of the flags bucket (test5: flags=667/735 merged
    // proved nothing about which flag). Presence counts among rejected
    // attempts; a texture with two bad flags counts in both, r_flags
    // stays the attempt count so reasons still sum to attempts.
    uint64_t r_flag_image, r_flag_compressible, r_flag_linear;
    uint64_t r_flag_linear_rt, r_flag_sparse, r_flag_display, r_flag_video;
    uint64_t compressible_relaxed;   // COMPRESSIBLE-only attempts let through to hash proof
    uint64_t r_gpu_written, r_rt_tagged;
    uint64_t r_size_not_candidate, r_hash_no_match, r_wh_mismatch;
    uint64_t r_padded_source, r_already, r_disabled;
    uint64_t evict_skipped_gpu_written, evict_skipped_dirty, evict_skipped_holder;
    uint64_t evict_skipped_rt, enforce_over_cap;
    // Test9 copy-source capture counters.
    uint64_t capture_attempts, capture_registered, capture_manifest_hit;
    uint64_t capture_file_hit, capture_written, capture_bytes_written;
    uint64_t capture_skip_small, capture_skip_partial, capture_skip_format;
    uint64_t capture_write_fail, evict_skipped_capture_dirty;
    uint64_t periodic_enforces, periodic_evict_bytes;
    uint64_t plateau_trims, plateau_evict_bytes;   // test13 long-play plateau guard
} dm_texcache_stats;
static dm_texcache_stats g_tc_stats;
static pthread_mutex_t g_tc_mu = PTHREAD_MUTEX_INITIALIZER;   // registry + stats

static int dm_texcache_enabled(void) {
    const char *b = getenv("DM_BAKE"), *e = getenv("DM_TEXCACHE");
    if (b && !strcmp(b, "0")) return 0;
    return !(e && !strcmp(e, "0"));
}
static uint64_t dm_texcache_cap(void) {
    const char *e = getenv("DM_TEXCACHE_CAP_MB");
    long mb = e ? atol(e) : 384;
    if (mb < 0) mb = 0;
    return (uint64_t)mb << 20;
}
static uint64_t dm_tc_footprint(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}
static void dm_tc_ram(const char *tag) {
    uint64_t fp = dm_tc_footprint();
    if (fp > g_tc_stats.peak_footprint) g_tc_stats.peak_footprint = fp;
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    MLOG("[texcache] ram %s t=%.3fs phys_footprint=%lluMB avail=%lluMB gpu_alloc=%lluMB peak_bake_footprint=%lluMB",
         tag, (bp_now() - g_bp_t0) / 1e9, (unsigned long long)(fp >> 20), avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (unsigned long long)(g_tc_stats.peak_footprint >> 20));
}
static NSString *dm_tc_manifest_path(void) {
    if (!g_shmap_path) return nil;
    return [g_shmap_path.stringByDeletingLastPathComponent
            stringByAppendingPathComponent:@"texture_manifest.tsv"];
}
static NSString *dm_tc_docs_dir(void) {   // beside DM_SAVE, never inside it
    const char *save = getenv("DM_SAVE");
    if (!save || !*save) return nil;
    return [@(save) stringByDeletingLastPathComponent];
}
static NSString *dm_tc_cache_dir(void) {
    NSString *docs = dm_tc_docs_dir();
    return docs ? [docs stringByAppendingPathComponent:@"dm_texcache_v1"] : nil;
}
static void dm_tc_sha256_hex(const void *data, size_t len, char out[65]) {
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)len, h);
    for (unsigned i = 0; i < sizeof h; i++) snprintf(out + i * 2, 3, "%02x", h[i]);
    out[64] = 0;
}
static NSString *dm_texcache_manifest_digest(void) {
    static NSString *digest;
    if (digest) return digest;
    NSData *d = [NSData dataWithContentsOfFile:dm_tc_manifest_path()];
    if (!d) { digest = @"missing"; return digest; }
    char hex[65]; dm_tc_sha256_hex(d.bytes, d.length, hex);
    digest = [@(hex) copy];
    return digest;
}
static int dm_texcache_cache_version(void) { return DM_TEXCACHE_FMT; }

// ---- manifest rows ----
typedef struct {
    int64_t bundle_off, bundle_size, payload_off, abs_off, source_size;
    int in_bundle, w, h, format, mips, image_count, dimension;
    int unknown_whf;          // width/height/format/mips not all proven
    char kind[16];            // stream / inline / none / unknown
    char sha[65];
} dm_tc_row;
static dm_tc_row *g_tc_rows;
static uint32_t g_tc_nrows;
static struct { int64_t off, size; } *g_tc_bundles;
static uint32_t g_tc_nbundles;
static int g_tc_manifest_state;   // 0 unparsed, 1 parsed, -1 missing/unreadable
static NSMutableDictionary<NSString *, NSNumber *> *g_tc_by_sha;
static NSMutableSet<NSNumber *> *g_tc_sizes;

static int64_t dm_tc_ll(NSString *s, int *known) {
    if (!s.length) { *known = 0; return -1; }
    char *end = NULL;
    long long v = strtoll(s.UTF8String, &end, 10);
    if (!end || *end) { *known = 0; return -1; }
    *known = 1;
    return (int64_t)v;
}
static int dm_tc_parse_manifest(void) {   // caller holds g_tc_mu
    if (g_tc_manifest_state) return g_tc_manifest_state > 0;
    g_tc_manifest_state = -1;
    NSString *path = dm_tc_manifest_path();
    NSString *txt = path ? [NSString stringWithContentsOfFile:path
                                                     encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!txt) {
        MLOG("[RED] [texcache] texture manifest missing at %s: texture build cannot run, gate fails",
             path.UTF8String ?: "(no shader map path)");
        return 0;
    }
    NSArray<NSString *> *lines = [txt componentsSeparatedByString:@"\n"];
    if (!lines.count) return 0;
    NSArray<NSString *> *head = [lines[0] componentsSeparatedByString:@"\t"];
    NSMutableDictionary<NSString *, NSNumber *> *col = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < head.count; i++) col[head[i]] = @(i);
    // Required columns (scripts/peak_texture_manifest.py COLUMNS).
    for (NSString *need in @[@"bundle_romfs_offset", @"bundle_size", @"in_bundle",
                             @"width", @"height", @"format", @"mip_count",
                             @"source_kind", @"source_size", @"bundle_payload_offset",
                             @"romfs_absolute_offset", @"content_sha256", @"fields_unknown"])
        if (!col[need]) { MLOG("[RED] [texcache] manifest lacks column %s: texture build cannot run", need.UTF8String); return 0; }
    g_tc_by_sha = [NSMutableDictionary dictionary];
    g_tc_sizes = [NSMutableSet set];
    uint32_t cap = 0, bcap = 0;
    for (NSUInteger li = 1; li < lines.count; li++) {
        NSString *line = lines[li];
        if (!line.length) continue;
        NSArray<NSString *> *f = [line componentsSeparatedByString:@"\t"];
        if (f.count < head.count) continue;
        #define TC_FIELD(name) f[col[name].unsignedIntegerValue]
        int k1, k2, k3, k4, kk;
        dm_tc_row r; memset(&r, 0, sizeof r);
        r.bundle_off = dm_tc_ll(TC_FIELD(@"bundle_romfs_offset"), &kk);
        r.bundle_size = dm_tc_ll(TC_FIELD(@"bundle_size"), &kk);
        r.in_bundle = (int)dm_tc_ll(TC_FIELD(@"in_bundle"), &kk);
        r.w = (int)dm_tc_ll(TC_FIELD(@"width"), &k1);
        r.h = (int)dm_tc_ll(TC_FIELD(@"height"), &k2);
        r.format = (int)dm_tc_ll(TC_FIELD(@"format"), &k3);
        r.mips = (int)dm_tc_ll(TC_FIELD(@"mip_count"), &k4);
        r.image_count = col[@"image_count"] ? (int)dm_tc_ll(TC_FIELD(@"image_count"), &kk) : -1;
        r.dimension = col[@"dimension"] ? (int)dm_tc_ll(TC_FIELD(@"dimension"), &kk) : -1;
        r.source_size = dm_tc_ll(TC_FIELD(@"source_size"), &kk);
        r.payload_off = dm_tc_ll(TC_FIELD(@"bundle_payload_offset"), &kk);
        r.abs_off = dm_tc_ll(TC_FIELD(@"romfs_absolute_offset"), &kk);
        NSString *unknown = TC_FIELD(@"fields_unknown");
        r.unknown_whf = !(k1 && k2 && k3 && k4) || r.w <= 0 || r.h <= 0 || r.format < 0 || r.mips <= 0 ||
                        [unknown containsString:@"width"] || [unknown containsString:@"height"] ||
                        [unknown containsString:@"format"] || [unknown containsString:@"mip_count"] ||
                        [unknown containsString:@"type_tree"] || [unknown containsString:@"decode_failed"];
        snprintf(r.kind, sizeof r.kind, "%s", TC_FIELD(@"source_kind").UTF8String ?: "unknown");
        snprintf(r.sha, sizeof r.sha, "%s", TC_FIELD(@"content_sha256").UTF8String ?: "");
        #undef TC_FIELD
        if (g_tc_nrows == cap) {
            cap = cap ? cap * 2 : 1024;
            g_tc_rows = realloc(g_tc_rows, cap * sizeof *g_tc_rows);
            if (!g_tc_rows) { g_tc_nrows = 0; return 0; }
        }
        uint32_t idx = g_tc_nrows;
        g_tc_rows[g_tc_nrows++] = r;
        if (strlen(r.sha) == 64 && !g_tc_by_sha[@(r.sha)]) g_tc_by_sha[@(r.sha)] = @(idx);
        if (r.source_size > 0) [g_tc_sizes addObject:@(r.source_size)];
        if (r.bundle_off >= 0 && r.bundle_size > 0) {
            int seen = 0;
            for (uint32_t i = 0; i < g_tc_nbundles; i++)
                if (g_tc_bundles[i].off == r.bundle_off && g_tc_bundles[i].size == r.bundle_size) { seen = 1; break; }
            if (!seen) {
                if (g_tc_nbundles == bcap) {
                    bcap = bcap ? bcap * 2 : 256;
                    g_tc_bundles = realloc(g_tc_bundles, bcap * sizeof *g_tc_bundles);
                    if (!g_tc_bundles) { g_tc_nbundles = 0; return 0; }
                }
                g_tc_bundles[g_tc_nbundles++] = (typeof(*g_tc_bundles)){r.bundle_off, r.bundle_size};
            }
        }
    }
    g_tc_stats.manifest_present = 1;
    g_tc_stats.manifest_rows = g_tc_nrows;
    g_tc_stats.manifest_bundles = g_tc_nbundles;
    g_tc_manifest_state = 1;
    MLOG("[texcache] manifest rows=%u bundles=%u digest=%s path=%s",
         g_tc_nrows, g_tc_nbundles, dm_texcache_manifest_digest().UTF8String, path.UTF8String);
    return 1;
}
static void dm_texcache_counts(uint32_t *rows, uint32_t *bundles) {
    pthread_mutex_lock(&g_tc_mu);
    if (dm_texcache_enabled()) dm_tc_parse_manifest();
    *rows = g_tc_nrows; *bundles = g_tc_nbundles;
    pthread_mutex_unlock(&g_tc_mu);
}

// ---- whole-game bundle/file manifest (coverage + page-warm) ----
typedef struct { int64_t off, size; int cat, is_bundle; char *path; } dm_cov_row;
static dm_cov_row *g_cov_rows;
static uint32_t g_cov_nrows;
static int g_cov_state;   // 0 unparsed, 1 parsed, -1 missing/unreadable
static int dm_cov_parse_bundle_manifest(void) {   // caller holds g_tc_mu
    if (g_cov_state) return g_cov_state > 0;
    g_cov_state = -1;
    NSString *path = g_shmap_path
        ? [g_shmap_path.stringByDeletingLastPathComponent
              stringByAppendingPathComponent:@"bundle_manifest.tsv"] : nil;
    NSString *txt = path ? [NSString stringWithContentsOfFile:path
                                                     encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!txt) {
        MLOG("[RED] [peak-coverage] bundle manifest missing at %s: whole-game coverage unproven, gate fails",
             path.UTF8String ?: "(no shader map path)");
        return 0;
    }
    uint32_t cap = 0;
    for (NSString *line in [txt componentsSeparatedByString:@"\n"]) {
        if (!line.length || [line hasPrefix:@"path\t"]) continue;
        NSArray<NSString *> *f = [line componentsSeparatedByString:@"\t"];
        if (f.count < 5) continue;
        int cat = -1;
        for (int c = 0; c < DM_COV_NCAT; c++)
            if (!strcmp(f[3].UTF8String ?: "", dm_cov_cat_name(c))) cat = c;
        if (cat < 0) continue;
        if (g_cov_nrows == cap) {
            cap = cap ? cap * 2 : 1024;
            g_cov_rows = realloc(g_cov_rows, cap * sizeof *g_cov_rows);
            if (!g_cov_rows) { g_cov_nrows = 0; return 0; }
        }
        dm_cov_row *r = &g_cov_rows[g_cov_nrows++];
        r->off = f[1].longLongValue; r->size = f[2].longLongValue;
        r->cat = cat; r->is_bundle = f[4].intValue;
        r->path = strdup(f[0].UTF8String ?: "?");
        g_tc_stats.cat_total[cat]++;
        if (r->is_bundle) g_tc_stats.bundle_total++;
    }
    g_tc_stats.bundle_manifest_present = 1;
    g_tc_stats.bundle_rows = g_cov_nrows;
    g_cov_state = 1;
    MLOG("[peak-coverage] bundle manifest rows=%u bundles=%llu scene=%llu audio_fmod_bank=%llu "
         "video=%llu font=%llu other_bundle=%llu metadata_catalog=%llu nonbundle_other=%llu path=%s",
         g_cov_nrows, (unsigned long long)g_tc_stats.bundle_total,
         (unsigned long long)g_tc_stats.cat_total[DM_COV_SCENE],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_AUDIO],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_VIDEO],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_FONT],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_OTHER_BUNDLE],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_METADATA],
         (unsigned long long)g_tc_stats.cat_total[DM_COV_NONBUNDLE],
         path.UTF8String);
    return 1;
}
static void dm_texcache_warm_counts(uint32_t *rows, uint32_t *warm_total) {
    pthread_mutex_lock(&g_tc_mu);
    if (dm_texcache_enabled()) { dm_tc_parse_manifest(); dm_cov_parse_bundle_manifest(); }
    *rows = g_tc_nrows;
    *warm_total = g_cov_nrows ? g_cov_nrows : g_tc_nbundles;
    pthread_mutex_unlock(&g_tc_mu);
}

// ---- LZ4 block decoder (UnityFS blocks; bounds-checked) ----
static int dm_tc_lz4_block(const uint8_t *src, size_t sn, uint8_t *dst, size_t dn) {
    size_t sp = 0, dp = 0;
    while (sp < sn) {
        unsigned token = src[sp++];
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do { if (sp >= sn) return -1; b = src[sp++]; lit += b; } while (b == 255);
        }
        if (lit > sn - sp || lit > dn - dp) return -1;
        memcpy(dst + dp, src + sp, lit); sp += lit; dp += lit;
        if (sp >= sn) break;
        if (sn - sp < 2) return -1;
        size_t off = src[sp] | ((size_t)src[sp + 1] << 8); sp += 2;
        if (!off || off > dp) return -1;
        size_t mlen = token & 15;
        if (mlen == 15) {
            unsigned b;
            do { if (sp >= sn) return -1; b = src[sp++]; mlen += b; } while (b == 255);
        }
        mlen += 4;
        if (mlen > dn - dp) return -1;
        for (size_t i = 0; i < mlen; i++) { dst[dp] = dst[dp - off]; dp++; }
    }
    return dp == dn ? 0 : -1;
}
static int dm_tc_pread_full(int fd, void *buf, size_t n, int64_t off) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r; off += r;
    }
    return 0;
}
static uint32_t dm_tc_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
// UnityFS block table for one bundle (cached: rows are bundle-grouped).
typedef struct { uint64_t doff; uint32_t usize, csize; int64_t coff; int kind; } dm_tc_block;
static dm_tc_block *g_tc_blocks;
static uint32_t g_tc_nblocks;
static int64_t g_tc_blocks_bundle = -1;
static uint8_t *g_tc_dec_block;          // last decompressed bundle block
static uint32_t g_tc_dec_block_idx = UINT32_MAX;
static int64_t g_tc_dec_bundle = -1;
static const char *dm_tc_bundle_blocks(int fd, const dm_tc_row *r) {
    if (g_tc_blocks_bundle == r->bundle_off && g_tc_blocks) return NULL;
    free(g_tc_blocks); g_tc_blocks = NULL; g_tc_nblocks = 0; g_tc_blocks_bundle = -1;
    free(g_tc_dec_block); g_tc_dec_block = NULL;
    g_tc_dec_block_idx = UINT32_MAX; g_tc_dec_bundle = -1;
    uint8_t head[4096];
    size_t hn = (size_t)MIN(r->bundle_size, (int64_t)sizeof head);
    if (hn < 64 || dm_tc_pread_full(fd, head, hn, r->bundle_off)) return "bundle-read";
    size_t prefix = SIZE_MAX;
    for (size_t i = 0; i + 8 <= hn && i < 256; i++)
        if (!memcmp(head + i, "UnityFS\0", 8)) { prefix = i; break; }
    if (prefix == SIZE_MAX) return "not-unityfs";
    size_t p = prefix + 8;
    if (p + 4 > hn) return "bundle-header";
    uint32_t fmt = dm_tc_be32(head + p); p += 4;
    for (int s = 0; s < 2; s++) {   // version strings
        while (p < hn && head[p]) p++;
        if (p >= hn) return "bundle-header";
        p++;
    }
    if (p + 20 > hn) return "bundle-header";
    int64_t total = ((int64_t)dm_tc_be32(head + p) << 32) | dm_tc_be32(head + p + 4);
    uint32_t csz = dm_tc_be32(head + p + 8), usz = dm_tc_be32(head + p + 12);
    uint32_t flags = dm_tc_be32(head + p + 16);
    p += 20;
    if (fmt >= 7) p = prefix + ((p - prefix + 15) & ~(size_t)15);
    if (total <= 0 || total > r->bundle_size || !csz || !usz || usz > (64u << 20)) return "bundle-header";
    int info_kind = (int)(flags & 0x3f);
    if (info_kind == 1) return "lzma-blocks-info-unsupported";
    if (info_kind > 3) return "unknown-blocks-info-compression";
    uint8_t *info_raw = malloc(csz), *info = malloc(usz);
    if (!info_raw || !info) { free(info_raw); free(info); return "oom"; }
    int64_t info_off = r->bundle_off + (int64_t)prefix +
        ((flags & 0x80) ? total - (int64_t)csz : (int64_t)(p - prefix));
    const char *err = NULL;
    if (dm_tc_pread_full(fd, info_raw, csz, info_off)) err = "blocks-info-read";
    else if (info_kind == 0) { if (csz != usz) err = "blocks-info-size"; else memcpy(info, info_raw, usz); }
    else if (dm_tc_lz4_block(info_raw, csz, info, usz)) err = "blocks-info-lz4";
    free(info_raw);
    if (err) { free(info); return err; }
    if (usz < 24) { free(info); return "blocks-info-short"; }
    size_t q = 16;
    uint32_t nb = dm_tc_be32(info + q); q += 4;
    if (nb > 100000 || q + (size_t)nb * 10 > usz) { free(info); return "blocks-info-count"; }
    g_tc_blocks = malloc(MAX(nb, 1) * sizeof *g_tc_blocks);
    if (!g_tc_blocks) { free(info); return "oom"; }
    int64_t data_off = r->bundle_off + (int64_t)p + ((flags & 0x80) ? 0 : (int64_t)csz);
    if (flags & 0x200)   // BlockInfoNeedPaddingAtStart: align within the bundle
        data_off = r->bundle_off + (int64_t)prefix +
                   (int64_t)(((size_t)(data_off - r->bundle_off - (int64_t)prefix) + 15) & ~(size_t)15);
    uint64_t doff = 0;
    for (uint32_t i = 0; i < nb; i++) {
        uint32_t u = dm_tc_be32(info + q), c = dm_tc_be32(info + q + 4);
        int kind = ((info[q + 8] << 8) | info[q + 9]) & 0x3f;
        q += 10;
        g_tc_blocks[i] = (dm_tc_block){doff, u, c, data_off, kind};
        doff += u; data_off += c;
    }
    free(info);
    g_tc_nblocks = nb;
    g_tc_blocks_bundle = r->bundle_off;
    return NULL;
}
// Extract a row's exact source bytes from romfs.img. Returns malloc'ed
// buffer or NULL with *reason set. Caller frees.
static uint8_t *dm_tc_extract(int fd, const dm_tc_row *r, const char **reason) {
    size_t n = (size_t)r->source_size;
    uint8_t *out = malloc(MAX(n, 1));
    if (!out) { *reason = "oom"; return NULL; }
    if (r->abs_off >= 0) {
        if (dm_tc_pread_full(fd, out, n, r->abs_off)) { free(out); *reason = "romfs-pread"; return NULL; }
        return out;
    }
    if (!r->in_bundle || r->payload_off < 0) { free(out); *reason = "no-extractable-offset"; return NULL; }
    const char *err = dm_tc_bundle_blocks(fd, r);
    if (err) { free(out); *reason = err; return NULL; }
    uint64_t want_lo = (uint64_t)r->payload_off, want_hi = want_lo + n;
    for (uint32_t i = 0; i < g_tc_nblocks; i++) {
        dm_tc_block *b = &g_tc_blocks[i];
        uint64_t blo = b->doff, bhi = blo + b->usize;
        if (bhi <= want_lo || blo >= want_hi) continue;
        if (b->kind == 1) { free(out); *reason = "lzma-block-unsupported"; return NULL; }
        if (b->kind > 3) { free(out); *reason = "unknown-block-compression"; return NULL; }
        // Reuse the last decompressed block: textures in one bundle
        // share 128 KiB blocks, and re-decoding per texture would
        // multiply first-launch CPU for no RAM saving.
        if (g_tc_dec_bundle != r->bundle_off || g_tc_dec_block_idx != i || !g_tc_dec_block) {
            uint8_t *raw = malloc(MAX(b->csize, 1)), *dec = malloc(MAX(b->usize, 1));
            if (!raw || !dec || dm_tc_pread_full(fd, raw, b->csize, b->coff)) {
                free(raw); free(dec); free(out); *reason = "block-read"; return NULL;
            }
            int bad = b->kind == 0 ? (b->csize != b->usize)
                                   : dm_tc_lz4_block(raw, b->csize, dec, b->usize);
            if (b->kind == 0 && !bad) memcpy(dec, raw, b->usize);
            free(raw);
            if (bad) { free(dec); free(out); *reason = "block-decode"; return NULL; }
            free(g_tc_dec_block);
            g_tc_dec_block = dec;
            g_tc_dec_block_idx = i;
            g_tc_dec_bundle = r->bundle_off;
        }
        uint64_t lo = MAX(blo, want_lo), hi = MIN(bhi, want_hi);
        memcpy(out + (lo - want_lo), g_tc_dec_block + (lo - blo), (size_t)(hi - lo));
    }
    return out;
}

// ---- cache files ----
typedef struct {
    char magic[8]; uint32_t version, codec, w, h, format, mips;
    uint64_t raw, stored; char sha[65]; uint8_t pad[7];
} dm_tc_header;
static NSString *dm_tc_cache_path(NSString *dir, const char *sha) {
    return [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.txc", sha]];
}
static int dm_tc_cache_write(NSString *dir, const dm_tc_row *r, const uint8_t *raw,
                             uint64_t *written) {
    size_t n = (size_t)r->source_size;
    const uint8_t *payload = raw;
    size_t payload_n = n;
    uint32_t codec = 0;
    uint8_t *enc = NULL;
    if (n >= 4096) {
        size_t cap = n + 4096;
        enc = malloc(cap);
        if (enc) {
            size_t zn = compression_encode_buffer(enc, cap, raw, n, NULL, COMPRESSION_LZFSE);
            if (zn && zn < n - n / 50) { payload = enc; payload_n = zn; codec = 1; }
        }
    }
    dm_tc_header hdr; memset(&hdr, 0, sizeof hdr);
    memcpy(hdr.magic, "DMTXC001", 8);
    hdr.version = DM_TEXCACHE_FMT; hdr.codec = codec;
    hdr.w = (uint32_t)r->w; hdr.h = (uint32_t)r->h;
    hdr.format = (uint32_t)r->format; hdr.mips = (uint32_t)r->mips;
    hdr.raw = n; hdr.stored = payload_n;
    snprintf(hdr.sha, sizeof hdr.sha, "%s", r->sha);
    NSString *dst = dm_tc_cache_path(dir, r->sha);
    NSString *tmp = [dst stringByAppendingString:@".tmp"];
    int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0;
    if (ok && write(fd, &hdr, sizeof hdr) != (ssize_t)sizeof hdr) ok = 0;
    size_t off = 0;
    while (ok && off < payload_n) {
        ssize_t w = write(fd, payload + off, payload_n - off);
        if (w <= 0) ok = 0; else off += (size_t)w;
    }
    if (ok && fsync(fd)) ok = 0;
    if (fd >= 0) close(fd);
    if (ok && rename(tmp.fileSystemRepresentation, dst.fileSystemRepresentation)) ok = 0;
    if (!ok) unlink(tmp.fileSystemRepresentation);
    free(enc);
    if (ok) *written = sizeof hdr + payload_n;
    return ok;
}
// Read + decode + hash-verify a cache file. Returns malloc'ed raw bytes.
static uint8_t *dm_tc_cache_read(NSString *dir, const char *sha, uint64_t expect_raw,
                                 int full_verify, const char **reason) {
    NSString *path = dm_tc_cache_path(dir, sha);
    int fd = open(path.fileSystemRepresentation, O_RDONLY);
    if (fd < 0) { *reason = "cache-missing"; return NULL; }
    struct stat st;
    dm_tc_header hdr;
    if (fstat(fd, &st) || pread(fd, &hdr, sizeof hdr, 0) != (ssize_t)sizeof hdr ||
        memcmp(hdr.magic, "DMTXC001", 8) || hdr.version != DM_TEXCACHE_FMT ||
        strcmp(hdr.sha, sha) || (expect_raw && hdr.raw != expect_raw) ||
        hdr.raw > DM_TEXCACHE_MAX_SOURCE ||
        st.st_size != (off_t)(sizeof hdr + hdr.stored)) {
        close(fd); *reason = "cache-header"; return NULL;
    }
    if (!full_verify) {   // completed-build resume: header+size only (logged)
        close(fd);
        uint8_t *one = malloc(1);
        if (one) one[0] = 0;
        return one;
    }
    uint8_t *stored = malloc(MAX((size_t)hdr.stored, 1));
    uint8_t *raw = malloc(MAX((size_t)hdr.raw, 1));
    if (!stored || !raw || dm_tc_pread_full(fd, stored, (size_t)hdr.stored, sizeof hdr)) {
        free(stored); free(raw); close(fd); *reason = "cache-read"; return NULL;
    }
    close(fd);
    int bad;
    if (hdr.codec == 0) { bad = hdr.stored != hdr.raw; if (!bad) memcpy(raw, stored, (size_t)hdr.raw); }
    else if (hdr.codec == 1)
        bad = compression_decode_buffer(raw, (size_t)hdr.raw, stored, (size_t)hdr.stored,
                                        NULL, COMPRESSION_LZFSE) != hdr.raw;
    else bad = 1;
    free(stored);
    if (bad) { free(raw); *reason = "cache-decode"; return NULL; }
    char hex[65]; dm_tc_sha256_hex(raw, (size_t)hdr.raw, hex);
    if (strcmp(hex, sha)) { free(raw); *reason = "cache-hash-mismatch"; return NULL; }
    return raw;
}

// ---- first-launch build + page-warm (called from dm_bake_run) ----
static void dm_tc_prepare_tick(int result) {   // 0 ok, 1 failed, 2 skipped
    atomic_fetch_add(&g_prepare_done, 1);
    if (result == 1) atomic_fetch_add(&g_prepare_failed, 1);
    else if (result == 2) atomic_fetch_add(&g_prepare_skipped, 1);
}
static void dm_texcache_build_and_warm(void) {
    if (!dm_texcache_enabled()) {
        MLOG("[texcache] disabled (DM_BAKE=0 or DM_TEXCACHE=0): no texture build, no cap, today's game");
        return;
    }
    uint64_t t0 = bp_now();
    dm_tc_ram("texcache-before");
    pthread_mutex_lock(&g_tc_mu);
    int have_manifest = dm_tc_parse_manifest();
    int have_bundles = dm_cov_parse_bundle_manifest();
    pthread_mutex_unlock(&g_tc_mu);
    (void)have_bundles;   // missing bundle manifest: coverage verdict fails honestly below
    NSString *docs = dm_tc_docs_dir(), *dir = dm_tc_cache_dir();
    const char *romfs = getenv("DM_ROMFS");
    if (!have_manifest || !docs || !dir || !romfs) {
        MLOG("[RED] [texcache] build cannot run manifest=%d docs=%d romfs=%s: counted failed, game continues uncached",
             have_manifest, docs != nil, romfs ?: "(unset)");
        g_tc_stats.failed += g_tc_nrows;
        uint32_t warm_n = g_cov_nrows ? g_cov_nrows : g_tc_nbundles;
        for (uint32_t i = 0; i < g_tc_nrows + warm_n; i++) dm_tc_prepare_tick(1);
        return;
    }
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSURL *dir_url = [NSURL fileURLWithPath:dir];
    [dir_url setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    int romfs_fd = open(romfs, O_RDONLY);
    struct stat romfs_st;
    int romfs_is_file = romfs_fd >= 0 && !fstat(romfs_fd, &romfs_st) && S_ISREG(romfs_st.st_mode);
    if (!romfs_is_file)
        MLOG("[RED] [texcache] DM_ROMFS is not a readable image file (%s): extraction will fail per row", romfs);
    // Checkpoint identity: manifest + cache format + romfs size. Saves untouched.
    NSString *identity_raw = [NSString stringWithFormat:@"texcache-v%d\t%@\t%lld",
        DM_TEXCACHE_FMT, dm_texcache_manifest_digest(),
        romfs_is_file ? (long long)romfs_st.st_size : -1];
    char id_hex[65]; dm_tc_sha256_hex(identity_raw.UTF8String, strlen(identity_raw.UTF8String), id_hex);
    NSString *ckpt_path = [docs stringByAppendingPathComponent:@"dm_texcache_checkpoint.tsv"];
    NSMutableSet<NSString *> *done_ok = [NSMutableSet set];
    int ckpt_complete = 0;
    uint64_t ckpt_skip_unknown = 0, ckpt_skip_nosource = 0, ckpt_fail = 0;
    NSString *old = [NSString stringWithContentsOfFile:ckpt_path
                                              encoding:NSUTF8StringEncoding error:nil];
    NSArray<NSString *> *old_lines = [old componentsSeparatedByString:@"\n"];
    if (old_lines.count && [old_lines[0] isEqualToString:
            [NSString stringWithFormat:@"# identity\t%s", id_hex]]) {
        for (NSString *line in old_lines) {
            NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
            if (c.count >= 2 && [c[0] isEqualToString:@"ok"]) [done_ok addObject:c[1]];
            else if (c.count >= 1 && [c[0] isEqualToString:@"# complete"]) ckpt_complete = 1;
            else if (c.count >= 3 && [c[0] isEqualToString:@"skip"]) {
                if ([c[2] hasPrefix:@"unknown"]) ckpt_skip_unknown++;
                else ckpt_skip_nosource++;
            }
            else if (c.count >= 2 && [c[0] isEqualToString:@"fail"]) ckpt_fail++;
        }
        MLOG("[texcache] checkpoint resume: %lu ok recorded complete=%d",
             (unsigned long)done_ok.count, ckpt_complete);
    } else if (old.length)
        MLOG("[texcache] checkpoint identity changed (manifest/cache-format/romfs): rebuilding texture cache");
    // Storage check (Hamza 2026-12-29): a complete checkpoint whose
    // every cache file is present in storage means NO texture rebuild,
    // no per-row header re-read, no romfs page-warm this launch. Only
    // stat() existence is checked; any missing file falls through to
    // the normal path, which rebuilds only the missing rows.
    if (ckpt_complete && done_ok.count) {
        uint64_t present = 0, missing_files = 0;
        for (NSString *sha in done_ok) {
            struct stat st;
            if (!stat(dm_tc_cache_path(dir, sha.UTF8String).fileSystemRepresentation, &st)
                && st.st_size > 0) present++;
            else missing_files++;
        }
        if (!missing_files) {
            g_tc_stats.ckpt_complete = 1;
            g_tc_stats.build_total = g_tc_nrows;
            g_tc_stats.build_done = g_tc_nrows;
            g_tc_stats.resume_verified = done_ok.count;
            g_tc_stats.skipped_unknown = ckpt_skip_unknown;
            g_tc_stats.skipped_nosource = ckpt_skip_nosource;
            g_tc_stats.failed = ckpt_fail;
            uint32_t warm_rows = g_cov_nrows ? g_cov_nrows : g_tc_nbundles;
            g_tc_stats.warm_total = warm_rows;
            g_tc_stats.warm_done = 0;   // page-warm skipped: storage present, honest 0
            for (uint32_t i = 0; i < g_tc_nrows + warm_rows; i++) dm_tc_prepare_tick(2);
            if (romfs_fd >= 0) close(romfs_fd);
            MLOG("[texcache] storage-check present: %llu cache files in storage, "
                 "texture building skipped, page-warm skipped (first launch only)",
                 (unsigned long long)present);
            dm_tc_ram("texcache-after");
            return;
        }
        MLOG("[texcache] storage-check: %llu cache files missing, rebuilding only missing rows",
             (unsigned long long)missing_files);
        ckpt_complete = 0;
    }
    FILE *ckpt = NULL;
    if (!ckpt_complete) {
        ckpt = fopen(ckpt_path.fileSystemRepresentation, done_ok.count ? "a" : "w");
        if (ckpt && !done_ok.count) {
            fprintf(ckpt, "# identity\t%s\n", id_hex);
            fflush(ckpt); fsync(fileno(ckpt));
        }
        if (!ckpt) MLOG("[RED] [texcache] checkpoint unavailable at %s: build runs but cannot resume",
                        ckpt_path.UTF8String);
    }
    g_tc_stats.ckpt_complete = ckpt_complete ? 1 : 0;
    NSString *missing_path = [docs stringByAppendingPathComponent:@"dm_coverage_missing.tsv"];
    FILE *missing = fopen(missing_path.fileSystemRepresentation, "w");
    if (missing) fprintf(missing, "category\titem\tresult\treason\n");
    else MLOG("[RED] [peak-coverage] cannot write missing list at %s", missing_path.UTF8String);
    g_tc_stats.build_total = g_tc_nrows;
    NSMutableSet<NSString *> *built_sha = [NSMutableSet set];
    uint32_t i = 0;
    unsigned fail_logged = 0;
    while (i < g_tc_nrows) {
        uint64_t batch_t0 = bp_now(), batch_src = 0;
        uint32_t batch_rows = 0, batch_done0 = (uint32_t)g_tc_stats.build_done;
        while (i < g_tc_nrows && batch_rows < DM_TEXCACHE_BATCH_ROWS) {
            dm_tc_row *r = &g_tc_rows[i];
            uint64_t src = r->source_size > 0 ? (uint64_t)r->source_size : 0;
            if (batch_rows && batch_src + src > DM_TEXCACHE_BATCH_BYTES) break;
            batch_src += src; batch_rows++; i++;
            @autoreleasepool {
                const char *reason = NULL;
                int result;   // 0 ok, 1 failed, 2 skipped
                NSString *sha = strlen(r->sha) == 64 ? @(r->sha) : nil;
                if (r->unknown_whf) {
                    result = 2; reason = "unknown-width-height-format-or-mips";
                    g_tc_stats.skipped_unknown++;
                } else if (!sha || r->source_size <= 0 ||
                           !strcmp(r->kind, "none") || !strcmp(r->kind, "inline") ||
                           !strcmp(r->kind, "unknown")) {
                    result = 2; reason = !strcmp(r->kind, "inline") ? "inline-offset-unknown"
                                       : "no-source-bytes";
                    g_tc_stats.skipped_nosource++;
                } else if (r->source_size > (int64_t)DM_TEXCACHE_MAX_SOURCE) {
                    result = 1; reason = "source-too-large";
                    g_tc_stats.failed++;
                } else if ([built_sha containsObject:sha]) {
                    result = 0; reason = "duplicate";
                    g_tc_stats.duplicate++;
                } else if ([done_ok containsObject:sha]) {
                    const char *vr = NULL;
                    uint8_t *v = dm_tc_cache_read(dir, r->sha, (uint64_t)r->source_size,
                                                  !ckpt_complete, &vr);
                    if (v) {
                        free(v);
                        result = 0; reason = ckpt_complete ? "resume-header-verified"
                                                           : "resume-hash-verified";
                        g_tc_stats.resume_verified++;
                        if (ckpt_complete) g_tc_stats.resume_header_only++;
                        [built_sha addObject:sha];
                    } else {
                        MLOG("[texcache] resume verify failed sha=%.12s reason=%s: rebuilding",
                             r->sha, vr ?: "?");
                        [done_ok removeObject:sha];
                        result = -1;   // fall through to rebuild below
                    }
                } else result = -1;
                if (result == -1) {   // extract, verify, persist; ok only if persisted
                    if (!romfs_is_file) { result = 1; reason = "romfs-not-image"; g_tc_stats.failed++; }
                    else {
                        const char *er = NULL;
                        uint8_t *raw = dm_tc_extract(romfs_fd, r, &er);
                        if (!raw) { result = 1; reason = er ?: "extract"; g_tc_stats.failed++; }
                        else {
                            char hex[65]; dm_tc_sha256_hex(raw, (size_t)r->source_size, hex);
                            if (strcmp(hex, r->sha)) {
                                result = 1; reason = "hash-mismatch";
                                g_tc_stats.failed++; g_tc_stats.hash_mismatch++;
                            } else {
                                uint64_t written = 0;
                                if (dm_tc_cache_write(dir, r, raw, &written)) {
                                    result = 0; reason = "built";
                                    g_tc_stats.built++;
                                    g_tc_stats.source_bytes += (uint64_t)r->source_size;
                                    g_tc_stats.cache_bytes_written += written;
                                    [built_sha addObject:sha];
                                } else { result = 1; reason = "cache-write"; g_tc_stats.failed++; }
                            }
                            free(raw);
                        }
                    }
                }
                if (result != 0 && missing) {
                    fprintf(missing, "textures\trow=%u sha=%s %dx%d format=%d kind=%s\t%s\t%s\n",
                            i - 1, r->sha, r->w, r->h, r->format, r->kind,
                            result == 1 ? "failed" : "skipped", reason ?: "?");
                    g_tc_stats.missing_listed++;
                }
                if (result == 1 && fail_logged++ < 8)
                    MLOG("[texcache] first-failure row=%u %dx%d format=%d kind=%s reason=%s",
                         i - 1, r->w, r->h, r->format, r->kind, reason ?: "?");
                if (ckpt && sha && result != -1)
                    fprintf(ckpt, "%s\t%s\t%s\n",
                            result == 0 ? "ok" : result == 1 ? "fail" : "skip",
                            r->sha, reason ?: "-");
                g_tc_stats.build_done++;
                dm_tc_prepare_tick(result);
            }
        }
        g_tc_stats.batches++;
        if (ckpt) { fflush(ckpt); fsync(fileno(ckpt)); g_tc_stats.fsyncs++; }
        int dfd = open(dir.fileSystemRepresentation, O_RDONLY);
        if (dfd >= 0) { fsync(dfd); close(dfd); g_tc_stats.fsyncs++; }
        MLOG("[texcache] batch %llu textures done=%llu/%llu built=%llu duplicate=%llu "
             "skipped_unknown=%llu skipped_nosource=%llu failed=%llu resume_verified=%llu "
             "batch_rows=%u batch_source=%lluMB batch_ms=%.1f cache_written=%lluMB",
             (unsigned long long)g_tc_stats.batches,
             (unsigned long long)g_tc_stats.build_done,
             (unsigned long long)g_tc_stats.build_total,
             (unsigned long long)g_tc_stats.built,
             (unsigned long long)g_tc_stats.duplicate,
             (unsigned long long)g_tc_stats.skipped_unknown,
             (unsigned long long)g_tc_stats.skipped_nosource,
             (unsigned long long)g_tc_stats.failed,
             (unsigned long long)g_tc_stats.resume_verified,
             batch_rows, (unsigned long long)(batch_src >> 20),
             (bp_now() - batch_t0) / 1e6,
             (unsigned long long)(g_tc_stats.cache_bytes_written >> 20));
        (void)batch_done0;
        dm_tc_ram("texcache-batch");
    }
    if (ckpt) {
        fprintf(ckpt, "# complete\tbuilt=%llu duplicate=%llu skipped_unknown=%llu "
                      "skipped_nosource=%llu failed=%llu resume_verified=%llu\n",
                (unsigned long long)g_tc_stats.built,
                (unsigned long long)g_tc_stats.duplicate,
                (unsigned long long)g_tc_stats.skipped_unknown,
                (unsigned long long)g_tc_stats.skipped_nosource,
                (unsigned long long)g_tc_stats.failed,
                (unsigned long long)g_tc_stats.resume_verified);
        fflush(ckpt); fsync(fileno(ckpt)); fclose(ckpt); g_tc_stats.fsyncs++;
    }
    // Page-warm pass over EVERY romfs file (bundle manifest), counted
    // per coverage category: honest warm, not build. Fallback to the
    // texture-bundle list only if the bundle manifest is missing
    // (coverage verdict then fails; game still proceeds).
    uint32_t warm_rows = g_cov_nrows ? g_cov_nrows : g_tc_nbundles;
    g_tc_stats.warm_total = warm_rows;
    uint32_t bi = 0;
    unsigned warm_fail_logged = 0;
    uint8_t *warm_buf = malloc(1 << 20);
    while (bi < warm_rows) {
        uint64_t batch_t0 = bp_now(), batch_bytes = 0;
        uint32_t batch_n = 0;
        while (bi < warm_rows && batch_bytes < DM_TEXCACHE_BATCH_BYTES) {
            int64_t off = g_cov_nrows ? g_cov_rows[bi].off : g_tc_bundles[bi].off;
            int64_t size = g_cov_nrows ? g_cov_rows[bi].size : g_tc_bundles[bi].size;
            int cat = g_cov_nrows ? g_cov_rows[bi].cat : -1;
            const char *wpath = g_cov_nrows ? g_cov_rows[bi].path : "(texture-bundle)";
            bi++; batch_n++;
            int ok = romfs_is_file && warm_buf;
            int64_t done = 0;
            while (ok && done < size) {
                size_t chunk = (size_t)MIN(size - done, (int64_t)(1 << 20));
                if (dm_tc_pread_full(romfs_fd, warm_buf, chunk, off + done)) ok = 0;
                else done += (int64_t)chunk;
            }
            if (ok) { g_tc_stats.warm_done++; g_tc_stats.warm_bytes += (uint64_t)size;
                      if (cat >= 0) g_tc_stats.cat_warm_done[cat]++; }
            else { g_tc_stats.warm_failed++;
                   if (cat >= 0) g_tc_stats.cat_warm_failed[cat]++;
                   if (missing) { fprintf(missing, "%s\t%s\tfailed\tpage-warm-read\n",
                                          dm_cov_cat_name(cat), wpath);
                                  g_tc_stats.missing_listed++; }
                   if (warm_fail_logged++ < 8)
                       MLOG("[peak-coverage] warm first-failure category=%s item=%s reason=page-warm-read",
                            dm_cov_cat_name(cat), wpath); }
            batch_bytes += (uint64_t)size;
            dm_tc_prepare_tick(ok ? 0 : 1);
        }
        MLOG("[texcache] warm batch files done=%llu/%llu failed=%llu warm_bytes=%lluMB "
             "batch_bundles=%u batch_ms=%.1f (page-cache warm only, not a build)",
             (unsigned long long)g_tc_stats.warm_done,
             (unsigned long long)g_tc_stats.warm_total,
             (unsigned long long)g_tc_stats.warm_failed,
             (unsigned long long)(g_tc_stats.warm_bytes >> 20),
             batch_n, (bp_now() - batch_t0) / 1e6);
        dm_tc_ram("warm-batch");
    }
    free(warm_buf);
    if (missing) { fflush(missing); fsync(fileno(missing)); fclose(missing); }
    if (romfs_fd >= 0) close(romfs_fd);
    free(g_tc_blocks); g_tc_blocks = NULL; g_tc_nblocks = 0; g_tc_blocks_bundle = -1;
    free(g_tc_dec_block); g_tc_dec_block = NULL;
    g_tc_dec_block_idx = UINT32_MAX; g_tc_dec_bundle = -1;
    dm_tc_ram("texcache-after");
    MLOG("[texcache] build done t=%.1fs textures total=%llu built=%llu duplicate=%llu "
         "skipped_unknown=%llu skipped_nosource=%llu failed=%llu resume_verified=%llu "
         "(header_only=%llu) source=%lluMB cache_written=%lluMB batches=%llu fsyncs=%llu "
         "warm bundles=%llu/%llu warm_failed=%llu warm_bytes=%lluMB peak_bake_footprint=%lluMB "
         "cache_dir=%s saves untouched",
         (bp_now() - t0) / 1e9,
         (unsigned long long)g_tc_stats.build_total,
         (unsigned long long)g_tc_stats.built,
         (unsigned long long)g_tc_stats.duplicate,
         (unsigned long long)g_tc_stats.skipped_unknown,
         (unsigned long long)g_tc_stats.skipped_nosource,
         (unsigned long long)g_tc_stats.failed,
         (unsigned long long)g_tc_stats.resume_verified,
         (unsigned long long)g_tc_stats.resume_header_only,
         (unsigned long long)(g_tc_stats.source_bytes >> 20),
         (unsigned long long)(g_tc_stats.cache_bytes_written >> 20),
         (unsigned long long)g_tc_stats.batches,
         (unsigned long long)g_tc_stats.fsyncs,
         (unsigned long long)g_tc_stats.warm_done,
         (unsigned long long)g_tc_stats.warm_total,
         (unsigned long long)g_tc_stats.warm_failed,
         (unsigned long long)(g_tc_stats.warm_bytes >> 20),
         (unsigned long long)(g_tc_stats.peak_footprint >> 20),
         dir.UTF8String);
}

// ---- resident registry + capped LRU (cache-proven textures only) ----
static int dm_tc_guest_hash_matches(const tex_t *, const char *);
// Defined in dm_peak_log.inc (included after this file): true when the
// texture root has actually been used as a pass attachment.
static int dm_peak_rt_tagged(id<MTLTexture>);
typedef struct {
    uint64_t serial;
    alias_key ak;
    char sha[65];
    id<MTLTexture> mt;          // strong while resident, nil when evicted
    uint64_t bytes, last_frame, source_size;
    int w, h, format, mips, resident;
    int packaged;               // holder is NvPkg; evict re-verifies guest hash
    int captured;               // test9: content captured at copy_b2t upload
    uint64_t capture_gpu_writes; // GPU-write count at capture; evict needs equal
    tex_t tex;                  // snapshot for evict-time deswizzle re-verify
} dm_tc_entry;
static dm_tc_entry *g_tc_entries;
static uint32_t g_tc_nentries, g_tc_entries_cap;

static int dm_tc_unity_bpp(int format) {   // supported evictable formats only
    switch (format) {
        case 4: return 4;    // RGBA32
        case 1: return 1;    // Alpha8
        default: return 0;   // RGB24/BC/other: cached on disk, never evicted here
    }
}
static uint64_t dm_tc_linear_size(int w, int h, int mips, int bpp) {
    uint64_t total = 0;
    for (int l = 0; l < mips; l++)
        total += (uint64_t)MAX(w >> l, 1) * (uint64_t)MAX(h >> l, 1) * (uint64_t)bpp;
    return total;
}
static void dm_tc_recount_locked(void) {
    uint64_t n = 0, bytes = 0;
    for (uint32_t i = 0; i < g_tc_nentries; i++)
        if (g_tc_entries[i].resident) { n++; bytes += g_tc_entries[i].bytes; }
    g_tc_stats.registered_n = g_tc_nentries;
    g_tc_stats.resident_n = n;
    g_tc_stats.resident_bytes = bytes;
    g_tc_stats.cap_bytes = dm_texcache_cap();
}
static dm_tc_entry *dm_tc_find_mt_locked(id<MTLTexture> mt) {
    for (uint32_t i = 0; i < g_tc_nentries; i++)
        if (g_tc_entries[i].resident && g_tc_entries[i].mt == mt) return &g_tc_entries[i];
    return NULL;
}
static int dm_texcache_is_resident(id<MTLTexture> mt) {
    if (!mt || !g_tc_nentries) return 0;
    pthread_mutex_lock(&g_tc_mu);
    int r = dm_tc_find_mt_locked(mt) != NULL;
    pthread_mutex_unlock(&g_tc_mu);
    return r;
}
static void dm_texcache_touch(id<MTLTexture> mt) {
    if (!mt || !g_tc_nentries) return;
    pthread_mutex_lock(&g_tc_mu);
    dm_tc_entry *e = dm_tc_find_mt_locked(mt);
    if (e) e->last_frame = atomic_load(&g_cur_frame);
    pthread_mutex_unlock(&g_tc_mu);
}
static NSMutableDictionary<NSNumber *, NSNumber *> *g_tc_gpu_writes;
static pthread_mutex_t g_tc_write_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_tc_any_captured;
// Called from gpu_tex_mark (overlay hook) for every GPU write mark;
// only captured serials are counted, everything else is one lookup.
static void dm_texcache_gpu_write(uint64_t serial) {
    if (!serial || !atomic_load(&g_tc_any_captured)) return;
    pthread_mutex_lock(&g_tc_write_mu);
    NSNumber *n = g_tc_gpu_writes[@(serial)];
    if (n) g_tc_gpu_writes[@(serial)] = @(n.unsignedLongLongValue + 1);
    pthread_mutex_unlock(&g_tc_write_mu);
}
static uint64_t dm_tc_gpu_write_count(uint64_t serial) {
    pthread_mutex_lock(&g_tc_write_mu);
    uint64_t n = g_tc_gpu_writes[@(serial)].unsignedLongLongValue;
    pthread_mutex_unlock(&g_tc_write_mu);
    return n;
}
static void dm_texcache_forget(uint64_t serial) {
    pthread_mutex_lock(&g_tc_write_mu);
    [g_tc_gpu_writes removeObjectForKey:@(serial)];
    pthread_mutex_unlock(&g_tc_write_mu);
    if (!g_tc_nentries) return;
    pthread_mutex_lock(&g_tc_mu);
    for (uint32_t i = 0; i < g_tc_nentries;)
        if (g_tc_entries[i].serial == serial) {
            g_tc_entries[i].mt = nil;
            g_tc_entries[i] = g_tc_entries[--g_tc_nentries];
        } else i++;
    dm_tc_recount_locked();
    pthread_mutex_unlock(&g_tc_mu);
}
// Evict LRU registered textures until resident <= limit. Caller holds
// g_tc_mu. Never evicts `keep`, never a texture touched this frame, and
// only unregisters alias/serial entries still pointing at the texture;
// the MTLTexture itself is released through defer_obj_release, which is
// fence-checked against in-flight submissions.
static void dm_tc_enforce_age_locked(uint64_t limit, id<MTLTexture> keep, const char *why,
                                     uint64_t min_age_frames, uint64_t byte_budget) {
    dm_tc_recount_locked();
    uint64_t frame = atomic_load(&g_cur_frame);
    uint64_t evict0 = g_tc_stats.evict_bytes;
    while (g_tc_stats.resident_bytes > limit) {
        if (byte_budget && g_tc_stats.evict_bytes - evict0 >= byte_budget) break;
        dm_tc_entry *victim = NULL;
        for (uint32_t i = 0; i < g_tc_nentries; i++) {
            dm_tc_entry *e = &g_tc_entries[i];
            if (!e->resident || e->mt == keep || e->last_frame >= frame) continue;
            if (min_age_frames && frame - e->last_frame < min_age_frames) continue;  // plateau: only stale LRU
            if (!victim || e->last_frame < victim->last_frame) victim = e;
        }
        if (!victim) break;
        id<MTLTexture> mt = victim->mt;
        // Never evict GPU-written content (drawn/cleared/copied into): the
        // disk cache holds the asset bytes, not the GPU result. Mark the
        // entry non-evictable by ageing it to now and try the next victim;
        // bounded by the entry count because last_frame only moves forward.
        if (victim->captured) {
            // Captured content is evictable only while no GPU write has
            // touched it since the captured upload (the upload's own
            // gpu_tex_mark precedes capture and is not counted).
            if (dm_tc_gpu_write_count(victim->serial) != victim->capture_gpu_writes) {
                g_tc_stats.evict_skipped_capture_dirty++;
                victim->last_frame = frame;
                continue;
            }
        } else if (gpu_tex_written(victim->serial)) {
            g_tc_stats.evict_skipped_gpu_written++;
            victim->last_frame = frame;
            continue;
        }
        // Never evict a texture actually used as a render target, even
        // if it registered as a hash-proven asset first (COMPRESSIBLE
        // relax): attachment use means the GPU result is the content.
        if (dm_peak_rt_tagged(mt)) {
            g_tc_stats.evict_skipped_rt++;
            victim->last_frame = frame;
            continue;
        }
        if (victim->packaged) {
            // Packaged/CPU-written: guest storage is ground truth and may
            // have changed since registration. Re-verify the guest hash
            // before dropping the Metal copy; on mismatch unregister
            // without evicting (content stays exactly as today).
            pthread_mutex_lock(&g_smu);
            id holder = hm_get_id(&g_by_serial, &victim->serial);
            int holder_ok = [holder isKindOfClass:[NvPkg class]] &&
                            ((NvPkg *)holder)->tex == mt && !((NvPkg *)holder)->spare;
            pthread_mutex_unlock(&g_smu);
            if (!holder_ok) {
                g_tc_stats.evict_skipped_holder++;
                victim->last_frame = frame;
                continue;
            }
            if (!dm_tc_guest_hash_matches(&victim->tex, victim->sha)) {
                g_tc_stats.evict_skipped_dirty++;
                // Dirty: no longer cache-proven. Drop the registry entry
                // (swap-remove) and keep the texture resident untouched.
                uint32_t vi = (uint32_t)(victim - g_tc_entries);
                g_tc_entries[vi].mt = nil;
                g_tc_entries[vi] = g_tc_entries[--g_tc_nentries];
                dm_tc_recount_locked();
                continue;
            }
            // Drop the NvPkg holder so the next resolve re-uploads from
            // the hash-verified guest bytes through the packaged branch.
            pthread_mutex_lock(&g_smu);
            void *old = nvn_hm_del(&g_by_serial, &victim->serial);
            if (old) CFRelease(old);
            g_ser_gen++;
            pthread_mutex_unlock(&g_smu);
            defer_obj_release(mt);
            victim->mt = nil;
            victim->resident = 0;
            g_tc_stats.evictions++;
            g_tc_stats.evict_bytes += victim->bytes;
            dm_tc_recount_locked();
            continue;
        }
        pthread_mutex_lock(&g_smu);
        if (hm_get_id(&g_alias, &victim->ak) == mt) {
            void *old = nvn_hm_del(&g_alias, &victim->ak);
            if (old) CFRelease(old);
            if (g_alias_set) CFSetRemoveValue(g_alias_set, (__bridge const void *)mt);
            g_alias_evicted++;
        }
        if (hm_get_id(&g_by_serial, &victim->serial) == mt) {
            void *old = nvn_hm_del(&g_by_serial, &victim->serial);
            if (old) CFRelease(old);
        }
        g_ser_gen++;
        pthread_mutex_unlock(&g_smu);
        defer_obj_release(mt);
        victim->mt = nil;
        victim->resident = 0;
        g_tc_stats.evictions++;
        g_tc_stats.evict_bytes += victim->bytes;
        dm_tc_recount_locked();
        static unsigned logged;
        if (logged++ < 8 || g_tc_stats.evictions % 64 == 0)
            MLOG("[texcache] evict why=%s ser=%llu %dx%d bytes=%lluMB resident=%lluMB cap=%lluMB evictions=%llu",
                 why, (unsigned long long)victim->serial, victim->w, victim->h,
                 (unsigned long long)(victim->bytes >> 20),
                 (unsigned long long)(g_tc_stats.resident_bytes >> 20),
                 (unsigned long long)(limit >> 20),
                 (unsigned long long)g_tc_stats.evictions);
    }
    if (!min_age_frames && !byte_budget && g_tc_stats.resident_bytes > limit) {
        // Cap could not be reached (every victim GPU-written/RT-tagged/
        // holder/dirty/keep/this-frame). Counted + logged, never silent:
        // resident<=cap is the claim, this line is its exception proof.
        g_tc_stats.enforce_over_cap++;
        static unsigned over_logged;
        if (over_logged++ < 8 || g_tc_stats.enforce_over_cap % 64 == 0)
            MLOG("[texcache] enforce over cap why=%s resident=%lluMB cap=%lluMB over_cap=%llu evict_skipped gpu_written=%llu rt=%llu dirty=%llu holder=%llu",
                 why, (unsigned long long)(g_tc_stats.resident_bytes >> 20),
                 (unsigned long long)(limit >> 20),
                 (unsigned long long)g_tc_stats.enforce_over_cap,
                 (unsigned long long)g_tc_stats.evict_skipped_gpu_written,
                 (unsigned long long)g_tc_stats.evict_skipped_rt,
                 (unsigned long long)g_tc_stats.evict_skipped_dirty,
                 (unsigned long long)g_tc_stats.evict_skipped_holder);
    }
}
static void dm_tc_enforce_locked(uint64_t limit, id<MTLTexture> keep, const char *why) {
    dm_tc_enforce_age_locked(limit, keep, why, 0, 0);
}
static void dm_texcache_pressure(int percent) {   // 50 avail<150MB, 25 memory warning
    if (!dm_texcache_enabled() || !g_tc_nentries) return;
    pthread_mutex_lock(&g_tc_mu);
    uint64_t before = 0;
    dm_tc_recount_locked(); before = g_tc_stats.resident_bytes;
    dm_tc_enforce_locked(dm_texcache_cap() * (uint64_t)percent / 100, nil, "pressure");
    if (before != g_tc_stats.resident_bytes)
        MLOG("[texcache] pressure evict to %d%% cap: resident %lluMB -> %lluMB evictions=%llu",
             percent, (unsigned long long)(before >> 20),
             (unsigned long long)(g_tc_stats.resident_bytes >> 20),
             (unsigned long long)g_tc_stats.evictions);
    pthread_mutex_unlock(&g_tc_mu);
}
// Small win §6 #3: spare cap. Keep the re-upload spare only up to a size
// cap (default 16 MiB, so the 8 MiB movie frame keeps its spare); larger
// spares are retired instead of holding a second copy.
static int dm_texcache_spare_keep(id<MTLTexture> old) {
    const char *e = getenv("DM_PEAK_SPARE_MAX_MB");
    long mb = e ? atol(e) : 16;
    return !old || (int64_t)old.allocatedSize <= ((int64_t)mb << 20);
}
static uint64_t dm_texcache_spare_trim(void) {   // pressure: drop all spares
    uint64_t bytes = 0; unsigned n = 0;
    pthread_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        if (!g_by_serial.vals[i]) continue;
        id holder = (__bridge id)g_by_serial.vals[i];
        if (![holder isKindOfClass:[NvPkg class]]) continue;
        NvPkg *pk = holder;
        if (pk->spare) {
            bytes += pk->spare.allocatedSize; n++;
            defer_obj_release(pk->spare);
            pk->spare = nil; pk->spare_fence = 0;
        }
    }
    if (n) g_ser_gen++;
    pthread_mutex_unlock(&g_smu);
    pthread_mutex_lock(&g_tc_mu);
    g_tc_stats.spare_trimmed += n;
    g_tc_stats.spare_trim_bytes += bytes;
    pthread_mutex_unlock(&g_tc_mu);
    return bytes;
}
// Small win §6 #4: release idle upload staging slot blocks under
// pressure, only when no upload batch is in flight.
static uint64_t dm_texcache_staging_trim(void) {
    if (g_up_cb || atomic_load(&g_up_pending)) return 0;
    uint64_t bytes = 0;
    for (int i = 0; i < 3; i++) {
        if (g_up_slot_blk[i] && g_up_slot_blk[i] != g_up_block) {
            bytes += g_up_slot_blk[i].length;
            defer_obj_release(g_up_slot_blk[i]);
            g_up_slot_blk[i] = nil;
        }
    }
    pthread_mutex_lock(&g_tc_mu);
    if (bytes) { g_tc_stats.staging_trimmed++; g_tc_stats.staging_trim_bytes += bytes; }
    pthread_mutex_unlock(&g_tc_mu);
    return bytes;
}
// Upload cache linear bytes into a fresh private texture (reload /
// initial-content-missing path). Synchronous and bounded to one texture;
// the wait is the stall the watcher counts.
static int dm_tc_upload_linear(const tex_t *t, id<MTLTexture> mt,
                               const uint8_t *raw, const dm_tc_row *r) {
    int bpp = dm_tc_unity_bpp(r->format);
    if (!bpp || !g_q) return 0;
    id<MTLBuffer> stg = [g_dev newBufferWithBytes:raw length:(NSUInteger)r->source_size
                                          options:MTLResourceStorageModeShared];
    if (!stg) return 0;
    res_add(stg);
    id<MTLCommandBuffer> cb = [g_q commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    size_t off = 0;
    for (int l = 0; l < r->mips; l++) {
        uint32_t w = MAX((uint32_t)r->w >> l, 1u), h = MAX((uint32_t)r->h >> l, 1u);
        size_t row = (size_t)w * (size_t)bpp;
        [b copyFromBuffer:stg sourceOffset:off sourceBytesPerRow:row
            sourceBytesPerImage:row * h sourceSize:MTLSizeMake(w, h, 1)
              toTexture:mt destinationSlice:0 destinationLevel:(NSUInteger)l
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        off += row * h;
    }
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    defer_obj_release(stg);
    (void)t;
    return cb.error == nil;
}
// Deswizzle guest bytes and compare SHA-256 to a manifest sha. Used at
// registration and again at evict time for packaged/CPU-written textures.
static int dm_tc_guest_hash_matches(const tex_t *t, const char *sha) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int levels = t->d.levels ? t->d.levels : 1;
    if (!bpb || bw != 1 || bh != 1 || !t->mem) return 0;
    CC_SHA256_CTX ctx; CC_SHA256_Init(&ctx);
    int ok = 1;
    for (int l = 0; ok && l < levels; l++) {
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u);
        size_t pitch = (size_t)w * (size_t)bpb;
        uint8_t *buf = malloc(pitch * h);
        if (!buf || nvn_deswizzle(&t->d, (unsigned)l, 0, t->mem, buf, pitch)) ok = 0;
        else CC_SHA256_Update(&ctx, buf, (CC_LONG)(pitch * h));
        free(buf);
    }
    if (!ok) return 0;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[65];
    for (unsigned i = 0; i < sizeof digest; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = 0;
    return !strcmp(hex, sha);
}
static void dm_tc_count_miss(uint64_t *bucket) {
    pthread_mutex_lock(&g_tc_mu);
    (*bucket)++; g_tc_stats.misses++; g_tc_stats.fallbacks++;
    pthread_mutex_unlock(&g_tc_mu);
}
// Attempt-once set for have/shared resolves (hashing on every resolve would
// tax the draw path). Packaged/ordinary creation attempts are once per
// creation by construction and are not gated by this set.
static NSMutableSet<NSNumber *> *g_tc_attempted;
static int dm_tc_attempt_once(uint64_t serial) {
    pthread_mutex_lock(&g_tc_mu);
    if (!g_tc_attempted) g_tc_attempted = [NSMutableSet set];
    if ([g_tc_attempted containsObject:@(serial)]) {
        pthread_mutex_unlock(&g_tc_mu);
        return 0;
    }
    if (g_tc_attempted.count > 16384) [g_tc_attempted removeAllObjects];
    [g_tc_attempted addObject:@(serial)];
    pthread_mutex_unlock(&g_tc_mu);
    return 1;
}
// Register a texture as cache-proven evictable, from any tex_mtl_ branch.
// Proof is identical everywhere: deswizzled guest bytes hash to a manifest
// row, w/h/mips/dimension/image-count match, exact-linear source (padded
// rows excluded: reload upload assumes tight rows), cache file on disk.
// branch: 0 ordinary, 1 packaged, 2 shared/alias, 3 have/serial.
// Returns 1 when registered (or already registered for this mt).
static int dm_texcache_try_register(const tex_t *t, id<MTLTexture> mt, int branch) {
    pthread_mutex_lock(&g_tc_mu);
    if (branch == 0) g_tc_stats.att_ordinary++;
    else if (branch == 1) g_tc_stats.att_packaged++;
    else if (branch == 2) g_tc_stats.att_shared++;
    else g_tc_stats.att_have++;
    int already = dm_tc_find_mt_locked(mt) != NULL;
    if (already) g_tc_stats.r_already++;
    pthread_mutex_unlock(&g_tc_mu);
    if (already) return 1;
    if (!dm_texcache_enabled()) { dm_tc_count_miss(&g_tc_stats.r_disabled); return 0; }
    if (!t->mem || !t->pool) { dm_tc_count_miss(&g_tc_stats.r_no_mem); return 0; }
    if (t->d.target != 1) { dm_tc_count_miss(&g_tc_stats.r_target); return 0; }
    if (t->d.samples > 1 || fmt_compressed(t->d.format) || fmt_depth(t->d.format)) {
        dm_tc_count_miss(&g_tc_stats.r_format); return 0;
    }
    // Flags gate, split per flag (test5: flags=667/735, registered=0,
    // hash_no_match only 9 -- the merged bucket hid which flag).
    // COMPRESSIBLE alone is relaxed to the hash proof below, and only
    // there: classic code treats COMPRESSIBLE as a render-target marker
    // (legacy_initial_content refuses it), so registration still needs
    // deswizzled guest bytes hashing to a manifest row + exact-linear
    // w/h/mips + cache file on disk, and eviction still skips
    // GPU-written and RT-tagged textures. A true render target has no
    // asset bytes to hash-match and stays unregistered. IMAGE
    // (shader-write) and every other flag stay rejected, always.
    // DM_TEXCACHE_FLAGS=old restores the merged gate exactly.
    {
        uint32_t fl = t->d.flags;
        uint32_t bad = fl & (NVN_TEXTURE_FLAGS_IMAGE |
                             NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET |
                             NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY |
                             NVN_TEXTURE_FLAGS_VIDEO_DECODE);
        int compressible = (fl & NVN_TEXTURE_FLAGS_COMPRESSIBLE) != 0;
        const char *fe = getenv("DM_TEXCACHE_FLAGS");
        int flags_old = fe && !strcmp(fe, "old");
        if (bad || (compressible && flags_old)) {
            pthread_mutex_lock(&g_tc_mu);
            if (fl & NVN_TEXTURE_FLAGS_IMAGE) g_tc_stats.r_flag_image++;
            if (compressible) g_tc_stats.r_flag_compressible++;
            if (fl & NVN_TEXTURE_FLAGS_LINEAR) g_tc_stats.r_flag_linear++;
            if (fl & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) g_tc_stats.r_flag_linear_rt++;
            if (fl & NVN_TEXTURE_FLAGS_SPARSE) g_tc_stats.r_flag_sparse++;
            if (fl & NVN_TEXTURE_FLAGS_DISPLAY) g_tc_stats.r_flag_display++;
            if (fl & NVN_TEXTURE_FLAGS_VIDEO_DECODE) g_tc_stats.r_flag_video++;
            pthread_mutex_unlock(&g_tc_mu);
            static unsigned flag_logged;
            if (flag_logged++ < 8)
                MLOG("[texcache] flags reject branch=%d ser=%llu flags=%#x %ux%u fmt=%#x (per-flag buckets in [peak-ram])",
                     branch, (unsigned long long)t->serial, fl,
                     t->d.width, t->d.height, t->d.format);
            dm_tc_count_miss(&g_tc_stats.r_flags); return 0;
        }
        if (compressible) {
            // Relaxed only with every guard: guest bytes readable (not
            // CPU_NO_ACCESS/VIRTUAL pool), not GPU-written, not already
            // used as a render target. Hash proof below decides.
            if ((t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS |
                                   NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
                gpu_tex_written(t->serial) || dm_peak_rt_tagged(mt)) {
                pthread_mutex_lock(&g_tc_mu);
                g_tc_stats.r_flag_compressible++;
                pthread_mutex_unlock(&g_tc_mu);
                dm_tc_count_miss(&g_tc_stats.r_flags); return 0;
            }
            pthread_mutex_lock(&g_tc_mu);
            g_tc_stats.compressible_relaxed++;
            pthread_mutex_unlock(&g_tc_mu);
            static unsigned relaxed_logged;
            if (relaxed_logged++ < 8)
                MLOG("[texcache] compressible_relaxed branch=%d ser=%llu flags=%#x %ux%u fmt=%#x: hash proof decides",
                     branch, (unsigned long long)t->serial, fl,
                     t->d.width, t->d.height, t->d.format);
        }
    }
    // GPU-written / RT-tagged content is never cache-proven, any flags:
    // the disk cache holds asset bytes, not the GPU result.
    if (gpu_tex_written(t->serial)) { dm_tc_count_miss(&g_tc_stats.r_gpu_written); return 0; }
    if (dm_peak_rt_tagged(mt)) { dm_tc_count_miss(&g_tc_stats.r_rt_tagged); return 0; }
    // Ordinary branch keeps the old cpu-written exclusion (packaged branch
    // is where CPU-written textures legitimately register, with evict-time
    // guest re-verify). has_layout textures only reach here packaged.
    if (branch == 0 && (t->has_layout || tex_cpu_written(t->serial))) {
        dm_tc_count_miss(&g_tc_stats.r_cpu_written); return 0;
    }
    pthread_mutex_lock(&g_tc_mu);
    int have_manifest = dm_tc_parse_manifest();
    pthread_mutex_unlock(&g_tc_mu);
    if (!have_manifest) { dm_tc_count_miss(&g_tc_stats.r_disabled); return 0; }
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int levels = t->d.levels ? t->d.levels : 1;
    if (!bpb || bw != 1 || bh != 1) { dm_tc_count_miss(&g_tc_stats.r_format); return 0; }
    uint64_t linear = dm_tc_linear_size((int)t->d.width, (int)t->d.height, levels, bpb);
    pthread_mutex_lock(&g_tc_mu);
    int candidate = [g_tc_sizes containsObject:@(linear)];
    pthread_mutex_unlock(&g_tc_mu);
    if (!candidate) { dm_tc_count_miss(&g_tc_stats.r_size_not_candidate); return 0; }
    // Hash guest bytes (candidate sizes only, attempt-once per serial on
    // the resolve branches).
    CC_SHA256_CTX ctx; CC_SHA256_Init(&ctx);
    int ok = 1;
    for (int l = 0; ok && l < levels; l++) {
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u);
        size_t pitch = (size_t)w * (size_t)bpb;
        uint8_t *buf = malloc(pitch * h);
        if (!buf || nvn_deswizzle(&t->d, (unsigned)l, 0, t->mem, buf, pitch)) ok = 0;
        else CC_SHA256_Update(&ctx, buf, (CC_LONG)(pitch * h));
        free(buf);
    }
    if (!ok) { dm_tc_count_miss(&g_tc_stats.r_hash_no_match); return 0; }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[65];
    for (unsigned i = 0; i < sizeof digest; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = 0;
    pthread_mutex_lock(&g_tc_mu);
    NSNumber *idx = g_tc_by_sha[@(hex)];
    dm_tc_row row; memset(&row, 0, sizeof row);
    int have_row = idx && (row = g_tc_rows[idx.unsignedIntValue], 1);
    pthread_mutex_unlock(&g_tc_mu);
    if (!have_row) { dm_tc_count_miss(&g_tc_stats.r_hash_no_match); return 0; }
    if ((uint64_t)row.source_size != linear) {
        dm_tc_count_miss(&g_tc_stats.r_padded_source); return 0;
    }
    if (!(row.w == (int)t->d.width && row.h == (int)t->d.height &&
          row.mips == levels && row.dimension == 2 && row.image_count == 1 &&
          dm_tc_unity_bpp(row.format) == bpb && !row.unknown_whf)) {
        dm_tc_count_miss(&g_tc_stats.r_wh_mismatch); return 0;
    }
    NSString *dir = dm_tc_cache_dir();
    struct stat cst;
    if (!dir || stat(dm_tc_cache_path(dir, hex).fileSystemRepresentation, &cst)) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.cache_missing++; g_tc_stats.misses++; g_tc_stats.fallbacks++;
        pthread_mutex_unlock(&g_tc_mu);
        return 0;
    }
    alias_key ak; memset(&ak, 0, sizeof ak);
    ak.pool = (uint64_t)(uintptr_t)t->pool; ak.off = t->off; ak.d = t->d;
    nvn2_rgba8_alias(&ak);
    pthread_mutex_lock(&g_tc_mu);
    if (dm_tc_find_mt_locked(mt)) {   // raced registration
        g_tc_stats.r_already++;
        pthread_mutex_unlock(&g_tc_mu);
        return 1;
    }
    if (g_tc_nentries == g_tc_entries_cap) {
        g_tc_entries_cap = g_tc_entries_cap ? g_tc_entries_cap * 2 : 256;
        g_tc_entries = realloc(g_tc_entries, g_tc_entries_cap * sizeof *g_tc_entries);
    }
    if (g_tc_entries) {
        dm_tc_entry *e = &g_tc_entries[g_tc_nentries++];
        memset(e, 0, sizeof *e);
        e->serial = t->serial; e->ak = ak;
        snprintf(e->sha, sizeof e->sha, "%s", hex);
        e->mt = mt; e->bytes = mt.allocatedSize;
        e->last_frame = atomic_load(&g_cur_frame);
        e->source_size = (uint64_t)row.source_size;
        e->w = row.w; e->h = row.h; e->format = row.format; e->mips = row.mips;
        e->resident = 1;
        e->packaged = branch == 1;
        e->tex = *t;
    }
    g_tc_stats.hits++;
    dm_tc_recount_locked();
    pthread_mutex_unlock(&g_tc_mu);
    return 1;
}

// ---- test9 copy-source capture (see header proof) ----
// Called from copy_b2t (overlay hook) after gpu_tex_mark and before
// the blit is encoded, with the CPU-readable staging source. Only a
// full level-0 single-mip upload of an uncompressed 2D texture is
// captured; anything else is counted and left exactly as today.
static int dm_texcache_capture_enabled(void) {
    const char *e = getenv("DM_TEXCACHE_CAPTURE");
    return dm_texcache_enabled() && !(e && !strcmp(e, "0"));
}
static void dm_texcache_capture_copy(const tex_t *t, id<MTLTexture> mt,
                                     const void *src, uint64_t src_bytes,
                                     size_t row, uint32_t rw, uint32_t rh,
                                     int32_t xoff, int32_t yoff, int32_t zoff,
                                     unsigned level, unsigned layer0, int nz) {
    if (!t || !mt || !src || !dm_texcache_capture_enabled()) return;
    pthread_mutex_lock(&g_tc_mu);
    g_tc_stats.capture_attempts++;
    pthread_mutex_unlock(&g_tc_mu);
    int unity_format = 0, bpp = 0;
    if (t->d.format == NVN_FORMAT_RGBA8 || t->d.format == NVN_FORMAT_RGBA8_SRGB) {
        unity_format = 4; bpp = 4;   // RGBA32
    } else if (t->d.format == NVN_FORMAT_R8) {
        unity_format = 1; bpp = 1;   // Alpha8
    }
    uint32_t bad_flags = t->d.flags & (NVN_TEXTURE_FLAGS_IMAGE |
        NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET |
        NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY |
        NVN_TEXTURE_FLAGS_VIDEO_DECODE);
    int levels = t->d.levels ? t->d.levels : 1;
    if (!bpp || bad_flags || t->d.target != 1 || t->d.samples > 1 ||
        fmt_compressed(t->d.format) || fmt_depth(t->d.format)) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_skip_format++;
        pthread_mutex_unlock(&g_tc_mu);
        return;
    }
    if (levels != 1 || level != 0 || layer0 != 0 || nz != 1 ||
        xoff != 0 || yoff != 0 || zoff != 0 ||
        rw != t->d.width || rh != t->d.height ||
        row < (size_t)rw * (size_t)bpp ||
        src_bytes < (uint64_t)row * (rh - 1) + (uint64_t)rw * (uint64_t)bpp) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_skip_partial++;
        pthread_mutex_unlock(&g_tc_mu);
        return;
    }
    uint64_t linear = (uint64_t)rw * (uint64_t)rh * (uint64_t)bpp;
    const char *me = getenv("DM_TEXCACHE_CAPTURE_MIN_KB");
    uint64_t min_bytes = (uint64_t)(me ? atol(me) : 128) << 10;
    if (linear < min_bytes || linear > DM_TEXCACHE_MAX_SOURCE) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_skip_small++;
        pthread_mutex_unlock(&g_tc_mu);
        return;
    }
    if (dm_peak_rt_tagged(mt)) {   // already used as a render target
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_skip_format++;
        pthread_mutex_unlock(&g_tc_mu);
        return;
    }
    // Hash the exact uploaded bytes, row padding stripped.
    const uint8_t *bytes = (const uint8_t *)src;
    size_t tight = (size_t)rw * (size_t)bpp;
    CC_SHA256_CTX ctx; CC_SHA256_Init(&ctx);
    if (row == tight) CC_SHA256_Update(&ctx, bytes, (CC_LONG)linear);
    else for (uint32_t y = 0; y < rh; y++)
        CC_SHA256_Update(&ctx, bytes + (size_t)y * row, (CC_LONG)tight);
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[65];
    for (unsigned i = 0; i < sizeof digest; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = 0;
    // Manifest hit is counted (root-cause proof on device) but never
    // required: identity rests on the captured bytes themselves.
    int manifest_hit = 0;
    pthread_mutex_lock(&g_tc_mu);
    if (dm_tc_parse_manifest() && g_tc_by_sha[@(hex)]) {
        dm_tc_row *r = &g_tc_rows[g_tc_by_sha[@(hex)].unsignedIntValue];
        manifest_hit = r->w == (int)rw && r->h == (int)rh && r->mips == 1 &&
                       dm_tc_unity_bpp(r->format) == bpp &&
                       (uint64_t)r->source_size == linear;
    }
    if (manifest_hit) g_tc_stats.capture_manifest_hit++;
    pthread_mutex_unlock(&g_tc_mu);
    NSString *dir = dm_tc_cache_dir();
    if (!dir) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_write_fail++;
        pthread_mutex_unlock(&g_tc_mu);
        return;
    }
    [NSFileManager.defaultManager createDirectoryAtPath:dir
                            withIntermediateDirectories:YES attributes:nil error:nil];
    struct stat cst;
    int file_hit = !stat(dm_tc_cache_path(dir, hex).fileSystemRepresentation, &cst) &&
                   cst.st_size > (off_t)sizeof(dm_tc_header);
    if (file_hit) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.capture_file_hit++;
        pthread_mutex_unlock(&g_tc_mu);
    } else {
        // Store the captured bytes in the same hash-verified cache.
        const uint8_t *raw = bytes;
        uint8_t *tight_buf = NULL;
        if (row != tight) {
            tight_buf = malloc((size_t)linear);
            if (!tight_buf) {
                pthread_mutex_lock(&g_tc_mu);
                g_tc_stats.capture_write_fail++;
                pthread_mutex_unlock(&g_tc_mu);
                return;
            }
            for (uint32_t y = 0; y < rh; y++)
                memcpy(tight_buf + (size_t)y * tight, bytes + (size_t)y * row, tight);
            raw = tight_buf;
        }
        dm_tc_row rowrec; memset(&rowrec, 0, sizeof rowrec);
        rowrec.w = (int)rw; rowrec.h = (int)rh; rowrec.format = unity_format;
        rowrec.mips = 1; rowrec.source_size = (int64_t)linear;
        snprintf(rowrec.sha, sizeof rowrec.sha, "%s", hex);
        uint64_t written = 0;
        int ok = dm_tc_cache_write(dir, &rowrec, raw, &written);
        free(tight_buf);
        pthread_mutex_lock(&g_tc_mu);
        if (ok) { g_tc_stats.capture_written++; g_tc_stats.capture_bytes_written += written; }
        else g_tc_stats.capture_write_fail++;
        pthread_mutex_unlock(&g_tc_mu);
        if (!ok) return;   // no disk proof, no registration: today's game
    }
    alias_key ak; memset(&ak, 0, sizeof ak);
    ak.pool = (uint64_t)(uintptr_t)t->pool; ak.off = t->off; ak.d = t->d;
    nvn2_rgba8_alias(&ak);
    // Start counting GPU writes for this serial from this capture;
    // the upload's own mark already happened and is not counted.
    pthread_mutex_lock(&g_tc_write_mu);
    if (!g_tc_gpu_writes) g_tc_gpu_writes = [NSMutableDictionary dictionary];
    g_tc_gpu_writes[@(t->serial)] = @0;
    pthread_mutex_unlock(&g_tc_write_mu);
    atomic_store(&g_tc_any_captured, 1);
    pthread_mutex_lock(&g_tc_mu);
    dm_tc_entry *e = NULL;
    for (uint32_t i = 0; i < g_tc_nentries; i++)
        if (g_tc_entries[i].serial == t->serial) { e = &g_tc_entries[i]; break; }
    if (!e) {
        if (g_tc_nentries == g_tc_entries_cap) {
            g_tc_entries_cap = g_tc_entries_cap ? g_tc_entries_cap * 2 : 256;
            g_tc_entries = realloc(g_tc_entries, g_tc_entries_cap * sizeof *g_tc_entries);
        }
        if (!g_tc_entries) { pthread_mutex_unlock(&g_tc_mu); return; }
        e = &g_tc_entries[g_tc_nentries++];
        memset(e, 0, sizeof *e);
    }
    e->serial = t->serial; e->ak = ak;
    snprintf(e->sha, sizeof e->sha, "%s", hex);
    e->mt = mt; e->bytes = mt.allocatedSize;
    e->last_frame = atomic_load(&g_cur_frame);
    e->source_size = linear;
    e->w = (int)rw; e->h = (int)rh; e->format = unity_format; e->mips = 1;
    e->resident = 1; e->packaged = 0; e->captured = 1;
    e->capture_gpu_writes = 0;
    e->tex = *t;
    g_tc_stats.capture_registered++;
    uint64_t registered = g_tc_stats.capture_registered;
    dm_tc_recount_locked();
    uint64_t resident_mb = g_tc_stats.resident_bytes >> 20;
    dm_tc_enforce_locked(dm_texcache_cap(), mt, "cap-capture");
    pthread_mutex_unlock(&g_tc_mu);
    if (registered <= 8 || registered % 64 == 0)
        MLOG("[texcache] capture registered ser=%llu %ux%u fmt=%#x bytes=%lluMB manifest_hit=%d resident=%lluMB cap=%lluMB capture_registered=%llu",
             (unsigned long long)t->serial, rw, rh, t->d.format,
             (unsigned long long)(linear >> 20), manifest_hit,
             (unsigned long long)resident_mb,
             (unsigned long long)(dm_texcache_cap() >> 20),
             (unsigned long long)registered);
}

// Branch hooks wired by the overlay in tex_mtl_ (test3 fix: registration
// was ordinary-branch-only and every early exit was uncounted).
static void dm_texcache_register_packaged(const tex_t *t, id<MTLTexture> mt) {
    if (dm_texcache_try_register(t, mt, 1)) {
        pthread_mutex_lock(&g_tc_mu);
        dm_tc_enforce_locked(dm_texcache_cap(), mt, "cap-packaged");
        pthread_mutex_unlock(&g_tc_mu);
    }
}
static void dm_texcache_register_resolved(const tex_t *t, id holder, int branch) {
    if (![holder conformsToProtocol:@protocol(MTLTexture)]) return;
    id<MTLTexture> mt = (id<MTLTexture>)holder;
    dm_texcache_touch(mt);   // LRU touch on every resolve
    if (!dm_tc_attempt_once(t->serial)) return;   // hash attempt once per serial
    if (dm_texcache_try_register(t, mt, branch)) {
        pthread_mutex_lock(&g_tc_mu);
        dm_tc_enforce_locked(dm_texcache_cap(), mt, "cap-resolved");
        pthread_mutex_unlock(&g_tc_mu);
    }
}
// Periodic cap enforcement (every 300-frame stat): same-frame bursts and
// branch registrations can exceed cap between creations; this closes the
// hole audit §1 named. Observe-then-evict only registered proven textures.
static void dm_texcache_periodic(void) {
    if (!dm_texcache_enabled() || !g_tc_nentries) return;
    pthread_mutex_lock(&g_tc_mu);
    dm_tc_recount_locked();
    uint64_t before = g_tc_stats.resident_bytes;
    if (before > dm_texcache_cap()) {
        dm_tc_enforce_locked(dm_texcache_cap(), nil, "periodic");
        g_tc_stats.periodic_enforces++;
        g_tc_stats.periodic_evict_bytes += before - g_tc_stats.resident_bytes;
        MLOG("[texcache] periodic enforce resident %lluMB -> %lluMB cap=%lluMB evictions=%llu",
             (unsigned long long)(before >> 20),
             (unsigned long long)(g_tc_stats.resident_bytes >> 20),
             (unsigned long long)(dm_texcache_cap() >> 20),
             (unsigned long long)g_tc_stats.evictions);
    }
    // Test13 long-play plateau guard (Hamza: RAM grows area by area,
    // 687MB frame300 -> 930MB frame15600, texcache pinned at cap).
    // Sitting at cap means every new area holds the full 384MB forever;
    // trim stale LRU (untouched >1800 frames ~30s) toward 75% of cap,
    // at most 32MB per 300-frame stat so no stat stalls, only proven
    // cache-backed textures through the same evict guards (GPU-written/
    // RT/dirty/holder still skip). Reload is from disk cache, quality
    // unchanged. DM_PEAK_PLATEAU=0 disables this trim only.
    static int plateau_on = -1;
    if (plateau_on < 0) { const char *e = getenv("DM_PEAK_PLATEAU"); plateau_on = !(e && !strcmp(e, "0")); }
    uint64_t target = dm_texcache_cap() * 3 / 4;
    if (plateau_on && target && g_tc_stats.resident_bytes > target) {
        uint64_t pbefore = g_tc_stats.resident_bytes;
        dm_tc_enforce_age_locked(target, nil, "plateau", 1800, 32ull << 20);
        if (g_tc_stats.resident_bytes < pbefore) {
            g_tc_stats.plateau_trims++;
            g_tc_stats.plateau_evict_bytes += pbefore - g_tc_stats.resident_bytes;
            MLOG("[peak-plateau] trim resident %lluMB -> %lluMB target=%lluMB cap=%lluMB plateau_trims=%llu plateau_evict=%lluMB evictions=%llu",
                 (unsigned long long)(pbefore >> 20),
                 (unsigned long long)(g_tc_stats.resident_bytes >> 20),
                 (unsigned long long)(target >> 20),
                 (unsigned long long)(dm_texcache_cap() >> 20),
                 (unsigned long long)g_tc_stats.plateau_trims,
                 (unsigned long long)(g_tc_stats.plateau_evict_bytes >> 20),
                 (unsigned long long)g_tc_stats.evictions);
        }
    }
    pthread_mutex_unlock(&g_tc_mu);
}
// Ordinary-texture creation hook (tex_mtl_): prove cache backing by
// deswizzling the guest bytes and hashing them against the manifest,
// then run today's initial-content path unchanged. Returns 1 when the
// texture content is handled (initial upload or cache upload), 0 when
// the caller must zero-fill exactly as today.
static int dm_texcache_initial(const tex_t *t, id<MTLTexture> mt) {
    // Registration attempt first (counted, miss-reason bucketed), then
    // today's initial-content path unchanged either way.
    int registered = dm_texcache_try_register(t, mt, 0);
    int handled = legacy_initial_content(t, mt);
    if (!handled && registered) {
        // Guest bytes proven cache-backed but not published: load from disk.
        dm_tc_entry entry; int have = 0;
        pthread_mutex_lock(&g_tc_mu);
        dm_tc_entry *e = dm_tc_find_mt_locked(mt);
        if (e) { entry = *e; have = 1; }
        pthread_mutex_unlock(&g_tc_mu);
        if (have) {
            dm_tc_row row; memset(&row, 0, sizeof row);
            row.w = entry.w; row.h = entry.h; row.format = entry.format;
            row.mips = entry.mips; row.source_size = (int64_t)entry.source_size;
            snprintf(row.sha, sizeof row.sha, "%s", entry.sha);
            NSString *dir = dm_tc_cache_dir();
            const char *reason = NULL;
            uint8_t *raw = dir ? dm_tc_cache_read(dir, entry.sha,
                                                  entry.source_size, 1, &reason) : NULL;
            if (raw && dm_tc_upload_linear(t, mt, raw, &row)) {
                handled = 1;
                pthread_mutex_lock(&g_tc_mu); g_tc_stats.reloads++; pthread_mutex_unlock(&g_tc_mu);
                MLOG("[texcache] initial load from cache ser=%llu %dx%d (guest initial content not published)",
                     (unsigned long long)t->serial, row.w, row.h);
            } else {
                pthread_mutex_lock(&g_tc_mu);
                g_tc_stats.fallbacks++;
                if (reason && !strcmp(reason, "cache-hash-mismatch")) g_tc_stats.hash_mismatch++;
                pthread_mutex_unlock(&g_tc_mu);
            }
            free(raw);
        }
    }
    if (registered) {
        pthread_mutex_lock(&g_tc_mu);
        dm_tc_enforce_locked(dm_texcache_cap(), mt, "cap");
        pthread_mutex_unlock(&g_tc_mu);
    }
    return handled;
}
// tex_mtl_ resolution hook for an evicted registered texture: reload
// from the disk cache (hash-verified) and re-register alias+serial.
static int dm_texcache_reload(const tex_t *t, id<MTLTexture> *out) {
    *out = nil;
    if (!dm_texcache_enabled() || !g_tc_nentries || t->d.target != 1) return 0;
    alias_key ak; memset(&ak, 0, sizeof ak);
    ak.pool = (uint64_t)(uintptr_t)t->pool; ak.off = t->off; ak.d = t->d;
    nvn2_rgba8_alias(&ak);
    pthread_mutex_lock(&g_tc_mu);
    dm_tc_entry *found = NULL;
    for (uint32_t i = 0; i < g_tc_nentries; i++) {
        dm_tc_entry *e = &g_tc_entries[i];
        if (!e->resident && e->serial == t->serial &&
            !memcmp(&e->ak, &ak, sizeof ak)) { found = e; break; }
    }
    dm_tc_entry entry;
    int have = found != NULL;
    if (have) entry = *found;
    pthread_mutex_unlock(&g_tc_mu);
    if (!have) return 0;
    uint64_t t0 = bp_now();
    NSString *dir = dm_tc_cache_dir();
    const char *reason = NULL;
    uint8_t *raw = dir ? dm_tc_cache_read(dir, entry.sha, entry.source_size, 1, &reason) : NULL;
    dm_tc_row row; memset(&row, 0, sizeof row);
    row.w = entry.w; row.h = entry.h; row.format = entry.format;
    row.mips = entry.mips; row.source_size = (int64_t)entry.source_size;
    snprintf(row.sha, sizeof row.sha, "%s", entry.sha);
    id<MTLTexture> mt = nil;
    if (raw) {
        MTLTextureDescriptor *d = tex_desc(t, 0);
        mt = d ? [g_dev newTextureWithDescriptor:d] : nil;
        if (mt) {
            tex_tag_format(mt, t->d.format);
            res_add(mt);
            if (!dm_tc_upload_linear(t, mt, raw, &row)) mt = nil;
        }
    }
    free(raw);
    if (!mt) {
        pthread_mutex_lock(&g_tc_mu);
        g_tc_stats.fallbacks++;
        if (reason && !strcmp(reason, "cache-hash-mismatch")) g_tc_stats.hash_mismatch++;
        pthread_mutex_unlock(&g_tc_mu);
        MLOG("[RED] [texcache] reload failed ser=%llu reason=%s: falling back to guest path",
             (unsigned long long)t->serial, reason ?: "create");
        return 0;
    }
    pthread_mutex_lock(&g_smu);
    if (!g_alias_set) g_alias_set = CFSetCreateMutable(NULL, 0, NULL);
    hm_put_id(&g_alias, &ak, mt);
    CFSetAddValue(g_alias_set, (__bridge const void *)mt);
    pthread_mutex_unlock(&g_smu);
    tex_put(t->serial, mt);
    double ms = (bp_now() - t0) / 1e6;
    pthread_mutex_lock(&g_tc_mu);
    for (uint32_t i = 0; i < g_tc_nentries; i++) {
        dm_tc_entry *e = &g_tc_entries[i];
        if (!e->resident && e->serial == t->serial && !strcmp(e->sha, entry.sha)) {
            e->mt = mt; e->bytes = mt.allocatedSize; e->resident = 1;
            e->last_frame = atomic_load(&g_cur_frame);
            if (e->captured) e->capture_gpu_writes = dm_tc_gpu_write_count(e->serial);
            break;
        }
    }
    g_tc_stats.reloads++;
    if (ms > (double)g_tc_stats.reload_max_ms) g_tc_stats.reload_max_ms = (uint64_t)ms;
    if (ms > 8) g_tc_stats.reload_stall8++;
    dm_tc_enforce_locked(dm_texcache_cap(), mt, "cap-after-reload");
    pthread_mutex_unlock(&g_tc_mu);
    if (ms > 8)
        MLOG("[texcache] reload stall ser=%llu %dx%d %.1fms reloads=%llu",
             (unsigned long long)t->serial, entry.w, entry.h, ms,
             (unsigned long long)g_tc_stats.reloads);
    *out = mt;
    return 1;
}
static void dm_texcache_stats_snapshot(dm_texcache_stats *out) {
    pthread_mutex_lock(&g_tc_mu);
    dm_tc_recount_locked();
    *out = g_tc_stats;
    pthread_mutex_unlock(&g_tc_mu);
}
