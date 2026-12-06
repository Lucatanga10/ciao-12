/*
 * ojbsd v29 — direct pawn camera + movement-verified pawn discovery.
 *             Camera reads pawn position via RC chain each frame
 *             instead of locking on a random entity.
 *             discover_pawn stores top candidates, then verify_pawn_movement
 *             sleeps 500ms and picks the one that actually moved.
 *             Pawn address search diagnostic after vtable match fails.
 *             Pawn position proximity matching to identify local entity.
 *             Scan results go to /data/local/tmp/ojbs/scan.log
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
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- build-dependent config ---- */

/* [rva 0x15806870 | build dec-2026 | flex scanner v21 | unverified] */
#define GWORLD_RVA   0x15806870ULL

/* chain: GWorld→+0x110 GI→+0x200 LParray→[0]→+0x18 PC→+0x280 PCM */
#define OFF_GI       0x110
#define OFF_LP_ARR   0x200
#define OFF_PC       0x18
#define OFF_PCM      0x280

/* [pcm+unknown | build dec-2026 | flex scanner gave NaN at 0x1018 | needs FOV scan] */
#define OFF_FOV      0x15B0

/* old build vtables — stale, kept for census display only */
#define PAWN_VT_RVA_1  0x1378e0b0ULL
#define PAWN_VT_RVA_2  0x1378d730ULL
#define PAWN_VT_COUNT  2

/* ---- tunables ---- */

#define PACKAGE      "com.epicgames.fortnite"
#define MODULE       "libUnreal.so"
#define MAX_ENTS     500
#define MAX_ACTORS   5000
#define MAX_CELLS    30
#define ABUF_SZ      0x800
#define SBUF_SZ      0x800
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
#define GRACE_FRAMES 500
#define MIN_CUM_MOVE 5.0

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

#define LOGPATH "/data/local/tmp/ojbs/scan.log"
static FILE *g_logf;

static void logboth(const char *fmt, ...) __attribute__((format(printf,1,2)));
static void logboth(const char *fmt, ...)
{
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    vfprintf(stderr, fmt, a);
    if (g_logf) { vfprintf(g_logf, fmt, b); fflush(g_logf); }
    va_end(a);
    va_end(b);
}

static uint64_t g_world, g_pc, g_pcm, g_lp;
static double   g_fov;
static int      g_fov_off;  /* runtime-discovered FOV offset in PCM */
static int      g_pcm_cam_off; /* offset of camera POV in PCM (FMinimalViewInfo) */
static uint64_t g_pawn_vt;     /* discovered player pawn vtable (runtime address) */
static uint64_t g_pawn_addr;   /* local pawn address */
static int      g_rc_off;      /* actor → RootComponent pointer offset */
static int      g_pos_off;     /* RootComponent → position doubles offset */
static bool     g_pos_chain_ok;/* true if rc_off + pos_off discovered */
static bool     g_pos_is_float;/* true if position is 3 floats, false if 3 doubles */
static bool     g_pawn_moves;  /* true if pawn position was verified moving */

#define MAX_PAWN_CANDS 8
typedef struct {
    uint64_t addr;
    uint64_t vt;
    int      pc_off;
    int      rc_off;
    int      pos_off;
    bool     is_float;
    int      hops;
    double   score;
} pawn_cand_t;
static pawn_cand_t g_pawn_cands[MAX_PAWN_CANDS];
static int g_npawn_cands;

static ent_t g_ents[MAX_ENTS];
static int   g_nents;

static bool g_touch_ok;

static uint64_t g_cam_sub;
static int      g_cam_frame;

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

/* ---- pawn vtable check ---- */

static const uint64_t g_pawn_vt_rvas[PAWN_VT_COUNT] = {
    PAWN_VT_RVA_1,
    PAWN_VT_RVA_2,
};

static bool is_pawn_vt(uint64_t vt)
{
    uint64_t rva = vt - g_tgt.module_base;
    for (int i = 0; i < PAWN_VT_COUNT; i++)
        if (rva == g_pawn_vt_rvas[i]) return true;
    return false;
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
    if (mem_read(&g_tgt, g_pcm + OFF_FOV, &fov, 4) &&
        isfinite(fov) && fov >= 30.0f && fov <= 150.0f) {
        g_fov = (double)fov;
        g_fov_off = OFF_FOV;
        return true;
    }

    uint8_t pcmbuf[0x2000];
    if (!mem_read(&g_tgt, g_pcm, pcmbuf, sizeof(pcmbuf))) return false;
    for (int off = 0x800; off + 4 <= 0x2000; off += 4) {
        float f;
        memcpy(&f, pcmbuf + off, 4);
        if (isfinite(f) && f >= 60.0f && f <= 120.0f) {
            logboth("  FOV trovato via scan: PCM+0x%X = %.1f\n", off, f);
            g_fov = (double)f;
            g_fov_off = off;
            return true;
        }
    }
    g_fov = 80.0;
    g_fov_off = 0;
    logboth("  FOV non trovato, default 80.0\n");
    return true;
}

/* ---- PCM camera discovery ---- */

static int discover_pcm_cam(void)
{
    if (!g_pcm) return 0;
    uint8_t buf[0x4000];
    if (!mem_read(&g_tgt, g_pcm, buf, sizeof(buf))) return 0;

    int best_off = 0;
    int n_cands = 0;

    /* pattern A: 3 doubles (pos) + 3 doubles (rot) + float (fov) */
    for (int off = 0x100; off + 52 <= 0x4000; off += 4) {
        double pos[3], rot[3];
        float fov;
        memcpy(pos, buf + off, 24);
        memcpy(rot, buf + off + 24, 24);
        memcpy(&fov, buf + off + 48, 4);

        if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) continue;
        if (!isfinite(rot[0]) || !isfinite(rot[1]) || !isfinite(rot[2])) continue;
        if (!isfinite(fov) || fov < 50.0f || fov > 130.0f) continue;
        if (fabs(rot[0]) > 360.0 || fabs(rot[1]) > 360.0 || fabs(rot[2]) > 360.0) continue;
        double m = sqrt(pos[0]*pos[0] + pos[1]*pos[1] + pos[2]*pos[2]);
        if (m < 1000.0 || m > 1e8) continue;

        logboth("  PCM cam hit A: pcm+0x%X pos=(%.0f,%.0f,%.0f) rot=(%.1f,%.1f,%.1f) fov=%.1f\n",
                off, pos[0], pos[1], pos[2], rot[0], rot[1], rot[2], fov);
        if (!best_off) best_off = off;
        n_cands++;
        if (n_cands >= 8) break;
    }

    /* pattern B: 3 doubles (pos) + 3 floats (rot) + float (fov) */
    if (!best_off) {
        for (int off = 0x100; off + 40 <= 0x4000; off += 4) {
            double pos[3];
            float rot_f[3], fov;
            memcpy(pos, buf + off, 24);
            memcpy(rot_f, buf + off + 24, 12);
            memcpy(&fov, buf + off + 36, 4);

            if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) continue;
            if (!isfinite(rot_f[0]) || !isfinite(rot_f[1]) || !isfinite(rot_f[2])) continue;
            if (!isfinite(fov) || fov < 50.0f || fov > 130.0f) continue;
            if (fabsf(rot_f[0]) > 360.0f || fabsf(rot_f[1]) > 360.0f || fabsf(rot_f[2]) > 360.0f) continue;
            double m = sqrt(pos[0]*pos[0] + pos[1]*pos[1] + pos[2]*pos[2]);
            if (m < 1000.0 || m > 1e8) continue;

            logboth("  PCM cam hit B: pcm+0x%X pos=(%.0f,%.0f,%.0f) rot=(%.1f,%.1f,%.1f) fov=%.1f\n",
                    off, pos[0], pos[1], pos[2],
                    (double)rot_f[0], (double)rot_f[1], (double)rot_f[2], fov);
            if (!best_off) best_off = off;
            n_cands++;
            if (n_cands >= 8) break;
        }
    }

    /* pattern C: position-only (3 doubles > 1000 magnitude, Fortnite scale) */
    if (!best_off) {
        logboth("  PCM: no cam pattern, scanning for position-only doubles...\n");
        for (int off = 0x100; off + 24 <= 0x4000; off += 8) {
            double pos[3];
            memcpy(pos, buf + off, 24);
            if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) continue;
            double m = sqrt(pos[0]*pos[0] + pos[1]*pos[1] + pos[2]*pos[2]);
            if (m < 1000.0 || m > 5e6) continue;
            if ((fabs(pos[0]) > 100) + (fabs(pos[1]) > 100) + (fabs(pos[2]) > 100) < 2) continue;
            logboth("  PCM pos-only: pcm+0x%X pos=(%.0f,%.0f,%.0f) mag=%.0f\n",
                    off, pos[0], pos[1], pos[2], m);
            n_cands++;
            if (n_cands >= 10) break;
        }
    }

    logboth("  PCM cam scan: %d candidati, scelto pcm+0x%X\n", n_cands, best_off);
    return best_off;
}

