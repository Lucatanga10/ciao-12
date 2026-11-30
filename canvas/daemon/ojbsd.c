/*
 * ojbsd v8 — real-time ESP daemon for Fortnite Android (build CL-60803671)
 *
 * v8: pointer-chase diff-scan — follows ALL pointers from PCM/PC/LP to
 *     sub-objects, diff-scans each one for changing rotation values.
 *     v7 proved rotation is NOT in PC or PCM directly.
 *
 * Build (aarch64 static, runs as root via su on Android):
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 \
 *     ojbsd.c memread.c vecmath.c protocol.c ipc.c -lm -o build/ojbsd
 */

#define _GNU_SOURCE
#include "memread.h"
#include "vecmath.h"
#include "protocol.h"
#include "ipc.h"

#include <dirent.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- build-dependent config ---- */

/* [rva 0x19cec360 | build CL-60803671-Android | heapscan v8 | verified live] */
#define GWORLD_RVA   0x19cec360ULL

/* chain: GWorld→+0x170 GI→+0x168 LParray→[0]→+0x20 PC→+0x338 PCM */
#define OFF_GI       0x170
#define OFF_LP_ARR   0x168
#define OFF_PC       0x20
#define OFF_PCM      0x338

/* [pcm+0x15B0 | build CL-60803671-Android | heapscan v8 | verified live: 79.5] */
#define OFF_FOV      0x15B0

/* ---- tunables ---- */

#define PACKAGE      "com.epicgames.fortnite"
#define MODULE       "libUnreal.so"
#define MAX_ENTS     500
#define MAX_ACTORS   3000
#define MAX_CELLS    30
#define ABUF_SZ      0x200
#define SBUF_SZ      0x500
#define MAX_SUBS_PER_ACTOR 4
#define CHAR_HEIGHT  190.0
#define MIN_BOX_PX   3.0f
#define FRAME_US     40000
#define MOVER_THRES  1.0
#define MOVER_FORGET 300
#define FAIL_LIMIT   20
#define STATS_FRAMES 125
#define REDISCOVER_S 30

/* ---- types ---- */

typedef struct {
    uint64_t sub;
    uint16_t pos_off;
    double   x, y, z;
    bool     moved;
    int      last_move_frame;
    int      fail;
} ent_t;

/* ---- globals ---- */

static volatile sig_atomic_t g_run = 1;

static mem_target g_tgt;

static uint64_t g_world, g_pc, g_pcm, g_lp;
static double   g_fov;

/* camera diff-scan: the found sub-object and offset within it */
static uint64_t g_cam_obj;      /* base address of the object holding rotation */

/* GG mode: absolute addresses from Game Guardian scan */
#define GG_MAX_ADDRS 8
static uint64_t g_gg_addrs[GG_MAX_ADDRS];
static int      g_gg_naddrs;
static bool     g_gg_mode;

static ent_t g_ents[MAX_ENTS];
static int   g_nents;

static bool g_cam_found;
static int  g_cam_pos_off;
static int  g_cam_rot_off;
static bool g_cam_rot_in_pc;
static bool g_cam_rot_float;

/* ---- signal ---- */

static void on_sig(int s) { (void)s; g_run = 0; }

/* ---- PID finder (multi-process aware) ---- */

static bool pid_has_mod(pid_t pid, const char *mod)
{
    char path[64], line[512];
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    f = fopen(path, "r");
    if (!f) return false;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, mod)) { fclose(f); return true; }
    }
    fclose(f);
    return false;
}

static pid_t find_pid(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    pid_t cands[20];
    int nc = 0;

    if (!d) return 0;
    while ((e = readdir(d)) != NULL && nc < 20) {
        char path[128], cmd[256] = {0};
        FILE *fp;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        fp = fopen(path, "r");
        if (!fp) continue;
        fread(cmd, 1, 255, fp);
        fclose(fp);
        if (strstr(cmd, PACKAGE)) cands[nc++] = (pid_t)atoi(e->d_name);
    }
    closedir(d);
    for (int i = 0; i < nc; i++)
        if (pid_has_mod(cands[i], MODULE)) return cands[i];
    return nc > 0 ? cands[0] : 0;
}

/* ---- pointer helpers ---- */

static bool ptr_ok(uint64_t p)
{
    return p > 0x100000ULL && p < 0x7fffffffffffULL && (p & 7) == 0;
}

static bool rptr(uint64_t addr, uint64_t *out)
{
    *out = 0;
    if (!mem_read(&g_tgt, addr, out, 8)) return false;
    return ptr_ok(*out);
}

/* ---- position validation (magnitude filter from heapscan v8) ---- */

static bool valid_pos(double x, double y, double z)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) return false;
    if (fabs(x) > 5e5 || fabs(y) > 5e5 || fabs(z) > 5e5) return false;
    double m = sqrt(x * x + y * y + z * z);
    if (m < 500.0 || m > 5e6) return false;
    return (fabs(x) > 50) + (fabs(y) > 50) + (fabs(z) > 50) >= 2;
}

/* ---- string filter (avoids false positions from string data) ---- */

static bool looks_like_string(const uint8_t *buf, int off, int len)
{
    int printable = 0, total = 0;
    int s = (off > 16) ? off - 16 : 0;
    int e = (off + 28 < len) ? off + 28 : len;
    for (int i = s; i < e; i++) {
        total++;
        if ((buf[i] >= 0x20 && buf[i] <= 0x7E) || buf[i] == 0) printable++;
    }
    return total > 0 && printable * 100 / total > 65;
}

/* ---- diversity scoring (range-based vtable check) ---- */

static int score_div(uint64_t arr_data, uint32_t cnt)
{
    int sn = cnt > 200 ? 200 : (int)cnt;
    uint64_t buf[200];
    uint64_t uv[100];
    int nu = 0;

    if (!mem_read(&g_tgt, arr_data, buf, sn * 8)) return 0;
    for (int i = 0; i < sn; i++) {
        uint64_t vt;
        if (!ptr_ok(buf[i])) continue;
        if (!mem_read(&g_tgt, buf[i], &vt, 8)) continue;
        if (!mem_in_module(&g_tgt, vt)) continue;
        bool dup = false;
        for (int j = 0; j < nu; j++) if (uv[j] == vt) { dup = true; break; }
        if (!dup && nu < 100) uv[nu++] = vt;
    }
    return nu;
}

/* ---- chain walk ---- */

static bool walk_chain(void)
{
    uint64_t lp_data, lp0;

    g_world = g_pc = g_pcm = g_lp = 0;
    g_fov = 0;
    g_cam_obj = 0;

    if (!rptr(g_tgt.module_base + GWORLD_RVA, &g_world)) return false;
    uint64_t gi;
    if (!rptr(g_world + OFF_GI, &gi)) return false;
    if (!rptr(gi + OFF_LP_ARR, &lp_data)) return false;
    if (!rptr(lp_data, &lp0)) return false;
    g_lp = lp0;
    if (!rptr(lp0 + OFF_PC, &g_pc)) return false;
    if (!rptr(g_pc + OFF_PCM, &g_pcm)) return false;

    float fov;
    if (!mem_read(&g_tgt, g_pcm + OFF_FOV, &fov, 4)) return false;
    if (fov < 30.0f || fov > 150.0f) return false;
    g_fov = (double)fov;
    return true;
}

