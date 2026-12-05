/*
 * ojbsd v16 — pawn-focused: float position scan, pawn vtable detection,
 *             actor-level dedup, targeted pawn position probe.
 *
 * Key changes from v15:
 * - Float position scanning (3×float = 12 bytes) alongside double (3×double = 24 bytes)
 * - Pawn vtable identification and actor counting per class
 * - Per-entity position format tracking (float/double)
 * - Actor-level dedup (one entity per unique actor address)
 * - Targeted pawn position probe on all sub-objects
 * - Increased actor buffer (0x600) for deeper pawn inspection
 * - Removed diff tracking (diagnostic served, results analyzed in v15)
 *
 * Build (aarch64 static, runs as root via su on Android):
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 \
 *     ojbsd.c memread.c vecmath.c protocol.c ipc.c touch.c \
 *     -lm -lpthread -o build/ojbsd
 */

#define _GNU_SOURCE
#include "memread.h"
#include "vecmath.h"
#include "protocol.h"
#include "ipc.h"
#include "touch.h"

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
#define ABUF_SZ      0x600
#define SBUF_SZ      0x600
#define MAX_SUBS_PER_ACTOR 8
#define CHAR_HEIGHT  190.0
#define MIN_BOX_PX   3.0f
#define FRAME_US     40000
#define MOVER_THRES  1.0
#define MOVER_FORGET 300
#define FAIL_LIMIT   20
#define STATS_FRAMES 125
#define REDISCOVER_S 15
#define CAM_STALE    200

/* position format */
#define POS_DOUBLE   0
#define POS_FLOAT    1

/* ---- types ---- */

typedef struct {
    uint64_t sub;
    uint64_t actor;
    uint16_t pos_off;
    uint8_t  fmt;
    double   x, y, z;
    bool     moved;
    bool     is_local;
    int      last_move_frame;
    int      fail;
    double   cum_move;
} ent_t;

/* ---- globals ---- */

static volatile sig_atomic_t g_run = 1;

static mem_target g_tgt;

static uint64_t g_world, g_pc, g_pcm, g_lp;
static double   g_fov;

static ent_t g_ents[MAX_ENTS];
static int   g_nents;

static bool g_touch_ok;

static uint64_t g_cam_sub;
static int      g_cam_frame;
static uint64_t g_pawn_addr;
static int      g_pawn_ctrl_off;
static uint64_t g_pawn_vt;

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

/* ---- position validation ---- */

static bool valid_pos(double x, double y, double z)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) return false;
    if (fabs(x) > 5e5 || fabs(y) > 5e5 || fabs(z) > 5e5) return false;
    double m = sqrt(x * x + y * y + z * z);
    if (m < 500.0 || m > 5e6) return false;
    return (fabs(x) > 50) + (fabs(y) > 50) + (fabs(z) > 50) >= 2;
}

static bool valid_pos_f(float x, float y, float z)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) return false;
    if (fabsf(x) > 5e5f || fabsf(y) > 5e5f || fabsf(z) > 5e5f) return false;
    float m = sqrtf(x * x + y * y + z * z);
    if (m < 500.0f || m > 5e6f) return false;
    return (fabsf(x) > 50) + (fabsf(y) > 50) + (fabsf(z) > 50) >= 2;
}

/* ---- string filter ---- */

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

/* ---- diversity scoring ---- */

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

/* ---- entity collection ---- */