static bool read_pcm_cam(vec3 *out_pos, rot3 *out_rot, double *out_fov)
{
    if (g_pcm_cam_off <= 0 || !g_pcm) return false;

    uint8_t buf[52];
    if (!mem_read(&g_tgt, g_pcm + g_pcm_cam_off, buf, 52)) return false;

    double pos[3], rot[3];
    float fov;
    memcpy(pos, buf, 24);
    memcpy(rot, buf + 24, 24);
    memcpy(&fov, buf + 48, 4);

    if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return false;
    if (!isfinite(rot[0]) || !isfinite(rot[1]) || !isfinite(rot[2])) return false;
    if (!isfinite(fov) || fov < 30.0f || fov > 150.0f) return false;

    *out_pos = vec3_make(pos[0], pos[1], pos[2]);
    out_rot->pitch = rot[0];
    out_rot->yaw   = rot[1];
    out_rot->roll  = rot[2];
    *out_fov = (double)fov;
    return true;
}

/* ---- pawn discovery via PlayerController + position chain ---- */

static void discover_pawn(void)
{
    if (!g_pc || !g_pcm) return;
    g_pawn_addr = 0;
    g_pawn_vt = 0;
    g_pos_chain_ok = false;
    g_rc_off = 0;
    g_pos_off = 0;

    uint8_t pcbuf[0x800];
    if (!mem_read(&g_tgt, g_pc, pcbuf, sizeof(pcbuf))) return;

    logboth("  pawn scan: PC=0x%llx\n", (unsigned long long)g_pc);

    /* find pawn pointer in PC buffer — object with vtable in module */
    struct { uint64_t addr; uint64_t vt; int off; } cands[10];
    int nc = 0;

    for (int off = 0x100; off + 8 <= 0x800 && nc < 10; off += 8) {
        uint64_t val;
        memcpy(&val, pcbuf + off, 8);
        if (!ptr_ok(val)) continue;
        if (val == g_pc || val == g_pcm || val == g_world) continue;

        uint64_t vt;
        if (!mem_read(&g_tgt, val, &vt, 8)) continue;
        if (!mem_in_module(&g_tgt, vt)) continue;

        bool dup = false;
        for (int d = 0; d < nc; d++) if (cands[d].addr == val) { dup = true; break; }
        if (!dup) {
            cands[nc].addr = val;
            cands[nc].vt   = vt;
            cands[nc].off  = off;
            nc++;
        }
    }

    logboth("  pawn: %d candidati UObject in PC\n", nc);

    /* for each pawn candidate, scan its buffer for RootComponent:
       a pointer to an object whose buffer contains Fortnite-scale position
       — doubles (UE5 large world) OR floats (UE5 mobile / older builds).
       Also try two-hop: pawn→ptr→ptr2→position. */
    int best_ci = -1;
    int best_rc = 0, best_pos = 0;
    double best_score = -1e9;
    bool best_is_float = false;
    int best_hops = 0;
    g_npawn_cands = 0;

    for (int ci = 0; ci < nc; ci++) {
        uint8_t abuf[0x800];
        if (!mem_read(&g_tgt, cands[ci].addr, abuf, sizeof(abuf))) continue;

        for (int rcoff = 0x80; rcoff + 8 <= 0x400; rcoff += 8) {
            uint64_t rcptr;
            memcpy(&rcptr, abuf + rcoff, 8);
            if (!ptr_ok(rcptr)) continue;
            if (rcptr == cands[ci].addr || rcptr == g_pc || rcptr == g_pcm) continue;

            uint8_t rcbuf[0x800];
            if (!mem_read(&g_tgt, rcptr, rcbuf, sizeof(rcbuf))) continue;

            /* 1-hop: scan RC buffer for doubles */
            for (int poff = 0x80; poff + 24 <= 0x800; poff += 8) {
                double x, y, z;
                memcpy(&x, rcbuf + poff, 8);
                memcpy(&y, rcbuf + poff + 8, 8);
                memcpy(&z, rcbuf + poff + 16, 8);
                if (!isfinite(x) || !isfinite(y) || !isfinite(z)) continue;
                double mag = sqrt(x*x + y*y + z*z);
                if (mag < 1000.0 || mag > 5e6) continue;
                if ((fabs(x) > 100) + (fabs(y) > 100) + (fabs(z) > 100) < 2) continue;

                logboth("    PC+0x%X → pawn: RC@+0x%X → 0x%llx pos_d@+0x%X (%.0f,%.0f,%.0f) mag=%.0f\n",
                        cands[ci].off, rcoff, (unsigned long long)rcptr, poff, x, y, z, mag);
                { double sc = -fabs(log10(mag / 50000.0));
                  if (fabs(x) < 1.0 || fabs(y) < 1.0 || fabs(z) < 1.0) sc -= 2.0;
                  if (g_npawn_cands < MAX_PAWN_CANDS)
                    g_pawn_cands[g_npawn_cands++] = (pawn_cand_t){
                        cands[ci].addr, cands[ci].vt, cands[ci].off,
                        rcoff, poff, false, 1, sc };
                  if (sc > best_score) {
                    best_ci = ci; best_rc = rcoff; best_pos = poff;
                    best_score = sc; best_is_float = false; best_hops = 1;
                } }
                break;
            }

            /* 1-hop: scan RC buffer for floats */
            for (int poff = 0x80; poff + 12 <= 0x800; poff += 4) {
                float fx, fy, fz;
                memcpy(&fx, rcbuf + poff, 4);
                memcpy(&fy, rcbuf + poff + 4, 4);
                memcpy(&fz, rcbuf + poff + 8, 4);
                if (!isfinite(fx) || !isfinite(fy) || !isfinite(fz)) continue;
                double mag = sqrt((double)fx*fx + (double)fy*fy + (double)fz*fz);
                if (mag < 1000.0 || mag > 5e6) continue;
                if ((fabsf(fx) > 100) + (fabsf(fy) > 100) + (fabsf(fz) > 100) < 2) continue;

                logboth("    PC+0x%X → pawn: RC@+0x%X → 0x%llx pos_f@+0x%X (%.0f,%.0f,%.0f) mag=%.0f\n",
                        cands[ci].off, rcoff, (unsigned long long)rcptr, poff,
                        (double)fx, (double)fy, (double)fz, mag);
                { double sc = -fabs(log10(mag / 50000.0));
                  if (fabsf(fx) < 1.0f || fabsf(fy) < 1.0f || fabsf(fz) < 1.0f) sc -= 2.0;
                  if (g_npawn_cands < MAX_PAWN_CANDS)
                    g_pawn_cands[g_npawn_cands++] = (pawn_cand_t){
                        cands[ci].addr, cands[ci].vt, cands[ci].off,
                        rcoff, poff, true, 1, sc };
                  if (sc > best_score) {
                    best_ci = ci; best_rc = rcoff; best_pos = poff;
                    best_score = sc; best_is_float = true; best_hops = 1;
                } }
                break;
            }

            /* 2-hop: scan RC buffer for pointers, follow to transform struct */
            if (best_ci < 0) {
                for (int hop2 = 0x80; hop2 + 8 <= 0x400; hop2 += 8) {
                    uint64_t p2;
                    memcpy(&p2, rcbuf + hop2, 8);
                    if (!ptr_ok(p2)) continue;
                    if (p2 == rcptr || p2 == cands[ci].addr || p2 == g_pc) continue;

                    uint8_t h2buf[0x400];
                    if (!mem_read(&g_tgt, p2, h2buf, sizeof(h2buf))) continue;

                    for (int poff = 0; poff + 24 <= 0x400; poff += 8) {
                        double x, y, z;
                        memcpy(&x, h2buf + poff, 8);
                        memcpy(&y, h2buf + poff + 8, 8);
                        memcpy(&z, h2buf + poff + 16, 8);
                        if (!isfinite(x) || !isfinite(y) || !isfinite(z)) continue;
                        double mag = sqrt(x*x + y*y + z*z);
                        if (mag < 1000.0 || mag > 5e6) continue;
                        if ((fabs(x) > 100) + (fabs(y) > 100) + (fabs(z) > 100) < 2) continue;

                        logboth("    PC+0x%X → pawn: RC@+0x%X → hop2@+0x%X → 0x%llx pos_d@+0x%X (%.0f,%.0f,%.0f) mag=%.0f\n",
                                cands[ci].off, rcoff, hop2, (unsigned long long)p2, poff, x, y, z, mag);
                        { double sc = -fabs(log10(mag / 50000.0));
                          if (fabs(x) < 1.0 || fabs(y) < 1.0 || fabs(z) < 1.0) sc -= 2.0;
                          if (g_npawn_cands < MAX_PAWN_CANDS)
                            g_pawn_cands[g_npawn_cands++] = (pawn_cand_t){
                                cands[ci].addr, cands[ci].vt, cands[ci].off,
                                rcoff, poff, false, 2, sc };
                          if (sc > best_score) {
                            best_ci = ci; best_rc = rcoff; best_pos = poff;
                            best_score = sc; best_is_float = false; best_hops = 2;
                        } }
                        break;
                    }
                    if (best_hops == 2) continue;

                    for (int poff = 0; poff + 12 <= 0x400; poff += 4) {
                        float fx, fy, fz;
                        memcpy(&fx, h2buf + poff, 4);
                        memcpy(&fy, h2buf + poff + 4, 4);
                        memcpy(&fz, h2buf + poff + 8, 4);
                        if (!isfinite(fx) || !isfinite(fy) || !isfinite(fz)) continue;
                        double mag = sqrt((double)fx*fx + (double)fy*fy + (double)fz*fz);
                        if (mag < 1000.0 || mag > 5e6) continue;
                        if ((fabsf(fx) > 100) + (fabsf(fy) > 100) + (fabsf(fz) > 100) < 2) continue;

                        logboth("    PC+0x%X → pawn: RC@+0x%X → hop2@+0x%X → 0x%llx pos_f@+0x%X (%.0f,%.0f,%.0f) mag=%.0f\n",
                                cands[ci].off, rcoff, hop2, (unsigned long long)p2, poff,
                                (double)fx, (double)fy, (double)fz, mag);
                        { double sc = -fabs(log10(mag / 50000.0));
                          if (fabsf(fx) < 1.0f || fabsf(fy) < 1.0f || fabsf(fz) < 1.0f) sc -= 2.0;
                          if (g_npawn_cands < MAX_PAWN_CANDS)
                            g_pawn_cands[g_npawn_cands++] = (pawn_cand_t){
                                cands[ci].addr, cands[ci].vt, cands[ci].off,
                                rcoff, poff, true, 2, sc };
                          if (sc > best_score) {
                            best_ci = ci; best_rc = rcoff; best_pos = poff;
                            best_score = sc; best_is_float = true; best_hops = 2;
                        } }
                        break;
                    }
                }
            }
        }
    }

    if (best_ci < 0) {
        logboth("  pawn: nessun RootComponent con coordinate Fortnite-scale\n");

        /* fallback: pick first candidate as pawn anyway (for vtable) */
        if (nc > 0) {
            g_pawn_addr = cands[0].addr;
            g_pawn_vt = cands[0].vt;
            logboth("  pawn fallback: PC+0x%X → 0x%llx vt=rva+0x%llx (no pos chain)\n",
                    cands[0].off, (unsigned long long)cands[0].addr,
                    (unsigned long long)(g_pawn_vt - g_tgt.module_base));

            /* dump raw doubles and floats from first candidate for diagnostics */
            uint8_t abuf[0x400];
            if (mem_read(&g_tgt, g_pawn_addr, abuf, sizeof(abuf))) {
                logboth("  pawn raw doubles scan:\n");
                int shown = 0;
                for (int off = 0x80; off + 24 <= 0x400 && shown < 15; off += 8) {
                    double x, y, z;
                    memcpy(&x, abuf + off, 8);
                    memcpy(&y, abuf + off + 8, 8);
                    memcpy(&z, abuf + off + 16, 8);
                    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) continue;
                    double m = sqrt(x*x + y*y + z*z);
                    if (m < 0.001 || m > 1e15) continue;
                    logboth("    pawn+0x%X: d(%.1f,%.1f,%.1f) mag=%.1f\n", off, x, y, z, m);
                    shown++;
                }
                logboth("  pawn raw floats scan:\n");
                shown = 0;
                for (int off = 0x80; off + 12 <= 0x400 && shown < 15; off += 4) {
                    float fx, fy, fz;
                    memcpy(&fx, abuf + off, 4);
                    memcpy(&fy, abuf + off + 4, 4);
                    memcpy(&fz, abuf + off + 8, 4);
                    if (!isfinite(fx) || !isfinite(fy) || !isfinite(fz)) continue;
                    double m = sqrt((double)fx*fx + (double)fy*fy + (double)fz*fz);
                    if (m < 0.001 || m > 1e15) continue;
                    logboth("    pawn+0x%X: f(%.1f,%.1f,%.1f) mag=%.1f\n", off, (double)fx, (double)fy, (double)fz, m);
                    shown++;
                }
            }

            /* dump pointer targets from pawn — doubles and floats */
            if (mem_read(&g_tgt, g_pawn_addr, abuf, sizeof(abuf))) {
                logboth("  pawn ptr-follow scan (doubles+floats in targets):\n");
                int shown2 = 0;
                for (int off = 0x80; off + 8 <= 0x400 && shown2 < 20; off += 8) {
                    uint64_t ptr;
                    memcpy(&ptr, abuf + off, 8);
                    if (!ptr_ok(ptr)) continue;
                    if (ptr == g_pawn_addr || ptr == g_pc || ptr == g_pcm || ptr == g_world) continue;

                    uint8_t tbuf[0x800];
                    if (!mem_read(&g_tgt, ptr, tbuf, sizeof(tbuf))) continue;

                    for (int poff = 0x80; poff + 24 <= 0x800; poff += 8) {
                        double x, y, z;
                        memcpy(&x, tbuf + poff, 8);
                        memcpy(&y, tbuf + poff + 8, 8);
                        memcpy(&z, tbuf + poff + 16, 8);
                        if (!isfinite(x) || !isfinite(y) || !isfinite(z)) continue;
                        double m = sqrt(x*x + y*y + z*z);
                        if (m < 50.0 || m > 1e10) continue;
                        logboth("    pawn+0x%X → 0x%llx: target+0x%X d(%.1f,%.1f,%.1f) mag=%.1f\n",
                                off, (unsigned long long)ptr, poff, x, y, z, m);
                        shown2++;
                        break;
                    }

                    for (int poff = 0x80; poff + 12 <= 0x800; poff += 4) {
                        float fx, fy, fz;
                        memcpy(&fx, tbuf + poff, 4);
                        memcpy(&fy, tbuf + poff + 4, 4);
                        memcpy(&fz, tbuf + poff + 8, 4);
                        if (!isfinite(fx) || !isfinite(fy) || !isfinite(fz)) continue;
                        double m = sqrt((double)fx*fx + (double)fy*fy + (double)fz*fz);
                        if (m < 1000.0 || m > 5e6) continue;
                        if ((fabsf(fx) > 100) + (fabsf(fy) > 100) + (fabsf(fz) > 100) < 2) continue;
                        logboth("    pawn+0x%X → 0x%llx: target+0x%X f(%.1f,%.1f,%.1f) mag=%.1f **FORTNITE**\n",
                                off, (unsigned long long)ptr, poff, (double)fx, (double)fy, (double)fz, m);
                        shown2++;
                        break;
                    }
                }
            }
        }
        return;
    }

    g_pawn_addr = cands[best_ci].addr;
    g_pawn_vt   = cands[best_ci].vt;
    g_rc_off    = best_rc;
    g_pos_off   = best_pos;
    g_pos_chain_ok = true;
    g_pos_is_float = best_is_float;

    logboth("  PAWN trovato: PC+0x%X → 0x%llx vt=rva+0x%llx\n",
            cands[best_ci].off, (unsigned long long)g_pawn_addr,
            (unsigned long long)(g_pawn_vt - g_tgt.module_base));
    logboth("  Position chain: actor+0x%X → RC, RC+0x%X → %s position (%d-hop)\n",
            g_rc_off, g_pos_off, best_is_float ? "float" : "double", best_hops);
    logboth("  pawn candidates stored: %d\n", g_npawn_cands);

    /* mark matching entities as local */
    for (int i = 0; i < g_nents; i++) {
        if (g_ents[i].actor == g_pawn_addr) {
            g_ents[i].is_local = true;
            logboth("  local pawn e%d matched by address\n", i);
        }
    }
}