/* ---- PersistentLevel and best TArray ---- */

typedef struct { uint64_t data; uint32_t cnt; int div; int off; } tarr_t;

static uint64_t find_pl(tarr_t *best)
{
    uint8_t wb[0x800];
    if (!mem_read(&g_tgt, g_world, wb, sizeof(wb))) return 0;

    struct { uint64_t addr; uint32_t wo; int div; uint8_t buf[0x600]; } pls[20];
    int npl = 0;

    for (uint32_t wo = 0x280; wo <= 0x380 && npl < 20; wo += 8) {
        uint64_t cand;
        memcpy(&cand, wb + wo, 8);
        if (!ptr_ok(cand)) continue;
        bool dup = false;
        for (int i = 0; i < npl; i++) if (pls[i].addr == cand) { dup = true; break; }
        if (dup) continue;
        uint8_t lb[0x600];
        if (!mem_read(&g_tgt, cand, lb, sizeof(lb))) continue;

        int bdiv = 0;
        for (int ao = 0; ao + 16 <= 0x600; ao += 8) {
            uint64_t dp; uint32_t cnt2, cap;
            memcpy(&dp, lb + ao, 8);
            memcpy(&cnt2, lb + ao + 8, 4);
            memcpy(&cap, lb + ao + 12, 4);
            if (!ptr_ok(dp) || cnt2 < 10 || cnt2 > 50000 || cap < cnt2 || cap > 100000) continue;
            uint64_t el[3];
            if (!mem_read(&g_tgt, dp, el, 24)) continue;
            int v = 0;
            for (int j = 0; j < 3; j++) if (ptr_ok(el[j])) v++;
            if (v < 2) continue;
            int d = score_div(dp, cnt2);
            if (d > bdiv) bdiv = d;
        }
        pls[npl].addr = cand;
        pls[npl].wo = wo;
        pls[npl].div = bdiv;
        memcpy(pls[npl].buf, lb, sizeof(lb));
        npl++;
    }

    int bp = -1;
    for (int i = 0; i < npl; i++)
        if (bp < 0 || pls[i].div > pls[bp].div) bp = i;
    if (bp < 0) return 0;

    uint8_t *lb = pls[bp].buf;
    tarr_t arrs[30];
    int narr = 0;

    for (int ao = 0; ao + 16 <= 0x600 && narr < 30; ao += 8) {
        uint64_t dp; uint32_t cnt2, cap;
        memcpy(&dp, lb + ao, 8);
        memcpy(&cnt2, lb + ao + 8, 4);
        memcpy(&cap, lb + ao + 12, 4);
        if (!ptr_ok(dp) || cnt2 < 10 || cnt2 > 50000 || cap < cnt2 || cap > 100000) continue;
        uint64_t el[5];
        if (!mem_read(&g_tgt, dp, el, 40)) continue;
        int v = 0;
        for (int j = 0; j < 5; j++) if (ptr_ok(el[j])) v++;
        if (v < 3) continue;
        int d = score_div(dp, cnt2);
        arrs[narr++] = (tarr_t){dp, cnt2, d, ao};
    }

    int bi = -1;
    for (int i = 0; i < narr; i++)
        if (bi < 0 || arrs[i].div > arrs[bi].div ||
            (arrs[i].div == arrs[bi].div && arrs[i].cnt > arrs[bi].cnt))
            bi = i;

    if (bi < 0 || arrs[bi].div < 2) return 0;
    *best = arrs[bi];
    return pls[bp].addr;
}

/* ---- entity collection (broad scan: all sub-offsets, all pos-offsets) ---- */

static int collect_ents(uint64_t arr_data, uint32_t cnt)
{
    uint32_t n = cnt > MAX_ACTORS ? MAX_ACTORS : cnt;
    uint64_t *actors = calloc(n, 8);
    int found = 0;

    if (!actors) return 0;
    if (!mem_read(&g_tgt, arr_data, actors, n * 8)) { free(actors); return 0; }

    for (uint32_t i = 0; i < n && g_nents < MAX_ENTS; i++) {
        if (!ptr_ok(actors[i])) continue;

        uint64_t vt;
        if (!mem_read(&g_tgt, actors[i], &vt, 8)) continue;
        if (!mem_in_module(&g_tgt, vt)) continue;

        uint8_t abuf[ABUF_SZ];
        if (!mem_read(&g_tgt, actors[i], abuf, ABUF_SZ)) continue;

        int subs_hit = 0;

        for (int soff = 0x28; soff + 8 <= ABUF_SZ &&
             subs_hit < MAX_SUBS_PER_ACTOR && g_nents < MAX_ENTS; soff += 8) {
            uint64_t sub;
            memcpy(&sub, abuf + soff, 8);
            if (!ptr_ok(sub) || sub == actors[i])
                continue;

            bool dup = false;
            for (int j = 0; j < g_nents; j++) {
                if (g_ents[j].sub == sub) { dup = true; break; }
            }
            if (dup) continue;

            uint8_t sbuf[SBUF_SZ];
            if (!mem_read(&g_tgt, sub, sbuf, SBUF_SZ)) continue;

            /* prefer known-good position offsets first, then scan rest */
            static const int pref[] = {0x200, 0x1A0, 0x1A8, 0x1B0, 0x208, 0x100};
            bool got = false;

            for (int pi = 0; pi < 6 && !got; pi++) {
                int poff = pref[pi];
                if (poff + 24 > SBUF_SZ) continue;
                if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
                double x, y, z;
                memcpy(&x, sbuf + poff, 8);
                memcpy(&y, sbuf + poff + 8, 8);
                memcpy(&z, sbuf + poff + 16, 8);
                if (!valid_pos(x, y, z)) continue;
                /* position dedup: skip if within 1m of an existing entity */
                bool pos_dup = false;
                for (int di = 0; di < g_nents; di++) {
                    double dx = fabs(x - g_ents[di].x);
                    double dy = fabs(y - g_ents[di].y);
                    double dz = fabs(z - g_ents[di].z);
                    if (dx < 100.0 && dy < 100.0 && dz < 100.0) {
                        pos_dup = true;
                        break;
                    }
                }
                if (pos_dup) continue;
                g_ents[g_nents].sub = sub;
                g_ents[g_nents].pos_off = (uint16_t)poff;
                g_ents[g_nents].x = x;
                g_ents[g_nents].y = y;
                g_ents[g_nents].z = z;
                g_ents[g_nents].moved = false;
                g_ents[g_nents].last_move_frame = 0;
                g_ents[g_nents].fail = 0;
                g_nents++;
                found++;
                subs_hit++;
                got = true;
            }

            (void)got;
        }
    }

    free(actors);
    return found;
}

/* ---- G0 dominant vtable ---- */