static void add_entity(uint64_t sub, uint64_t actor, uint16_t poff,
                       double x, double y, double z, bool is_local, uint8_t fmt)
{
    if (g_nents >= MAX_ENTS) return;

    /* position dedup */
    for (int di = 0; di < g_nents; di++) {
        double ddx = fabs(x - g_ents[di].x);
        double ddy = fabs(y - g_ents[di].y);
        double ddz = fabs(z - g_ents[di].z);
        if (ddx < 50.0 && ddy < 50.0 && ddz < 50.0) {
            if (is_local) {
                g_ents[di].is_local = true;
                g_ents[di].sub = sub;
                g_ents[di].pos_off = poff;
                g_ents[di].fmt = fmt;
            }
            return;
        }
    }

    /* actor dedup: one entity per unique actor (unless pawn overrides) */
    for (int di = 0; di < g_nents; di++) {
        if (g_ents[di].actor == actor) {
            if (is_local) {
                g_ents[di].is_local = true;
                g_ents[di].sub = sub;
                g_ents[di].pos_off = poff;
                g_ents[di].x = x;
                g_ents[di].y = y;
                g_ents[di].z = z;
                g_ents[di].fmt = fmt;
            }
            return;
        }
    }

    g_ents[g_nents].sub = sub;
    g_ents[g_nents].actor = actor;
    g_ents[g_nents].pos_off = poff;
    g_ents[g_nents].fmt = fmt;
    g_ents[g_nents].x = x;
    g_ents[g_nents].y = y;
    g_ents[g_nents].z = z;
    g_ents[g_nents].moved = false;
    g_ents[g_nents].is_local = is_local;
    g_ents[g_nents].last_move_frame = 0;
    g_ents[g_nents].fail = 0;
    g_ents[g_nents].cum_move = 0.0;
    g_nents++;
}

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

        /* pawn detection: scan for Controller pointer == g_pc */
        bool actor_is_pawn = false;
        for (int co = 0x248; co + 8 <= ABUF_SZ; co += 8) {
            uint64_t cval;
            memcpy(&cval, abuf + co, 8);
            if (cval == g_pc) {
                actor_is_pawn = true;
                if (g_pawn_addr != actors[i]) {
                    g_pawn_addr = actors[i];
                    g_pawn_ctrl_off = co;
                    g_pawn_vt = vt;
                    fprintf(stderr, "[pawn] found actor 0x%llx Controller==PC at +0x%X vt_rva=0x%llx\n",
                            (unsigned long long)actors[i], co,
                            (unsigned long long)(vt - g_tgt.module_base));
                }
                break;
            }
        }

        bool actor_got = false;

        /* --- DOUBLE position scan in actor buffer --- */
        for (int poff = 0x100; poff + 24 <= ABUF_SZ && !actor_got; poff += 8) {
            if (looks_like_string(abuf, poff, ABUF_SZ)) continue;
            double x, y, z;
            memcpy(&x, abuf + poff, 8);
            memcpy(&y, abuf + poff + 8, 8);
            memcpy(&z, abuf + poff + 16, 8);
            if (!valid_pos(x, y, z)) continue;
            int before = g_nents;
            add_entity(actors[i], actors[i], (uint16_t)poff, x, y, z, actor_is_pawn, POS_DOUBLE);
            if (g_nents > before) { found++; actor_got = true; }
        }

        /* --- FLOAT position scan in actor buffer --- */
        for (int poff = 0x100; poff + 12 <= ABUF_SZ && !actor_got; poff += 4) {
            if (looks_like_string(abuf, poff, ABUF_SZ)) continue;
            float fx, fy, fz;
            memcpy(&fx, abuf + poff, 4);
            memcpy(&fy, abuf + poff + 4, 4);
            memcpy(&fz, abuf + poff + 8, 4);
            if (!valid_pos_f(fx, fy, fz)) continue;
            int before = g_nents;
            add_entity(actors[i], actors[i], (uint16_t)poff,
                       (double)fx, (double)fy, (double)fz,
                       actor_is_pawn, POS_FLOAT);
            if (g_nents > before) { found++; actor_got = true; }
        }

        /* skip sub-object scan if we already have this actor */
        if (actor_got) continue;
        {
            bool already = false;
            for (int j = 0; j < g_nents; j++)
                if (g_ents[j].actor == actors[i]) { already = true; break; }
            if (already) continue;
        }

        /* --- sub-object scan --- */
        int subs_hit = 0;
        for (int soff = 0x28; soff + 8 <= ABUF_SZ &&
             subs_hit < MAX_SUBS_PER_ACTOR && g_nents < MAX_ENTS; soff += 8) {
            uint64_t sub;
            memcpy(&sub, abuf + soff, 8);
            if (!ptr_ok(sub) || sub == actors[i]) continue;

            bool dup = false;
            for (int j = 0; j < g_nents; j++) {
                if (g_ents[j].sub == sub) { dup = true; break; }
            }
            if (dup) continue;

            uint8_t sbuf[SBUF_SZ];
            if (!mem_read(&g_tgt, sub, sbuf, SBUF_SZ)) continue;

            bool got = false;

            /* sub: DOUBLE scan (prioritized offsets then full range) */
            for (int poff = 0x100; poff + 24 <= SBUF_SZ && !got; poff += 8) {
                if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
                double x, y, z;
                memcpy(&x, sbuf + poff, 8);
                memcpy(&y, sbuf + poff + 8, 8);
                memcpy(&z, sbuf + poff + 16, 8);
                if (!valid_pos(x, y, z)) continue;
                add_entity(sub, actors[i], (uint16_t)poff, x, y, z,
                           actor_is_pawn, POS_DOUBLE);
                found++;
                subs_hit++;
                got = true;
            }

            /* sub: FLOAT scan */
            for (int poff = 0x100; poff + 12 <= SBUF_SZ && !got; poff += 4) {
                if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
                float fx, fy, fz;
                memcpy(&fx, sbuf + poff, 4);
                memcpy(&fy, sbuf + poff + 4, 4);
                memcpy(&fz, sbuf + poff + 8, 4);
                if (!valid_pos_f(fx, fy, fz)) continue;
                add_entity(sub, actors[i], (uint16_t)poff,
                           (double)fx, (double)fy, (double)fz,
                           actor_is_pawn, POS_FLOAT);
                found++;
                subs_hit++;
                got = true;
            }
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

/* ---- targeted pawn position probe ---- */

static bool probe_pawn_pos(void)
{
    if (!g_pawn_addr) return false;

    uint8_t abuf[ABUF_SZ];
    if (!mem_read(&g_tgt, g_pawn_addr, abuf, ABUF_SZ)) return false;

    fprintf(stderr, "[probe] scanning pawn 0x%llx for position...\n",
            (unsigned long long)g_pawn_addr);

    /* ---- try doubles in actor buffer ---- */
    int dcand = 0;
    for (int poff = 0x100; poff + 24 <= ABUF_SZ; poff += 8) {
        if (looks_like_string(abuf, poff, ABUF_SZ)) continue;
        double x, y, z;
        memcpy(&x, abuf + poff, 8);
        memcpy(&y, abuf + poff + 8, 8);
        memcpy(&z, abuf + poff + 16, 8);
        if (!valid_pos(x, y, z)) continue;
        dcand++;
        if (dcand <= 5)
            fprintf(stderr, "[probe] actor DOUBLE +0x%X = (%.1f, %.1f, %.1f)\n",
                    poff, x, y, z);
    }

    /* ---- try floats in actor buffer ---- */
    int fcand = 0;
    for (int poff = 0x100; poff + 12 <= ABUF_SZ; poff += 4) {
        if (looks_like_string(abuf, poff, ABUF_SZ)) continue;
        float fx, fy, fz;
        memcpy(&fx, abuf + poff, 4);
        memcpy(&fy, abuf + poff + 4, 4);
        memcpy(&fz, abuf + poff + 8, 4);
        if (!valid_pos_f(fx, fy, fz)) continue;
        fcand++;
        if (fcand <= 5)
            fprintf(stderr, "[probe] actor FLOAT  +0x%X = (%.1f, %.1f, %.1f)\n",
                    poff, (double)fx, (double)fy, (double)fz);
    }

    fprintf(stderr, "[probe] actor: %d double candidates, %d float candidates\n",
            dcand, fcand);

    /* ---- scan sub-objects in pawn ---- */
    int sub_dcand = 0, sub_fcand = 0;
    for (int soff = 0x28; soff + 8 <= ABUF_SZ; soff += 8) {
        uint64_t sub;
        memcpy(&sub, abuf + soff, 8);
        if (!ptr_ok(sub) || sub == g_pawn_addr) continue;

        uint64_t svt;
        if (!mem_read(&g_tgt, sub, &svt, 8)) continue;
        if (!mem_in_module(&g_tgt, svt)) continue;

        uint8_t sbuf[SBUF_SZ];
        if (!mem_read(&g_tgt, sub, sbuf, SBUF_SZ)) continue;

        /* doubles in sub */
        for (int poff = 0x100; poff + 24 <= SBUF_SZ; poff += 8) {
            if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
            double x, y, z;
            memcpy(&x, sbuf + poff, 8);
            memcpy(&y, sbuf + poff + 8, 8);
            memcpy(&z, sbuf + poff + 16, 8);
            if (!valid_pos(x, y, z)) continue;
            sub_dcand++;
            if (sub_dcand <= 5)
                fprintf(stderr, "[probe] sub 0x%llx+0x%X DOUBLE = (%.1f, %.1f, %.1f) [actor+0x%X]\n",
                        (unsigned long long)sub, poff, x, y, z, soff);
        }

        /* floats in sub */
        for (int poff = 0x100; poff + 12 <= SBUF_SZ; poff += 4) {
            if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
            float fx, fy, fz;
            memcpy(&fx, sbuf + poff, 4);
            memcpy(&fy, sbuf + poff + 4, 4);
            memcpy(&fz, sbuf + poff + 8, 4);
            if (!valid_pos_f(fx, fy, fz)) continue;
            sub_fcand++;
            if (sub_fcand <= 5)
                fprintf(stderr, "[probe] sub 0x%llx+0x%X FLOAT  = (%.1f, %.1f, %.1f) [actor+0x%X]\n",
                        (unsigned long long)sub, poff,
                        (double)fx, (double)fy, (double)fz, soff);
        }
    }

    fprintf(stderr, "[probe] sub-objects: %d double, %d float candidates\n",
            sub_dcand, sub_fcand);

    /* ---- differential check: read twice with delay ---- */
    fprintf(stderr, "[probe] waiting 500ms for differential check...\n");
    usleep(500000);

    uint8_t abuf2[ABUF_SZ];
    if (!mem_read(&g_tgt, g_pawn_addr, abuf2, ABUF_SZ)) return false;

    /* check doubles in actor */
    for (int poff = 0x100; poff + 24 <= ABUF_SZ; poff += 8) {
        double x1, y1, z1, x2, y2, z2;
        memcpy(&x1, abuf + poff, 8);
        memcpy(&y1, abuf + poff + 8, 8);
        memcpy(&z1, abuf + poff + 16, 8);
        memcpy(&x2, abuf2 + poff, 8);
        memcpy(&y2, abuf2 + poff + 8, 8);
        memcpy(&z2, abuf2 + poff + 16, 8);
        if (!valid_pos(x1, y1, z1) || !valid_pos(x2, y2, z2)) continue;
        double dx = fabs(x2 - x1), dy = fabs(y2 - y1), dz = fabs(z2 - z1);
        if (dx + dy + dz > 0.1 && dx + dy + dz < 50000.0) {
            fprintf(stderr, "[probe] LIVE DOUBLE actor+0x%X: (%.1f,%.1f,%.1f) -> (%.1f,%.1f,%.1f) delta=%.1f\n",
                    poff, x1, y1, z1, x2, y2, z2, dx+dy+dz);
        }
    }

    /* check floats in actor */
    for (int poff = 0x100; poff + 12 <= ABUF_SZ; poff += 4) {
        float fx1, fy1, fz1, fx2, fy2, fz2;
        memcpy(&fx1, abuf + poff, 4);
        memcpy(&fy1, abuf + poff + 4, 4);
        memcpy(&fz1, abuf + poff + 8, 4);
        memcpy(&fx2, abuf2 + poff, 4);
        memcpy(&fy2, abuf2 + poff + 4, 4);
        memcpy(&fz2, abuf2 + poff + 8, 4);
        if (!valid_pos_f(fx1, fy1, fz1) || !valid_pos_f(fx2, fy2, fz2)) continue;
        double dx = fabs(fx2 - fx1), dy = fabs(fy2 - fy1), dz = fabs(fz2 - fz1);
        if (dx + dy + dz > 0.1 && dx + dy + dz < 50000.0) {
            fprintf(stderr, "[probe] LIVE FLOAT  actor+0x%X: (%.1f,%.1f,%.1f) -> (%.1f,%.1f,%.1f) delta=%.1f\n",
                    poff, (double)fx1, (double)fy1, (double)fz1,
                    (double)fx2, (double)fy2, (double)fz2, dx+dy+dz);
        }
    }

    /* check sub-objects differential */
    for (int soff = 0x28; soff + 8 <= ABUF_SZ; soff += 8) {
        uint64_t sub;
        memcpy(&sub, abuf2 + soff, 8);
        if (!ptr_ok(sub) || sub == g_pawn_addr) continue;

        uint64_t svt;
        if (!mem_read(&g_tgt, sub, &svt, 8)) continue;
        if (!mem_in_module(&g_tgt, svt)) continue;

        uint8_t sb1[SBUF_SZ], sb2[SBUF_SZ];
        /* sb1 = data from before the delay (re-read the sub too for consistency) */
        /* actually we need to re-read since we didn't save them; use sb2 as "now" */
        if (!mem_read(&g_tgt, sub, sb2, SBUF_SZ)) continue;

        /* wait a little more for sub diff */
        usleep(100000);
        uint8_t sb3[SBUF_SZ];
        if (!mem_read(&g_tgt, sub, sb3, SBUF_SZ)) continue;

        /* check doubles */
        for (int poff = 0x100; poff + 24 <= SBUF_SZ; poff += 8) {
            double x1, y1, z1, x2, y2, z2;
            memcpy(&x1, sb2 + poff, 8);
            memcpy(&y1, sb2 + poff + 8, 8);
            memcpy(&z1, sb2 + poff + 16, 8);
            memcpy(&x2, sb3 + poff, 8);
            memcpy(&y2, sb3 + poff + 8, 8);
            memcpy(&z2, sb3 + poff + 16, 8);
            if (!valid_pos(x1, y1, z1) || !valid_pos(x2, y2, z2)) continue;
            double dx = fabs(x2 - x1), dy = fabs(y2 - y1), dz = fabs(z2 - z1);
            if (dx + dy + dz > 0.1 && dx + dy + dz < 50000.0) {
                fprintf(stderr, "[probe] LIVE sub DOUBLE 0x%llx+0x%X: delta=%.1f\n",
                        (unsigned long long)sub, poff, dx+dy+dz);
            }
        }

        /* check floats */
        for (int poff = 0x100; poff + 12 <= SBUF_SZ; poff += 4) {
            float fx1, fy1, fz1, fx2, fy2, fz2;
            memcpy(&fx1, sb2 + poff, 4);
            memcpy(&fy1, sb2 + poff + 4, 4);
            memcpy(&fz1, sb2 + poff + 8, 4);
            memcpy(&fx2, sb3 + poff, 4);
            memcpy(&fy2, sb3 + poff + 4, 4);
            memcpy(&fz2, sb3 + poff + 8, 4);
            if (!valid_pos_f(fx1, fy1, fz1) || !valid_pos_f(fx2, fy2, fz2)) continue;
            double dx = fabs(fx2 - fx1), dy = fabs(fy2 - fy1), dz = fabs(fz2 - fz1);
            if (dx + dy + dz > 0.1 && dx + dy + dz < 50000.0) {
                fprintf(stderr, "[probe] LIVE sub FLOAT  0x%llx+0x%X: delta=%.1f\n",
                        (unsigned long long)sub, poff, dx+dy+dz);
            }
        }
    }

    /* check if pawn entity is in list now */
    int lc = 0;
    for (int i = 0; i < g_nents; i++) if (g_ents[i].is_local) lc++;
    fprintf(stderr, "[probe] pawn entities in list: %d\n", lc);

    return lc > 0;
}

/* ---- per-frame camera read ---- */

static bool read_cam(vec3 *pos, rot3 *rot, double *fov, int frame)
{
    float fov_f;
    if (!mem_read(&g_tgt, g_pcm + OFF_FOV, &fov_f, 4)) return false;
    if (fov_f < 30.0f || fov_f > 150.0f) return false;
    *fov = (double)fov_f;

    if (!g_touch_ok) return false;

    double yaw, pitch;
    touch_get(&yaw, &pitch);
    rot->pitch = pitch;
    rot->yaw   = yaw;
    rot->roll  = 0.0;

    int best = -1;

    /* priority 1: local player pawn */
    for (int i = 0; i < g_nents; i++) {
        if (g_ents[i].is_local && g_ents[i].fail <= FAIL_LIMIT) {
            best = i;
            break;
        }
    }

    /* priority 2: existing camera lock */
    if (best < 0 && g_cam_sub) {
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].sub == g_cam_sub && g_ents[i].fail <= FAIL_LIMIT) {
                best = i;
                break;
            }
        }
    }

    /* priority 3: entity with most movement */
    if (best < 0) {
        double best_cum = -1;
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].fail <= FAIL_LIMIT && g_ents[i].moved &&
                g_ents[i].cum_move > best_cum) {
                best_cum = g_ents[i].cum_move;
                best = i;
            }
        }
    }

    /* priority 4: first alive entity */
    if (best < 0) {
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].fail <= FAIL_LIMIT) { best = i; break; }
        }
    }

    if (best < 0) return false;

    if (g_cam_sub != g_ents[best].sub) {
        fprintf(stderr, "[cam] lock e%d sub=0x%llx%s\n",
                best, (unsigned long long)g_ents[best].sub,
                g_ents[best].is_local ? " (PAWN)" : "");
        g_cam_sub = g_ents[best].sub;
    }
    g_cam_frame = frame;

    basis3 b = rot_to_basis(*rot);
    *pos = vec3_make(
        g_ents[best].x - b.forward.x * 300.0 + b.up.x * 150.0,
        g_ents[best].y - b.forward.y * 300.0 + b.up.y * 150.0,
        g_ents[best].z - b.forward.z * 300.0 + b.up.z * 150.0
    );

    return true;
}