/* ---- read position from a specific pawn candidate's RC chain ---- */

static bool read_pawn_cand_pos(int idx, double *x, double *y, double *z)
{
    if (idx < 0 || idx >= g_npawn_cands) return false;
    pawn_cand_t *c = &g_pawn_cands[idx];
    uint64_t rcptr;
    if (!rptr(c->addr + c->rc_off, &rcptr)) return false;

    if (c->is_float) {
        float fp[3];
        if (!mem_read(&g_tgt, rcptr + c->pos_off, fp, 12)) return false;
        if (!isfinite(fp[0]) || !isfinite(fp[1]) || !isfinite(fp[2])) return false;
        *x = (double)fp[0]; *y = (double)fp[1]; *z = (double)fp[2];
    } else {
        double pos[3];
        if (!mem_read(&g_tgt, rcptr + c->pos_off, pos, 24)) return false;
        if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return false;
        *x = pos[0]; *y = pos[1]; *z = pos[2];
    }
    return true;
}

/* ---- movement-verified pawn selection ---- */

static void verify_pawn_movement(void)
{
    if (g_npawn_cands == 0) return;
    g_pawn_moves = false;

    double init[MAX_PAWN_CANDS][3];
    bool valid[MAX_PAWN_CANDS];

    for (int i = 0; i < g_npawn_cands; i++) {
        valid[i] = read_pawn_cand_pos(i, &init[i][0], &init[i][1], &init[i][2]);
        if (valid[i])
            logboth("  verify[%d]: PC+0x%X RC+0x%X pos=(%.0f,%.0f,%.0f) %s\n",
                    i, g_pawn_cands[i].pc_off, g_pawn_cands[i].rc_off,
                    init[i][0], init[i][1], init[i][2],
                    g_pawn_cands[i].is_float ? "F" : "D");
    }

    logboth("  verify: sleeping 500ms...\n");
    usleep(500000);

    int best = -1;
    double best_delta = 0;

    for (int i = 0; i < g_npawn_cands; i++) {
        if (!valid[i]) continue;
        double x, y, z;
        if (!read_pawn_cand_pos(i, &x, &y, &z)) continue;

        double dx = x - init[i][0], dy = y - init[i][1], dz = z - init[i][2];
        double delta = sqrt(dx*dx + dy*dy + dz*dz);

        logboth("  verify[%d]: delta=%.1f (%.0f,%.0f,%.0f) → (%.0f,%.0f,%.0f)\n",
                i, delta, init[i][0], init[i][1], init[i][2], x, y, z);

        if (delta > best_delta) {
            best_delta = delta;
            best = i;
        }
    }

    if (best >= 0 && best_delta > 1.0) {
        pawn_cand_t *c = &g_pawn_cands[best];
        logboth("  PAWN MOVEMENT CONFIRMED: cand[%d] delta=%.1f — switching\n",
                best, best_delta);
        g_pawn_addr    = c->addr;
        g_pawn_vt      = c->vt;
        g_rc_off       = c->rc_off;
        g_pos_off      = c->pos_off;
        g_pos_is_float = c->is_float;
        g_pos_chain_ok = true;
        g_pawn_moves   = true;
    } else {
        logboth("  pawn: no movement detected (max delta=%.1f) — keeping plausibility pick\n",
                best_delta);
    }
}

