// peak blasphemy test10: file-backed guest memory (DM_GUEST_FILE), backported
// into the pinned classic engine from this repo's newer dm/host/hle_svc.c
// (guest_file_open / guest_file_class / guest_files_map_range /
// guest_file_chunk_for / guest_file_punch / guest_file_init there).
//
// Why: test9 capture worked (432 registered, root_tex 476 -> 303 MB) and the
// game still died at footprint 2,330 MB / avail 17 MB, frame 9,300. The
// holders left are pool backing 914 MB (626 nonresident + 288 windows) and
// unnamed non-Metal 1,031 MB, both mostly touched guest pages. Sparse
// unlinked files MAP_SHARED over the same guest reservation at the same
// addresses move those pages out of phys_footprint (the figure iOS kills
// at): the kernel can write them back to the files and evict them under
// pressure instead of ending the app. No quality, resolution or format
// change; mprotect (dirty tracking), alias mapping and Metal no-copy pool
// buffers work on file pages as on anonymous pages (proven in the newer
// tree). Estimate, not a measurement: 700-1,200 MB out of footprint,
// landing roughly 1,150-1,600 MB against the 830 MB needed for 1.5 GB.
//
// Contract: DM_GUEST_FILE=1 forces it on, DM_GUEST_FILE=0 (or unset) is
// today's anonymous guest memory exactly. Any setup failure (no temp dir,
// protection class, under 1 GB free, create/size/map failure) logs [RED]
// and leaves the anonymous mapping untouched. Files are unlinked at
// creation, sparse, protection class C on iOS. Chunked files
// (DM_GUEST_FILE_CHUNK, workflow bakes 256M): the system's periodic-flush
// stall grows with file size in the newer tree's measurements, so small
// chunks bound it. Disk cost while running: up to the touched guest bytes
// (~1-1.5 GB sparse) in the temp dir, freed on exit.
//
// Included by the build-script overlay into classic dm/host/hle_svc.c after
// g_as/g_reserve/g_heap are declared; dm_guest_file_init() runs right after
// the anonymous reservation mmap, guest_release() punches released ranges,
// and SetHeapSize grow-back zeroes over the files (a wired page can keep
// its bytes through a punch, as in the newer tree's guest_zero).
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>

#define DM_GF_MAX 1024
static int g_gf_tab[DM_GF_MAX];    // the guest files, open for reading and writing
static int g_gf_n;                 // how many guest files, or 0 for anonymous guest memory
static size_t g_gf_chunk;          // each file's size; the last one holds the rest of the block
static size_t g_gf_heap_seen;      // largest heap opened: grow-back over the files reads 0
static char g_gf_dir[1024];

int dm_guest_file_active(void) { return g_gf_n != 0; }

// A size switch: bytes (decimal or 0x hex), or whole K / M / G
// (DM_GUEST_FILE_CHUNK=256M); 0 when unset or malformed (caller falls back
// to its default instead of dying: this lever must never break boot).
static size_t dm_gf_env_size(const char *name, size_t min, size_t align) {
    const char *s = getenv(name);
    if (!s || !*s) return 0;
    char *end; unsigned long long v = strtoull(s, &end, 0); int sh = 0;
    switch (*end) { case 'G': case 'g': sh = 30; end++; break; case 'M': case 'm': sh = 20; end++; break; case 'K': case 'k': sh = 10; end++; break; default: break; }
    if (*end || v > (~0ull >> sh) || (v << sh) < min || ((v << sh) & (align - 1))) return 0;
    return (size_t)(v << sh);
}

// Give the files' blocks under [lo, hi) back to the disk with F_PUNCHHOLE.
// Over a mapped range it also drops the pages, written out or still dirty,
// and they read 0 again. A wired page (as under a Metal no-copy buffer the
// GPU still holds) keeps its bytes and is written back later, so heap
// grow-back still zeroes (dm_guest_file_heap_grow below).
static void dm_guest_file_punch(uintptr_t lo, uintptr_t hi) {
    while (lo < hi) {
        size_t off = lo - (uintptr_t)g_as, k = off / g_gf_chunk, in = off - k * g_gf_chunk;
        size_t fsz = (int)k == g_gf_n - 1 ? g_reserve - k * g_gf_chunk : g_gf_chunk;
        size_t len = hi - lo < fsz - in ? hi - lo : fsz - in;
        fpunchhole_t ph = {0}; ph.fp_offset = (off_t)in; ph.fp_length = (off_t)len;
        if (fcntl(g_gf_tab[k], F_PUNCHHOLE, &ph)) {
            static _Atomic int nred;
            if (atomic_fetch_add(&nred, 1) < 4)
                LOG("[RED] [mem] guest file: F_PUNCHHOLE file %zu +%#zx+%#zx failed (errno %d): the range keeps its disk blocks", k, in, len, errno);
        }
        lo += len;
    }
}

