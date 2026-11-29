/*
 * ojbs heapscan v2
 * Fixed: false-positive vtable matches, output flooding, startup delay.
 * Detail -> file, screen -> summary only.
 *
 * Build: aarch64-linux-gnu-gcc -static -O2 -std=c11 heapscan.c -lm -o heapscan
 * Run:   su -c "/data/local/tmp/ojbs/heapscan"
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/uio.h>
#include <errno.h>

#define MODULE_NAME   "libUnreal.so"
#define GWORLD_RVA    0x19cec360
#define MAX_HITS      512
#define SCAN_BUF      (4 * 1024 * 1024)
#define DETAIL_PATH   "/data/local/tmp/ojbs/heapscan_detail.txt"
#define DELAY_SEC     10
#define MAX_MOD_PAGES 512
#define MAX_REGIONS   8192

static pid_t g_pid;
static FILE *g_det;

/* ---- memory read ---- */
static bool mem_read(uint64_t addr, void *buf, size_t len)
{
    struct iovec local  = { buf, len };
    struct iovec remote = { (void *)addr, len };
    return process_vm_readv(g_pid, &local, 1, &remote, 1, 0) == (ssize_t)len;
}

static bool rp(uint64_t a, uint64_t *o)
{ *o = 0; return mem_read(a, o, 8); }

static bool r32(uint64_t a, uint32_t *o)
{ *o = 0; return mem_read(a, o, 4); }

static bool rf32(uint64_t a, float *o)
{ *o = 0; return mem_read(a, o, 4); }

static bool pp(uint64_t p)
{ return p > 0x100000ULL && p < 0x7fffffffffffULL; }

/* ---- process / module ---- */
static pid_t find_pid(const char *name)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char p[128];
        snprintf(p, sizeof(p), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        char cmd[256] = {0};
        size_t nr = fread(cmd, 1, sizeof(cmd) - 1, f);
        (void)nr;
        fclose(f);
        if (strstr(cmd, name)) { found = (pid_t)atoi(e->d_name); break; }
    }
    closedir(d);
    return found;
}

static bool find_module(pid_t pid, const char *name,
                        uint64_t *base, uint64_t *sz)
{
    char p[64]; snprintf(p, sizeof(p), "/proc/%d/maps", pid);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    *base = 0; uint64_t end = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, name)) continue;
        uint64_t lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) != 2) continue;
        if (*base == 0 || lo < *base) *base = lo;
        if (hi > end) end = hi;
    }
    fclose(f);
    if (*base == 0) return false;
    *sz = end - *base;
    return true;
}

/* ---- region collectors ---- */
typedef struct { uint64_t start, end; } region_t;

static int collect_module_pages(pid_t pid, const char *name,
                                region_t *out, int max)
{
    char p[64]; snprintf(p, sizeof(p), "/proc/%d/maps", pid);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int n = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && n < max) {
        if (!strstr(line, name)) continue;
        uint64_t lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
            out[n].start = lo; out[n].end = hi; n++;
        }
    }
    fclose(f);
    return n;
}

static int collect_heap_regions(pid_t pid, region_t *out, int max)
{
    char p[64]; snprintf(p, sizeof(p), "/proc/%d/maps", pid);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int n = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && n < max) {
        uint64_t lo, hi;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) < 3) continue;
        if (perms[0] != 'r') continue;
        if (hi - lo < 4096) continue;
        char *slash = strchr(line + 50, '/');
        if (slash) continue;
        if (strstr(line, "[vdso]") || strstr(line, "[stack]")) continue;
        out[n].start = lo; out[n].end = hi; n++;
    }
    fclose(f);
    return n;
}

static bool in_module_page(uint64_t addr, region_t *mp, int nmp)
{
    int i;
    for (i = 0; i < nmp; i++)
        if (addr >= mp[i].start && addr < mp[i].end) return true;
    return false;
}

/* ---- UObject check (vtable must be in a real module page) ---- */
static bool is_uobj(uint64_t addr, region_t *mp, int nmp)
{
    uint64_t vt = 0;
    if (!rp(addr, &vt)) return false;
    if (!in_module_page(vt, mp, nmp)) return false;
    uint32_t idx = 0;
    r32(addr + 0x0C, &idx);
    return idx > 0 && idx < 10000000;
}

