/*
 * ojbs heapscan — standalone heap scanner
 * Scansiona tutta la memoria heap del processo Fortnite per trovare
 * oggetti che riferiscono il PlayerController.
 * Usa process_vm_readv, stesso meccanismo del daemon.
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
#include <time.h>

/* ---- config ---- */
#define MODULE_NAME  "libUnreal.so"
#define GWORLD_RVA   0x19cec360
#define MAX_HITS     200
#define SCAN_BUF     (4 * 1024 * 1024)

/* ---- memory read ---- */
static pid_t g_pid;

static bool mem_read(uint64_t addr, void *buf, size_t len)
{
    struct iovec local  = { buf, len };
    struct iovec remote = { (void *)addr, len };
    ssize_t n = process_vm_readv(g_pid, &local, 1, &remote, 1, 0);
    return n == (ssize_t)len;
}

static bool mem_read_ptr(uint64_t addr, uint64_t *out)
{
    *out = 0;
    return mem_read(addr, out, 8);
}

static bool mem_read_u32(uint64_t addr, uint32_t *out)
{
    *out = 0;
    return mem_read(addr, out, 4);
}

static bool mem_read_f32(uint64_t addr, float *out)
{
    *out = 0;
    return mem_read(addr, out, 4);
}

static bool ptr_plausible(uint64_t p)
{
    return p > 0x100000ULL && p < 0x7fffffffffffULL;
}

/* ---- process finder ---- */
static pid_t find_pid(const char *name)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[128];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char cmd[256] = {0};
        fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        if (strstr(cmd, name)) {
            found = (pid_t)atoi(e->d_name);
            break;
        }
    }
    closedir(d);
    return found;
}

/* ---- module finder ---- */
static bool find_module(pid_t pid, const char *name,
                        uint64_t *base, uint64_t *size)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *f = fopen(path, "r");
    if (!f) return false;

    *base = 0;
    uint64_t end = 0;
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
    *size = end - *base;
    return true;
}

/* ---- memory region collector ---- */
typedef struct {
    uint64_t start;
    uint64_t end;
    bool is_lib;
} mem_region;

static int collect_regions(pid_t pid, mem_region *out, int max,
                           uint64_t mod_base, uint64_t mod_end)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    int n = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && n < max) {
        uint64_t lo, hi;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) < 3)
            continue;
        if (perms[0] != 'r') continue;
        if (hi - lo < 4096) continue;

        bool is_lib = (perms[2] == 'x')
            || (lo >= mod_base && hi <= mod_end);

        out[n].start = lo;
        out[n].end = hi;
        out[n].is_lib = is_lib;
        n++;
    }
    fclose(f);
    return n;
}

/* ---- UObject check ---- */
static bool looks_like_uobject(uint64_t addr, uint64_t mod_base,
                                uint64_t mod_end)
{
    uint64_t vt = 0;
    if (!mem_read_ptr(addr, &vt)) return false;
    if (vt < mod_base || vt >= mod_end) return false;
    uint32_t idx = 0;
    mem_read_u32(addr + 0x0C, &idx);
    return idx > 0 && idx < 10000000;
}

/* ---- hit record ---- */
typedef struct {
    uint64_t addr;      /* address where PC was found */
    uint64_t obj_base;  /* UObject start (0 if not found) */
    uint32_t pc_off;    /* offset of PC ref within object */
    uint32_t obj_idx;   /* UObject index */
} hit_t;