// guest_release over the files: PROT_NONE + punch, backing stays
// file-backed. Returns 0 (range may hold old bytes on wired pages), so
// alias_initialize still zeroes what does not read 0 when remapped.
static int dm_guest_file_release(uintptr_t lo, uintptr_t hi) {
    if (mprotect((void *)lo, hi - lo, PROT_NONE))
        die("guest_release mprotect %#lx+%#lx errno=%d", (unsigned long)lo, (unsigned long)(hi - lo), errno);
    dm_guest_file_punch(lo, hi);
    return 0;
}

// Zero the 4 KB pages [a, a + n) over the files: one that reads 0 already
// is left as it is, since reading a hole maps a clean zero page and
// dirties nothing, where the memset would dirty it and the kernel would
// write zeros back.
static void dm_guest_file_zero(uint8_t *a, uint64_t n) {
    for (uint8_t *e = a + n; a < e; a += 4096) {
        uint64_t w[8], any = 0;
        for (size_t i = 0; !any && i < 4096; i += sizeof w) { memcpy(w, a + i, sizeof w); any = w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7]; }
        if (any) memset(a, 0, 4096);
    }
}

// SetHeapSize: with the guest in files a heap given back kept its old
// bytes on wired pages; one that grows back over them reads 0 there, as
// the fresh anonymous mapping reads without the files. Called with the
// new size before g_heap_cur moves; a no-op when anonymous.
static void dm_guest_file_heap_grow(size_t size) {
    if (g_gf_n && size > g_heap_cur && g_gf_heap_seen > g_heap_cur)
        dm_guest_file_zero(g_heap + g_heap_cur,
                           (size < g_gf_heap_seen ? size : g_gf_heap_seen) - g_heap_cur);
    if (size > g_gf_heap_seen) g_gf_heap_seen = size;
}

// A new file of this process's own, never a link's target (O_EXCL,
// O_NOFOLLOW): one a dead process with the same number left is replaced.
static int dm_guest_file_open(const char *path) {
    const int fl = O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    for (int i = 0;; i++) {
#if TARGET_OS_IPHONE
        // Protection class C (3, which the SDK's headers do not name),
        // whose key stays from the first unlock until the phone restarts;
        // also the class an app's files get by default, hence the plain open.
        int fd = open_dprotected_np(path, fl, 3, 0, 0600);
        if (fd < 0 && errno != EEXIST) fd = open(path, fl, 0600);
#else
        int fd = open(path, fl, 0600);
#endif
        if (fd >= 0 || errno != EEXIST || i) return fd;
        unlink(path);
    }
}
#if TARGET_OS_IPHONE
// Class C or D, setting C while the file is empty when it has another
// one; 0 with the class in why otherwise. In a class that closes when
// the phone locks, its pages could not be read or written out locked.
static int dm_guest_file_class(int fd, char *why, size_t nwhy) {
    int was = fcntl(fd, F_GETPROTECTIONCLASS), cls = was, err = 0;
    if (cls != 3 && cls != 4) {
#ifdef F_SETPROTECTIONCLASS
        err = fcntl(fd, F_SETPROTECTIONCLASS, 3) ? errno : 0;
        cls = fcntl(fd, F_GETPROTECTIONCLASS);
#else
        err = ENOTSUP;
#endif
    }
    if (cls == 3 || cls == 4) return 1;
    snprintf(why, nwhy, "protection class %d, not C (3) or D (4), and %d after setting C (errno %d)", was, cls, err);
    return 0;
}
#endif