/* forward decl */
static void add_entity(uint64_t sub, uint64_t actor, uint16_t poff,
                       double x, double y, double z, bool is_local, uint8_t fmt);

/* ---- read position via RootComponent chain ---- */

static bool read_pos_rc(uint64_t actor, double *x, double *y, double *z)
{
    if (!g_pos_chain_ok) return false;
    uint64_t rcptr;
    if (!rptr(actor + g_rc_off, &rcptr)) return false;

    if (g_pos_is_float) {
        float fp[3];
        if (!mem_read(&g_tgt, rcptr + g_pos_off, fp, 12)) return false;
        if (!isfinite(fp[0]) || !isfinite(fp[1]) || !isfinite(fp[2])) return false;
        double m = sqrt((double)fp[0]*fp[0] + (double)fp[1]*fp[1] + (double)fp[2]*fp[2]);
        if (m < 100.0 || m > 5e6) return false;
        *x = (double)fp[0]; *y = (double)fp[1]; *z = (double)fp[2];
    } else {
        double pos[3];
        if (!mem_read(&g_tgt, rcptr + g_pos_off, pos, 24)) return false;
        if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return false;
        double m = sqrt(pos[0]*pos[0] + pos[1]*pos[1] + pos[2]*pos[2]);
        if (m < 100.0 || m > 5e6) return false;
        *x = pos[0]; *y = pos[1]; *z = pos[2];
    }
    return true;
}

/* ---- collect entities matching pawn vtable using RC chain ---- */

static int collect_pawns(uint64_t arr_data, uint32_t cnt)
{
    if (!g_pawn_vt || !g_pos_chain_ok) return 0;

    uint32_t n = cnt > MAX_ACTORS ? MAX_ACTORS : cnt;
    int batch = 500;
    int found = 0;

    for (uint32_t start = 0; start < n && g_nents < MAX_ENTS; start += batch) {
        uint32_t end = start + batch;
        if (end > n) end = n;
        uint32_t chunk = end - start;

        uint64_t *actors = calloc(chunk, 8);
        if (!actors) continue;
        if (!mem_read(&g_tgt, arr_data + start * 8, actors, chunk * 8)) {
            free(actors);
            continue;
        }

        for (uint32_t i = 0; i < chunk && g_nents < MAX_ENTS; i++) {
            if (!ptr_ok(actors[i])) continue;

            uint64_t vt;
            if (!mem_read(&g_tgt, actors[i], &vt, 8)) continue;
            if (vt != g_pawn_vt) continue;

            double x, y, z;
            if (!read_pos_rc(actors[i], &x, &y, &z)) continue;

            bool is_local = (actors[i] == g_pawn_addr);
            add_entity(actors[i], actors[i], 0, x, y, z, is_local, POS_DOUBLE);
            found++;
        }
        free(actors);
    }

    logboth("  collect_pawns: scanned %u actors, found %d matching vt=rva+0x%llx\n",
            n, found, (unsigned long long)(g_pawn_vt - g_tgt.module_base));
    return found;
}

/* ---- GWorld auto-scanner ---- */

#define SCAN_CHUNK   0x400000   /* 4 MB per read */

static void dump_maps(void)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)g_tgt.pid);
    FILE *f = fopen(path, "r");
    if (!f) { logboth("  maps: non leggibile\n"); return; }

    char line[512];
    int total = 0, so_lines = 0;
    logboth("\n  --- maps (.so only) ---\n");
    while (fgets(line, sizeof(line), f)) {
        total++;
        if (strstr(line, ".so")) {
            logboth("  %s", line);
            so_lines++;
        }
    }
    fclose(f);
    logboth("  --- %d regioni totali, %d .so ---\n\n", total, so_lines);
}

static void diag_reads(void)
{
    uint64_t mod_size = g_tgt.module_end - g_tgt.module_base;
    uint64_t steps[] = {0, mod_size/4, mod_size/2, mod_size*3/4, mod_size - 0x1000};
    logboth("  test lettura modulo:\n");
    for (int i = 0; i < 5; i++) {
        if (steps[i] >= mod_size) continue;
        uint64_t addr = g_tgt.module_base + steps[i];
        uint64_t val = 0;
        bool ok = mem_read(&g_tgt, addr, &val, 8);
        logboth("    RVA 0x%llx: %s\n",
                (unsigned long long)steps[i], ok ? "OK" : "FAIL");
    }
}

