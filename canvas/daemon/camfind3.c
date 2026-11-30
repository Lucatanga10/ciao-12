/*
 * camfind3 — FOV signature scan
 *
 * Searches ALL readable memory for the float value ~79.49 (known FOV).
 * For each hit, reads 128 bytes around it looking for rotation-like values.
 * Then waits for camera movement and re-reads to find changing rotation.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 camfind3.c -lm -o build/camfind3
 *
 * Run:
 *   su -c "/data/local/tmp/ojbs/camfind3"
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

#define PACKAGE "com.epicgames.fortnite"
#define CHUNK   (64 * 1024)
#define MAX_FOV_HITS 200

static volatile int g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }

static pid_t find_pid(void)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[128];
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

typedef struct {
    uint64_t addr;      /* address of the FOV float */
    float    fov;       /* the FOV value read */
    uint8_t  ctx[256];  /* 128 bytes before + 128 bytes after the FOV */
} fov_hit_t;

static int is_fov(float v)
{
    return v > 79.0f && v < 80.0f;
}

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "\n=== camfind3 — FOV signature scan ===\n\n");

    pid_t pid = find_pid();
    if (!pid) {
        fprintf(stderr, "Fortnite non trovato!\n");
        return 1;
    }
    fprintf(stderr, "PID %d\n", pid);

    /* parse maps and scan every readable region for FOV float */
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", (int)pid);
    FILE *maps = fopen(maps_path, "r");
    if (!maps) { fprintf(stderr, "can't open maps\n"); return 1; }

    fov_hit_t *hits = calloc(MAX_FOV_HITS, sizeof(fov_hit_t));
    int nhits = 0;
    uint64_t total_scanned = 0;
    int regions_scanned = 0;

    uint8_t buf[CHUNK];
    char line[512];

    fprintf(stderr, "Scanno TUTTA la memoria per FOV ~79.49...\n\n");

    while (fgets(line, sizeof(line), maps) && g_run) {
        uint64_t start, end;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) < 3) continue;
        if (perms[0] != 'r') continue;

        uint64_t size = end - start;
        if (size < 64) continue;

        /* skip only truly irrelevant regions */
        if (strstr(line, "[vvar") || strstr(line, "[vsyscall") ||
            strstr(line, "[vdso"))
            continue;

        regions_scanned++;

        /* scan this entire region in CHUNK-sized blocks */
        for (uint64_t off = 0; off < size && g_run && nhits < MAX_FOV_HITS; off += CHUNK) {
            uint64_t raddr = start + off;
            uint32_t rlen = CHUNK;
            if (raddr + rlen > end) rlen = (uint32_t)(end - raddr);
            if (rlen < 4) break;

            if (!pvm_read(pid, raddr, buf, rlen)) continue;
            total_scanned += rlen;

            /* scan every 4-byte aligned position for FOV float */
            for (uint32_t i = 0; i + 4 <= rlen; i += 4) {
                float val;
                memcpy(&val, buf + i, 4);
                if (!is_fov(val)) continue;

                uint64_t fov_addr = raddr + i;

                /* found a FOV! record it */
                hits[nhits].addr = fov_addr;
                hits[nhits].fov = val;

                /* read 128 bytes before and 128 after */
                uint64_t ctx_start = (fov_addr >= 128) ? fov_addr - 128 : 0;
                memset(hits[nhits].ctx, 0, 256);
                pvm_read(pid, ctx_start, hits[nhits].ctx, 256);

                /* quick summary */
                fprintf(stderr, "  FOV #%d: 0x%llX = %.4f",
                        nhits + 1, (unsigned long long)fov_addr, val);

                /* check if this looks like it's inside a named mapping */
                if (strstr(line, ".so"))
                    fprintf(stderr, " (in .so)");
                else if (strstr(line, ".apk"))
                    fprintf(stderr, " (in .apk)");
                else
                    fprintf(stderr, " (anon heap)");

                fprintf(stderr, "\n");
                nhits++;
            }
        }

        if (regions_scanned % 100 == 0)
            fprintf(stderr, "  ... %d regioni, %llu MB scannati, %d FOV trovati\n",
                    regions_scanned,
                    (unsigned long long)(total_scanned / (1024 * 1024)),
                    nhits);
    }
    fclose(maps);

    fprintf(stderr, "\nScan completo: %d regioni, %llu MB, %d FOV trovati\n\n",
            regions_scanned,
            (unsigned long long)(total_scanned / (1024 * 1024)),
            nhits);

    if (nhits == 0) {
        fprintf(stderr, "Nessun FOV trovato!\n");
        free(hits);
        return 1;
    }

    /* now take snapshot A of context around each FOV */
    fprintf(stderr, "FERMO! Prendo snapshot A (3 sec)...\n");
    sleep(3);

    uint8_t snap_a[MAX_FOV_HITS][256];
    for (int i = 0; i < nhits; i++) {
        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        pvm_read(pid, ctx_start, snap_a[i], 256);
    }

    /* user moves camera */
    fprintf(stderr, "\n============================================\n");
    fprintf(stderr, "  GIRA LA CAMERA TANTO! Hai 8 secondi!\n");
    fprintf(stderr, "============================================\n\n");
    sleep(8);

    /* snapshot B and compare */
    fprintf(stderr, "Confronto...\n\n");

    uint8_t snap_b[MAX_FOV_HITS][256];
    for (int i = 0; i < nhits; i++) {
        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        pvm_read(pid, ctx_start, snap_b[i], 256);
    }

    /* report which FOV locations have changing context */
    int active_count = 0;
    for (int i = 0; i < nhits; i++) {
        int changed_bytes = 0;
        for (int b = 0; b < 256; b++)
            if (snap_a[i][b] != snap_b[i][b]) changed_bytes++;

        if (changed_bytes == 0) continue;
        active_count++;

        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        int fov_offset = (int)(hits[i].addr - ctx_start);

        fprintf(stderr, "=== FOV #%d: 0x%llX (fov=%.4f) — %d bytes cambiati ===\n",
                i + 1, (unsigned long long)hits[i].addr, hits[i].fov, changed_bytes);

        /* print changed doubles/floats in the context */
        /* FMinimalViewInfo layout: Location(3 doubles=24B) + Rotation(3 doubles=24B) + FOV(float=4B) */
        /* So rotation would be at FOV - 24 bytes, location at FOV - 48 bytes */

        /* check doubles in the 48 bytes before FOV (potential Location + Rotation) */
        fprintf(stderr, "  Bytes -48 to FOV (Location+Rotation candidate):\n");
        for (int off = fov_offset - 48; off < fov_offset; off += 8) {
            if (off < 0 || off + 8 > 256) continue;
            double da, db;
            memcpy(&da, snap_a[i] + off, 8);
            memcpy(&db, snap_b[i] + off, 8);
            int rel = off - fov_offset;
            char mark = (memcmp(snap_a[i] + off, snap_b[i] + off, 8) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%.4f  B=%.4f\n", mark, rel, da, db);
        }

        /* also check floats before FOV (in case rotation is float, not double) */
        fprintf(stderr, "  Float check -24 to FOV (Rotation as floats):\n");
        for (int off = fov_offset - 24; off < fov_offset; off += 4) {
            if (off < 0 || off + 4 > 256) continue;
            float fa, fb;
            memcpy(&fa, snap_a[i] + off, 4);
            memcpy(&fb, snap_b[i] + off, 4);
            int rel = off - fov_offset;
            char mark = (memcmp(snap_a[i] + off, snap_b[i] + off, 4) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%.4f  B=%.4f\n", mark, rel, fa, fb);
        }

        /* check after FOV too (in case FOV comes before rotation in this build) */
        fprintf(stderr, "  After FOV (+4 to +52):\n");
        for (int off = fov_offset + 4; off < fov_offset + 52 && off + 8 <= 256; off += 8) {
            double da, db;
            memcpy(&da, snap_a[i] + off, 8);
            memcpy(&db, snap_b[i] + off, 8);
            int rel = off - fov_offset;
            char mark = (memcmp(snap_a[i] + off, snap_b[i] + off, 8) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%.4f  B=%.4f\n", mark, rel, da, db);
        }
        fprintf(stderr, "\n");
    }

    fprintf(stderr, "=== Totale: %d FOV con contesto che cambia su %d totali ===\n",
            active_count, nhits);

    if (active_count == 0) {
        fprintf(stderr, "Nessun FOV ha contesto che cambia!\n");
        fprintf(stderr, "La rotation non e' vicino al FOV in questa build.\n");
    }

    free(hits);
    return 0;
}