static uint64_t find_dom_vt(uint64_t arr_data, uint32_t cnt)
{
    uint32_t n = cnt > 500 ? 500 : cnt;
    uint64_t *actors = calloc(n, 8);
    uint64_t vts[200];
    int vtc[200], nvt = 0;

    if (!actors) return 0;
    mem_read(&g_tgt, arr_data, actors, n * 8);

    for (uint32_t i = 0; i < n; i++) {
        uint64_t vt2;
        if (!ptr_ok(actors[i])) continue;
        if (!mem_read(&g_tgt, actors[i], &vt2, 8)) continue;
        if (!mem_in_module(&g_tgt, vt2)) continue;
        int f = -1;
        for (int v = 0; v < nvt; v++) if (vts[v] == vt2) { f = v; break; }
        if (f >= 0) vtc[f]++;
        else if (nvt < 200) { vts[nvt] = vt2; vtc[nvt] = 1; nvt++; }
    }
    free(actors);

    uint64_t dom = 0;
    int dom_c = 0;
    for (int i = 0; i < nvt; i++) if (vtc[i] > dom_c) { dom_c = vtc[i]; dom = vts[i]; }
    return dom_c >= 5 ? dom : 0;
}

/* ---- cell following ---- */

static int follow_cells(tarr_t *pl_arr, uint64_t dom_vt)
{
    uint32_t n = pl_arr->cnt > MAX_ACTORS ? MAX_ACTORS : pl_arr->cnt;
    uint64_t *actors = calloc(n, 8);
    uint64_t g0[100];
    int ng0 = 0, cells = 0;
    uint64_t seen[200];
    int nseen = 0;

    if (!actors) return 0;
    mem_read(&g_tgt, pl_arr->data, actors, n * 8);

    for (uint32_t i = 0; i < n && ng0 < 100; i++) {
        uint64_t vt2;
        if (!ptr_ok(actors[i])) continue;
        if (mem_read(&g_tgt, actors[i], &vt2, 8) && vt2 == dom_vt)
            g0[ng0++] = actors[i];
    }
    free(actors);

    for (int gi = 0; gi < ng0 && gi < 50 && cells < MAX_CELLS; gi++) {
        uint8_t abuf[0x600];
        if (!mem_read(&g_tgt, g0[gi], abuf, sizeof(abuf))) continue;

        int b_div = 0;
        uint32_t b_cnt = 0;
        uint64_t b_dp = 0;

        for (int off = 0x20; off + 8 <= 0x600; off += 8) {
            uint64_t ptr;
            memcpy(&ptr, abuf + off, 8);
            if (!ptr_ok(ptr) || ptr == g0[gi])
                continue;

            uint8_t tbuf[0x600];
            if (!mem_read(&g_tgt, ptr, tbuf, sizeof(tbuf))) continue;

            for (int tao = 0; tao + 16 <= 0x600; tao += 8) {
                uint64_t dp;
                uint32_t tc, tcap;
                memcpy(&dp, tbuf + tao, 8);
                memcpy(&tc, tbuf + tao + 8, 4);
                memcpy(&tcap, tbuf + tao + 12, 4);
                if (!ptr_ok(dp) || tc < 15 || tc > 50000 || tcap < tc || tcap > 100000)
                    continue;

                bool s = false;
                for (int k = 0; k < nseen; k++) if (seen[k] == dp) { s = true; break; }
                if (s) continue;

                uint64_t el[5];
                if (!mem_read(&g_tgt, dp, el, 40)) continue;
                int v = 0;
                for (int j = 0; j < 5; j++) if (ptr_ok(el[j])) v++;
                if (v < 3) continue;

                int div = score_div(dp, tc);
                if (div < 3) continue;
                if (div > b_div || (div == b_div && tc > b_cnt)) {
                    b_div = div;
                    b_cnt = tc;
                    b_dp = dp;
                }
            }
        }

        if (b_dp && nseen < 200) {
            seen[nseen++] = b_dp;
            collect_ents(b_dp, b_cnt);
            cells++;
        }
    }

    return cells;
}

/* ---- camera helpers ---- */

static void median_ent_pos(double *mx, double *my)
{
    if (g_nents == 0) { *mx = 0; *my = 0; return; }
    double xs[MAX_ENTS], ys[MAX_ENTS];
    for (int i = 0; i < g_nents; i++) { xs[i] = g_ents[i].x; ys[i] = g_ents[i].y; }
    for (int i = 0; i < g_nents - 1; i++)
        for (int j = i + 1; j < g_nents; j++) {
            if (xs[j] < xs[i]) { double t = xs[i]; xs[i] = xs[j]; xs[j] = t; }
            if (ys[j] < ys[i]) { double t = ys[i]; ys[i] = ys[j]; ys[j] = t; }
        }
    *mx = xs[g_nents / 2];
    *my = ys[g_nents / 2];
}

static bool is_cam_pos(const double *v, double ref_x, double ref_y)
{
    if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return false;
    if (fabs(v[0]) > 1e6 || fabs(v[1]) > 1e6 || fabs(v[2]) > 1e6) return false;
    double m = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (m < 500.0) return false;
    if (ref_x != 0 || ref_y != 0) {
        if (fabs(v[0] - ref_x) > 50000 || fabs(v[1] - ref_y) > 50000) return false;
    }
    return true;
}

static bool is_rot_d(const double *v)
{
    if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return false;
    return fabs(v[0]) <= 90.0 && fabs(v[1]) <= 720.0 && fabs(v[2]) <= 90.0;
}

static bool is_rot_f(const float *v)
{
    if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return false;
    return fabsf(v[0]) <= 90.0f && fabsf(v[1]) <= 720.0f && fabsf(v[2]) <= 90.0f;
}

/* ---- camera finding ---- */

static int  g_cam_blacklist[8];
static int  g_cam_bl_count = 0;
static bool g_cam_bl_in_pc[8];

static bool cam_is_blacklisted(int off, bool in_pc)
{
    for (int i = 0; i < g_cam_bl_count; i++)
        if (g_cam_blacklist[i] == off && g_cam_bl_in_pc[i] == in_pc) return true;
    return false;
}

static void cam_blacklist_add(int off, bool in_pc)
{
    if (g_cam_bl_count < 8 && !cam_is_blacklisted(off, in_pc)) {
        g_cam_blacklist[g_cam_bl_count] = off;
        g_cam_bl_in_pc[g_cam_bl_count] = in_pc;
        g_cam_bl_count++;
    }
}