static bool scan_exact(void)
{
    uint64_t mod_size = g_tgt.module_end - g_tgt.module_base;

    logboth("\n=== SCAN esatto (modulo intero, %llu MB) ===\n",
            (unsigned long long)(mod_size / (1024*1024)));

    uint8_t *chunk = malloc(SCAN_CHUNK);
    if (!chunk) return false;

    int chunks_done = 0, total_chunks = (int)((mod_size + SCAN_CHUNK - 1) / SCAN_CHUNK);
    int n_heap = 0, n_uobj = 0, n_gi = 0;
    bool found = false;

    for (uint64_t addr = g_tgt.module_base; addr < g_tgt.module_end && !found; addr += SCAN_CHUNK) {
        uint64_t left = g_tgt.module_end - addr;
        size_t rsz = left < SCAN_CHUNK ? (size_t)left : SCAN_CHUNK;

        if (!mem_read(&g_tgt, addr, chunk, rsz)) { chunks_done++; continue; }

        for (size_t off = 0; off + 8 <= rsz && !found; off += 8) {
            uint64_t val;
            memcpy(&val, chunk + off, 8);
            if (!ptr_ok(val)) continue;
            if (val >= g_tgt.module_base && val < g_tgt.module_end) continue;
            n_heap++;

            uint64_t vt;
            if (!mem_read(&g_tgt, val, &vt, 8)) continue;
            if (!mem_in_module(&g_tgt, vt)) continue;
            n_uobj++;

            uint64_t gi;
            if (!rptr(val + OFF_GI, &gi)) continue;
            uint64_t gv;
            if (!mem_read(&g_tgt, gi, &gv, 8)) continue;
            if (!mem_in_module(&g_tgt, gv)) continue;
            n_gi++;

            uint64_t lpd;
            if (!rptr(gi + OFF_LP_ARR, &lpd)) continue;
            uint64_t lp0;
            if (!rptr(lpd, &lp0)) continue;
            uint64_t pc;
            if (!rptr(lp0 + OFF_PC, &pc)) continue;
            uint64_t pv;
            if (!mem_read(&g_tgt, pc, &pv, 8)) continue;
            if (!mem_in_module(&g_tgt, pv)) continue;
            uint64_t pcm;
            if (!rptr(pc + OFF_PCM, &pcm)) continue;
            uint64_t mv;
            if (!mem_read(&g_tgt, pcm, &mv, 8)) continue;
            if (!mem_in_module(&g_tgt, mv)) continue;

            float fov;
            mem_read(&g_tgt, pcm + OFF_FOV, &fov, 4);
            uint64_t rva = (addr + off) - g_tgt.module_base;
            logboth("\n  >>> EXACT HIT RVA=0x%llx FOV=%.1f <<<\n", (unsigned long long)rva, fov);
            g_world = val; g_lp = lp0; g_pc = pc; g_pcm = pcm;
            g_fov = (isfinite(fov) && fov > 50 && fov < 150) ? (double)fov : 80.0;
            g_fov_off = OFF_FOV;
            found = true;
        }

        chunks_done++;
        if (chunks_done % 8 == 0) {
            fprintf(stderr, "\r  exact... %d/%d (%d%%)  heap=%d uobj=%d gi=%d  ",
                    chunks_done, total_chunks, 100*chunks_done/total_chunks, n_heap, n_uobj, n_gi);
        }
    }

    free(chunk);
    logboth("\n  exact done: heap=%d uobj=%d gi_match=%d found=%d\n", n_heap, n_uobj, n_gi, found);
    return found;
}

#define MAX_CANDS 30000

