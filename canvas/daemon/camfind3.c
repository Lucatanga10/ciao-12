/*
 * camfind3 v2 — FOV signature scan
 *
 * Searches ALL readable memory for the float value ~79.49 (known FOV).
 * For each hit, reads 128 bytes around it looking for rotation-like values.
 * Then waits for camera movement and re-reads to find changing rotation.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 camfind3.c -lm -o build/camfind3
 *
 * Run (IN MATCH, not lobby):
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
#define MAX_FOV_HITS 1000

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

typedef struct {
    uint64_t addr;
    float    fov;
} fov_addr_t;

static int is_fov(float v)
{
    return v > 79.44f && v < 79.55f;
}

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "\n=== camfind3 v2 — FOV signature scan ===\n\n");

    pid_t pid = find_pid();
    if (!pid) {
        fprintf(stderr, "Fortnite non trovato!\n");
        return 1;
    }
    fprintf(stderr, "PID %d\n\n", pid);

    fprintf(stderr, "IMPORTANTE: devi essere GIA' IN PARTITA!\n");
    fprintf(stderr, "Lo scan parte tra 5 secondi...\n\n");
    sleep(5);

    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", (int)pid);
    FILE *maps = fopen(maps_path, "r");
    if (!maps) { fprintf(stderr, "can't open maps\n"); return 1; }

    fov_addr_t *hits = calloc(MAX_FOV_HITS, sizeof(fov_addr_t));
    if (!hits) { fprintf(stderr, "malloc fail\n"); return 1; }

    uint8_t *buf = malloc(CHUNK);
    if (!buf) { fprintf(stderr, "malloc fail\n"); free(hits); return 1; }

    int nhits = 0;
    uint64_t total_scanned = 0;
    int regions_scanned = 0;
    char line[512];

    fprintf(stderr, "Scanno TUTTA la memoria per FOV ~79.49 (range 79.44-79.55)...\n\n");

    while (fgets(line, sizeof(line), maps) && g_run) {
        uint64_t start, end;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) < 3) continue;
        if (perms[0] != 'r') continue;

        uint64_t size = end - start;
        if (size < 64) continue;

        if (strstr(line, "[vvar") || strstr(line, "[vsyscall") ||
            strstr(line, "[vdso"))
            continue;

        regions_scanned++;

        for (uint64_t off = 0; off < size && g_run && nhits < MAX_FOV_HITS; off += CHUNK) {
            uint64_t raddr = start + off;
            uint32_t rlen = CHUNK;
            if (raddr + rlen > end) rlen = (uint32_t)(end - raddr);
            if (rlen < 4) break;

            if (!pvm_read(pid, raddr, buf, rlen)) continue;
            total_scanned += rlen;

            for (uint32_t i = 0; i + 4 <= rlen; i += 4) {
                float val;
                memcpy(&val, buf + i, 4);
                if (!is_fov(val)) continue;

                hits[nhits].addr = raddr + i;
                hits[nhits].fov = val;

                fprintf(stderr, "  FOV #%d: 0x%llX = %.4f",
                        nhits + 1, (unsigned long long)(raddr + i), val);

                if (strstr(line, ".so"))
                    fprintf(stderr, " (.so)");
                else if (strstr(line, ".apk"))
                    fprintf(stderr, " (.apk)");
                else
                    fprintf(stderr, " (heap)");
                fprintf(stderr, "\n");

                nhits++;
            }
        }

        if (regions_scanned % 200 == 0)
            fprintf(stderr, "  ... %d regioni, %llu MB, %d FOV\n",
                    regions_scanned,
                    (unsigned long long)(total_scanned / (1024 * 1024)),
                    nhits);
    }
    fclose(maps);

    fprintf(stderr, "\nScan: %d regioni, %llu MB, %d FOV trovati\n\n",
            regions_scanned,
            (unsigned long long)(total_scanned / (1024 * 1024)),
            nhits);

    if (nhits == 0) {
        fprintf(stderr, "Nessun FOV trovato!\n");
        free(buf); free(hits);
        return 1;
    }

    /* allocate snapshot buffers on heap */
    int ctx_size = 256;
    uint8_t *snap_a = calloc(nhits, ctx_size);
    uint8_t *snap_b = calloc(nhits, ctx_size);
    if (!snap_a || !snap_b) {
        fprintf(stderr, "malloc fail per snapshot\n");
        free(buf); free(hits); free(snap_a); free(snap_b);
        return 1;
    }

    /* snapshot A — camera still */
    fprintf(stderr, "NON TOCCARE! Prendo snapshot A (3 sec)...\n");
    sleep(3);

    for (int i = 0; i < nhits; i++) {
        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        pvm_read(pid, ctx_start, snap_a + i * ctx_size, ctx_size);
    }

    fprintf(stderr, "\n============================================\n");
    fprintf(stderr, "  GIRA LA CAMERA TANTO! Hai 8 secondi!\n");
    fprintf(stderr, "============================================\n\n");
    sleep(8);

    /* snapshot B — camera moved */
    fprintf(stderr, "Confronto...\n\n");

    for (int i = 0; i < nhits; i++) {
        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        pvm_read(pid, ctx_start, snap_b + i * ctx_size, ctx_size);
    }

    int active_count = 0;
    for (int i = 0; i < nhits; i++) {
        uint8_t *sa = snap_a + i * ctx_size;
        uint8_t *sb = snap_b + i * ctx_size;

        int changed_bytes = 0;
        for (int b = 0; b < ctx_size; b++)
            if (sa[b] != sb[b]) changed_bytes++;

        if (changed_bytes == 0) continue;
        active_count++;

        uint64_t ctx_start = (hits[i].addr >= 128) ? hits[i].addr - 128 : 0;
        int fov_off = (int)(hits[i].addr - ctx_start);

        fprintf(stderr, "=== FOV #%d: 0x%llX (%.4f) — %d bytes changed ===\n",
                i + 1, (unsigned long long)hits[i].addr, hits[i].fov, changed_bytes);

        /* doubles before FOV: Location(24B) + Rotation(24B) = 48 bytes */
        fprintf(stderr, "  Doubles before FOV (Location+Rotation):\n");
        for (int off = fov_off - 48; off < fov_off; off += 8) {
            if (off < 0 || off + 8 > ctx_size) continue;
            double da, db;
            memcpy(&da, sa + off, 8);
            memcpy(&db, sb + off, 8);
            int rel = off - fov_off;
            char mark = (memcmp(sa + off, sb + off, 8) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%12.4f  B=%12.4f\n", mark, rel, da, db);
        }

        /* floats before FOV (rotation as floats: 12 bytes = 3 floats) */
        fprintf(stderr, "  Floats -12 to FOV:\n");
        for (int off = fov_off - 12; off < fov_off; off += 4) {
            if (off < 0 || off + 4 > ctx_size) continue;
            float fa, fb;
            memcpy(&fa, sa + off, 4);
            memcpy(&fb, sb + off, 4);
            int rel = off - fov_off;
            char mark = (memcmp(sa + off, sb + off, 4) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%12.4f  B=%12.4f\n", mark, rel, fa, fb);
        }

        /* after FOV */
        fprintf(stderr, "  After FOV (+4 to +52):\n");
        for (int off = fov_off + 4; off < fov_off + 52 && off + 8 <= ctx_size; off += 8) {
            double da, db;
            memcpy(&da, sa + off, 8);
            memcpy(&db, sb + off, 8);
            int rel = off - fov_off;
            char mark = (memcmp(sa + off, sb + off, 8) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%12.4f  B=%12.4f\n", mark, rel, da, db);
        }

        /* also dump raw floats +4 to +28 in case rotation is after FOV as floats */
        fprintf(stderr, "  Floats after FOV (+4 to +16):\n");
        for (int off = fov_off + 4; off < fov_off + 16 && off + 4 <= ctx_size; off += 4) {
            float fa, fb;
            memcpy(&fa, sa + off, 4);
            memcpy(&fb, sb + off, 4);
            int rel = off - fov_off;
            char mark = (memcmp(sa + off, sb + off, 4) != 0) ? '*' : ' ';
            fprintf(stderr, "    %c FOV%+d: A=%12.4f  B=%12.4f\n", mark, rel, fa, fb);
        }

        fprintf(stderr, "\n");
    }

    fprintf(stderr, "=== Totale: %d FOV attivi su %d ===\n", active_count, nhits);

    if (active_count == 0) {
        fprintf(stderr, "Nessun FOV ha contesto che cambia!\n");
        fprintf(stderr, "Prossimo passo: cercare ViewProjectionMatrix.\n");
    }

    free(snap_a); free(snap_b);
    free(buf); free(hits);
    return 0;
}