/* ---- frame builder ---- */

static int build_boxes(vec3 cam_pos, basis3 cam_basis, double fov,
                       double sw, double sh, int frame,
                       esp_box *boxes, int max_boxes)
{
    int count = 0;

    for (int i = 0; i < g_nents && count < max_boxes; i++) {
        ent_t *e = &g_ents[i];
        if (e->fail > FAIL_LIMIT) continue;

        double pos[3];

        if (e->fmt == POS_FLOAT) {
            float fp[3];
            if (!mem_read(&g_tgt, e->sub + e->pos_off, fp, 12)) {
                e->fail++;
                continue;
            }
            if (!valid_pos_f(fp[0], fp[1], fp[2])) {
                e->fail++;
                continue;
            }
            pos[0] = (double)fp[0];
            pos[1] = (double)fp[1];
            pos[2] = (double)fp[2];
        } else {
            if (!mem_read(&g_tgt, e->sub + e->pos_off, pos, 24) ||
                !valid_pos(pos[0], pos[1], pos[2])) {
                e->fail++;
                continue;
            }
        }
        e->fail = 0;

        double dx = fabs(pos[0] - e->x);
        double dy = fabs(pos[1] - e->y);
        double dz = fabs(pos[2] - e->z);
        if (dx + dy + dz > MOVER_THRES) {
            e->moved = true;
            e->last_move_frame = frame;
            e->cum_move += dx + dy + dz;
            if (e->sub == g_cam_sub) g_cam_frame = frame;
        }

        e->x = pos[0];
        e->y = pos[1];
        e->z = pos[2];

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

/* ---- main loop ---- */

static void run_loop(void)
{
    ipc_link link;
    ipc_init(&link);

    int frame = 0;
    int movers_shown = 0;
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
        bool cam_ok = read_cam(&cam_pos, &cam_rot, &fov, frame);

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

            if (frame < 3 || (frame > 0 && frame % 50 == 0)) {
                int cam_idx = -1;
                for (int ci = 0; ci < g_nents; ci++)
                    if (g_ents[ci].sub == g_cam_sub) { cam_idx = ci; break; }
                fprintf(stderr, "[dbg f%d] cam=(%.0f,%.0f,%.0f) rot=(%.1f,%.1f) fov=%.0f boxes=%d lock=e%d\n",
                        frame, cam_pos.x, cam_pos.y, cam_pos.z,
                        cam_rot.pitch, cam_rot.yaw, fov, count, cam_idx);
                int show = g_nents < 6 ? g_nents : 6;
                for (int di = 0; di < show; di++) {
                    double ddx = g_ents[di].x - cam_pos.x;
                    double ddy = g_ents[di].y - cam_pos.y;
                    double ddz = g_ents[di].z - cam_pos.z;
                    double dd = sqrt(ddx*ddx + ddy*ddy + ddz*ddz);
                    const char *tag = "";
                    if (g_ents[di].is_local) tag = " <PAWN>";
                    else if (g_ents[di].sub == g_cam_sub) tag = " <CAM>";
                    fprintf(stderr, "  e%d: (%.0f,%.0f,%.0f) d=%.0f mov=%d cum=%.0f fail=%d fmt=%c%s\n",
                            di, g_ents[di].x, g_ents[di].y, g_ents[di].z,
                            dd, g_ents[di].moved, g_ents[di].cum_move, g_ents[di].fail,
                            g_ents[di].fmt == POS_FLOAT ? 'F' : 'D',
                            tag);
                }
            }
        } else {
            uint8_t empty[OJBS_HEADER_SIZE + 2];
            size_t elen = proto_encode_frame(NULL, 0, empty, sizeof(empty));
            if (elen > 0) ipc_send(&link, empty, elen);
            movers_shown = 0;
        }

        if (frame > 0 && frame % STATS_FRAMES == 0) {
            int alive = 0, movers = 0, flt = 0, dbl = 0;
            for (int i = 0; i < g_nents; i++) {
                if (g_ents[i].fail <= FAIL_LIMIT) alive++;
                if (g_ents[i].moved) movers++;
                if (g_ents[i].fmt == POS_FLOAT) flt++; else dbl++;
            }
            fprintf(stderr, "[f%d] ent=%d alive=%d mov=%d drawn=%d cam=%s flt=%d dbl=%d",
                    frame, g_nents, alive, movers, movers_shown,
                    cam_ok ? "ok" : "NO", flt, dbl);
            if (cam_ok)
                fprintf(stderr, " rot=(%.1f,%.1f) fov=%.0f",
                        cam_rot.pitch, cam_rot.yaw, fov);
            fprintf(stderr, "\n");
        }

        /* periodic re-discovery */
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
                                g_ents[nj].cum_move = saved[si].cum_move;
                                g_ents[nj].is_local = g_ents[nj].is_local || saved[si].is_local;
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
            last_disc = now;
        }

        frame++;
        long spent = usec_since(&fstart);
        if (spent < FRAME_US) usleep(FRAME_US - spent);
    }

    ipc_close(&link);
}