static bool scan_flex(void)
{
    uint64_t mod_size = g_tgt.module_end - g_tgt.module_base;

    logboth("\n=== SCAN flessibile ===\n");
    logboth("  fase 1: raccolta UObject dal modulo...\n");

    uint8_t *chunk = malloc(SCAN_CHUNK);
    uint64_t *cands = malloc(MAX_CANDS * 8);
    uint64_t *cand_rvas = malloc(MAX_CANDS * 8);
    if (!chunk || !cands || !cand_rvas) {
        free(chunk); free(cands); free(cand_rvas);
        return false;
    }

    int ncands = 0;
    int chunks_done = 0, total_chunks = (int)((mod_size + SCAN_CHUNK - 1) / SCAN_CHUNK);

    for (uint64_t addr = g_tgt.module_base; addr < g_tgt.module_end && ncands < MAX_CANDS; addr += SCAN_CHUNK) {
        uint64_t left = g_tgt.module_end - addr;
        size_t rsz = left < SCAN_CHUNK ? (size_t)left : SCAN_CHUNK;
        if (!mem_read(&g_tgt, addr, chunk, rsz)) { chunks_done++; continue; }

        for (size_t off = 0; off + 8 <= rsz && ncands < MAX_CANDS; off += 8) {
            uint64_t val;
            memcpy(&val, chunk + off, 8);
            if (!ptr_ok(val)) continue;
            if (val >= g_tgt.module_base && val < g_tgt.module_end) continue;
            uint64_t vt;
            if (!mem_read(&g_tgt, val, &vt, 8)) continue;
            if (!mem_in_module(&g_tgt, vt)) continue;
            cands[ncands] = val;
            cand_rvas[ncands] = (addr + off) - g_tgt.module_base;
            ncands++;
        }

        chunks_done++;
        if (chunks_done % 8 == 0)
            fprintf(stderr, "\r  collect... %d/%d  cands=%d  ",
                    chunks_done, total_chunks, ncands);
    }

    logboth("\n  fase 1 completa: %d UObject candidati\n", ncands);
    logboth("  fase 2: chain flessibile su ogni candidato...\n");

    bool found = false;
    int tested = 0;

    for (int ci = 0; ci < ncands && !found; ci++) {
        uint64_t gw = cands[ci];
        uint8_t gwbuf[0x400];
        if (!mem_read(&g_tgt, gw, gwbuf, sizeof(gwbuf))) continue;
        tested++;

        if (tested % 2000 == 0)
            fprintf(stderr, "\r  flex... %d/%d  ", tested, ncands);

        for (int gi_off = 0x100; gi_off + 8 <= 0x400 && !found; gi_off += 8) {
            uint64_t gi;
            memcpy(&gi, gwbuf + gi_off, 8);
            if (!ptr_ok(gi) || gi == gw) continue;
            if (gi >= g_tgt.module_base && gi < g_tgt.module_end) continue;
            uint64_t gv;
            if (!mem_read(&g_tgt, gi, &gv, 8)) continue;
            if (!mem_in_module(&g_tgt, gv)) continue;

            uint8_t gibuf[0x400];
            if (!mem_read(&g_tgt, gi, gibuf, sizeof(gibuf))) continue;

            for (int lp_off = 0x100; lp_off + 16 <= 0x400 && !found; lp_off += 8) {
                uint64_t lpd;
                uint32_t lpc, lcap;
                memcpy(&lpd, gibuf + lp_off, 8);
                memcpy(&lpc, gibuf + lp_off + 8, 4);
                memcpy(&lcap, gibuf + lp_off + 12, 4);
                if (!ptr_ok(lpd) || lpc < 1 || lpc > 4 || lcap < lpc || lcap > 16) continue;

                uint64_t lp0;
                if (!mem_read(&g_tgt, lpd, &lp0, 8)) continue;
                if (!ptr_ok(lp0)) continue;
                uint64_t lv;
                if (!mem_read(&g_tgt, lp0, &lv, 8)) continue;
                if (!mem_in_module(&g_tgt, lv)) continue;

                uint8_t lpbuf[0x80];
                if (!mem_read(&g_tgt, lp0, lpbuf, sizeof(lpbuf))) continue;

                for (int pc_off = 0x18; pc_off + 8 <= 0x80 && !found; pc_off += 8) {
                    uint64_t pc;
                    memcpy(&pc, lpbuf + pc_off, 8);
                    if (!ptr_ok(pc) || pc == lp0 || pc == gi) continue;
                    if (pc >= g_tgt.module_base && pc < g_tgt.module_end) continue;
                    uint64_t pv;
                    if (!mem_read(&g_tgt, pc, &pv, 8)) continue;
                    if (!mem_in_module(&g_tgt, pv)) continue;

                    uint8_t pcbuf[0x600];
                    if (!mem_read(&g_tgt, pc, pcbuf, sizeof(pcbuf))) continue;

                    for (int pcm_off = 0x200; pcm_off + 8 <= 0x600 && !found; pcm_off += 8) {
                        uint64_t pcm;
                        memcpy(&pcm, pcbuf + pcm_off, 8);
                        if (!ptr_ok(pcm) || pcm == pc) continue;
                        if (pcm >= g_tgt.module_base && pcm < g_tgt.module_end) continue;
                        uint64_t mv;
                        if (!mem_read(&g_tgt, pcm, &mv, 8)) continue;
                        if (!mem_in_module(&g_tgt, mv)) continue;

                        uint8_t pcmbuf[0x2000];
                        if (!mem_read(&g_tgt, pcm, pcmbuf, sizeof(pcmbuf))) continue;

                        for (int fov_off = 0x800; fov_off + 4 <= 0x2000; fov_off += 4) {
                            float fov;
                            memcpy(&fov, pcmbuf + fov_off, 4);
                            if (!isfinite(fov) || fov < 60.0f || fov > 120.0f) continue;

                            logboth("\n\n========== FLEX HIT ==========\n");
                            logboth("  GW RVA = 0x%llx\n", (unsigned long long)cand_rvas[ci]);
                            logboth("  GI_OFF=0x%X  LP_OFF=0x%X  PC_OFF=0x%X  PCM_OFF=0x%X  FOV_OFF=0x%X\n",
                                    gi_off, lp_off, pc_off, pcm_off, fov_off);
                            logboth("  FOV=%.1f\n", fov);
                            logboth("  GW=0x%llx GI=0x%llx LP0=0x%llx PC=0x%llx PCM=0x%llx\n",
                                    (unsigned long long)gw, (unsigned long long)gi,
                                    (unsigned long long)lp0, (unsigned long long)pc,
                                    (unsigned long long)pcm);
                            logboth("==============================\n");

                            g_world = gw; g_lp = lp0; g_pc = pc; g_pcm = pcm;
                            g_fov = (double)fov;
                            g_fov_off = fov_off;
                            found = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    free(chunk); free(cands); free(cand_rvas);
    logboth("\n  flex done: tested=%d found=%d\n", tested, found);
    return found;
}

static bool scan_gworld(void)
{
    dump_maps();
    diag_reads();
    if (scan_exact()) return true;
    return scan_flex();
}

/* ---- PersistentLevel and best TArray ---- */

typedef struct { uint64_t data; uint32_t cnt; int div; int off; } tarr_t;

#define MAX_EXTRA_ARRS 5
static tarr_t g_extra_arrs[MAX_EXTRA_ARRS];
static int g_nextra;

static uint64_t find_pl(tarr_t *best)
{
    g_nextra = 0;

    uint8_t wb[0x2000];
    if (!mem_read(&g_tgt, g_world, wb, sizeof(wb))) return 0;

    struct {
        uint64_t addr; uint32_t wo;
        int div; int cnt;
        int max_cnt; int max_off; uint64_t max_data;
        uint8_t buf[0x1800];
    } pls[15];
    int npl = 0;
    int n_ptr = 0;

    for (uint32_t wo = 0x80; wo + 8 <= 0x2000 && npl < 15; wo += 8) {
        uint64_t cand;
        memcpy(&cand, wb + wo, 8);
        if (!ptr_ok(cand)) continue;
        if (cand >= g_tgt.module_base && cand < g_tgt.module_end) continue;
        n_ptr++;
        bool dup = false;
        for (int i = 0; i < npl; i++) if (pls[i].addr == cand) { dup = true; break; }
        if (dup) continue;
        if (!mem_read(&g_tgt, cand, pls[npl].buf, 0x1800)) continue;
        uint8_t *lb = pls[npl].buf;

        int bdiv = 0, bcnt = 0, boff = 0;
        int mcnt = 0, moff = 0;
        uint64_t mdata = 0;

        for (int ao = 0; ao + 16 <= 0x1800; ao += 8) {
            uint64_t dp; uint32_t cnt2, cap;
            memcpy(&dp, lb + ao, 8);
            memcpy(&cnt2, lb + ao + 8, 4);
            memcpy(&cap, lb + ao + 12, 4);
            if (!ptr_ok(dp) || cnt2 < 3 || cnt2 > 80000 || cap < cnt2 || cap > 200000) continue;
            uint64_t el[3];
            if (!mem_read(&g_tgt, dp, el, 24)) continue;
            int v = 0;
            for (int j = 0; j < 3; j++) if (ptr_ok(el[j])) v++;
            if (v < 2) continue;
            int d = score_div(dp, cnt2);
            if (d > bdiv) { bdiv = d; bcnt = (int)cnt2; boff = ao; }
            if ((int)cnt2 > mcnt) { mcnt = (int)cnt2; moff = ao; mdata = dp; }
        }
        if (bdiv > 0 || mcnt >= 50)
            logboth("  PL cand: world+0x%X → 0x%llx div=%d divcnt=%d maxcnt=%d maxoff=0x%X\n",
                    wo, (unsigned long long)cand, bdiv, bcnt, mcnt, moff);
        pls[npl].addr = cand;
        pls[npl].wo = wo;
        pls[npl].div = bdiv;
        pls[npl].cnt = bcnt;
        pls[npl].max_cnt = mcnt;
        pls[npl].max_off = moff;
        pls[npl].max_data = mdata;
        npl++;
    }

    logboth("  PL scan: %d ptr in world, %d candidati unici\n", n_ptr, npl);

    /* pick PL: massive boost for PLs with large TArrays (cnt >= 100).
       Otherwise composite score = div * log2(cnt). */
    int bp = -1;
    double bp_score = 0;
    for (int i = 0; i < npl; i++) {
        double sc = 0;
        if (pls[i].div > 0)
            sc = (double)pls[i].div * log2(pls[i].cnt > 1 ? (double)pls[i].cnt : 2.0);
        if (pls[i].max_cnt >= 100)
            sc += log2((double)pls[i].max_cnt) * 5.0;
        if (sc > 0 && (bp < 0 || sc > bp_score)) { bp = i; bp_score = sc; }
    }
    if (bp < 0) {
        logboth("  PL: nessun candidato valido\n");
        return 0;
    }

    logboth("  PL scelto: world+0x%X → 0x%llx div=%d maxcnt=%d\n",
            pls[bp].wo, (unsigned long long)pls[bp].addr, pls[bp].div, pls[bp].max_cnt);

    uint8_t *lb = pls[bp].buf;
    tarr_t arrs[60];
    int narr = 0;

    for (int ao = 0; ao + 16 <= 0x1800 && narr < 60; ao += 8) {
        uint64_t dp; uint32_t cnt2, cap;
        memcpy(&dp, lb + ao, 8);
        memcpy(&cnt2, lb + ao + 8, 4);
        memcpy(&cap, lb + ao + 12, 4);
        if (!ptr_ok(dp) || cnt2 < 3 || cnt2 > 80000 || cap < cnt2 || cap > 200000) continue;
        uint64_t el[5];
        if (!mem_read(&g_tgt, dp, el, 40)) continue;
        int v = 0;
        for (int j = 0; j < 5; j++) if (ptr_ok(el[j])) v++;
        if (v < 2) continue;
        int d = score_div(dp, cnt2);
        if (d >= 1 || cnt2 >= 50)
            logboth("    TArray off=0x%X cnt=%u div=%d\n", ao, cnt2, d);
        arrs[narr++] = (tarr_t){dp, cnt2, d, ao};
    }

    /* prefer large arrays (cnt >= 100) over diverse small ones */
    int bi = -1;
    int bi_cnt = -1;
    for (int i = 0; i < narr; i++) {
        if ((int)arrs[i].cnt >= 100 && (bi_cnt < 0 || arrs[i].cnt > arrs[bi_cnt].cnt))
            bi_cnt = i;
        if (arrs[i].div >= 1 &&
            (bi < 0 || arrs[i].div > arrs[bi].div ||
            (arrs[i].div == arrs[bi].div && arrs[i].cnt > arrs[bi].cnt)))
            bi = i;
    }
    if (bi_cnt >= 0) bi = bi_cnt;

    if (bi < 0) {
        logboth("  PL: nessun TArray valido\n");
        return 0;
    }
    logboth("  PL TArray scelto: off=0x%X cnt=%u div=%d%s\n",
            arrs[bi].off, arrs[bi].cnt, arrs[bi].div,
            bi_cnt >= 0 ? " (count-priority)" : "");
    *best = arrs[bi];

    /* collect extra TArrays from other PLs for multi-source scan */
    for (int pi = 0; pi < npl && g_nextra < MAX_EXTRA_ARRS; pi++) {
        if (pi == bp) continue;
        if (pls[pi].max_cnt >= 10 && pls[pi].max_data &&
            pls[pi].max_data != best->data) {
            g_extra_arrs[g_nextra].data = pls[pi].max_data;
            g_extra_arrs[g_nextra].cnt = (uint32_t)pls[pi].max_cnt;
            g_extra_arrs[g_nextra].div = 0;
            g_extra_arrs[g_nextra].off = pls[pi].max_off;
            g_nextra++;
        }
    }
    if (g_nextra > 0)
        logboth("  extra arrays: %d from other PLs (", g_nextra);
    for (int ei = 0; ei < g_nextra; ei++)
        logboth("%scnt=%u", ei ? ", " : "", g_extra_arrs[ei].cnt);
    if (g_nextra > 0)
        logboth(")\n");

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
            add_entity(actors[i], actors[i], (uint16_t)poff, x, y, z, false, POS_DOUBLE);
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
                       false, POS_FLOAT);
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

            /* sub: DOUBLE scan */
            for (int poff = 0x100; poff + 24 <= SBUF_SZ && !got; poff += 8) {
                if (looks_like_string(sbuf, poff, SBUF_SZ)) continue;
                double x, y, z;
                memcpy(&x, sbuf + poff, 8);
                memcpy(&y, sbuf + poff + 8, 8);
                memcpy(&z, sbuf + poff + 16, 8);
                if (!valid_pos(x, y, z)) continue;
                add_entity(sub, actors[i], (uint16_t)poff, x, y, z,
                           false, POS_DOUBLE);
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
                           false, POS_FLOAT);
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

/* ---- local pawn identification via PC buffer scan ---- */

static void find_local_pawn(void)
{
    if (!g_pc || g_nents == 0) return;

    uint8_t pcbuf[0x400];
    if (!mem_read(&g_tgt, g_pc, pcbuf, sizeof(pcbuf))) return;

    for (int off = 0x100; off + 8 <= 0x400; off += 8) {
        uint64_t val;
        memcpy(&val, pcbuf + off, 8);
        if (!ptr_ok(val)) continue;

        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].actor == val && !g_ents[i].is_local) {
                g_ents[i].is_local = true;
                fprintf(stderr, "[local] e%d actor=0x%llx via PC+0x%X\n",
                        i, (unsigned long long)val, off);
                return;
            }
        }
    }
}

/* ---- per-frame camera read ---- */

static bool read_cam(vec3 *pos, rot3 *rot, double *fov, int frame)
{
    /* priority 1: read camera directly from PCM memory */
    if (read_pcm_cam(pos, rot, fov)) {
        g_cam_frame = frame;
        return true;
    }

    /* fallback: touch rotation + entity position */
    if (g_fov_off > 0) {
        float fov_f;
        if (mem_read(&g_tgt, g_pcm + g_fov_off, &fov_f, 4) &&
            isfinite(fov_f) && fov_f >= 30.0f && fov_f <= 150.0f) {
            *fov = (double)fov_f;
        } else {
            *fov = g_fov;
        }
    } else {
        *fov = g_fov > 0 ? g_fov : 80.0;
    }

    if (!g_touch_ok) return false;

    double yaw, pitch;
    touch_get(&yaw, &pitch);
    rot->pitch = pitch;
    rot->yaw   = yaw;
    rot->roll  = 0.0;

    /* priority 2: direct pawn position via RC chain */
    if (g_pos_chain_ok && g_pawn_addr) {
        double px, py, pz;
        if (read_pos_rc(g_pawn_addr, &px, &py, &pz)) {
            basis3 b = rot_to_basis(*rot);
            *pos = vec3_make(
                px - b.forward.x * 300.0 + b.up.x * 150.0,
                py - b.forward.y * 300.0 + b.up.y * 150.0,
                pz - b.forward.z * 300.0 + b.up.z * 150.0
            );
            g_cam_frame = frame;
            return true;
        }
    }

    /* priority 3: entity position (best available) */
    int best = -1;

    for (int i = 0; i < g_nents; i++) {
        if (g_ents[i].is_local && g_ents[i].fail <= FAIL_LIMIT) {
            best = i;
            break;
        }
    }

    if (best < 0 && g_cam_sub) {
        for (int i = 0; i < g_nents; i++) {
            if (g_ents[i].sub == g_cam_sub && g_ents[i].fail <= FAIL_LIMIT) {
                best = i;
                break;
            }
        }
    }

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

        /* try RootComponent chain first (reliable for pawns) */
        bool pos_ok = false;
        if (g_pos_chain_ok) {
            pos_ok = read_pos_rc(e->actor, &pos[0], &pos[1], &pos[2]);
        }

        /* fallback to stored sub+offset */
        if (!pos_ok) {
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
            } else if (e->pos_off > 0) {
                if (!mem_read(&g_tgt, e->sub + e->pos_off, pos, 24) ||
                    !valid_pos(pos[0], pos[1], pos[2])) {
                    e->fail++;
                    continue;
                }
            } else {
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

        if (e->is_local) continue;

        /* distance filter: skip entities too far from camera */
        double ddx = pos[0] - cam_pos.x;
        double ddy = pos[1] - cam_pos.y;
        double ddz = pos[2] - cam_pos.z;
        double dist_sq = ddx*ddx + ddy*ddy + ddz*ddz;
        if (dist_sq > 300000.0 * 300000.0) continue;

        /* after grace: prefer movers, but keep close entities too */
        if (frame > GRACE_FRAMES && e->cum_move < MIN_CUM_MOVE) {
            if (dist_sq > 50000.0 * 50000.0) continue;
        }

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

            if (g_pos_chain_ok && g_pawn_addr) {
                double px, py, pz;
                if (read_pos_rc(g_pawn_addr, &px, &py, &pz))
                    fprintf(stderr, "  pawn=(%.0f,%.0f,%.0f)\n", px, py, pz);
                else
                    fprintf(stderr, "  pawn read FAILED\n");
            }

            if (movers > 0) {
                int shown = 0;
                for (int i = 0; i < g_nents && shown < 5; i++) {
                    if (!g_ents[i].moved) continue;
                    fprintf(stderr, "  mover e%d: (%.0f,%.0f,%.0f) cum=%.0f%s\n",
                            i, g_ents[i].x, g_ents[i].y, g_ents[i].z,
                            g_ents[i].cum_move,
                            g_ents[i].is_local ? " <LOCAL>" : "");
                    shown++;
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

                if (g_pos_chain_ok && g_pawn_vt) {
                    collect_pawns(pl_arr.data, pl_arr.cnt);
                    for (int ei = 0; ei < g_nextra && g_nents == 0; ei++)
                        collect_pawns(g_extra_arrs[ei].data, g_extra_arrs[ei].cnt);
                }
                if (g_nents == 0) {
                    collect_ents(pl_arr.data, pl_arr.cnt);
                    for (int ei = 0; ei < g_nextra && g_nents < 5; ei++)
                        collect_ents(g_extra_arrs[ei].data, g_extra_arrs[ei].cnt);
                    uint64_t dom = find_dom_vt(pl_arr.data, pl_arr.cnt);
                    if (dom) follow_cells(&pl_arr, dom);
                }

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

    g_logf = fopen(LOGPATH, "w");
    if (g_logf)
        fprintf(stderr, "=== log -> %s ===\n", LOGPATH);
    else
        fprintf(stderr, "!!! log file non apribile, solo stderr\n");

    logboth("=== ojbsd v29 — direct pawn camera + movement verify ===\n");
    logboth("Apri Fortnite e entra in partita!\n");
    logboth("Lo scanner parte tra 10 secondi...\n\n");
    for (int s = 10; s > 0; s--) {
        fprintf(stderr, "\r  %d...  ", s);
        fflush(stderr);
        sleep(1);
    }
    fprintf(stderr, "\r  VIA!    \n\n");

    while (g_run) {
        logboth("\ncerco Fortnite...\n");
        pid_t pid = find_pid();
        if (!pid) {
            logboth("  non trovato, riprovo tra 3s\n");
            sleep(3);
            continue;
        }
        logboth("  PID %d\n", pid);

        if (!mem_find_module(pid, MODULE, &g_tgt)) {
            logboth("  modulo non trovato\n");
            sleep(3);
            continue;
        }
        logboth("  base=0x%llx end=0x%llx size=0x%llx (%llu MB)\n",
                (unsigned long long)g_tgt.module_base,
                (unsigned long long)g_tgt.module_end,
                (unsigned long long)(g_tgt.module_end - g_tgt.module_base),
                (unsigned long long)((g_tgt.module_end - g_tgt.module_base) / (1024*1024)));

        bool chain_ok = walk_chain();
        if (!chain_ok) {
            logboth("  chain con RVA hardcoded fallita — lancio scanner...\n");
            chain_ok = scan_gworld();
            if (!chain_ok) {
                logboth("  scanner fallito (sei in partita?)\n");
                sleep(5);
                continue;
            }
        }
        logboth("\n========== CHAIN OK ==========\n");
        logboth("  world=0x%llx pc=0x%llx pcm=0x%llx fov=%.1f\n",
                (unsigned long long)g_world,
                (unsigned long long)g_pc,
                (unsigned long long)g_pcm, g_fov);
        logboth("==============================\n");

        g_pcm_cam_off = discover_pcm_cam();

        g_nents = 0;
        tarr_t pl_arr;
        uint64_t pl = find_pl(&pl_arr);
        if (!pl) {
            logboth("  PL non trovato\n");
            sleep(5);
            continue;
        }

        /* discover pawn + position chain BEFORE collecting entities */
        discover_pawn();
        verify_pawn_movement();

        int from_pawns = 0;
        if (g_pos_chain_ok && g_pawn_vt) {
            logboth("  collect_pawns (vtable filter + RC chain)...\n");
            from_pawns = collect_pawns(pl_arr.data, pl_arr.cnt);
            /* multi-PL: try extra arrays if primary found nothing */
            for (int ei = 0; ei < g_nextra && from_pawns == 0; ei++) {
                logboth("  collect_pawns extra[%d] cnt=%u...\n", ei, g_extra_arrs[ei].cnt);
                from_pawns += collect_pawns(g_extra_arrs[ei].data, g_extra_arrs[ei].cnt);
            }

            /* diagnostic: search for pawn address in actor arrays */
            if (from_pawns == 0 && g_pawn_addr) {
                logboth("  pawn addr search: 0x%llx in arrays...\n",
                        (unsigned long long)g_pawn_addr);
                bool found_addr = false;
                uint32_t sn = pl_arr.cnt > 2000 ? 2000 : pl_arr.cnt;
                uint64_t *sa = calloc(sn, 8);
                if (sa && mem_read(&g_tgt, pl_arr.data, sa, sn * 8)) {
                    for (uint32_t si = 0; si < sn; si++) {
                        if (sa[si] == g_pawn_addr) {
                            logboth("    FOUND pawn in primary array at index %u\n", si);
                            found_addr = true;
                            uint64_t vt;
                            if (mem_read(&g_tgt, sa[si], &vt, 8))
                                logboth("    actual vt=rva+0x%llx vs expected rva+0x%llx\n",
                                        (unsigned long long)(vt - g_tgt.module_base),
                                        (unsigned long long)(g_pawn_vt - g_tgt.module_base));
                            break;
                        }
                    }
                }
                free(sa);
                for (int ei = 0; ei < g_nextra && !found_addr; ei++) {
                    uint32_t en = g_extra_arrs[ei].cnt > 2000 ? 2000 : g_extra_arrs[ei].cnt;
                    uint64_t *ea = calloc(en, 8);
                    if (ea && mem_read(&g_tgt, g_extra_arrs[ei].data, ea, en * 8)) {
                        for (uint32_t si = 0; si < en; si++) {
                            if (ea[si] == g_pawn_addr) {
                                logboth("    FOUND pawn in extra[%d] at index %u\n", ei, si);
                                found_addr = true;
                                uint64_t vt;
                                if (mem_read(&g_tgt, ea[si], &vt, 8))
                                    logboth("    actual vt=rva+0x%llx vs expected rva+0x%llx\n",
                                            (unsigned long long)(vt - g_tgt.module_base),
                                            (unsigned long long)(g_pawn_vt - g_tgt.module_base));
                                break;
                            }
                        }
                    }
                    free(ea);
                }
                if (!found_addr)
                    logboth("    pawn address NOT in any actor array\n");
            }
        }

        /* fallback: old broad scan if pawn method found nothing */
        int from_pl = 0;
        if (g_nents == 0) {
            logboth("  fallback: scansione ampia...\n");
            from_pl = collect_ents(pl_arr.data, pl_arr.cnt);
            /* multi-PL fallback */
            for (int ei = 0; ei < g_nextra && g_nents < 5; ei++) {
                logboth("  collect_ents extra[%d] cnt=%u...\n", ei, g_extra_arrs[ei].cnt);
                from_pl += collect_ents(g_extra_arrs[ei].data, g_extra_arrs[ei].cnt);
            }

            uint64_t dom = find_dom_vt(pl_arr.data, pl_arr.cnt);
            int cells = 0;
            if (dom) {
                logboth("  seguo celle...\n");
                cells = follow_cells(&pl_arr, dom);
            }
            logboth("  celle=%d | entita totali=%d\n", cells, g_nents);
        }
        logboth("  PL: cnt=%u div=%d pawns=%d fallback=%d extra=%d totale=%d\n",
                pl_arr.cnt, pl_arr.div, from_pawns, from_pl, g_nextra, g_nents);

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
                logboth("  vtable census (%d classi in %u attori):\n", nu, cn);
                for (int r = 0; r < 8 && r < nu; r++) {
                    int bi = -1;
                    for (int v = 0; v < nu; v++)
                        if (uvc[v] > 0 && (bi < 0 || uvc[v] > uvc[bi])) bi = v;
                    if (bi < 0) break;
                    const char *tag = "";
                    if (is_pawn_vt(uvt[bi])) tag = " <-- PAWN CLASS";
                    logboth("    #%d: rva=0x%llx cnt=%d%s\n",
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
            logboth("  entity formats: %d float, %d double\n", flt, dbl);
        }
        logboth("  entity details:\n");
        for (int ei = 0; ei < g_nents && ei < 10; ei++) {
            uint64_t vt = 0;
            mem_read(&g_tgt, g_ents[ei].actor, &vt, 8);
            logboth("    e%d: vt=rva+0x%llx act=0x%llx sub=0x%llx off=0x%X fmt=%c pos=(%.0f,%.0f,%.0f)%s\n",
                    ei, (unsigned long long)(vt - g_tgt.module_base),
                    (unsigned long long)g_ents[ei].actor,
                    (unsigned long long)g_ents[ei].sub,
                    g_ents[ei].pos_off,
                    g_ents[ei].fmt == POS_FLOAT ? 'F' : 'D',
                    g_ents[ei].x, g_ents[ei].y, g_ents[ei].z,
                    g_ents[ei].is_local ? " <LOCAL>" : "");
        }

        /* proximity match: find entity near pawn position */
        if (g_pos_chain_ok && g_pawn_addr && g_nents > 0) {
            double px, py, pz;
            if (read_pos_rc(g_pawn_addr, &px, &py, &pz)) {
                logboth("  pawn live pos: (%.0f,%.0f,%.0f)\n", px, py, pz);
                double best_d = 500.0;
                int best_ei = -1;
                for (int i = 0; i < g_nents; i++) {
                    double dx = g_ents[i].x - px;
                    double dy = g_ents[i].y - py;
                    double dz = g_ents[i].z - pz;
                    double d = sqrt(dx*dx + dy*dy + dz*dz);
                    if (d < best_d) { best_d = d; best_ei = i; }
                }
                if (best_ei >= 0) {
                    g_ents[best_ei].is_local = true;
                    logboth("  local pawn e%d matched by proximity (dist=%.0f)\n",
                            best_ei, best_d);
                }
            }
        }

        {
            int lc = 0;
            for (int li = 0; li < g_nents; li++) if (g_ents[li].is_local) lc++;
            logboth("  local pawn: %s (%d)\n", lc > 0 ? "trovato" : "non trovato", lc);
            if (g_pawn_vt)
                logboth("  pawn vtable: rva=0x%llx\n",
                        (unsigned long long)(g_pawn_vt - g_tgt.module_base));
            logboth("  pos chain: %s (RC+0x%X pos+0x%X) moves=%s\n",
                    g_pos_chain_ok ? "OK" : "NO", g_rc_off, g_pos_off,
                    g_pawn_moves ? "YES" : "no");
        }

        if (g_nents == 0) {
            logboth("  nessuna entita\n");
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

        logboth("\n=== LOOP: %d entita | touch %s ===\n",
                g_nents, g_touch_ok ? "OK" : "NO");
        logboth("log salvato in: %s\n", LOGPATH);

        run_loop();
    }

    if (g_touch_ok) touch_stop();
    return 0;
}