static void find_camera(void)
{
    double ref_x, ref_y;
    median_ent_pos(&ref_x, &ref_y);

    g_cam_found = false;

    /* strategy 0: pointer-chase diff-scan.
       The rotation is NOT in PC or PCM directly (v7 proved it).
       It must be in a sub-object pointed to by PCM — likely UCameraComponent.
       Read all pointers from PCM, scan each sub-object for changing values. */
    {
        fprintf(stderr, "  [ptr-chase] scanning sub-objects of PCM, PC, LP...\n");

        /* collect unique pointers from PCM, PC, LP */
        #define MAX_PTRS 256
        #define CHASE_SZ 0x400
        uint64_t ptrs[MAX_PTRS];
        const char *src_name[MAX_PTRS];
        int nptrs = 0;

        uint64_t bases[] = { g_pcm, g_pc, g_lp };
        const char *names[] = { "PCM", "PC", "LP" };
        int sizes[] = { 0x3000, 0x1000, 0x1000 };

        for (int bi = 0; bi < 3; bi++) {
            if (!bases[bi]) continue;
            uint8_t buf[0x3000];
            int sz = sizes[bi];
            if (!mem_read(&g_tgt, bases[bi], buf, sz)) continue;
            for (int off = 0; off + 8 <= sz && nptrs < MAX_PTRS; off += 8) {
                uint64_t p;
                memcpy(&p, buf + off, 8);
                if (!ptr_ok(p) || p == bases[bi]) continue;
                /* skip if it's one of our known bases */
                if (p == g_pcm || p == g_pc || p == g_lp || p == g_world) continue;
                /* dedup */
                bool dup = false;
                for (int j = 0; j < nptrs; j++)
                    if (ptrs[j] == p) { dup = true; break; }
                if (dup) continue;
                ptrs[nptrs] = p;
                src_name[nptrs] = names[bi];
                nptrs++;
            }
        }
        fprintf(stderr, "  [ptr-chase] %d unique sub-objects found\n", nptrs);

        /* snapshot A: read CHASE_SZ bytes of each sub-object */
        uint8_t (*snap_a)[CHASE_SZ] = malloc(nptrs * CHASE_SZ);
        uint8_t (*snap_b)[CHASE_SZ] = malloc(nptrs * CHASE_SZ);
        bool *readable = malloc(nptrs);

        if (snap_a && snap_b && readable) {
            for (int i = 0; i < nptrs; i++)
                readable[i] = mem_read(&g_tgt, ptrs[i], snap_a[i], CHASE_SZ);

            int readable_cnt = 0;
            for (int i = 0; i < nptrs; i++) if (readable[i]) readable_cnt++;
            fprintf(stderr, "  [ptr-chase] %d readable, waiting 1.5s...\n", readable_cnt);
            usleep(1500000);

            /* snapshot B */
            for (int i = 0; i < nptrs; i++) {
                if (!readable[i]) continue;
                readable[i] = mem_read(&g_tgt, ptrs[i], snap_b[i], CHASE_SZ);
            }

            /* find changed rotation-like floats in sub-objects */
            int best_ptr_idx = -1;
            int best_off = -1;
            bool best_is_float = true;
            float best_score = 0;

            for (int i = 0; i < nptrs; i++) {
                if (!readable[i]) continue;

                for (int off = 0; off + 8 <= CHASE_SZ; off += 4) {
                    float fa[2], fb[2];
                    memcpy(fa, snap_a[i] + off, 8);
                    memcpy(fb, snap_b[i] + off, 8);
                    if (!isfinite(fa[0]) || !isfinite(fa[1])) continue;
                    if (!isfinite(fb[0]) || !isfinite(fb[1])) continue;
                    float d0 = fabsf(fb[0] - fa[0]);
                    float d1 = fabsf(fb[1] - fa[1]);
                    if (d0 < 0.01f && d1 < 0.01f) continue;
                    if (fabsf(fb[0]) > 90.f || fabsf(fb[1]) > 720.f) continue;
                    if (fabsf(fa[0]) > 90.f || fabsf(fa[1]) > 720.f) continue;
                    float score = d0 + d1;
                    if (score > best_score) {
                        fprintf(stderr, "    [%s->0x%lx]+0x%x: f(%.2f,%.2f)->(%.2f,%.2f) d=%.1f\n",
                                src_name[i], (unsigned long)ptrs[i], off,
                                fa[0], fa[1], fb[0], fb[1], score);
                        best_score = score;
                        best_ptr_idx = i;
                        best_off = off;
                        best_is_float = true;
                    }
                }

                for (int off = 0; off + 16 <= CHASE_SZ; off += 8) {
                    double da[2], db[2];
                    memcpy(da, snap_a[i] + off, 16);
                    memcpy(db, snap_b[i] + off, 16);
                    if (!isfinite(da[0]) || !isfinite(da[1])) continue;
                    if (!isfinite(db[0]) || !isfinite(db[1])) continue;
                    double dd0 = fabs(db[0] - da[0]);
                    double dd1 = fabs(db[1] - da[1]);
                    if (dd0 < 0.01 && dd1 < 0.01) continue;
                    if (fabs(db[0]) > 90.0 || fabs(db[1]) > 720.0) continue;
                    if (fabs(da[0]) > 90.0 || fabs(da[1]) > 720.0) continue;
                    float score = (float)(dd0 + dd1);
                    if (score > best_score) {
                        fprintf(stderr, "    [%s->0x%lx]+0x%x: d(%.2f,%.2f)->(%.2f,%.2f) d=%.1f\n",
                                src_name[i], (unsigned long)ptrs[i], off,
                                da[0], da[1], db[0], db[1], score);
                        best_score = score;
                        best_ptr_idx = i;
                        best_off = off;
                        best_is_float = false;
                    }
                }
            }

            if (best_ptr_idx >= 0) {
                g_cam_found = true;
                g_cam_obj = ptrs[best_ptr_idx];
                g_cam_pos_off = -1;
                g_cam_rot_off = best_off;
                g_cam_rot_in_pc = false;
                g_cam_rot_float = best_is_float;
                if (best_is_float) {
                    float r[2]; memcpy(r, snap_b[best_ptr_idx] + best_off, 8);
                    fprintf(stderr, "  camera: [%s->0x%lx]+0x%x rot (f)(%.1f,%.1f) [ptr-chase]\n",
                            src_name[best_ptr_idx], (unsigned long)g_cam_obj,
                            best_off, r[0], r[1]);
                } else {
                    double r[2]; memcpy(r, snap_b[best_ptr_idx] + best_off, 16);
                    fprintf(stderr, "  camera: [%s->0x%lx]+0x%x rot (d)(%.1f,%.1f) [ptr-chase]\n",
                            src_name[best_ptr_idx], (unsigned long)g_cam_obj,
                            best_off, r[0], r[1]);
                }
                free(snap_a); free(snap_b); free(readable);
                return;
            }
            fprintf(stderr, "  [ptr-chase] nessun cambio in %d sub-objects\n", readable_cnt);
        }
        free(snap_a); free(snap_b); free(readable);
    }

    /* strategy 1: pos+rot adjacent near FOV */
    for (int delta = 48; delta <= 128; delta += 8) {
        int po = (int)OFF_FOV - delta;
        if (po < 0) break;
        double pos[3];
        if (!mem_read(&g_tgt, g_pcm + po, pos, 24)) continue;
        if (!is_cam_pos(pos, ref_x, ref_y)) continue;

        int ro = po + 24;
        double rot[3];
        if (mem_read(&g_tgt, g_pcm + ro, rot, 24) && is_rot_d(rot) &&
            (fabs(rot[0]) > 0.1 || fabs(rot[1]) > 0.1)) {
            g_cam_found = true;
            g_cam_pos_off = po;
            g_cam_rot_off = ro;
            g_cam_rot_in_pc = false;
            g_cam_rot_float = false;
            fprintf(stderr, "  camera: PCM+0x%x pos, PCM+0x%x rot (d)(%.1f,%.1f)\n",
                    po, ro, rot[0], rot[1]);
            return;
        }
        float rotf[3];
        if (mem_read(&g_tgt, g_pcm + ro, rotf, 12) && is_rot_f(rotf) &&
            (fabsf(rotf[0]) > 0.1f || fabsf(rotf[1]) > 0.1f)) {
            g_cam_found = true;
            g_cam_pos_off = po;
            g_cam_rot_off = ro;
            g_cam_rot_in_pc = false;
            g_cam_rot_float = true;
            fprintf(stderr, "  camera: PCM+0x%x pos, PCM+0x%x rot (f)(%.1f,%.1f)\n",
                    po, ro, rotf[0], rotf[1]);
            return;
        }
    }

    /* strategy 1.5: rotation-only near FOV in PCM, position from entities.
       UE5 FMinimalViewInfo: Location(24b) Rotation(24b) FOV(4b).
       FOV at OFF_FOV → Rotation at OFF_FOV-24 (doubles) or OFF_FOV-12 (floats). */
    for (int delta = 8; delta <= 80; delta += 4) {
        int ro = (int)OFF_FOV - delta;
        if (ro < 0) break;
        double rot[3];
        if (mem_read(&g_tgt, g_pcm + ro, rot, 24) && is_rot_d(rot) &&
            (fabs(rot[0]) > 0.1 || fabs(rot[1]) > 0.1)) {
            g_cam_found = true;
            g_cam_pos_off = -1;
            g_cam_rot_off = ro;
            g_cam_rot_in_pc = false;
            g_cam_rot_float = false;
            fprintf(stderr, "  camera: PCM+0x%x rot (d)(%.1f,%.1f), entita pos\n",
                    ro, rot[0], rot[1]);
            return;
        }
        float rotf[3];
        if (mem_read(&g_tgt, g_pcm + ro, rotf, 12) && is_rot_f(rotf) &&
            (fabsf(rotf[0]) > 0.1f || fabsf(rotf[1]) > 0.1f)) {
            g_cam_found = true;
            g_cam_pos_off = -1;
            g_cam_rot_off = ro;
            g_cam_rot_in_pc = false;
            g_cam_rot_float = true;
            fprintf(stderr, "  camera: PCM+0x%x rot (f)(%.1f,%.1f), entita pos\n",
                    ro, rotf[0], rotf[1]);
            return;
        }
    }

    /* strategy 2: broad PCM scan (extended to 0x4000) */
    for (int chunk = 0; chunk < 0x4000; chunk += 0x400) {
        uint8_t buf[0x400];
        if (!mem_read(&g_tgt, g_pcm + chunk, buf, sizeof(buf))) continue;

        for (int off = 0; off + 56 <= 0x400; off += 8) {
            double pos[3];
            memcpy(pos, buf + off, 24);
            if (!is_cam_pos(pos, ref_x, ref_y)) continue;

            double rot[3];
            memcpy(rot, buf + off + 24, 24);
            if (is_rot_d(rot)) {
                g_cam_found = true;
                g_cam_pos_off = chunk + off;
                g_cam_rot_off = chunk + off + 24;
                g_cam_rot_in_pc = false;
                g_cam_rot_float = false;
                fprintf(stderr, "  camera: PCM+0x%x pos, PCM+0x%x rot (scan d)\n",
                        g_cam_pos_off, g_cam_rot_off);
                return;
            }
            float rotf[3];
            memcpy(rotf, buf + off + 24, 12);
            if (is_rot_f(rotf)) {
                g_cam_found = true;
                g_cam_pos_off = chunk + off;
                g_cam_rot_off = chunk + off + 24;
                g_cam_rot_in_pc = false;
                g_cam_rot_float = true;
                fprintf(stderr, "  camera: PCM+0x%x pos, PCM+0x%x rot (scan f)\n",
                        g_cam_pos_off, g_cam_rot_off);
                return;
            }
        }
    }

    /* strategy 3: rotation in PC (0x200..0x600), position from entities */
    if (g_pc) {
        uint8_t pcbuf[0x600];
        if (mem_read(&g_tgt, g_pc, pcbuf, sizeof(pcbuf))) {
            for (int off = 0x200; off + 24 <= 0x600; off += 8) {
                if (cam_is_blacklisted(off, true)) continue;
                double rot[3];
                memcpy(rot, pcbuf + off, 24);
                if (is_rot_d(rot) &&
                    (fabs(rot[0]) > 0.1 || fabs(rot[1]) > 0.1)) {
                    g_cam_found = true;
                    g_cam_pos_off = -1;
                    g_cam_rot_off = off;
                    g_cam_rot_in_pc = true;
                    g_cam_rot_float = false;
                    fprintf(stderr, "  camera: entita pos, PC+0x%x rot (%.1f,%.1f)\n",
                            off, rot[0], rot[1]);
                    return;
                }
            }
            for (int off = 0x200; off + 12 <= 0x600; off += 4) {
                if (cam_is_blacklisted(off, true)) continue;
                float rotf[3];
                memcpy(rotf, pcbuf + off, 12);
                if (is_rot_f(rotf) &&
                    (fabsf(rotf[0]) > 0.1f || fabsf(rotf[1]) > 0.1f)) {
                    g_cam_found = true;
                    g_cam_pos_off = -1;
                    g_cam_rot_off = off;
                    g_cam_rot_in_pc = true;
                    g_cam_rot_float = true;
                    fprintf(stderr, "  camera: entita pos, PC+0x%x rot (f)(%.1f,%.1f)\n",
                            off, rotf[0], rotf[1]);
                    return;
                }
            }
        }
    }

    fprintf(stderr, "  camera: NON TROVATA\n");
}