/* ---- position probe ---- */
static void probe_positions(uint64_t obj, uint64_t mod_base,
                            uint64_t mod_end)
{
    static const uint32_t rc_offs[] = {
        0x100, 0x110, 0x120, 0x130, 0x140, 0x150,
        0x160, 0x168, 0x180, 0x198, 0x1A0, 0x1B0
    };
    static const uint32_t pos_offs[] = {
        0x0F0, 0x100, 0x110, 0x120, 0x130, 0x140,
        0x150, 0x160, 0x170, 0x1D0, 0x1E0, 0x200
    };

    int ri, pi;
    for (ri = 0; ri < (int)(sizeof(rc_offs)/sizeof(rc_offs[0])); ri++) {
        uint64_t rc = 0;
        mem_read_ptr(obj + rc_offs[ri], &rc);
        if (!ptr_plausible(rc)) continue;
        /* skip vtables */
        if (rc >= mod_base && rc < mod_end) continue;

        for (pi = 0; pi < (int)(sizeof(pos_offs)/sizeof(pos_offs[0])); pi++) {
            /* doubles */
            double d[3];
            if (mem_read(rc + pos_offs[pi], d, 24)) {
                if (isfinite(d[0]) && isfinite(d[1]) && isfinite(d[2])) {
                    double m = sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
                    int nz = (fabs(d[0]) > 1) + (fabs(d[1]) > 1)
                           + (fabs(d[2]) > 1);
                    if (m > 100 && m < 2e7 && nz >= 2) {
                        fprintf(stderr,
                            "  POS RC+0x%x dbl@+0x%x: (%.1f, %.1f, %.1f)"
                            " mag=%.0f\n",
                            rc_offs[ri], pos_offs[pi],
                            d[0], d[1], d[2], m);
                    }
                }
            }
            /* floats */
            float f[3];
            if (mem_read(rc + pos_offs[pi], f, 12)) {
                if (isfinite(f[0]) && isfinite(f[1]) && isfinite(f[2])) {
                    double m = sqrt((double)f[0]*f[0] + (double)f[1]*f[1]
                                  + (double)f[2]*f[2]);
                    int nz = (fabsf(f[0]) > 1) + (fabsf(f[1]) > 1)
                           + (fabsf(f[2]) > 1);
                    if (m > 100 && m < 2e7 && nz >= 2) {
                        fprintf(stderr,
                            "  POS RC+0x%x flt@+0x%x: (%.1f, %.1f, %.1f)"
                            " mag=%.0f\n",
                            rc_offs[ri], pos_offs[pi],
                            f[0], f[1], f[2], m);
                    }
                }
            }
        }
    }
}

/* ---- hex dump ---- */
static void hexdump(uint64_t addr, int rows)
{
    int r;
    for (r = 0; r < rows; r++) {
        uint8_t buf[32];
        uint32_t off = r * 32;
        if (!mem_read(addr + off, buf, 32)) {
            fprintf(stderr, "  +%03x: (unreadable)\n", off);
            continue;
        }
        fprintf(stderr, "  +%03x: ", off);
        int i;
        for (i = 0; i < 32; i++) {
            fprintf(stderr, "%02x", buf[i]);
            if (i % 8 == 7) fprintf(stderr, " ");
        }
        fprintf(stderr, "\n");
    }
}