/* ---- entry ---- */

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    fprintf(stderr, "=== ojbsd v16 — float scan + pawn probe ===\n");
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
        g_pawn_addr = 0;
        g_pawn_vt = 0;
        tarr_t pl_arr;
        uint64_t pl = find_pl(&pl_arr);
        if (!pl) {
            fprintf(stderr, "  PL non trovato\n");
            sleep(5);
            continue;
        }

        fprintf(stderr, "  scansione ampia entita (double+float)...\n");
        int from_pl = collect_ents(pl_arr.data, pl_arr.cnt);
        fprintf(stderr, "  PL: cnt=%u div=%d ent=%d\n", pl_arr.cnt, pl_arr.div, from_pl);

        uint64_t dom = find_dom_vt(pl_arr.data, pl_arr.cnt);
        int cells = 0;
        if (dom) {
            fprintf(stderr, "  seguo celle...\n");
            cells = follow_cells(&pl_arr, dom);
        }
        fprintf(stderr, "  celle=%d | entita totali=%d\n", cells, g_nents);

        /* vtable census */
        {
            uint32_t cn = pl_arr.cnt > 500 ? 500 : pl_arr.cnt;
            uint64_t *ca = calloc(cn, 8);
            if (ca && mem_read(&g_tgt, pl_arr.data, ca, cn * 8)) {
                uint64_t uvt[50]; int uvc[50]; int nu = 0;
                for (uint32_t ci = 0; ci < cn; ci++) {
                    uint64_t vt;
                    if (!ptr_ok(ca[ci])) continue;
                    if (!mem_read(&g_tgt, ca[ci], &vt, 8)) continue;
                    if (!mem_in_module(&g_tgt, vt)) continue;
                    int fi = -1;
                    for (int v = 0; v < nu; v++) if (uvt[v] == vt) { fi = v; break; }
                    if (fi >= 0) uvc[fi]++;
                    else if (nu < 50) { uvt[nu] = vt; uvc[nu] = 1; nu++; }
                }
                fprintf(stderr, "  vtable census (%d classi in %u attori):\n", nu, cn);
                for (int r = 0; r < 8 && r < nu; r++) {
                    int bi = -1;
                    for (int v = 0; v < nu; v++)
                        if (uvc[v] > 0 && (bi < 0 || uvc[v] > uvc[bi])) bi = v;
                    if (bi < 0) break;
                    const char *tag = "";
                    if (g_pawn_vt && uvt[bi] == g_pawn_vt) tag = " <-- PAWN CLASS";
                    fprintf(stderr, "    #%d: rva=0x%llx cnt=%d%s\n",
                            r, (unsigned long long)(uvt[bi] - g_tgt.module_base), uvc[bi], tag);
                    uvc[bi] = 0;
                }
            }
            free(ca);
        }

        /* entity detail logging */
        {
            int flt = 0, dbl = 0;
            for (int i = 0; i < g_nents; i++) {
                if (g_ents[i].fmt == POS_FLOAT) flt++; else dbl++;
            }
            fprintf(stderr, "  entity formats: %d float, %d double\n", flt, dbl);
        }
        fprintf(stderr, "  entity details:\n");
        for (int ei = 0; ei < g_nents && ei < 10; ei++) {
            uint64_t vt = 0;
            mem_read(&g_tgt, g_ents[ei].actor, &vt, 8);
            fprintf(stderr, "    e%d: vt=rva+0x%llx act=0x%llx sub=0x%llx off=0x%X fmt=%c pos=(%.0f,%.0f,%.0f)%s\n",
                    ei, (unsigned long long)(vt - g_tgt.module_base),
                    (unsigned long long)g_ents[ei].actor,
                    (unsigned long long)g_ents[ei].sub,
                    g_ents[ei].pos_off,
                    g_ents[ei].fmt == POS_FLOAT ? 'F' : 'D',
                    g_ents[ei].x, g_ents[ei].y, g_ents[ei].z,
                    g_ents[ei].is_local ? " <LOCAL>" : "");
        }

        if (g_pawn_addr) {
            fprintf(stderr, "  PAWN trovato! actor=0x%llx ctrl_off=+0x%X vt_rva=0x%llx\n",
                    (unsigned long long)g_pawn_addr, g_pawn_ctrl_off,
                    (unsigned long long)(g_pawn_vt ? g_pawn_vt - g_tgt.module_base : 0));
            int lc = 0;
            for (int li = 0; li < g_nents; li++) if (g_ents[li].is_local) lc++;
            fprintf(stderr, "  entita local=%d\n", lc);

            /* targeted pawn probe */
            probe_pawn_pos();
        } else {
            fprintf(stderr, "  pawn NON trovato (Controller!=PC in %d attori)\n", g_nents);
        }

        if (g_nents == 0) {
            fprintf(stderr, "  nessuna entita\n");
            sleep(5);
            continue;
        }

        /* touch-based camera rotation */
        if (!g_touch_ok) {
            fprintf(stderr, "  init touch...\n");
            g_touch_ok = (touch_init() == 0);
            if (!g_touch_ok)
                fprintf(stderr, "  !!! touch fallito — boxes non appariranno\n");
        }

        fprintf(stderr, "\n=== LOOP: %d entita | touch %s ===\n",
                g_nents, g_touch_ok ? "OK" : "NO");

        run_loop();
    }

    if (g_touch_ok) touch_stop();
    return 0;
}