/* ---- per-frame camera read (rotation first, then position with fallback) ---- */

static bool read_cam(vec3 *pos, rot3 *rot, double *fov)
{
    float fov_f;
    if (!mem_read(&g_tgt, g_pcm + OFF_FOV, &fov_f, 4)) return false;
    if (fov_f < 30.0f || fov_f > 150.0f) return false;
    *fov = (double)fov_f;

    /* GG mode: read rotation from absolute addresses found by Game Guardian */
    if (g_gg_mode && g_gg_naddrs >= 1) {
        float vals[GG_MAX_ADDRS];
        for (int i = 0; i < g_gg_naddrs; i++) {
            if (!mem_read(&g_tgt, g_gg_addrs[i], &vals[i], 4)) return false;
            if (!isfinite(vals[i])) return false;
        }
        /* values are in radians — convert to degrees */
        double deg0 = (double)vals[0] * (180.0 / M_PI);
        double deg1 = g_gg_naddrs >= 2 ? (double)vals[1] * (180.0 / M_PI) : 0.0;

        /* auto-detect: larger absolute value is likely yaw (-360..360 range),
           smaller one is likely pitch (-90..90 range) */
        if (g_gg_naddrs >= 2) {
            rot->yaw   = deg0;
            rot->pitch = deg1;
        } else {
            rot->yaw   = deg0;
            rot->pitch = 0.0;
        }
        rot->roll = 0.0;
        g_cam_found = true;

        /* position: entity fallback */
        int best = -1;
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].moved && g_ents[i].fail <= FAIL_LIMIT) { best = i; break; }
        }
        if (best < 0)
            for (int i = 0; i < g_nents; i++)
                if (g_ents[i].fail <= FAIL_LIMIT) { best = i; break; }
        if (best < 0) return false;

        basis3 b = rot_to_basis(*rot);
        double bk = 300.0, up = 150.0;
        *pos = vec3_make(
            g_ents[best].x - b.forward.x * bk + b.up.x * up,
            g_ents[best].y - b.forward.y * bk + b.up.y * up,
            g_ents[best].z - b.forward.z * bk + b.up.z * up);
        return true;
    }

    if (!g_cam_found) return false;

    /* rotation first — needed for position fallback */
    uint64_t rot_base = g_cam_obj ? g_cam_obj
                      : g_cam_rot_in_pc ? g_pc : g_pcm;
    if (g_cam_rot_float) {
        float r[3];
        if (!mem_read(&g_tgt, rot_base + g_cam_rot_off, r, 12)) return false;
        if (!isfinite(r[0]) || !isfinite(r[1]) || !isfinite(r[2])) return false;
        rot->pitch = (double)r[0];
        rot->yaw   = (double)r[1];
        rot->roll  = (double)r[2];
    } else {
        double r[3];
        if (!mem_read(&g_tgt, rot_base + g_cam_rot_off, r, 24)) return false;
        if (!isfinite(r[0]) || !isfinite(r[1]) || !isfinite(r[2])) return false;
        rot->pitch = r[0];
        rot->yaw   = r[1];
        rot->roll  = r[2];
    }

    /* position */
    if (g_cam_pos_off >= 0) {
        double p[3];
        if (!mem_read(&g_tgt, g_pcm + g_cam_pos_off, p, 24)) return false;
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) return false;
        *pos = vec3_make(p[0], p[1], p[2]);
    } else {
        /* fallback: first moving entity, offset behind using rotation */
        int best = -1;
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].moved && g_ents[i].fail <= FAIL_LIMIT) {
                best = i;
                break;
            }
        }
        if (best < 0) {
            for (int i = 0; i < g_nents; i++) {
                if (g_ents[i].fail <= FAIL_LIMIT) { best = i; break; }
            }
        }
        if (best < 0) return false;

        basis3 b = rot_to_basis(*rot);
        double bk = 300.0, up = 150.0;
        *pos = vec3_make(
            g_ents[best].x - b.forward.x * bk + b.up.x * up,
            g_ents[best].y - b.forward.y * bk + b.up.y * up,
            g_ents[best].z - b.forward.z * bk + b.up.z * up
        );
    }

    return true;
}

