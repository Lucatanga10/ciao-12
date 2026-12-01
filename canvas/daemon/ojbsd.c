/*
 * ojbsd v15 — diagnostic: memory diff scanner + vtable census
 *
 * v15: memory diff tracker (every 25 frames, diff 0x800 bytes from each
 *      entity's actor and sub-object, report which entities have LIVE
 *      changing memory and at which offsets), vtable census (count actors
 *      per class to identify player-class actors vs world objects),
 *      entity detail logging (vtable, addresses, offsets at init).
 *      Extended sub-object buffer (0x600), full-range actor position scan.
 *
 * v14: pawn finder via Controller pointer scan, actor-level position scan,
 *      stable camera lock (no more teleporting).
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

/* [pcm+0x15B0 | build CL-60803671-Android | heapscan v8 | verified live: 79.5]
 * NOTE: could be DefaultFOV, not CameraCachePrivate.POV.FOV.
 * v10 probes both theories. */
#define OFF_FOV      0x15B0

/* ---- tunables ---- */

#define PACKAGE      "com.epicgames.fortnite"
#define MODULE       "libUnreal.so"
#define MAX_ENTS     500
#define MAX_ACTORS   3000
#define MAX_CELLS    30
#define ABUF_SZ      0x380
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

/* ---- types ---- */