/* ---- main ---- */
int main(void)
{
    fprintf(stderr, "=== ojbs heap scanner ===\n");

    /* find process */
    g_pid = find_pid("com.epicgames.fortnite");
    if (g_pid == 0) {
        fprintf(stderr, "[!] Fortnite non trovato — aprilo prima\n");
        return 1;
    }
    fprintf(stderr, "[*] PID: %d\n", g_pid);

    /* find module */
    uint64_t mod_base = 0, mod_size = 0;
    if (!find_module(g_pid, MODULE_NAME, &mod_base, &mod_size)) {
        fprintf(stderr, "[!] %s non trovato\n", MODULE_NAME);
        return 1;
    }
    uint64_t mod_end = mod_base + mod_size;
    fprintf(stderr, "[*] %s base=0x%llx size=0x%llx\n",
            MODULE_NAME,
            (unsigned long long)mod_base,
            (unsigned long long)mod_size);

    /* chain walk */
    fprintf(stderr, "\n=== Phase 1: Chain ===\n");

    uint64_t world = 0;
    mem_read_ptr(mod_base + GWORLD_RVA, &world);
    fprintf(stderr, "GWorld = 0x%llx\n", (unsigned long long)world);
    if (world == 0) {
        fprintf(stderr, "[!] GWorld NULL — devi essere in partita\n");
        return 1;
    }

    uint64_t gi = 0;
    mem_read_ptr(world + 0x170, &gi);
    fprintf(stderr, "GI = 0x%llx\n", (unsigned long long)gi);

    uint64_t lp_data = 0;
    uint32_t lp_num = 0;
    mem_read_ptr(gi + 0x168, &lp_data);
    mem_read_u32(gi + 0x170, &lp_num);

    uint64_t lp0 = 0;
    mem_read_ptr(lp_data, &lp0);
    fprintf(stderr, "LP[0] = 0x%llx\n", (unsigned long long)lp0);

    uint64_t pc = 0;
    mem_read_ptr(lp0 + 0x20, &pc);
    fprintf(stderr, "PC (LP+0x20) = 0x%llx\n", (unsigned long long)pc);

    /* validate — PCM at +0x338 with FOV */
    uint64_t pcm = 0;
    mem_read_ptr(pc + 0x338, &pcm);
    if (pcm != 0 && ptr_plausible(pcm)) {
        float fov = 0;
        mem_read_f32(pcm + 0x15B0, &fov);
        if (fov < 30 || fov > 150) pcm = 0;
    } else {
        pcm = 0;
    }

    if (pcm == 0) {
        fprintf(stderr, "[*] PCM non valido a PC+0x338, cerco...\n");
        uint32_t o;
        for (o = 0; o <= 0x400; o += 8) {
            uint64_t c = 0;
            mem_read_ptr(lp0 + o, &c);
            if (!ptr_plausible(c)) continue;
            uint64_t t = 0;
            mem_read_ptr(c + 0x338, &t);
            if (!ptr_plausible(t)) continue;
            float fov = 0;
            mem_read_f32(t + 0x15B0, &fov);
            if (fov > 30 && fov < 150) {
                pc = c;
                pcm = t;
                fprintf(stderr, "PC trovato a LP+0x%x = 0x%llx"
                        " PCM=0x%llx fov=%.1f\n",
                        o, (unsigned long long)pc,
                        (unsigned long long)pcm, fov);
                break;
            }
        }
    }
    fprintf(stderr, "PCM = 0x%llx\n", (unsigned long long)pcm);

    uint64_t pawn_h = 0;
    mem_read_ptr(pc + 0x80, &pawn_h);
    fprintf(stderr, "Pawn handle = 0x%llx\n", (unsigned long long)pawn_h);

    uint64_t gs = 0;
    mem_read_ptr(world + 0x270, &gs);
    fprintf(stderr, "GS = 0x%llx\n", (unsigned long long)gs);

    /* collect known addresses */
    uint64_t known[128];
    int n_known = 0;
    known[n_known++] = world;
    known[n_known++] = gi;
    known[n_known++] = lp0;
    known[n_known++] = pc;
    if (pcm) known[n_known++] = pcm;
    if (gs) known[n_known++] = gs;

    /* PlayerStates */
    uint64_t pa_data = 0;
    uint32_t pa_num = 0;
    if (gs) {
        mem_read_ptr(gs + 0x138, &pa_data);
        mem_read_u32(gs + 0x140, &pa_num);
        fprintf(stderr, "PA: data=0x%llx num=%u\n",
                (unsigned long long)pa_data, pa_num);
        uint32_t pi;
        for (pi = 0; pi < pa_num && pi < 60 && n_known < 120; pi++) {
            uint64_t ps = 0;
            mem_read_ptr(pa_data + (uint64_t)pi * 8, &ps);
            if (ptr_plausible(ps)) known[n_known++] = ps;
        }
    }

    /* ---- Phase 2: heap scan ---- */
    fprintf(stderr, "\n=== Phase 2: Heap scan per PC 0x%llx ===\n",
            (unsigned long long)pc);

    uint8_t needle[8];
    memcpy(needle, &pc, 8);

    /* collect memory regions */
    mem_region *regions = calloc(8192, sizeof(mem_region));
    int n_regions = collect_regions(g_pid, regions, 8192,
                                   mod_base, mod_end);

    uint64_t total_bytes = 0;
    int heap_count = 0;
    int ri;
    for (ri = 0; ri < n_regions; ri++) {
        if (!regions[ri].is_lib) {
            total_bytes += regions[ri].end - regions[ri].start;
            heap_count++;
        }
    }
    fprintf(stderr, "Regions: %d totali, %d heap (%.0f MB)\n",
            n_regions, heap_count, (double)total_bytes / 1048576.0);

    uint8_t *scan_buf = malloc(SCAN_BUF);
    if (!scan_buf) {
        fprintf(stderr, "[!] malloc fallito\n");
        free(regions);
        return 1;
    }

    hit_t hits[MAX_HITS];
    int n_hits = 0;
    uint64_t scanned = 0;

    for (ri = 0; ri < n_regions && n_hits < MAX_HITS; ri++) {
        if (regions[ri].is_lib) continue;

        uint64_t rstart = regions[ri].start;
        uint64_t rsize = regions[ri].end - rstart;
        uint64_t off;

        for (off = 0; off < rsize && n_hits < MAX_HITS; ) {
            uint64_t chunk = rsize - off;
            if (chunk > SCAN_BUF) chunk = SCAN_BUF;

            if (!mem_read(rstart + off, scan_buf, chunk)) {
                off += chunk;
                continue;
            }

            uint64_t i;
            for (i = 0; i + 8 <= chunk && n_hits < MAX_HITS; i += 8) {
                if (memcmp(scan_buf + i, needle, 8) == 0) {
                    uint64_t hit_addr = rstart + off + i;

                    /* skip if inside a known object */
                    bool is_known = false;
                    int ki;
                    for (ki = 0; ki < n_known; ki++) {
                        int64_t diff = (int64_t)(hit_addr - known[ki]);
                        if (diff >= 0 && diff < 0x2000) {
                            is_known = true;
                            break;
                        }
                    }
                    if (is_known) continue;

                    hits[n_hits].addr = hit_addr;
                    hits[n_hits].obj_base = 0;
                    hits[n_hits].pc_off = 0;
                    hits[n_hits].obj_idx = 0;
                    n_hits++;
                }
            }

            off += chunk;
            scanned += chunk;
        }

        if (scanned > 0 && (scanned % (256 * 1048576)) < SCAN_BUF) {
            fprintf(stderr, "  scanned %.0f MB...\n",
                    (double)scanned / 1048576.0);
        }
    }

    fprintf(stderr, "Scan completo: %.0f MB, %d hit sconosciuti\n",
            (double)scanned / 1048576.0, n_hits);

    /* ---- Phase 3: analyze hits ---- */
    fprintf(stderr, "\n=== Phase 3: Analisi %d hit ===\n", n_hits);

    int hi;
    for (hi = 0; hi < n_hits; hi++) {
        uint64_t addr = hits[hi].addr;
        fprintf(stderr, "\n--- Hit #%d: 0x%llx ---\n",
                hi, (unsigned long long)addr);

        /* scan backward for UObject vtable */
        uint32_t back;
        for (back = 0; back <= 0x600; back += 8) {
            uint64_t base = addr - back;
            if (looks_like_uobject(base, mod_base, mod_end)) {
                uint32_t idx = 0;
                mem_read_u32(base + 0x0C, &idx);
                hits[hi].obj_base = base;
                hits[hi].pc_off = back;
                hits[hi].obj_idx = idx;
                fprintf(stderr, "  UObject: 0x%llx (PC at +0x%x, idx=%u)\n",
                        (unsigned long long)base, back, idx);

                /* hex dump 0x200 bytes */
                hexdump(base, 16);

                /* probe positions */
                probe_positions(base, mod_base, mod_end);

                /* inline position scan */
                uint32_t ioff;
                for (ioff = 0x80; ioff + 24 <= 0x600; ioff += 8) {
                    double d[3];
                    if (!mem_read(base + ioff, d, 24)) continue;
                    if (!isfinite(d[0]) || !isfinite(d[1])
                        || !isfinite(d[2])) continue;
                    double m = sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
                    int nz = (fabs(d[0]) > 1) + (fabs(d[1]) > 1)
                           + (fabs(d[2]) > 1);
                    if (m > 100 && m < 2e7 && nz >= 2) {
                        fprintf(stderr,
                            "  INLINE +0x%x dbl: (%.1f, %.1f, %.1f)"
                            " mag=%.0f\n",
                            ioff, d[0], d[1], d[2], m);
                    }
                }

                /* pointer fields */
                fprintf(stderr, "  Ptr fields:\n");
                uint32_t pf;
                for (pf = 0; pf + 8 <= 0x400; pf += 8) {
                    uint64_t v = 0;
                    mem_read_ptr(base + pf, &v);
                    if (!ptr_plausible(v)) continue;
                    if (v >= mod_base && v < mod_end) continue;
                    /* mark if it's a known object */
                    const char *mark = "";
                    int ki2;
                    for (ki2 = 0; ki2 < n_known; ki2++) {
                        if (v == known[ki2]) {
                            if (v == pc) mark = " <=PC";
                            else if (v == pcm) mark = " <=PCM";
                            else if (v == gs) mark = " <=GS";
                            else if (v == world) mark = " <=World";
                            else mark = " <=known";
                            break;
                        }
                    }
                    fprintf(stderr, "    +0x%03x = 0x%llx%s\n",
                            pf, (unsigned long long)v, mark);
                }
                break;
            }
        }

        if (hits[hi].obj_base == 0) {
            fprintf(stderr, "  (no UObject trovato entro 0x600 indietro)\n");
        }
    }

    /* ---- Phase 4: PC field scan 0x0..0xC00 ---- */
    fprintf(stderr, "\n=== Phase 4: PC field scan 0x0..0xC00 ===\n");
    {
        uint32_t poff;
        for (poff = 0; poff + 8 <= 0xC00; poff += 8) {
            uint64_t cand = 0;
            mem_read_ptr(pc + poff, &cand);
            if (cand == 0 || !ptr_plausible(cand)) continue;
            if (cand == pc || cand == pcm) continue;
            if (cand >= mod_base && cand < mod_end) continue;
            if (!looks_like_uobject(cand, mod_base, mod_end)) continue;

            uint32_t idx = 0;
            mem_read_u32(cand + 0x0C, &idx);
            fprintf(stderr, "PC+0x%03x -> 0x%llx idx=%u\n",
                    poff, (unsigned long long)cand, idx);
            probe_positions(cand, mod_base, mod_end);
        }
    }

    /* ---- Phase 5: diff (2 seconds) ---- */
    fprintf(stderr, "\n=== Phase 5: Diff (2 sec — MUOVITI!) ===\n");

    typedef struct { uint64_t addr; uint8_t data[0x400]; } snap_t;
    snap_t *snaps = calloc(n_hits + 10, sizeof(snap_t));
    int n_snaps = 0;

    /* snapshot all hit objects */
    for (hi = 0; hi < n_hits; hi++) {
        if (hits[hi].obj_base == 0) continue;
        snaps[n_snaps].addr = hits[hi].obj_base;
        mem_read(hits[hi].obj_base, snaps[n_snaps].data, 0x400);
        n_snaps++;

        /* also snapshot RCs */
        uint32_t rco;
        for (rco = 0x100; rco <= 0x1B0; rco += 0x10) {
            uint64_t rc = 0;
            mem_read_ptr(hits[hi].obj_base + rco, &rc);
            if (ptr_plausible(rc) && n_snaps < n_hits + 9) {
                snaps[n_snaps].addr = rc;
                mem_read(rc, snaps[n_snaps].data, 0x400);
                n_snaps++;
            }
        }
    }

    /* snapshot PC+0x3d0 object + its RCs */
    {
        uint64_t pg = 0;
        mem_read_ptr(pc + 0x3d0, &pg);
        if (ptr_plausible(pg) && n_snaps < n_hits + 9) {
            snaps[n_snaps].addr = pg;
            mem_read(pg, snaps[n_snaps].data, 0x400);
            n_snaps++;
            uint32_t rco;
            for (rco = 0x100; rco <= 0x1B0; rco += 0x10) {
                uint64_t rc = 0;
                mem_read_ptr(pg + rco, &rc);
                if (ptr_plausible(rc) && n_snaps < n_hits + 9) {
                    snaps[n_snaps].addr = rc;
                    mem_read(rc, snaps[n_snaps].data, 0x400);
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
        uint8_t data2[0x400];
        if (!mem_read(snaps[si].addr, data2, 0x400)) continue;

        int changes = 0;
        int first_off = -1;
        int bi;
        for (bi = 0; bi < 0x400; bi++) {
            if (snaps[si].data[bi] != data2[bi]) {
                changes++;
                if (first_off < 0) first_off = bi;
            }
        }

        if (changes > 0) {
            movers++;
            fprintf(stderr, "  MOVED: 0x%llx changes=%d first=+0x%x\n",
                    (unsigned long long)snaps[si].addr, changes, first_off);

            /* read position at changing region */
            int d_start = first_off > 24 ? first_off - 24 : 0;
            d_start &= ~7;
            uint32_t doff;
            for (doff = d_start; doff + 24 <= 0x400; doff += 8) {
                double d[3];
                if (!mem_read(snaps[si].addr + doff, d, 24)) continue;
                if (!isfinite(d[0]) || !isfinite(d[1])
                    || !isfinite(d[2])) continue;
                double m = sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
                int nz = (fabs(d[0]) > 1) + (fabs(d[1]) > 1)
                       + (fabs(d[2]) > 1);
                if (m > 100 && m < 2e7 && nz >= 2) {
                    fprintf(stderr, "    +0x%x dbl (%.1f, %.1f, %.1f)"
                            " mag=%.0f\n",
                            doff, d[0], d[1], d[2], m);
                }
            }
        }
    }

    fprintf(stderr, "\nDiff: %d/%d mossi\n", movers, n_snaps);

    /* ---- Phase 6: also scan for PCM address ---- */
    fprintf(stderr, "\n=== Phase 6: Heap scan per PCM 0x%llx ===\n",
            (unsigned long long)pcm);

    if (pcm != 0) {
        uint8_t needle2[8];
        memcpy(needle2, &pcm, 8);
        int pcm_hits = 0;

        for (ri = 0; ri < n_regions && pcm_hits < 20; ri++) {
            if (regions[ri].is_lib) continue;
            uint64_t rstart = regions[ri].start;
            uint64_t rsize = regions[ri].end - rstart;
            uint64_t off;

            for (off = 0; off < rsize && pcm_hits < 20; ) {
                uint64_t chunk = rsize - off;
                if (chunk > SCAN_BUF) chunk = SCAN_BUF;

                if (!mem_read(rstart + off, scan_buf, chunk)) {
                    off += chunk;
                    continue;
                }

                uint64_t i;
                for (i = 0; i + 8 <= chunk && pcm_hits < 20; i += 8) {
                    if (memcmp(scan_buf + i, needle2, 8) == 0) {
                        uint64_t ha = rstart + off + i;
                        bool is_k = false;
                        int ki;
                        for (ki = 0; ki < n_known; ki++) {
                            int64_t diff = (int64_t)(ha - known[ki]);
                            if (diff >= 0 && diff < 0x2000) {
                                is_k = true;
                                break;
                            }
                        }
                        if (!is_k) {
                            fprintf(stderr, "PCM hit: 0x%llx\n",
                                    (unsigned long long)ha);
                            /* find object */
                            uint32_t back;
                            for (back = 0; back <= 0x600; back += 8) {
                                uint64_t base = ha - back;
                                if (looks_like_uobject(base, mod_base,
                                                       mod_end)) {
                                    uint32_t idx = 0;
                                    mem_read_u32(base + 0x0C, &idx);
                                    fprintf(stderr,
                                        "  UObj: 0x%llx PCM at +0x%x"
                                        " idx=%u\n",
                                        (unsigned long long)base,
                                        back, idx);
                                    probe_positions(base, mod_base,
                                                    mod_end);
                                    break;
                                }
                            }
                            pcm_hits++;
                        }
                    }
                }
                off += chunk;
            }
        }
        fprintf(stderr, "PCM scan: %d hit sconosciuti\n", pcm_hits);
    }

    free(scan_buf);
    free(regions);
    free(snaps);

    fprintf(stderr, "\n=== Scan completo ===\n");
    return 0;
}