/* ---- frame builder (per-entity pos_off) ---- */

static int build_boxes(vec3 cam_pos, basis3 cam_basis, double fov,
                       double sw, double sh, int frame,
                       esp_box *boxes, int max_boxes)
{
    int count = 0;

    for (int i = 0; i < g_nents && count < max_boxes; i++) {
        ent_t *e = &g_ents[i];
        if (e->fail > FAIL_LIMIT) continue;

        double pos[3];
        if (!mem_read(&g_tgt, e->sub + e->pos_off, pos, 24) ||
            !valid_pos(pos[0], pos[1], pos[2])) {
            e->fail++;
            continue;
        }
        e->fail = 0;

        double dx = fabs(pos[0] - e->x);
        double dy = fabs(pos[1] - e->y);
        double dz = fabs(pos[2] - e->z);
        if (dx + dy + dz > MOVER_THRES) {
            e->moved = true;
            e->last_move_frame = frame;
        }

        e->x = pos[0];
        e->y = pos[1];
        e->z = pos[2];

        /* skip self-entity: within 300 UU (~3m) of camera */
        double sdx = pos[0] - cam_pos.x;
        double sdy = pos[1] - cam_pos.y;
        double sdz = pos[2] - cam_pos.z;
        if (sdx*sdx + sdy*sdy + sdz*sdz < 300.0*300.0) continue;

        vec3 feet = vec3_make(pos[0], pos[1], pos[2]);
        vec3 head = vec3_make(pos[0], pos[1], pos[2] + CHAR_HEIGHT);
        vec2 fs, hs;
        if (!world_to_screen(feet, cam_pos, cam_basis, fov, sw, sh, &fs)) continue;
        if (!world_to_screen(head, cam_pos, cam_basis, fov, sw, sh, &hs)) continue;

        float bh = (float)(fs.y - hs.y);
        if (bh < MIN_BOX_PX) continue;

        float bw = bh * 0.4f;
        float cx = (float)((fs.x + hs.x) * 0.5);

        double dist = vec3_length(vec3_sub(feet, cam_pos));
        int r, g, b2;
        if (dist < 5000.0) {
            r = 0; g = 255; b2 = 0;
        } else if (dist < 15000.0) {
            double t = (dist - 5000.0) / 10000.0;
            r = (int)(255.0 * t);
            g = (int)(255.0 * (1.0 - t));
            b2 = 0;
        } else {
            r = 255; g = 0; b2 = 0;
        }

        esp_box *box = &boxes[count++];
        box->left   = cx - bw * 0.5f;
        box->right  = cx + bw * 0.5f;
        box->top    = (float)hs.y;
        box->bottom = (float)fs.y;
        box->argb   = (int32_t)(0xFF000000u | ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b2);
        box->health = -1.0f;

        int dm = (int)(dist / 100.0);
        snprintf(box->name, OJBS_MAX_NAME_BYTES, "%dm", dm);
    }

    return count;
}

/* ---- clock helper ---- */

static long usec_since(struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000000L +
           (now.tv_nsec - start->tv_nsec) / 1000L;
}

/* ---- main loop (with rediscovery safety) ---- */

