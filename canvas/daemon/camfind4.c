/*
 * camfind4 — PCM vtable scanner + live probe
 *
 * Our known PCM (from chain walk) might be a CDO (Class Default Object),
 * not the live runtime instance. This tool:
 *   1. Walks the chain to get the PCM pointer
 *   2. Reads its vtable (first 8 bytes)
 *   3. Scans ALL readable memory for objects with the same vtable
 *   4. For each match, reads FOV at +0x15B0 and probes 4KB live
 *   5. Reports which copies have changing data (= live instance)
 *
 * Build:
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 camfind4.c -lm -o build/camfind4
 *
 * Run (IN MATCH, not lobby):
 *   su -c "/data/local/tmp/ojbs/camfind4"
 */

#define _GNU_SOURCE
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/uio.h>
#include <unistd.h>

#define PACKAGE   "com.epicgames.fortnite"
#define MODULE    "libUnreal.so"
#define CHUNK     (64 * 1024)
#define MAX_MATCH 50
#define PROBE_SZ  0x2000       /* 8KB per object probe */
#define OFF_GI    0x170
#define OFF_LP    0x168
#define OFF_PC    0x20
#define OFF_PCM   0x338
#define OFF_FOV   0x15B0
#define GWORLD_RVA 0x19cec360ULL

static volatile int g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }

static pid_t find_pid(void)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[256];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        char cmd[256] = {0};
        size_t nr = fread(cmd, 1, 255, fp);
        fclose(fp);
        if (nr > 0 && strstr(cmd, PACKAGE)) {
            pid_t pid = (pid_t)atoi(e->d_name);
            closedir(d);
            return pid;
        }
    }
    closedir(d);
    return 0;
}

static int pvm_read(pid_t pid, uint64_t addr, void *buf, size_t len)
{
    struct iovec local  = { .iov_base = buf,                     .iov_len = len };
    struct iovec remote = { .iov_base = (void *)(uintptr_t)addr, .iov_len = len };
    ssize_t got = process_vm_readv(pid, &local, 1, &remote, 1, 0);
    return got == (ssize_t)len;
}

static uint64_t find_module(pid_t pid, const char *name, uint64_t *out_size)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;

    uint64_t base = 0, end_max = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        if (!strstr(line, name)) continue;
        uint64_t s, e;
        if (sscanf(line, "%lx-%lx", &s, &e) < 2) continue;
        if (base == 0 || s < base) base = s;
        if (e > end_max) end_max = e;
    }
    fclose(fp);
    if (out_size && base) *out_size = end_max - base;
    return base;
}

