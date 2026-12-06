/*
 * camfind v2 — scans ALL readable heap memory for camera rotation
 *
 * Uses process_vm_readv directly (no mem_ptr_plausible ceiling).
 * Takes two snapshots of every anonymous heap region, with camera
 * movement between them. Reports all doubles/floats that changed
 * and look like rotation values.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 camfind.c -lm -o build/camfind
 *
 * Run:
 *   su -c "/data/local/tmp/ojbs/camfind"
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define PACKAGE  "com.epicgames.fortnite"

#define CHUNK    (64 * 1024)
#define MAX_CHUNKS 16000
#define MAX_HITS   500

typedef struct {
    uint64_t addr;
    uint32_t len;         /* actual bytes to read (<= CHUNK) */
    uint8_t  data[CHUNK];
} chunk_t;

typedef struct {
    uint64_t addr;
    double   val_a;
    double   val_b;
    double   delta;
    int      is_float;    /* 1 = float pair, 0 = double */
} hit_t;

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
    struct iovec local  = { .iov_base = buf,                       .iov_len = len };
    struct iovec remote = { .iov_base = (void *)(uintptr_t)addr,   .iov_len = len };
    ssize_t got = process_vm_readv(pid, &local, 1, &remote, 1, 0);
    return got == (ssize_t)len;
}

