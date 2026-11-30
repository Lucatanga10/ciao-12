/*
 * ojbsd v10 — real-time ESP daemon for Fortnite Android (build CL-60803671)
 *
 * v10: targeted camera probe based on UE5 FMinimalViewInfo struct layout
 *      from online offset dumps + byte-level diff of PCM/PC.
 *      v8/v9 ptr-chase scanned sub-objects but never diffed PCM's own bytes.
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

static ent_t g_ents[MAX_ENTS];
static int   g_nents;

static bool g_cam_found;
static int  g_cam_pos_off;    /* offset in PCM, or -1 for entity fallback */
static int  g_cam_rot_off;    /* offset in PC or PCM */
static bool g_cam_rot_in_pc;  /* true = rotation is in PC, false = PCM */
static bool g_cam_rot_float;  /* true = float[3], false = double[3] */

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

/* ---- camera probe: byte-level diff + targeted offsets ---- */

/*
 * UE5 FMinimalViewInfo struct layout (from official docs + community dump):
 *   Location:   +0x00  (3 doubles = 24 bytes)
 *   Rotation:   +0x18  (3 doubles = 24 bytes, order: pitch/yaw/roll)
 *   FOV:        +0x30  (float, 4 bytes)
 *   DesiredFOV: +0x34  (float)
 *   OrthoWidth: +0x40  (float)
 *   struct size: ~0x908
 *
 * FCameraCacheEntry:
 *   TimeStamp:  +0x00  (float, 4 bytes)
 *   <pad to 8>
 *   POV:        +0x08  (FMinimalViewInfo)
 *
 * CameraCachePrivate offset in APlayerCameraManager:
 *   Build 43.10: 0x15A0 (from online dump)
 *   Build 41.20: 0x1590
 *   This build (43.11): unknown — we probe.
 */

#define PROBE_SZ  0x4000
#define PROBE_PC_SZ 0x2000