typedef struct {
    uint64_t addr;      /* address of the vtable match (= object start) */
    float    fov;       /* value at +OFF_FOV */
    int      fov_ok;    /* 1 if FOV ≈ 79.49 */
} match_t;

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "\n=== camfind4 — PCM vtable scanner ===\n\n");

    pid_t pid = find_pid();
    if (!pid) { fprintf(stderr, "Fortnite non trovato!\n"); return 1; }
    fprintf(stderr, "PID %d\n", pid);

    uint64_t mod_size = 0;
    uint64_t base = find_module(pid, MODULE, &mod_size);
    if (!base) { fprintf(stderr, "libUnreal.so non trovato!\n"); return 1; }
    fprintf(stderr, "libUnreal.so: 0x%llX (size %llu MB)\n",
            (unsigned long long)base, (unsigned long long)(mod_size / (1024*1024)));

    fprintf(stderr, "\nIMPORTANTE: devi essere GIA' IN PARTITA!\n");
    fprintf(stderr, "Lo scan parte tra 5 secondi...\n\n");
    sleep(5);

    /* walk chain to PCM */
    uint64_t gw, gi, lp_arr, lp0, pc, pcm;
    if (!pvm_read(pid, base + GWORLD_RVA, &gw, 8) || !gw) {
        fprintf(stderr, "GWorld read fail\n"); return 1;
    }
    if (!pvm_read(pid, gw + OFF_GI, &gi, 8) || !gi) {
        fprintf(stderr, "GameInstance read fail\n"); return 1;
    }
    if (!pvm_read(pid, gi + OFF_LP, &lp_arr, 8) || !lp_arr) {
        fprintf(stderr, "LocalPlayers read fail\n"); return 1;
    }
    if (!pvm_read(pid, lp_arr, &lp0, 8) || !lp0) {
        fprintf(stderr, "LP[0] read fail\n"); return 1;
    }
    if (!pvm_read(pid, lp0 + OFF_PC, &pc, 8) || !pc) {
        fprintf(stderr, "PlayerController read fail\n"); return 1;
    }
    if (!pvm_read(pid, pc + OFF_PCM, &pcm, 8) || !pcm) {
        fprintf(stderr, "PCM read fail\n"); return 1;
    }

    fprintf(stderr, "Chain: GW=0x%llX GI=0x%llX PC=0x%llX PCM=0x%llX\n",
            (unsigned long long)gw, (unsigned long long)gi,
            (unsigned long long)pc, (unsigned long long)pcm);

    /* read FOV to verify */
    float fov_check = 0;
    pvm_read(pid, pcm + OFF_FOV, &fov_check, 4);
    fprintf(stderr, "Known PCM FOV: %.4f (expect ~79.49)\n", fov_check);

    /* read vtable from PCM */
    uint64_t vtable = 0;
    if (!pvm_read(pid, pcm, &vtable, 8) || !vtable) {
        fprintf(stderr, "vtable read fail\n"); return 1;
    }
    fprintf(stderr, "PCM vtable: 0x%llX\n", (unsigned long long)vtable);

    /* sanity: vtable should point inside libUnreal.so */
    if (vtable >= base && vtable < base + mod_size) {
        fprintf(stderr, "  -> inside libUnreal.so (+0x%llX) OK\n",
                (unsigned long long)(vtable - base));
    } else {
        fprintf(stderr, "  -> OUTSIDE libUnreal.so range, unusual but continuing\n");
    }

    /* scan ALL readable memory for 8-byte aligned vtable matches */
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", (int)pid);
    FILE *maps = fopen(maps_path, "r");
    if (!maps) { fprintf(stderr, "can't open maps\n"); return 1; }

    uint8_t *buf = malloc(CHUNK);
    if (!buf) { fprintf(stderr, "malloc fail\n"); return 1; }

    match_t matches[MAX_MATCH];
    int nmatch = 0;
    uint64_t total_scanned = 0;
    int regions = 0;
    char line[512];

    fprintf(stderr, "\nScanno TUTTA la memoria per vtable 0x%llX...\n",
            (unsigned long long)vtable);

    while (fgets(line, sizeof(line), maps) && g_run && nmatch < MAX_MATCH) {
        uint64_t start, end;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) < 3) continue;
        if (perms[0] != 'r') continue;

        uint64_t size = end - start;
        if (size < 8) continue;

        if (strstr(line, "[vvar") || strstr(line, "[vsyscall") ||
            strstr(line, "[vdso"))
            continue;

        regions++;

        for (uint64_t off = 0; off < size && g_run && nmatch < MAX_MATCH; off += CHUNK) {
            uint64_t raddr = start + off;
            uint32_t rlen = CHUNK;
            if (raddr + rlen > end) rlen = (uint32_t)(end - raddr);
            if (rlen < 8) break;

            if (!pvm_read(pid, raddr, buf, rlen)) continue;
            total_scanned += rlen;

            for (uint32_t i = 0; i + 8 <= rlen; i += 8) {
                uint64_t val;
                memcpy(&val, buf + i, 8);
                if (val != vtable) continue;

                uint64_t obj_addr = raddr + i;

                /* skip our known PCM */
                if (obj_addr == pcm) continue;

                /* read FOV at +OFF_FOV from this candidate */
                float obj_fov = 0;
                int fov_ok = 0;
                if (OFF_FOV + 4 <= 0x100000) {  /* sanity limit */
                    pvm_read(pid, obj_addr + OFF_FOV, &obj_fov, 4);
                    fov_ok = (obj_fov > 79.0f && obj_fov < 80.0f);
                }

                matches[nmatch].addr = obj_addr;
                matches[nmatch].fov = obj_fov;
                matches[nmatch].fov_ok = fov_ok;
                nmatch++;

                fprintf(stderr, "  MATCH #%d: 0x%llX  FOV=%.4f %s\n",
                        nmatch, (unsigned long long)obj_addr,
                        obj_fov, fov_ok ? "<-- FOV MATCH!" : "");
            }
        }

        if (regions % 500 == 0)
            fprintf(stderr, "  ... %d regioni, %llu MB, %d matches\n",
                    regions,
                    (unsigned long long)(total_scanned / (1024*1024)),
                    nmatch);
    }
    fclose(maps);

    fprintf(stderr, "\nScan completo: %d regioni, %llu MB, %d vtable matches\n",
            regions, (unsigned long long)(total_scanned / (1024*1024)), nmatch);

    if (nmatch == 0) {
        fprintf(stderr, "\nNessun altro oggetto con vtable PCM trovato.\n");
        fprintf(stderr, "Il nostro PCM e' l'UNICA istanza — NON e' un CDO.\n");
        fprintf(stderr, "La rotation non e' nel PCM su questa build.\n");
        fprintf(stderr, "Prossimo passo: touch input tracking.\n");
        free(buf);
        return 0;
    }

    /* also probe our known PCM for reference */
    fprintf(stderr, "\n--- Probing known PCM + %d matches ---\n", nmatch);
    fprintf(stderr, "NON TOCCARE per 3 secondi...\n");
    sleep(3);

    /* snapshot A: known PCM + all matches */
    int total_probes = nmatch + 1;  /* +1 for known PCM */
    uint8_t *snap_a = calloc(total_probes, PROBE_SZ);
    uint8_t *snap_b = calloc(total_probes, PROBE_SZ);
    if (!snap_a || !snap_b) {
        fprintf(stderr, "malloc fail\n");
        free(buf); free(snap_a); free(snap_b);
        return 1;
    }

    /* read known PCM as probe 0 */
    pvm_read(pid, pcm, snap_a, PROBE_SZ);
    for (int i = 0; i < nmatch; i++)
        pvm_read(pid, matches[i].addr, snap_a + (i + 1) * PROBE_SZ, PROBE_SZ);

    fprintf(stderr, "\n============================================\n");
    fprintf(stderr, "  GIRA LA CAMERA TANTO! Hai 8 secondi!\n");
    fprintf(stderr, "============================================\n\n");
    sleep(8);

    /* snapshot B */
    pvm_read(pid, pcm, snap_b, PROBE_SZ);
    for (int i = 0; i < nmatch; i++)
        pvm_read(pid, matches[i].addr, snap_b + (i + 1) * PROBE_SZ, PROBE_SZ);

    /* compare known PCM */
    {
        int changed = 0;
        for (int b = 0; b < PROBE_SZ; b++)
            if (snap_a[b] != snap_b[b]) changed++;

        fprintf(stderr, "Known PCM (0x%llX): %d / %d bytes changed\n",
                (unsigned long long)pcm, changed, PROBE_SZ);

        if (changed > 0) {
            fprintf(stderr, "  !!! PCM HA DATI LIVE! Dump dei cambiamenti:\n");
            for (int off = 0; off < PROBE_SZ; off += 8) {
                if (memcmp(snap_a + off, snap_b + off, 8) == 0) continue;
                double da, db;
                memcpy(&da, snap_a + off, 8);
                memcpy(&db, snap_b + off, 8);
                float fa, fb;
                memcpy(&fa, snap_a + off, 4);
                memcpy(&fb, snap_b + off, 4);
                fprintf(stderr, "    +0x%04X: d[%.4f -> %.4f]  f[%.4f -> %.4f]\n",
                        off, da, db, fa, fb);
            }
        }
    }

    /* compare each match */
    int live_count = 0;
    for (int i = 0; i < nmatch; i++) {
        uint8_t *sa = snap_a + (i + 1) * PROBE_SZ;
        uint8_t *sb = snap_b + (i + 1) * PROBE_SZ;

        int changed = 0;
        for (int b = 0; b < PROBE_SZ; b++)
            if (sa[b] != sb[b]) changed++;

        fprintf(stderr, "\nMatch #%d (0x%llX, FOV=%.4f): %d / %d bytes changed",
                i + 1, (unsigned long long)matches[i].addr,
                matches[i].fov, changed, PROBE_SZ);

        if (changed == 0) {
            fprintf(stderr, " — STATIC\n");
            continue;
        }

        live_count++;
        fprintf(stderr, " — LIVE!\n");

        /* dump all changed 8-byte slots */
        int shown = 0;
        for (int off = 0; off < PROBE_SZ && shown < 60; off += 8) {
            if (memcmp(sa + off, sb + off, 8) == 0) continue;

            double da, db;
            memcpy(&da, sa + off, 8);
            memcpy(&db, sb + off, 8);
            float fa, fb;
            memcpy(&fa, sa + off, 4);
            memcpy(&fb, sb + off, 4);

            char mark = ' ';
            /* flag plausible rotation doubles [-360, 360] */
            if (fabs(da) < 360.0 && fabs(db) < 360.0 &&
                fabs(da) > 0.001 && fabs(db) > 0.001)
                mark = 'R';
            /* flag plausible rotation floats [-360, 360] */
            else if (fabs(fa) < 360.0 && fabs(fb) < 360.0 &&
                     fabs(fa) > 0.001 && fabs(fb) > 0.001)
                mark = 'r';
            /* flag plausible position doubles [large values] */
            else if (fabs(da) > 100.0 && fabs(da) < 1e8 &&
                     fabs(db) > 100.0 && fabs(db) < 1e8)
                mark = 'P';

            fprintf(stderr, "  %c +0x%04X: d[%14.4f -> %14.4f]  f[%12.4f -> %12.4f]\n",
                    mark, off, da, db, fa, fb);
            shown++;
        }

        if (shown >= 60)
            fprintf(stderr, "  ... (troncato, troppi cambiamenti)\n");
    }

    fprintf(stderr, "\n=== Risultato: %d live su %d matches ===\n",
            live_count, nmatch);

    if (live_count > 0) {
        fprintf(stderr, "\nGuarda le righe con 'R' (rotation doubles) e 'P' (position).\n");
        fprintf(stderr, "Se trovi 3 doubles consecutive in [-360,360] che cambiano,\n");
        fprintf(stderr, "quella e' la rotation!\n");
    } else {
        fprintf(stderr, "\nTutti i match sono statici (CDO o template).\n");
        fprintf(stderr, "La rotation NON e' nel PCM su questa build.\n");
        fprintf(stderr, "Prossimo passo: touch input tracking.\n");
    }

    free(snap_a); free(snap_b); free(buf);
    return 0;
}