// Map [g_as, g_as + g_reserve) over n sparse unlinked files of chunk
// bytes (the last holding the rest), PROT_NONE at the same addresses:
// returns 1 with the open descriptors in g_gf_tab; 0 with why filled in,
// every file closed, and any already-mapped prefix restored to anonymous
// PROT_NONE. Free-space gate: under 1 GB free refuses (anonymous
// fallback), so a nearly full phone keeps today's behaviour instead of
// filling its disk; free space is logged either way by the caller.
static int dm_guest_files_map_range(size_t chunk, int n, struct statfs *fs,
                                    double *free_gb, char *why, size_t nwhy) {
    const double G = 1073741824.0; char path[1100]; int made = 0, ok = 1; size_t mapped = 0;
    const char *sep = g_gf_dir[0] && g_gf_dir[strlen(g_gf_dir) - 1] == '/' ? "" : "/";
    *free_gb = -1;
    for (int k = 0; ok && k < n; k++) {
        snprintf(path, sizeof path, "%s%sguest-%d-%d.mem", g_gf_dir, sep, (int)getpid(), k);
        if ((g_gf_tab[k] = dm_guest_file_open(path)) < 0) { snprintf(why, nwhy, "cannot create %s, errno %d", path, errno); ok = 0; break; }
        made++;
        if (unlink(path)) { snprintf(why, nwhy, "cannot unlink %s, errno %d", path, errno); ok = 0; break; }
#if TARGET_OS_IPHONE
        ok = dm_guest_file_class(g_gf_tab[k], why, nwhy);
#endif
    }
    if (ok && fstatfs(g_gf_tab[0], fs)) { snprintf(why, nwhy, "cannot read their disk's free space, errno %d", errno); ok = 0; }
    if (ok) {
        double avail = (double)fs->f_bavail * fs->f_bsize;
        *free_gb = avail / G;
        double gate_gb = getenv("DM_GUEST_FILE_MIN_FREE_GB") ? atof(getenv("DM_GUEST_FILE_MIN_FREE_GB")) : 1.0;
        if (gate_gb < 0) gate_gb = 1.0;
        if (avail < gate_gb * G) { snprintf(why, nwhy, "%.1f GB free on their disk, under the %.1f GB gate", avail / G, gate_gb); ok = 0; }
    }
    for (int k = 0; ok && k < n; k++) {
        size_t sz = k == n - 1 ? g_reserve - (size_t)k * chunk : chunk;
        uint8_t *at = g_as + (size_t)k * chunk;
        if (ftruncate(g_gf_tab[k], (off_t)sz)) { snprintf(why, nwhy, "cannot size file %d to %.2f GB, errno %d", k, sz / G, errno); ok = 0; }
        else if (mmap(at, sz, PROT_NONE, MAP_SHARED | MAP_FIXED, g_gf_tab[k], 0) != at) { snprintf(why, nwhy, "cannot map file %d, errno %d", k, errno); ok = 0; }
        else mapped += sz;
    }
    if (ok) return 1;
    for (int k = 0; k < made; k++) close(g_gf_tab[k]);
    if (mapped && mmap(g_as, mapped, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != g_as)
        die("restore anonymous range after DM_GUEST_FILE failure (errno %d)", errno);
    return 0;
}

static size_t dm_guest_file_chunk_for(size_t total, int *n_out) {
    size_t chunk = dm_gf_env_size("DM_GUEST_FILE_CHUNK", (size_t)64 << 20, 0x100000);
    if (!chunk) chunk = (size_t)256 << 20;
    if ((total + chunk - 1) / chunk > DM_GF_MAX)
        chunk = ((total + DM_GF_MAX - 1) / DM_GF_MAX + 0xfffff) & ~(size_t)0xfffff;
    *n_out = (int)((total + chunk - 1) / chunk);
    return chunk;
}

// Called once from mem_init_once, immediately after the anonymous
// reservation mmap succeeds and before any partition is used. Forced by
// env only (no auto-decide): DM_GUEST_FILE=1 in files, anything else
// anonymous exactly as today.
static void dm_guest_file_init(void) {
    const char *e = getenv("DM_GUEST_FILE");
    if (!e || atoi(e) <= 0) {
        LOG("[mem] guest memory: anonymous (DM_GUEST_FILE %s) guest_file=0", e && *e ? e : "unset");
        return;
    }
    const char *d = getenv("DM_GUEST_FILE_DIR");
    if (d && *d) snprintf(g_gf_dir, sizeof g_gf_dir, "%s", d);
    else if (!confstr(_CS_DARWIN_USER_TEMP_DIR, g_gf_dir, sizeof g_gf_dir)) {
        LOG("[RED] [mem] guest memory: anonymous (DM_GUEST_FILE: no temporary folder, errno %d) guest_file=0", errno);
        return;
    }
    int n = 0; size_t chunk = dm_guest_file_chunk_for(g_reserve, &n);
    char why[1400]; struct statfs fs; double free_gb = -1;
    if (!dm_guest_files_map_range(chunk, n, &fs, &free_gb, why, sizeof why)) {
        LOG("[RED] [mem] guest memory: anonymous (DM_GUEST_FILE: %s; %.1f GB free) guest_file=0", why, free_gb);
        return;
    }
    g_gf_n = n; g_gf_chunk = chunk;
    const double G = 1073741824.0;
    LOG("[mem] guest memory: in files (%d x %zuMB, %.1f GB free) guest_file=1: %d files of %.2f GB in %s (unlinked, sparse, shared), %.2f GB in all, on the %s volume",
        n, chunk >> 20, free_gb, n, chunk / G, g_gf_dir, g_reserve / G, fs.f_fstypename);
    if (strcmp(fs.f_fstypename, "apfs") || !(fs.f_flags & MNT_LOCAL))
        LOG("[RED] [mem] guest file: not on a local APFS volume, where it may not be sparse, or be slow");
}