static void probe_camera(void)
{
    fprintf(stderr, "\n  === CAMERA PROBE v10 ===\n");

    /* first: read 8 bytes at our FOV offset to see if it's really float or double */
    {
        uint8_t raw[8];
        if (mem_read(&g_tgt, g_pcm + OFF_FOV, raw, 8)) {
            float fv; double dv;
            memcpy(&fv, raw, 4);
            memcpy(&dv, raw, 8);
            fprintf(stderr, "  PCM+0x%x: float=%.4f double=%.6f\n", OFF_FOV, fv, dv);
        }
    }

    /* check for FOV at other candidate offsets (would confirm CCP position) */
    {
        int fov_cands[] = {0x15D0, 0x15D4, 0x15D8, 0x15DC, 0x15E0, 0x15E4,
                           0x15E8, 0x15EC, 0x15F0, 0x1620, 0x1628, 0x1630};
        fprintf(stderr, "  FOV scan (looking for ~%.1f):", g_fov);
        for (int i = 0; i < 12; i++) {
            float fv;
            if (mem_read(&g_tgt, g_pcm + fov_cands[i], &fv, 4) &&
                fabsf(fv - (float)g_fov) < 1.0f)
                fprintf(stderr, " +0x%x=%.2f!", fov_cands[i], fv);
        }
        fprintf(stderr, "\n");
    }

    /* byte-level diff of PCM 0 to PROBE_SZ */
    uint8_t *pcm_a = malloc(PROBE_SZ);
    uint8_t *pcm_b = malloc(PROBE_SZ);
    uint8_t *pc_a  = malloc(PROBE_PC_SZ);
    uint8_t *pc_b  = malloc(PROBE_PC_SZ);
    if (!pcm_a || !pcm_b || !pc_a || !pc_b) {
        fprintf(stderr, "  malloc fallito\n");
        free(pcm_a); free(pcm_b); free(pc_a); free(pc_b);
        return;
    }

    /* snapshot A: stay still */
    fprintf(stderr, "\n  FERMO! Non toccare per 3 secondi...\n");
    sleep(3);
    bool pcm_ok_a = mem_read(&g_tgt, g_pcm, pcm_a, PROBE_SZ);
    bool pc_ok_a  = mem_read(&g_tgt, g_pc,  pc_a,  PROBE_PC_SZ);
    fprintf(stderr, "  snapshot A: PCM %s (%d bytes), PC %s (%d bytes)\n",
            pcm_ok_a ? "OK" : "FAIL", PROBE_SZ,
            pc_ok_a ? "OK" : "FAIL", PROBE_PC_SZ);

    /* user moves camera */
    fprintf(stderr, "\n  >>> GIRA LA CAMERA TANTO! Hai 5 secondi <<<\n");
    sleep(5);

    /* snapshot B: after camera move */
    bool pcm_ok_b = pcm_ok_a && mem_read(&g_tgt, g_pcm, pcm_b, PROBE_SZ);
    bool pc_ok_b  = pc_ok_a  && mem_read(&g_tgt, g_pc,  pc_b,  PROBE_PC_SZ);
    fprintf(stderr, "  snapshot B: PCM %s, PC %s\n",
            pcm_ok_b ? "OK" : "FAIL", pc_ok_b ? "OK" : "FAIL");

    int best_off = -1, best_in_pc = 0;
    double best_score = 0;

    /* compare PCM */
    if (pcm_ok_b) {
        int changes = 0;
        for (int i = 0; i < PROBE_SZ; i++)
            if (pcm_a[i] != pcm_b[i]) changes++;

        fprintf(stderr, "\n  PCM: %d bytes cambiati su %d (0x%x)\n",
                changes, PROBE_SZ, PROBE_SZ);

        if (changes > 0) {
            /* report all changed 8-byte-aligned double values */
            fprintf(stderr, "  PCM cambiamenti (doubles):\n");
            int reported = 0;
            for (int off = 0; off + 8 <= PROBE_SZ && reported < 60; off += 8) {
                bool any = false;
                for (int b = 0; b < 8; b++)
                    if (pcm_a[off + b] != pcm_b[off + b]) { any = true; break; }
                if (!any) continue;

                double da, db;
                memcpy(&da, pcm_a + off, 8);
                memcpy(&db, pcm_b + off, 8);
                float fa, fb;
                memcpy(&fa, pcm_a + off, 4);
                memcpy(&fb, pcm_b + off, 4);

                fprintf(stderr, "    PCM+0x%04x: d=%.4f->%.4f  f=%.4f->%.4f\n",
                        off, da, db, fa, fb);
                reported++;

                /* check if this looks like rotation (pitch/yaw as doubles) */
                if (isfinite(db) && fabs(db) <= 720.0 && fabs(da) <= 720.0 &&
                    fabs(db - da) > 0.5) {
                    double score = fabs(db - da);
                    if (score > best_score) {
                        best_score = score;
                        best_off = off;
                        best_in_pc = 0;
                    }
                }
            }
            if (reported == 0)
                fprintf(stderr, "    (nessun double allineato cambiato)\n");
        }
    }

    /* compare PC */
    if (pc_ok_b) {
        int changes = 0;
        for (int i = 0; i < PROBE_PC_SZ; i++)
            if (pc_a[i] != pc_b[i]) changes++;

        fprintf(stderr, "\n  PC: %d bytes cambiati su %d (0x%x)\n",
                changes, PROBE_PC_SZ, PROBE_PC_SZ);

        if (changes > 0) {
            fprintf(stderr, "  PC cambiamenti (doubles):\n");
            int reported = 0;
            for (int off = 0; off + 8 <= PROBE_PC_SZ && reported < 60; off += 8) {
                bool any = false;
                for (int b = 0; b < 8; b++)
                    if (pc_a[off + b] != pc_b[off + b]) { any = true; break; }
                if (!any) continue;

                double da, db;
                memcpy(&da, pc_a + off, 8);
                memcpy(&db, pc_b + off, 8);

                fprintf(stderr, "    PC+0x%04x: d=%.4f->%.4f\n", off, da, db);
                reported++;

                if (isfinite(db) && fabs(db) <= 720.0 && fabs(da) <= 720.0 &&
                    fabs(db - da) > 0.5) {
                    double score = fabs(db - da);
                    if (score > best_score) {
                        best_score = score;
                        best_off = off;
                        best_in_pc = 1;
                    }
                }
            }
        }
    }

    /* use best found rotation candidate */
    if (best_off >= 0) {
        /* read 24 bytes as 3 doubles: pitch, yaw, roll */
        uint64_t base = best_in_pc ? g_pc : g_pcm;
        double rot[3];
        if (mem_read(&g_tgt, base + best_off, rot, 24)) {
            g_cam_found = true;
            g_cam_rot_off = best_off;
            g_cam_rot_in_pc = (bool)best_in_pc;
            g_cam_rot_float = false;
            g_cam_pos_off = -1;
            fprintf(stderr, "\n  >>> CAMERA TROVATA: %s+0x%x (%.1f, %.1f, %.1f) <<<\n",
                    best_in_pc ? "PC" : "PCM", best_off,
                    rot[0], rot[1], rot[2]);
        }
    }

    /* also check the specific calculated offsets regardless of diff */
    if (!g_cam_found) {
        fprintf(stderr, "\n  Provo offset calcolati dalla struct layout...\n");
        struct { const char *name; int off; bool in_pc; } tries[] = {
            {"CCP@0x1570 rot", 0x1598, false},
            {"CCP@0x1580 rot", 0x15A0, false},
            {"CCP@0x1590 rot", 0x15B8, false},
            {"CCP@0x15A0 rot", 0x15C0, false},
            {"CCP@0x15A0 rot+8", 0x15C8, false},
            {"PC CtrlRot", 0x290, true},
            {"PC CtrlRot", 0x298, true},
            {"PC CtrlRot", 0x2A0, true},
            {"PC CtrlRot", 0x2B0, true},
            {"PC CtrlRot", 0x2C0, true},
            {"PC CtrlRot", 0x2D0, true},
            {"PC CtrlRot", 0x2D8, true},
            {"PC CtrlRot", 0x2E0, true},
        };
        for (int i = 0; i < 13; i++) {
            uint64_t base = tries[i].in_pc ? g_pc : g_pcm;
            double rot[3];
            if (!mem_read(&g_tgt, base + tries[i].off, rot, 24)) continue;
            if (!isfinite(rot[0]) || !isfinite(rot[1]) || !isfinite(rot[2])) continue;
            if (fabs(rot[0]) > 720 || fabs(rot[1]) > 720) continue;
            fprintf(stderr, "    %s+0x%x: (%.4f, %.4f, %.4f)\n",
                    tries[i].in_pc ? "PC" : "PCM", tries[i].off,
                    rot[0], rot[1], rot[2]);
            /* use first non-zero rotation-like value if diff found nothing */
            if (!g_cam_found &&
                (fabs(rot[0]) > 0.01 || fabs(rot[1]) > 0.01) &&
                fabs(rot[0]) <= 90 && fabs(rot[1]) <= 360) {
                g_cam_found = true;
                g_cam_rot_off = tries[i].off;
                g_cam_rot_in_pc = tries[i].in_pc;
                g_cam_rot_float = false;
                g_cam_pos_off = -1;
                fprintf(stderr, "    >>> usando questo: %s <<<\n", tries[i].name);
            }
        }
    }

    if (!g_cam_found) {
        fprintf(stderr, "\n  !!! CAMERA NON TROVATA — zero bytes changed !!!\n");
        fprintf(stderr, "  Possibili cause:\n");
        fprintf(stderr, "    1. Camera rotation e' criptata/obfuscata\n");
        fprintf(stderr, "    2. E' in una struttura diversa (non PCM/PC)\n");
        fprintf(stderr, "    3. Non hai girato abbastanza la camera\n");
    }

    free(pcm_a); free(pcm_b); free(pc_a); free(pc_b);
}