typedef struct {
    uint64_t sub;
    uint64_t actor;
    uint16_t pos_off;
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

/* ---- diff tracking ---- */

#define DIFF_ENTS     8
#define DIFF_BUF      0x800
#define DIFF_INTERVAL 25

static uint8_t  g_diff_abuf[DIFF_ENTS][DIFF_BUF];
static uint8_t  g_diff_sbuf[DIFF_ENTS][DIFF_BUF];
static uint64_t g_diff_actor[DIFF_ENTS];
static uint64_t g_diff_sub[DIFF_ENTS];
static bool     g_diff_has_prev[DIFF_ENTS];
static int      g_diff_live[DIFF_ENTS];
static int      g_diff_checks;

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

/* ---- entity collection (broad scan) ---- */

static void add_entity(uint64_t sub, uint64_t actor, uint16_t poff,
                       double x, double y, double z, bool is_local)
{
    if (g_nents >= MAX_ENTS) return;
    bool pos_dup = false;
    for (int di = 0; di < g_nents; di++) {
        double ddx = fabs(x - g_ents[di].x);
        double ddy = fabs(y - g_ents[di].y);
        double ddz = fabs(z - g_ents[di].z);
        if (ddx < 50.0 && ddy < 50.0 && ddz < 50.0) {
            if (is_local) g_ents[di].is_local = true;
            pos_dup = true;
            break;
        }
    }
    if (pos_dup) return;
    g_ents[g_nents].sub = sub;
    g_ents[g_nents].actor = actor;
    g_ents[g_nents].pos_off = poff;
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

    static const int pref[] = {
        0x1D0, 0x1D8, 0x1E0, 0x1E8, 0x1F0, 0x1F8,
        0x200, 0x208, 0x210,
        0x1A0, 0x1A8, 0x1B0, 0x1B8, 0x1C0, 0x1C8,
        0x100, 0x108, 0x110, 0x118, 0x120, 0x128,
        0x130, 0x138, 0x140, 0x148, 0x150, 0x158,
        0x160, 0x168, 0x170, 0x178, 0x180, 0x188, 0x190, 0x198,
        0x220, 0x228, 0x230, 0x238, 0x240, 0x248,
        0x250, 0x258, 0x260, 0x268, 0x270, 0x278,
        0x280, 0x288, 0x290, 0x298, 0x2A0, 0x2A8,
        0x2B0, 0x2B8, 0x2C0, 0x2C8, 0x2D0, 0x2D8,
        0x2E0, 0x2E8, 0x2F0, 0x2F8, 0x300, 0x308,
        0x310, 0x318, 0x320, 0x328, 0x330, 0x338,
        0x340, 0x348, 0x350, 0x358, 0x360, 0x368,
        0x370, 0x378, 0x380, 0x388, 0x390, 0x398,
        0x3A0, 0x3A8, 0x3B0, 0x3B8, 0x3C0, 0x3C8,
        0x3D0, 0x3D8, 0x3E0, 0x3E8, 0x3F0, 0x3F8,
        0x400, 0x408, 0x410, 0x418, 0x420, 0x428,
        0x430, 0x438, 0x440, 0x448, 0x450, 0x458,
        0x460, 0x468, 0x470, 0x478, 0x480, 0x488,
        0x490, 0x498, 0x4A0, 0x4A8, 0x4B0, 0x4B8,
        0x4C0, 0x4C8, 0x4D0, 0x4D8, 0x4E0, 0x4E8,
        0x4F0, 0x4F8, 0x500, 0x508, 0x510, 0x518,
        0x520, 0x528, 0x530, 0x538, 0x540, 0x548,
        0x550, 0x558, 0x560, 0x568, 0x570, 0x578,
        0x580, 0x588, 0x590, 0x598, 0x5A0, 0x5A8,
        0x5B0, 0x5B8, 0x5C0, 0x5C8, 0x5D0, 0x5D8,
    };
    static const int npref = sizeof(pref) / sizeof(pref[0]);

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
                    fprintf(stderr, "[pawn] found actor 0x%llx Controller==PC at +0x%X\n",
                            (unsigned long long)actors[i], co);
                }
                break;
            }
        }

        /* actor-level position scan — full range (catches ReplicatedMovement etc.) */
        for (int poff = 0x100; poff + 24 <= ABUF_SZ; poff += 8) {
            if (looks_like_string(abuf, poff, ABUF_SZ)) continue;
            double x, y, z;
            memcpy(&x, abuf + poff, 8);
            memcpy(&y, abuf + poff + 8, 8);
            memcpy(&z, abuf + poff + 16, 8);
            if (!valid_pos(x, y, z)) continue;
            int before = g_nents;
            add_entity(actors[i], actors[i], (uint16_t)poff, x, y, z, actor_is_pawn);
            if (g_nents > before) { found++; break; }
        }

        /* sub-object position scan */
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

            bool got = false;
            for (int pi = 0; pi < npref && !got; pi++) {
                int poff = pref[pi];
                if (poff + 24 > SBUF_SZ) continue;
                if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
                double x, y, z;
                memcpy(&x, sbuf + poff, 8);
                memcpy(&y, sbuf + poff + 8, 8);
                memcpy(&z, sbuf + poff + 16, 8);
                if (!valid_pos(x, y, z)) continue;
                add_entity(sub, actors[i], (uint16_t)poff, x, y, z, actor_is_pawn);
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

/* probe_camera removed in v11 — camera rotation from touch input */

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

    /* priority 1: local player pawn (found via Controller==PC scan) */
    for (int i = 0; i < g_nents; i++) {
        if (g_ents[i].is_local && g_ents[i].fail <= FAIL_LIMIT) {
            best = i;
            break;
        }
    }

    /* priority 2: existing camera lock (NEVER switch — no teleporting) */
    if (best < 0 && g_cam_sub) {
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].sub == g_cam_sub && g_ents[i].fail <= FAIL_LIMIT) {
                best = i;
                break;
            }
        }
    }

    /* priority 3: first entity with movement */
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
                    fprintf(stderr, "  e%d: (%.0f,%.0f,%.0f) d=%.0f mov=%d cum=%.0f fail=%d%s\n",
                            di, g_ents[di].x, g_ents[di].y, g_ents[di].z,
                            dd, g_ents[di].moved, g_ents[di].cum_move, g_ents[di].fail,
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
            int alive = 0, movers = 0;
            for (int i = 0; i < g_nents; i++) {
                if (g_ents[i].fail <= FAIL_LIMIT) alive++;
                if (g_ents[i].moved) movers++;
            }
            fprintf(stderr, "[f%d] ent=%d alive=%d mov=%d drawn=%d cam=%s tev=%d",
                    frame, g_nents, alive, movers, movers_shown,
                    cam_ok ? "ok" : "NO", touch_events());
            if (cam_ok)
                fprintf(stderr, " rot=(%.1f,%.1f) fov=%.0f",
                        cam_rot.pitch, cam_rot.yaw, fov);
            fprintf(stderr, "\n");
        }

        /* memory diff check — detect live-updating entities */
        if (frame > 0 && frame % DIFF_INTERVAL == 0) {
            g_diff_checks++;
            int de = g_nents < DIFF_ENTS ? g_nents : DIFF_ENTS;
            for (int di = 0; di < de; di++) {
                uint8_t abuf[DIFF_BUF], sbuf[DIFF_BUF];
                memset(abuf, 0, DIFF_BUF);
                memset(sbuf, 0, DIFF_BUF);
                bool aok = mem_read(&g_tgt, g_ents[di].actor, abuf, DIFF_BUF);
                bool sok = mem_read(&g_tgt, g_ents[di].sub, sbuf, DIFF_BUF);

                if (g_diff_has_prev[di] &&
                    g_diff_actor[di] == g_ents[di].actor &&
                    g_diff_sub[di] == g_ents[di].sub) {
                    int achg = 0, schg = 0;
                    if (aok) for (int b = 0; b < DIFF_BUF; b++)
                        if (abuf[b] != g_diff_abuf[di][b]) achg++;
                    if (sok) for (int b = 0; b < DIFF_BUF; b++)
                        if (sbuf[b] != g_diff_sbuf[di][b]) schg++;

                    if (achg > 0 || schg > 0) {
                        g_diff_live[di]++;
                        if (g_diff_live[di] <= 3) {
                            fprintf(stderr, "[diff f%d] e%d LIVE: act_chg=%d sub_chg=%d\n",
                                    frame, di, achg, schg);
                            /* print first 3 changed 8-byte offsets in actor */
                            if (achg > 0 && aok) {
                                int pr = 0;
                                for (int b = 0; b < DIFF_BUF - 7 && pr < 3; b += 8) {
                                    bool d = false;
                                    for (int j = 0; j < 8; j++)
                                        if (abuf[b+j] != g_diff_abuf[di][b+j]) { d = true; break; }
                                    if (d) {
                                        double dv; uint64_t hv;
                                        memcpy(&dv, abuf + b, 8);
                                        memcpy(&hv, abuf + b, 8);
                                        fprintf(stderr, "  act[0x%03X]=0x%llx (%.1f)\n",
                                                b, (unsigned long long)hv, dv);
                                        pr++;
                                    }
                                }
                            }
                            /* print first 3 changed 8-byte offsets in sub */
                            if (schg > 0 && sok) {
                                int pr = 0;
                                for (int b = 0; b < DIFF_BUF - 7 && pr < 3; b += 8) {
                                    bool d = false;
                                    for (int j = 0; j < 8; j++)
                                        if (sbuf[b+j] != g_diff_sbuf[di][b+j]) { d = true; break; }
                                    if (d) {
                                        double dv; uint64_t hv;
                                        memcpy(&dv, sbuf + b, 8);
                                        memcpy(&hv, sbuf + b, 8);
                                        fprintf(stderr, "  sub[0x%03X]=0x%llx (%.1f)\n",
                                                b, (unsigned long long)hv, dv);
                                        pr++;
                                    }
                                }
                            }
                        }
                    }
                }

                if (aok) memcpy(g_diff_abuf[di], abuf, DIFF_BUF);
                if (sok) memcpy(g_diff_sbuf[di], sbuf, DIFF_BUF);
                g_diff_actor[di] = g_ents[di].actor;
                g_diff_sub[di] = g_ents[di].sub;
                g_diff_has_prev[di] = true;
            }

            /* summary after 20 checks (~500 frames) */
            if (g_diff_checks == 20) {
                fprintf(stderr, "[diff summary] %d checks:\n", g_diff_checks);
                for (int di = 0; di < de; di++) {
                    fprintf(stderr, "  e%d: live=%d/20 act=0x%llx sub=0x%llx\n",
                            di, g_diff_live[di],
                            (unsigned long long)g_ents[di].actor,
                            (unsigned long long)g_ents[di].sub);
                }
            }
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
                /* reset diff tracker after entity list changed */
                memset(g_diff_has_prev, 0, sizeof(g_diff_has_prev));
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

    fprintf(stderr, "=== ojbsd v15 — diff scanner + vtable census ===\n");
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

        /* vtable census — count actors per class in PL */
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
                    fprintf(stderr, "    #%d: rva=0x%llx cnt=%d\n",
                            r, (unsigned long long)(uvt[bi] - g_tgt.module_base), uvc[bi]);
                    uvc[bi] = 0;
                }
            }
            free(ca);
        }

        /* entity detail logging — vtable + addresses + offsets */
        fprintf(stderr, "  entity details:\n");
        for (int ei = 0; ei < g_nents && ei < 10; ei++) {
            uint64_t vt = 0;
            mem_read(&g_tgt, g_ents[ei].actor, &vt, 8);
            fprintf(stderr, "    e%d: vt=rva+0x%llx act=0x%llx sub=0x%llx off=0x%X pos=(%.0f,%.0f,%.0f)%s\n",
                    ei, (unsigned long long)(vt - g_tgt.module_base),
                    (unsigned long long)g_ents[ei].actor,
                    (unsigned long long)g_ents[ei].sub,
                    g_ents[ei].pos_off,
                    g_ents[ei].x, g_ents[ei].y, g_ents[ei].z,
                    g_ents[ei].is_local ? " <LOCAL>" : "");
        }

        if (g_pawn_addr) {
            fprintf(stderr, "  PAWN trovato! actor=0x%llx ctrl_off=+0x%X\n",
                    (unsigned long long)g_pawn_addr, g_pawn_ctrl_off);
            int lc = 0;
            for (int li = 0; li < g_nents; li++) if (g_ents[li].is_local) lc++;
            fprintf(stderr, "  entita local=%d\n", lc);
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