static void run_loop(void)
{
    ipc_link link;
    ipc_init(&link);

    int frame = 0;
    int movers_shown = 0;
    double prev_rot_pitch = 0, prev_rot_yaw = 0;
    int cam_static_count = 0;
    struct timespec last_disc;
    clock_gettime(CLOCK_MONOTONIC, &last_disc);

    while (g_run) {
        struct timespec fstart;
        clock_gettime(CLOCK_MONOTONIC, &fstart);

        if (!ipc_connected(&link)) {
            if (!ipc_connect(&link, OJBS_SOCKET_NAME)) {
                usleep(500000);
                continue;
            }
            fprintf(stderr, "overlay: %ux%u\n", link.screen_width, link.screen_height);
        }

        {
            char path[64];
            snprintf(path, sizeof(path), "/proc/%d/status", (int)g_tgt.pid);
            if (access(path, F_OK) != 0) {
                fprintf(stderr, "processo terminato\n");
                ipc_close(&link);
                return;
            }
        }

        vec3 cam_pos;
        rot3 cam_rot;
        double fov;
        bool cam_ok = read_cam(&cam_pos, &cam_rot, &fov);

        if (cam_ok) {
            basis3 cam_basis = rot_to_basis(cam_rot);
            double sw = (double)link.screen_width;
            double sh = (double)link.screen_height;

            esp_box boxes[OJBS_MAX_BOXES];
            int count = build_boxes(cam_pos, cam_basis, fov, sw, sh, frame,
                                    boxes, OJBS_MAX_BOXES);

            uint8_t fbuf[OJBS_MAX_FRAME];
            size_t flen = proto_encode_frame(boxes, (uint16_t)count, fbuf, sizeof(fbuf));
            if (flen > 0 && !ipc_send(&link, fbuf, flen)) continue;
            movers_shown = count;
        } else {
            uint8_t empty[OJBS_HEADER_SIZE + 2];
            size_t elen = proto_encode_frame(NULL, 0, empty, sizeof(empty));
            if (elen > 0) ipc_send(&link, empty, elen);
            movers_shown = 0;
        }

        /* GG mode: print raw values every 30 frames so we see changes fast */
        if (g_gg_mode && frame % 30 == 0) {
            fprintf(stderr, "[GG f%d]", frame);
            for (int gi = 0; gi < g_gg_naddrs; gi++) {
                float gv;
                if (mem_read(&g_tgt, g_gg_addrs[gi], &gv, 4))
                    fprintf(stderr, " addr%d=%.4f", gi, gv);
                else
                    fprintf(stderr, " addr%d=FAIL", gi);
            }
            if (cam_ok)
                fprintf(stderr, " -> deg=(%.1f,%.1f)", cam_rot.yaw, cam_rot.pitch);
            fprintf(stderr, "\n");
        }

        /* camera static detection: if rotation hasn't changed in 250 frames, re-scan */
        if (cam_ok && !g_gg_mode) {
            if (fabs(cam_rot.pitch - prev_rot_pitch) < 0.01 &&
                fabs(cam_rot.yaw - prev_rot_yaw) < 0.01) {
                cam_static_count++;
            } else {
                cam_static_count = 0;
            }
            prev_rot_pitch = cam_rot.pitch;
            prev_rot_yaw = cam_rot.yaw;
            if (cam_static_count >= 250) {
                if (g_cam_obj) {
                    fprintf(stderr, "[cam] rotation static for %d frames at sub-obj 0x%lx+0x%x, re-scanning\n",
                            cam_static_count, (unsigned long)g_cam_obj, g_cam_rot_off);
                } else {
                    fprintf(stderr, "[cam] rotation static for %d frames, blacklisting %s+0x%x, re-scanning\n",
                            cam_static_count,
                            g_cam_rot_in_pc ? "PC" : "PCM", g_cam_rot_off);
                }
                cam_blacklist_add(g_cam_rot_off, g_cam_rot_in_pc);
                g_cam_obj = 0;
                g_cam_found = false;
                find_camera();
                cam_static_count = 0;
            }
        }

        if (frame > 0 && frame % STATS_FRAMES == 0) {
            int alive = 0, movers = 0;
            for (int i = 0; i < g_nents; i++) {
                if (g_ents[i].fail <= FAIL_LIMIT) alive++;
                if (g_ents[i].moved) movers++;
            }
            fprintf(stderr, "[f%d] ent=%d alive=%d mov=%d drawn=%d cam=%s",
                    frame, g_nents, alive, movers, movers_shown,
                    cam_ok ? "ok" : "NO");
            if (cam_ok) {
                fprintf(stderr, " rot=(%.1f,%.1f) fov=%.0f", cam_rot.pitch, cam_rot.yaw, fov);
                if (g_gg_mode) {
                    fprintf(stderr, " [GG raw:");
                    for (int gi = 0; gi < g_gg_naddrs; gi++) {
                        float gv; mem_read(&g_tgt, g_gg_addrs[gi], &gv, 4);
                        fprintf(stderr, " %.3f", gv);
                    }
                    fprintf(stderr, "]");
                }
            }
            fprintf(stderr, "\n");
        }

        /* periodic re-discovery with safety: don't discard on 0 results */
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - last_disc.tv_sec) +
                         (now.tv_nsec - last_disc.tv_nsec) * 1e-9;
        if (elapsed > REDISCOVER_S) {
            int saved_n = g_nents;
            ent_t saved[MAX_ENTS];
            memcpy(saved, g_ents, saved_n * sizeof(ent_t));

            tarr_t pl_arr;
            uint64_t pl = find_pl(&pl_arr);
            if (pl) {
                g_nents = 0;
                collect_ents(pl_arr.data, pl_arr.cnt);
                uint64_t dom = find_dom_vt(pl_arr.data, pl_arr.cnt);
                if (dom) follow_cells(&pl_arr, dom);

                {
                    int new_n = g_nents;
                    for (int si = 0; si < saved_n && g_nents < MAX_ENTS; si++) {
                        if (saved[si].fail > FAIL_LIMIT) continue;
                        bool dup = false;
                        for (int nj = 0; nj < new_n; nj++) {
                            if (g_ents[nj].sub == saved[si].sub) {
                                g_ents[nj].moved = saved[si].moved;
                                g_ents[nj].last_move_frame = saved[si].last_move_frame;
                                g_ents[nj].x = saved[si].x;
                                g_ents[nj].y = saved[si].y;
                                g_ents[nj].z = saved[si].z;
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) g_ents[g_nents++] = saved[si];
                    }
                    fprintf(stderr, "[rediscover] new=%d merged=%d\n",
                            new_n, g_nents);
                }
            }
            find_camera();
            last_disc = now;
        }

        frame++;
        long spent = usec_since(&fstart);
        if (spent < FRAME_US) usleep(FRAME_US - spent);
    }

    ipc_close(&link);
}

/* ---- entry ---- */