static int collect_regions(pid_t pid, chunk_t *chunks, int max_chunks)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    int nc = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && nc < max_chunks) {
        uint64_t start, end;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) < 3) continue;
        if (perms[0] != 'r') continue;

        uint64_t size = end - start;
        if (size < (uint64_t)CHUNK) continue;

        /* skip file-backed and special regions */
        if (strstr(line, ".so")  || strstr(line, ".apk") ||
            strstr(line, ".dex") || strstr(line, ".oat") ||
            strstr(line, ".art") || strstr(line, "/dev/") ||
            strstr(line, "[stack") || strstr(line, "[vvar") ||
            strstr(line, "[vsyscall") || strstr(line, "[vdso"))
            continue;

        /* sample 5 points from this region */
        uint64_t offsets[5];
        int noff = 0;
        offsets[noff++] = 0;
        if (size >= CHUNK * 4ULL) {
            offsets[noff++] = (size / 4) & ~7ULL;
            offsets[noff++] = (size / 2) & ~7ULL;
            offsets[noff++] = (size * 3 / 4) & ~7ULL;
        }
        offsets[noff++] = size - CHUNK;

        for (int oi = 0; oi < noff && nc < max_chunks; oi++) {
            uint64_t a = start + offsets[oi];
            uint32_t rlen = CHUNK;
            if (a + rlen > end) rlen = (uint32_t)(end - a);
            if (rlen < 64) continue;

            chunks[nc].addr = a;
            chunks[nc].len  = rlen;
            nc++;
        }
    }

    fclose(f);
    return nc;
}

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "\n=== camfind v2 — full heap scan ===\n\n");

    pid_t pid = find_pid();
    if (!pid) {
        fprintf(stderr, "Fortnite non trovato! Aprilo prima.\n");
        return 1;
    }
    fprintf(stderr, "PID %d\n", pid);

    chunk_t *chunks = calloc(MAX_CHUNKS, sizeof(chunk_t));
    if (!chunks) {
        fprintf(stderr, "malloc fallito (serve ~1GB libero)\n");
        return 1;
    }

    fprintf(stderr, "Leggo /proc/%d/maps...\n", pid);
    int nc = collect_regions(pid, chunks, MAX_CHUNKS);
    uint64_t total_mb = 0;
    for (int i = 0; i < nc; i++) total_mb += chunks[i].len;
    fprintf(stderr, "Chunks: %d (%llu MB)\n\n",
            nc, (unsigned long long)(total_mb / (1024 * 1024)));

    /* === SNAPSHOT A === */
    fprintf(stderr, "FERMO! Non toccare niente per 3 secondi...\n");
    sleep(3);
    fprintf(stderr, "Prendo snapshot A...\n");

    int readable = 0;
    for (int i = 0; i < nc; i++) {
        if (pvm_read(pid, chunks[i].addr, chunks[i].data, chunks[i].len))
            readable++;
        else
            chunks[i].len = 0;

        if (i > 0 && i % 2000 == 0)
            fprintf(stderr, "  %d/%d ...\n", i, nc);
    }
    fprintf(stderr, "Snapshot A: %d/%d chunks letti OK\n\n", readable, nc);

    /* === CAMERA MOVE === */
    fprintf(stderr, "============================================\n");
    fprintf(stderr, "  GIRA LA CAMERA TANTO! Hai 8 secondi!\n");
    fprintf(stderr, "  Destra, sinistra, su, giu — MUOVITI!\n");
    fprintf(stderr, "============================================\n\n");
    sleep(8);

    /* === SNAPSHOT B + COMPARE === */
    fprintf(stderr, "Confronto in corso...\n");

    hit_t *hits = calloc(MAX_HITS, sizeof(hit_t));
    int nhits = 0;
    int chunks_changed = 0;
    uint64_t total_bytes_changed = 0;

    uint8_t buf_b[CHUNK];
    for (int i = 0; i < nc && g_run; i++) {
        if (chunks[i].len == 0) continue;
        uint32_t len = chunks[i].len;

        if (!pvm_read(pid, chunks[i].addr, buf_b, len)) continue;

        int changes = 0;
        for (uint32_t b = 0; b < len; b++)
            if (chunks[i].data[b] != buf_b[b]) changes++;

        if (changes == 0) continue;
        chunks_changed++;
        total_bytes_changed += changes;

        /* scan for changed doubles in rotation range */
        for (uint32_t off = 0; off + 8 <= len && nhits < MAX_HITS; off += 8) {
            int any = 0;
            for (int b = 0; b < 8; b++)
                if (chunks[i].data[off + b] != buf_b[off + b]) { any = 1; break; }
            if (!any) continue;

            double da, db;
            memcpy(&da, chunks[i].data + off, 8);
            memcpy(&db, buf_b + off, 8);

            if (!isfinite(da) || !isfinite(db)) continue;
            if (fabs(da) > 720 || fabs(db) > 720) continue;

            double delta = fabs(db - da);
            if (delta < 0.5) continue;

            hits[nhits].addr = chunks[i].addr + off;
            hits[nhits].val_a = da;
            hits[nhits].val_b = db;
            hits[nhits].delta = delta;
            hits[nhits].is_float = 0;
            nhits++;
        }

        /* scan for changed float pairs */
        for (uint32_t off = 0; off + 8 <= len && nhits < MAX_HITS; off += 4) {
            float fa, fb, fa2, fb2;
            memcpy(&fa, chunks[i].data + off, 4);
            memcpy(&fb, buf_b + off, 4);

            if (!isfinite(fa) || !isfinite(fb)) continue;
            if (fabsf(fa) > 720 || fabsf(fb) > 720) continue;
            float d1 = fabsf(fb - fa);
            if (d1 < 0.5f) continue;

            memcpy(&fa2, chunks[i].data + off + 4, 4);
            memcpy(&fb2, buf_b + off + 4, 4);
            if (!isfinite(fa2) || !isfinite(fb2)) continue;
            if (fabsf(fa2) > 720 || fabsf(fb2) > 720) continue;
            float d2 = fabsf(fb2 - fa2);
            if (d2 < 0.5f) continue;

            hits[nhits].addr = chunks[i].addr + off;
            hits[nhits].val_a = (double)fa;
            hits[nhits].val_b = (double)fb;
            hits[nhits].delta = (double)d1;
            hits[nhits].is_float = 1;
            nhits++;
        }

        if (i > 0 && i % 2000 == 0)
            fprintf(stderr, "  %d/%d confrontati...\n", i, nc);
    }

    /* === RESULTS === */
    fprintf(stderr, "\n=== RISULTATI ===\n");
    fprintf(stderr, "Chunks totali: %d\n", nc);
    fprintf(stderr, "Chunks con cambiamenti: %d\n", chunks_changed);
    fprintf(stderr, "Bytes cambiati totali: %llu\n",
            (unsigned long long)total_bytes_changed);
    fprintf(stderr, "Hit rotazione: %d\n\n", nhits);

    if (nhits == 0) {
        fprintf(stderr, "!!! ZERO rotation-like values found !!!\n");
        fprintf(stderr, "Camera rotation e' CRIPTATA nel processo.\n");
        fprintf(stderr, "Prossimo passo: reverse engineering libUnreal.so\n");
    } else {
        /* sort: biggest delta first */
        for (int i = 0; i < nhits - 1; i++)
            for (int j = i + 1; j < nhits; j++)
                if (hits[j].delta > hits[i].delta) {
                    hit_t tmp = hits[i]; hits[i] = hits[j]; hits[j] = tmp;
                }

        int show = nhits < 50 ? nhits : 50;
        fprintf(stderr, "Top %d candidati:\n\n", show);
        for (int i = 0; i < show; i++) {
            fprintf(stderr, "  #%-3d 0x%llX  %s: %.4f -> %.4f  delta=%.1f\n",
                    i + 1, (unsigned long long)hits[i].addr,
                    hits[i].is_float ? "FLOAT" : "DOUBL",
                    hits[i].val_a, hits[i].val_b, hits[i].delta);
        }

        FILE *out = fopen("/data/local/tmp/ojbs/cam_addrs.txt", "w");
        if (out) {
            for (int i = 0; i < show; i++) {
                fprintf(out, "0x%llX %s %.6f %.6f %.1f\n",
                        (unsigned long long)hits[i].addr,
                        hits[i].is_float ? "F" : "D",
                        hits[i].val_a, hits[i].val_b,
                        hits[i].delta);
            }
            fclose(out);
            fprintf(stderr, "\nSalvato: /data/local/tmp/ojbs/cam_addrs.txt\n");
        }
    }

    free(chunks);
    free(hits);
    return 0;
}