/* ---- hit record ---- */
typedef struct {
    uint64_t addr;
    uint64_t obj;
    uint32_t pc_off;
    uint32_t obj_idx;
    double pos[3];
    bool has_pos;
} hit_t;

/* ---- position probe (writes to g_det, returns best) ---- */
static bool probe_pos(uint64_t obj, region_t *mp, int nmp,
                      double best[3])
{
    static const uint32_t rco[] = {
        0x100,0x110,0x120,0x130,0x140,0x150,
        0x160,0x168,0x180,0x198,0x1A0,0x1B0};
    static const uint32_t poff[] = {
        0x0F0,0x100,0x110,0x120,0x130,0x140,
        0x150,0x160,0x170,0x1D0,0x1E0,0x200};

    bool found = false;
    int ri, pi;
    for (ri = 0; ri < (int)(sizeof(rco)/sizeof(rco[0])); ri++) {
        uint64_t rc = 0;
        rp(obj + rco[ri], &rc);
        if (!pp(rc) || in_module_page(rc, mp, nmp)) continue;

        for (pi = 0; pi < (int)(sizeof(poff)/sizeof(poff[0])); pi++) {
            double d[3];
            if (!mem_read(rc + poff[pi], d, 24)) continue;
            if (!isfinite(d[0]) || !isfinite(d[1]) || !isfinite(d[2]))
                continue;
            double m = sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
            int nz = (fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
            if (m > 100 && m < 2e7 && nz >= 2) {
                fprintf(g_det,
                    "  POS obj+0x%x->RC+0x%x dbl (%.1f,%.1f,%.1f) mag=%.0f\n",
                    rco[ri], poff[pi], d[0],d[1],d[2], m);
                if (!found || m > 1000) {
                    best[0]=d[0]; best[1]=d[1]; best[2]=d[2];
                    found = true;
                }
            }
            float fl[3];
            if (!mem_read(rc + poff[pi], fl, 12)) continue;
            if (!isfinite(fl[0])||!isfinite(fl[1])||!isfinite(fl[2]))
                continue;
            double mf = sqrt((double)fl[0]*fl[0]+(double)fl[1]*fl[1]
                            +(double)fl[2]*fl[2]);
            int nzf = (fabsf(fl[0])>1)+(fabsf(fl[1])>1)+(fabsf(fl[2])>1);
            if (mf > 100 && mf < 2e7 && nzf >= 2) {
                fprintf(g_det,
                    "  POS obj+0x%x->RC+0x%x flt (%.1f,%.1f,%.1f) mag=%.0f\n",
                    rco[ri], poff[pi], fl[0],fl[1],fl[2], mf);
                if (!found) {
                    best[0]=fl[0]; best[1]=fl[1]; best[2]=fl[2];
                    found = true;
                }
            }
        }
    }

    uint32_t ioff;
    for (ioff = 0x80; ioff + 24 <= 0x600; ioff += 8) {
        double d[3];
        if (!mem_read(obj + ioff, d, 24)) continue;
        if (!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
        double m = sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
        int nz = (fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
        if (m > 100 && m < 2e7 && nz >= 2) {
            fprintf(g_det, "  INLINE +0x%x dbl (%.1f,%.1f,%.1f) mag=%.0f\n",
                    ioff, d[0],d[1],d[2], m);
            if (!found) {
                best[0]=d[0]; best[1]=d[1]; best[2]=d[2];
                found = true;
            }
        }
    }
    return found;
}

/* ---- hex dump to file ---- */
static void hexdump_f(uint64_t addr, int rows)
{
    int r;
    for (r = 0; r < rows; r++) {
        uint8_t buf[32];
        uint32_t off = r * 32;
        if (!mem_read(addr + off, buf, 32)) {
            fprintf(g_det, "  +%03x: (unreadable)\n", off);
            continue;
        }
        fprintf(g_det, "  +%03x: ", off);
        int i;
        for (i = 0; i < 32; i++) {
            fprintf(g_det, "%02x", buf[i]);
            if (i % 8 == 7) fprintf(g_det, " ");
        }
        fprintf(g_det, "\n");
    }
}

/* ========== main ========== */
int main(void)
{
    fprintf(stderr, "=== ojbs heap scanner v2 ===\n\n");
    fprintf(stderr, "Apri Fortnite e entra in partita!\n");
    fprintf(stderr, "MUOVITI durante lo scan!\n");
    fprintf(stderr, "Lo scanner parte tra %d secondi...\n\n", DELAY_SEC);

    int s;
    for (s = DELAY_SEC; s > 0; s--) {
        fprintf(stderr, "\r  %d...  ", s);
        fflush(stderr);
        sleep(1);
    }
    fprintf(stderr, "\r  VIA!    \n\n");

    g_pid = find_pid("com.epicgames.fortnite");
    if (g_pid == 0) {
        fprintf(stderr, "[!] Fortnite non trovato — aprilo prima\n");
        return 1;
    }
    fprintf(stderr, "[*] PID: %d\n", g_pid);

    uint64_t mod_base = 0, mod_size = 0;
    if (!find_module(g_pid, MODULE_NAME, &mod_base, &mod_size)) {
        fprintf(stderr, "[!] %s non trovato\n", MODULE_NAME);
        return 1;
    }
    fprintf(stderr, "[*] %s base=0x%llx size=0x%llx\n",
            MODULE_NAME, (unsigned long long)mod_base,
            (unsigned long long)mod_size);

    region_t *mod_pages = calloc(MAX_MOD_PAGES, sizeof(region_t));
    int n_mp = collect_module_pages(g_pid, MODULE_NAME,
                                    mod_pages, MAX_MOD_PAGES);
    fprintf(stderr, "[*] Module pages: %d\n", n_mp);

    g_det = fopen(DETAIL_PATH, "w");
    if (!g_det) {
        fprintf(stderr, "[!] Impossibile aprire %s\n", DETAIL_PATH);
        return 1;
    }
    fprintf(g_det, "=== ojbs heap scanner v2 detail ===\n");
    fprintf(g_det, "PID: %d\n", g_pid);
    fprintf(g_det, "Module: base=0x%llx size=0x%llx pages=%d\n",
            (unsigned long long)mod_base, (unsigned long long)mod_size, n_mp);

    /* ---- Phase 1: chain walk ---- */
    fprintf(stderr, "\n=== Phase 1: Chain ===\n");
    fprintf(g_det, "\n=== Phase 1: Chain ===\n");

    uint64_t world = 0; rp(mod_base + GWORLD_RVA, &world);
    if (world == 0) {
        fprintf(stderr, "[!] GWorld NULL — devi essere in partita!\n");
        fclose(g_det);
        return 1;
    }

    uint64_t gi = 0; rp(world + 0x170, &gi);
    uint64_t lp_data = 0; rp(gi + 0x168, &lp_data);
    uint64_t lp0 = 0; rp(lp_data, &lp0);
    uint64_t pc = 0; rp(lp0 + 0x20, &pc);

    uint64_t pcm = 0;
    rp(pc + 0x338, &pcm);
    if (pcm && pp(pcm)) {
        float fov = 0; rf32(pcm + 0x15B0, &fov);
        if (fov < 30 || fov > 150) pcm = 0;
    } else pcm = 0;

    if (pcm == 0) {
        uint32_t o;
        for (o = 0; o <= 0x400; o += 8) {
            uint64_t c = 0; rp(lp0 + o, &c);
            if (!pp(c)) continue;
            uint64_t t = 0; rp(c + 0x338, &t);
            if (!pp(t)) continue;
            float fov = 0; rf32(t + 0x15B0, &fov);
            if (fov > 30 && fov < 150) { pc = c; pcm = t; break; }
        }
    }

    uint64_t gs = 0; rp(world + 0x270, &gs);
    uint64_t pa_data = 0; uint32_t pa_num = 0;
    if (gs) { rp(gs + 0x138, &pa_data); r32(gs + 0x140, &pa_num); }

    fprintf(stderr, "PC=0x%llx PCM=0x%llx GS=0x%llx PA=%u\n",
            (unsigned long long)pc, (unsigned long long)pcm,
            (unsigned long long)gs, pa_num);
    fprintf(g_det, "PC=0x%llx PCM=0x%llx GS=0x%llx PA=%u\n",
            (unsigned long long)pc, (unsigned long long)pcm,
            (unsigned long long)gs, pa_num);

    uint64_t known[128];
    int n_known = 0;
    known[n_known++] = world;
    known[n_known++] = gi;
    known[n_known++] = lp0;
    known[n_known++] = pc;
    if (pcm) known[n_known++] = pcm;
    if (gs) known[n_known++] = gs;

    uint32_t pi;
    for (pi = 0; pi < pa_num && pi < 60 && n_known < 120; pi++) {
        uint64_t ps = 0; rp(pa_data + (uint64_t)pi * 8, &ps);
        if (pp(ps)) known[n_known++] = ps;
    }

    /* ---- Phase 2: heap scan for PC ---- */
    fprintf(stderr, "\n=== Phase 2: Heap scan per PC ===\n");
    fprintf(g_det, "\n=== Phase 2: Heap scan per PC ===\n");

    uint8_t needle[8];
    memcpy(needle, &pc, 8);

    region_t *heap = calloc(MAX_REGIONS, sizeof(region_t));
    int n_heap = collect_heap_regions(g_pid, heap, MAX_REGIONS);

    uint64_t total_mb = 0;
    int ri;
    for (ri = 0; ri < n_heap; ri++)
        total_mb += heap[ri].end - heap[ri].start;
    fprintf(stderr, "Regioni heap: %d (%.0f MB)\n",
            n_heap, (double)total_mb / 1048576.0);

    uint8_t *scan_buf = malloc(SCAN_BUF);
    if (!scan_buf) { fprintf(stderr, "[!] malloc\n"); return 1; }

    hit_t hits[MAX_HITS];
    int n_hits = 0;
    int raw_hits = 0;
    int vtable_skipped = 0;
    int known_skipped = 0;
    uint64_t scanned = 0;

    for (ri = 0; ri < n_heap && n_hits < MAX_HITS; ri++) {
        uint64_t rstart = heap[ri].start;
        uint64_t rsize  = heap[ri].end - rstart;
        uint64_t off;

        for (off = 0; off < rsize && n_hits < MAX_HITS; ) {
            uint64_t chunk = rsize - off;
            if (chunk > SCAN_BUF) chunk = SCAN_BUF;
            if (!mem_read(rstart + off, scan_buf, chunk)) {
                off += chunk; continue;
            }
            uint64_t i;
            for (i = 0; i + 8 <= chunk && n_hits < MAX_HITS; i += 8) {
                if (memcmp(scan_buf + i, needle, 8) != 0) continue;
                raw_hits++;
                uint64_t ha = rstart + off + i;

                bool is_k = false;
                int ki;
                for (ki = 0; ki < n_known; ki++) {
                    int64_t diff = (int64_t)(ha - known[ki]);
                    if (diff >= 0 && diff < 0x400) { is_k = true; break; }
                }
                if (is_k) { known_skipped++; continue; }

                uint32_t back;
                uint64_t obj = 0;
                uint32_t obj_idx = 0;
                for (back = 8; back <= 0x600; back += 8) {
                    uint64_t base = ha - back;
                    if (is_uobj(base, mod_pages, n_mp)) {
                        r32(base + 0x0C, &obj_idx);
                        obj = base;
                        break;
                    }
                }

                if (obj == 0) {
                    if (is_uobj(ha, mod_pages, n_mp)) {
                        vtable_skipped++;
                        continue;
                    }
                }

                hits[n_hits].addr = ha;
                hits[n_hits].obj  = obj;
                hits[n_hits].pc_off = obj ? (uint32_t)(ha - obj) : 0;
                hits[n_hits].obj_idx = obj_idx;
                hits[n_hits].has_pos = false;
                n_hits++;
            }
            off += chunk;
            scanned += chunk;
        }
    }

    fprintf(stderr, "Scanned %.0f MB: %d raw, %d known, %d vtable-false, %d reali\n",
            (double)scanned / 1048576.0, raw_hits,
            known_skipped, vtable_skipped, n_hits);
    fprintf(g_det, "Scan: %.0f MB, %d raw, %d known, %d vtable-false, %d reali\n",
            (double)scanned / 1048576.0, raw_hits,
            known_skipped, vtable_skipped, n_hits);

    /* ---- Phase 3: analyze hits ---- */
    fprintf(stderr, "\n=== Phase 3: Analisi %d hit ===\n", n_hits);
    fprintf(g_det, "\n=== Phase 3: Analisi %d hit ===\n", n_hits);

    int pos_found = 0;
    int hi;
    for (hi = 0; hi < n_hits; hi++) {
        uint64_t obj = hits[hi].obj;
        fprintf(g_det, "\n--- Hit #%d: addr=0x%llx obj=0x%llx PC@+0x%x idx=%u ---\n",
                hi, (unsigned long long)hits[hi].addr,
                (unsigned long long)obj, hits[hi].pc_off, hits[hi].obj_idx);

        if (obj && hi < 20)
            hexdump_f(obj, 16);

        if (obj) {
            double best[3] = {0};
            if (probe_pos(obj, mod_pages, n_mp, best)) {
                hits[hi].has_pos = true;
                hits[hi].pos[0] = best[0];
                hits[hi].pos[1] = best[1];
                hits[hi].pos[2] = best[2];
                pos_found++;
                fprintf(stderr, "  #%d: obj=0x%llx PC@+0x%x pos=(%.0f,%.0f,%.0f)\n",
                        hi, (unsigned long long)obj, hits[hi].pc_off,
                        best[0], best[1], best[2]);
            } else {
                fprintf(stderr, "  #%d: obj=0x%llx PC@+0x%x (no pos)\n",
                        hi, (unsigned long long)obj, hits[hi].pc_off);
            }

            fprintf(g_det, "  Ptr fields:\n");
            uint32_t pf;
            for (pf = 0; pf + 8 <= 0x400; pf += 8) {
                uint64_t v = 0; rp(obj + pf, &v);
                if (!pp(v)) continue;
                if (in_module_page(v, mod_pages, n_mp)) continue;
                const char *mark = "";
                int ki2;
                for (ki2 = 0; ki2 < n_known; ki2++) {
                    if (v == known[ki2]) {
                        if (v == pc) mark = " <=PC";
                        else if (v == pcm) mark = " <=PCM";
                        else if (v == gs) mark = " <=GS";
                        else mark = " <=known";
                        break;
                    }
                }
                fprintf(g_det, "    +0x%03x = 0x%llx%s\n",
                        pf, (unsigned long long)v, mark);
            }
        } else {
            fprintf(stderr, "  #%d: addr=0x%llx (no UObject)\n",
                    hi, (unsigned long long)hits[hi].addr);
        }
    }

    fprintf(stderr, "Posizioni trovate: %d/%d\n", pos_found, n_hits);

    /* ---- Phase 4: PC field scan ---- */
    fprintf(stderr, "\n=== Phase 4: PC field scan 0x0..0xC00 ===\n");
    fprintf(g_det, "\n=== Phase 4: PC field scan ===\n");

    int pc_fields = 0;
    {
        uint32_t poff;
        for (poff = 0; poff + 8 <= 0xC00; poff += 8) {
            uint64_t cand = 0;
            rp(pc + poff, &cand);
            if (cand == 0 || !pp(cand) || cand == pc || cand == pcm)
                continue;
            if (in_module_page(cand, mod_pages, n_mp)) continue;
            if (!is_uobj(cand, mod_pages, n_mp)) continue;
            uint32_t idx = 0; r32(cand + 0x0C, &idx);
            fprintf(stderr, "  PC+0x%03x -> 0x%llx idx=%u\n",
                    poff, (unsigned long long)cand, idx);
            fprintf(g_det, "PC+0x%03x -> 0x%llx idx=%u\n",
                    poff, (unsigned long long)cand, idx);
            double best[3];
            if (probe_pos(cand, mod_pages, n_mp, best)) {
                fprintf(stderr, "    pos=(%.0f,%.0f,%.0f)\n",
                        best[0], best[1], best[2]);
            }
            pc_fields++;
        }
    }
    fprintf(stderr, "%d UObject nei campi PC\n", pc_fields);

    /* ---- Phase 5: diff (2 seconds) ---- */
    fprintf(stderr, "\n=== Phase 5: Diff (2 sec — MUOVITI!) ===\n");
    fprintf(g_det, "\n=== Phase 5: Diff ===\n");

    typedef struct { uint64_t addr; uint8_t d[0x400]; } snap_t;
    int max_snaps = n_hits * 4 + 20;
    snap_t *snaps = calloc(max_snaps, sizeof(snap_t));
    int n_snaps = 0;

    for (hi = 0; hi < n_hits && n_snaps < max_snaps - 5; hi++) {
        uint64_t base = hits[hi].obj ? hits[hi].obj : hits[hi].addr;
        snaps[n_snaps].addr = base;
        mem_read(base, snaps[n_snaps].d, 0x400);
        n_snaps++;

        if (!hits[hi].obj) continue;
        uint32_t rco;
        for (rco = 0x100; rco <= 0x1B0; rco += 0x10) {
            uint64_t rc = 0; rp(hits[hi].obj + rco, &rc);
            if (pp(rc) && !in_module_page(rc, mod_pages, n_mp)
                && n_snaps < max_snaps) {
                snaps[n_snaps].addr = rc;
                mem_read(rc, snaps[n_snaps].d, 0x400);
                n_snaps++;
            }
        }
    }

    {
        uint64_t pg = 0; rp(pc + 0x3d0, &pg);
        if (pp(pg) && n_snaps < max_snaps) {
            snaps[n_snaps].addr = pg;
            mem_read(pg, snaps[n_snaps].d, 0x400);
            n_snaps++;
            uint32_t rco;
            for (rco = 0x100; rco <= 0x1B0 && n_snaps < max_snaps; rco += 0x10) {
                uint64_t rc = 0; rp(pg + rco, &rc);
                if (pp(rc) && !in_module_page(rc, mod_pages, n_mp)) {
                    snaps[n_snaps].addr = rc;
                    mem_read(rc, snaps[n_snaps].d, 0x400);
                    n_snaps++;
                }
            }
        }
    }

    fprintf(stderr, "Snap1: %d oggetti, aspetto 2 sec...\n", n_snaps);
    sleep(2);

    int movers = 0;
    int si;
    for (si = 0; si < n_snaps; si++) {
        uint8_t d2[0x400];
        if (!mem_read(snaps[si].addr, d2, 0x400)) continue;

        int changes = 0, first_off = -1;
        int bi;
        for (bi = 0; bi < 0x400; bi++) {
            if (snaps[si].d[bi] != d2[bi]) {
                changes++;
                if (first_off < 0) first_off = bi;
            }
        }
        if (changes == 0) continue;

        movers++;
        fprintf(stderr, "  MOVED: 0x%llx changes=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr, changes, first_off);
        fprintf(g_det, "MOVED: 0x%llx changes=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr, changes, first_off);

        int ds = (first_off > 24 ? first_off - 24 : 0) & ~7;
        uint32_t doff;
        for (doff = ds; doff + 24 <= 0x400; doff += 8) {
            double d[3];
            if (!mem_read(snaps[si].addr + doff, d, 24)) continue;
            if (!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
            double m = sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
            int nz = (fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
            if (m > 100 && m < 2e7 && nz >= 2) {
                fprintf(stderr, "    +0x%x dbl (%.1f,%.1f,%.1f)\n",
                        doff, d[0], d[1], d[2]);
                fprintf(g_det, "  +0x%x dbl (%.1f,%.1f,%.1f)\n",
                        doff, d[0], d[1], d[2]);
            }
        }
    }

    fprintf(stderr, "\nDiff: %d/%d mossi\n", movers, n_snaps);

    /* ---- Phase 6: PCM scan ---- */
    fprintf(stderr, "\n=== Phase 6: Heap scan per PCM ===\n");
    fprintf(g_det, "\n=== Phase 6: PCM scan ===\n");

    int pcm_hits = 0;
    if (pcm != 0) {
        uint8_t needle2[8];
        memcpy(needle2, &pcm, 8);

        for (ri = 0; ri < n_heap && pcm_hits < 30; ri++) {
            uint64_t rstart = heap[ri].start;
            uint64_t rsize  = heap[ri].end - rstart;
            uint64_t off;
            for (off = 0; off < rsize && pcm_hits < 30; ) {
                uint64_t chunk = rsize - off;
                if (chunk > SCAN_BUF) chunk = SCAN_BUF;
                if (!mem_read(rstart + off, scan_buf, chunk)) {
                    off += chunk; continue;
                }
                uint64_t i;
                for (i = 0; i + 8 <= chunk && pcm_hits < 30; i += 8) {
                    if (memcmp(scan_buf + i, needle2, 8) != 0) continue;
                    uint64_t ha = rstart + off + i;
                    bool is_k = false;
                    int ki;
                    for (ki = 0; ki < n_known; ki++) {
                        int64_t diff = (int64_t)(ha - known[ki]);
                        if (diff >= 0 && diff < 0x400) { is_k = true; break; }
                    }
                    if (is_k) continue;

                    uint32_t back;
                    uint64_t obj2 = 0;
                    for (back = 8; back <= 0x600; back += 8) {
                        if (is_uobj(ha - back, mod_pages, n_mp)) {
                            obj2 = ha - back;
                            break;
                        }
                    }
                    uint32_t idx2 = 0;
                    if (obj2) r32(obj2 + 0x0C, &idx2);

                    fprintf(stderr, "  PCM hit: 0x%llx obj=0x%llx @+0x%x idx=%u\n",
                            (unsigned long long)ha,
                            (unsigned long long)obj2,
                            obj2 ? (uint32_t)(ha - obj2) : 0, idx2);
                    fprintf(g_det, "PCM hit: 0x%llx obj=0x%llx @+0x%x idx=%u\n",
                            (unsigned long long)ha,
                            (unsigned long long)obj2,
                            obj2 ? (uint32_t)(ha - obj2) : 0, idx2);

                    if (obj2) {
                        double best[3];
                        if (probe_pos(obj2, mod_pages, n_mp, best))
                            fprintf(stderr, "    pos=(%.0f,%.0f,%.0f)\n",
                                    best[0], best[1], best[2]);
                    }
                    pcm_hits++;
                }
                off += chunk;
            }
        }
    }
    fprintf(stderr, "PCM hits: %d\n", pcm_hits);

    /* ---- summary ---- */
    fprintf(stderr, "\n=============================\n");
    fprintf(stderr, "=== RISULTATO ===\n");
    fprintf(stderr, "Hit PC reali:       %d\n", n_hits);
    fprintf(stderr, "Falsi filtrati:     %d (vtable) + %d (known)\n",
            vtable_skipped, known_skipped);
    fprintf(stderr, "Posizioni trovate:  %d\n", pos_found);
    fprintf(stderr, "Movers (diff 2s):   %d\n", movers);
    fprintf(stderr, "PCM hits:           %d\n", pcm_hits);
    fprintf(stderr, "PC fields UObject:  %d\n", pc_fields);
    fprintf(stderr, "=============================\n");
    fprintf(stderr, "Dettagli: %s\n", DETAIL_PATH);
    fprintf(stderr, "Per mandare:\n");
    fprintf(stderr, "  cat %s\n", DETAIL_PATH);
    fprintf(stderr, "=============================\n");

    fprintf(g_det, "\n=== SUMMARY ===\n");
    fprintf(g_det, "PC hits: %d, pos: %d, movers: %d, pcm: %d, pc_fields: %d\n",
            n_hits, pos_found, movers, pcm_hits, pc_fields);

    fclose(g_det);
    free(scan_buf);
    free(heap);
    free(mod_pages);
    free(snaps);

    return 0;
}