static void load_gg_addrs(void)
{
    const char *path = "/data/local/tmp/ojbs/gg_addrs.txt";
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[64];
    g_gg_naddrs = 0;
    while (fgets(line, sizeof(line), f) && g_gg_naddrs < GG_MAX_ADDRS) {
        uint64_t addr = 0;
        if (sscanf(line, "0x%llx", (unsigned long long *)&addr) == 1 ||
            sscanf(line, "%llx", (unsigned long long *)&addr) == 1) {
            if (addr > 0x1000) {
                g_gg_addrs[g_gg_naddrs++] = addr;
            }
        }
    }
    fclose(f);
    if (g_gg_naddrs > 0) {
        g_gg_mode = true;
        fprintf(stderr, "[GG] %d indirizzi caricati da %s:\n", g_gg_naddrs, path);
        for (int i = 0; i < g_gg_naddrs; i++)
            fprintf(stderr, "  [%d] 0x%llx\n", i, (unsigned long long)g_gg_addrs[i]);
    }
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    /* parse optional GG addresses from command line */
    for (int i = 1; i < argc && g_gg_naddrs < GG_MAX_ADDRS; i++) {
        uint64_t addr = 0;
        if (sscanf(argv[i], "0x%llx", (unsigned long long *)&addr) == 1 ||
            sscanf(argv[i], "%llx", (unsigned long long *)&addr) == 1) {
            if (addr > 0x1000) {
                g_gg_addrs[g_gg_naddrs++] = addr;
            }
        }
    }
    if (g_gg_naddrs > 0) {
        g_gg_mode = true;
        fprintf(stderr, "[GG] %d indirizzi da command line\n", g_gg_naddrs);
    } else {
        load_gg_addrs();
    }

    fprintf(stderr, "=== ojbsd v9 ===\n");
    fprintf(stderr, "Apri Fortnite e entra in partita!\n");
    fprintf(stderr, "Lo scanner parte tra 10 secondi...\n\n");
    for (int s = 10; s > 0; s--) {
        fprintf(stderr, "\r  %d...  ", s);
        fflush(stderr);
        sleep(1);
    }
    fprintf(stderr, "\r  VIA!    \n\n");

    while (g_run) {
        fprintf(stderr, "\ncerco Fortnite...\n");
        pid_t pid = find_pid();
        if (!pid) {
            fprintf(stderr, "  non trovato, riprovo tra 3s\n");
            sleep(3);
            continue;
        }
        fprintf(stderr, "  PID %d\n", pid);

        if (!mem_find_module(pid, MODULE, &g_tgt)) {
            fprintf(stderr, "  modulo non trovato\n");
            sleep(3);
            continue;
        }
        fprintf(stderr, "  base=0x%llx end=0x%llx\n",
                (unsigned long long)g_tgt.module_base,
                (unsigned long long)g_tgt.module_end);

        if (!walk_chain()) {
            fprintf(stderr, "  chain fallita (sei in partita?)\n");
            sleep(5);
            continue;
        }
        fprintf(stderr, "  world=0x%llx pc=0x%llx pcm=0x%llx fov=%.1f\n",
                (unsigned long long)g_world,
                (unsigned long long)g_pc,
                (unsigned long long)g_pcm, g_fov);

        g_nents = 0;
        tarr_t pl_arr;
        uint64_t pl = find_pl(&pl_arr);
        if (!pl) {
            fprintf(stderr, "  PL non trovato\n");
            sleep(5);
            continue;
        }

        fprintf(stderr, "  scansione ampia entita...\n");
        int from_pl = collect_ents(pl_arr.data, pl_arr.cnt);
        fprintf(stderr, "  PL: cnt=%u div=%d ent=%d\n", pl_arr.cnt, pl_arr.div, from_pl);

        uint64_t dom = find_dom_vt(pl_arr.data, pl_arr.cnt);
        int cells = 0;
        if (dom) {
            fprintf(stderr, "  seguo celle...\n");
            cells = follow_cells(&pl_arr, dom);
        }
        fprintf(stderr, "  celle=%d | entita totali=%d\n", cells, g_nents);

        if (g_nents == 0) {
            fprintf(stderr, "  nessuna entita\n");
            sleep(5);
            continue;
        }

        /* scan PCM for ALL FOV-matching floats (find the real CameraCachePrivate) */
        {
            uint8_t pcm_big[0x2000];
            if (mem_read(&g_tgt, g_pcm, pcm_big, sizeof(pcm_big))) {
                fprintf(stderr, "  [fov-scan] cercando tutti FOV=%.1f in PCM:\n", g_fov);
                for (int fo = 0; fo + 4 <= 0x2000; fo += 4) {
                    float fv;
                    memcpy(&fv, pcm_big + fo, 4);
                    if (fabsf(fv - (float)g_fov) < 0.5f) {
                        fprintf(stderr, "    PCM+0x%x = %.2f", fo, fv);
                        /* check what's before it as float rotation */
                        if (fo >= 12) {
                            float rf[3];
                            memcpy(rf, pcm_big + fo - 12, 12);
                            if (isfinite(rf[0]) && isfinite(rf[1]) && isfinite(rf[2]) &&
                                fabsf(rf[0]) <= 90.f && fabsf(rf[1]) <= 720.f)
                                fprintf(stderr, "  pre12f=(%.1f,%.1f,%.1f)", rf[0], rf[1], rf[2]);
                        }
                        if (fo >= 24) {
                            double rd[3];
                            memcpy(rd, pcm_big + fo - 24, 24);
                            if (isfinite(rd[0]) && isfinite(rd[1]) && isfinite(rd[2]) &&
                                fabs(rd[0]) <= 90.0 && fabs(rd[1]) <= 720.0)
                                fprintf(stderr, "  pre24d=(%.1f,%.1f,%.1f)", rd[0], rd[1], rd[2]);
                        }
                        fprintf(stderr, "\n");
                    }
                }
            }
        }

        /* diff phase: wait 3s, re-read positions, count movers.
           MUOVI LA CAMERA durante questa fase per il diff-scan! */
        fprintf(stderr, "  verifica posizioni (3s) — MUOVI LA CAMERA!\n");
        system("cmd notification post -S bigtext -t 'OJBS' 'Tag2' "
               "'MUOVI LA CAMERA adesso!' 2>/dev/null");
        sleep(3);
        {
            int nmov = 0;
            for (int i = 0; i < g_nents; i++) {
                double pos[3];
                if (!mem_read(&g_tgt, g_ents[i].sub + g_ents[i].pos_off, pos, 24))
                    continue;
                if (!valid_pos(pos[0], pos[1], pos[2])) continue;
                double d = fabs(pos[0] - g_ents[i].x) +
                           fabs(pos[1] - g_ents[i].y) +
                           fabs(pos[2] - g_ents[i].z);
                if (d > 1.0) {
                    g_ents[i].moved = true;
                    g_ents[i].last_move_frame = 0;
                    g_ents[i].x = pos[0];
                    g_ents[i].y = pos[1];
                    g_ents[i].z = pos[2];
                    nmov++;
                }
            }
            fprintf(stderr, "  movers dopo diff: %d / %d\n", nmov, g_nents);
        }

        if (g_gg_mode) {
            g_cam_found = true;
            fprintf(stderr, "  [GG] camera da Game Guardian (%d addr, rad->deg)\n", g_gg_naddrs);
        } else {
            find_camera();
        }

        fprintf(stderr, "\n=== LOOP: %d entita | camera %s%s ===\n",
                g_nents, g_cam_found ? "OK" : "NO", g_gg_mode ? " [GG]" : "");
        {
            char notif[256];
            snprintf(notif, sizeof(notif),
                     "cmd notification post -S bigtext -t 'OJBS ESP' 'Tag3' "
                     "'ESP attivo! %d entita, camera %s' 2>/dev/null",
                     g_nents, g_cam_found ? "OK" : "NON TROVATA");
            system(notif);
        }
        run_loop();

        fprintf(stderr, "loop terminato\n");
        sleep(2);
    }

    fprintf(stderr, "uscita\n");
    return 0;
}