/* ---- per-frame camera read ---- */

static bool read_cam(vec3 *pos, rot3 *rot, double *fov)
{
    float fov_f;
    if (!mem_read(&g_tgt, g_pcm + OFF_FOV, &fov_f, 4)) return false;
    if (fov_f < 30.0f || fov_f > 150.0f) return false;
    *fov = (double)fov_f;

    if (!g_cam_found) return false;

    /* rotation */
    uint64_t rot_base = g_cam_rot_in_pc ? g_pc : g_pcm;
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

    /* position: from PCM if we found it, otherwise entity fallback */
    if (g_cam_pos_off >= 0) {
        double p[3];
        if (!mem_read(&g_tgt, g_pcm + g_cam_pos_off, p, 24)) return false;
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) return false;
        *pos = vec3_make(p[0], p[1], p[2]);
    } else {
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

        /* camera static detection: if rotation hasn't changed in 250 frames, re-probe */
        if (cam_ok) {
            if (fabs(cam_rot.pitch - prev_rot_pitch) < 0.01 &&
                fabs(cam_rot.yaw - prev_rot_yaw) < 0.01) {
                cam_static_count++;
            } else {
                cam_static_count = 0;
            }
            prev_rot_pitch = cam_rot.pitch;
            prev_rot_yaw = cam_rot.yaw;
            if (cam_static_count >= 500) {
                fprintf(stderr, "[cam] rotazione statica per %d frame a %s+0x%x, ri-probe...\n",
                        cam_static_count,
                        g_cam_rot_in_pc ? "PC" : "PCM", g_cam_rot_off);
                g_cam_found = false;
                probe_camera();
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

    fprintf(stderr, "=== ojbsd v10 ===\n");
    fprintf(stderr, "Camera probe: byte-diff + offset calcolati da layout UE5\n");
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

        /* THE PROBE: byte-level diff of PCM + PC to find camera rotation */
        g_cam_found = false;
        probe_camera();

        fprintf(stderr, "\n=== LOOP: %d entita | camera %s ===\n",
                g_nents, g_cam_found ? "OK" : "NON TROVATA (provo comunque)");

        run_loop();
    }

    return 0;
}
