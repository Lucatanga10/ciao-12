/*
 * camverify — reads top candidate addresses in a loop to find real camera rotation
 *
 * Reads the most promising addresses from camfind and prints them every 500ms.
 * Move camera slowly and watch which values track your rotation.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -static -O2 -std=c11 camverify.c -lm -o build/camverify
 *
 * Run:
 *   su -c "/data/local/tmp/ojbs/camverify"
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
    uint64_t addr;
    int      is_float; /* 1=float, 0=double */
    char     label[16];
} probe_t;

int main(void)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    fprintf(stderr, "=== camverify — live rotation probe ===\n\n");

    pid_t pid = find_pid();
    if (!pid) {
        fprintf(stderr, "Fortnite non trovato!\n");
        return 1;
    }
    fprintf(stderr, "PID %d\n\n", pid);

    /* top candidates from camfind results */
    probe_t probes[] = {
        /* float pair at low address — 360/180 is very suspicious */
        { 0x48005784, 1, "FL_YAW?" },
        { 0x48005788, 1, "FL_PIT?" },

        /* also read surrounding floats for context */
        { 0x4800577C, 1, "FL_-2"   },
        { 0x48005780, 1, "FL_-1"   },
        { 0x4800578C, 1, "FL_+1"   },
        { 0x48005790, 1, "FL_+2"   },
        { 0x48005794, 1, "FL_+3"   },
        { 0x48005798, 1, "FL_+4"   },

        /* top doubles from 0x6D region */
        { 0x6D6D9F1768, 0, "D_572"  },
        { 0x6D6D9F3A80, 0, "D_240"  },
        { 0x6D6D9F1910, 0, "D_186"  },
        { 0x6D6D9F0B38, 0, "D_131"  },

        /* also check near the float pair for a second float triplet */
        { 0x48005770, 1, "FL_-5"   },
        { 0x48005774, 1, "FL_-4"   },
        { 0x48005778, 1, "FL_-3"   },

        /* doubles near #14 hit */
        { 0x46005BB8, 0, "D_16"    },
        { 0x46005BC0, 0, "D_16+8"  },
    };
    int nprobes = sizeof(probes) / sizeof(probes[0]);

    fprintf(stderr, "Gira la camera LENTAMENTE e guarda i valori.\n");
    fprintf(stderr, "CTRL+C per uscire.\n\n");

    int frame = 0;
    while (g_run) {
        fprintf(stderr, "--- frame %d ---\n", frame++);

        for (int i = 0; i < nprobes; i++) {
            if (probes[i].is_float) {
                float val = 0;
                if (pvm_read(pid, probes[i].addr, &val, 4)) {
                    fprintf(stderr, "  %-8s 0x%llX = %10.4f\n",
                            probes[i].label,
                            (unsigned long long)probes[i].addr, val);
                } else {
                    fprintf(stderr, "  %-8s 0x%llX = READ FAIL\n",
                            probes[i].label,
                            (unsigned long long)probes[i].addr);
                }
            } else {
                double val = 0;
                if (pvm_read(pid, probes[i].addr, &val, 8)) {
                    fprintf(stderr, "  %-8s 0x%llX = %12.4f\n",
                            probes[i].label,
                            (unsigned long long)probes[i].addr, val);
                } else {
                    fprintf(stderr, "  %-8s 0x%llX = READ FAIL\n",
                            probes[i].label,
                            (unsigned long long)probes[i].addr);
                }
            }
        }

        fprintf(stderr, "\n");
        usleep(500000); /* 500ms */
    }

    fprintf(stderr, "\nDone.\n");
    return 0;
}
