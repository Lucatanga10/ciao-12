#define _GNU_SOURCE
#include "touch.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef ABS_MT_SLOT
#define ABS_MT_SLOT        0x2f
#endif
#ifndef ABS_MT_TRACKING_ID
#define ABS_MT_TRACKING_ID 0x39
#endif
#ifndef ABS_MT_POSITION_X
#define ABS_MT_POSITION_X  0x35
#endif
#ifndef ABS_MT_POSITION_Y
#define ABS_MT_POSITION_Y  0x36
#endif

#define MAX_SLOTS       10
#define SENS_DEFAULT    0.15     /* degrees per screen pixel */

/* S25 Ultra physical resolution in portrait (native) orientation.
 * Touch X spans the short axis, touch Y spans the long axis. */
#define PORTRAIT_W      1440.0
#define PORTRAIT_H      3120.0

#define PITCH_MIN      -75.0
#define PITCH_MAX       75.0

static int              g_fd = -1;
static pthread_t        g_thread;
static volatile int     g_running;
static pthread_mutex_t  g_mutex = PTHREAD_MUTEX_INITIALIZER;

static double g_yaw, g_pitch;
static double g_sens = SENS_DEFAULT;

static int32_t g_x_max, g_y_max;
static double  g_px_per_x, g_px_per_y;

static int g_syn_count;

typedef struct {
    int     active;
    int32_t x, y;
    int32_t last_x, last_y;
    int     has_pos;
} slot_t;

static slot_t g_slots[MAX_SLOTS];
static int    g_cur_slot;

static int find_touchscreen(void)
{
    char path[64], name[256];
    for (int i = 0; i < 20; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;

        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
            if (strcasestr(name, "touch")) {
                fprintf(stderr, "[touch] found: %s (%s)\n", path, name);
                return fd;
            }
        }

        unsigned long abs_bits[2] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
            if (abs_bits[ABS_MT_POSITION_X / (8 * sizeof(unsigned long))] &
                (1UL << (ABS_MT_POSITION_X % (8 * sizeof(unsigned long))))) {
                fprintf(stderr, "[touch] found (abs bits): %s\n", path);
                return fd;
            }
        }
        close(fd);
    }
    return -1;
}

static void process_syn(void)
{
    int best_slot = -1;
    int32_t best_dx = 0, best_dy = 0;
    int best_mag = 0;

    for (int s = 0; s < MAX_SLOTS; s++) {
        slot_t *sl = &g_slots[s];
        if (!sl->active || !sl->has_pos) continue;

        int32_t dx = sl->x - sl->last_x;
        int32_t dy = sl->y - sl->last_y;
        sl->last_x = sl->x;
        sl->last_y = sl->y;

        int mag = abs(dx) + abs(dy);
        if (mag > best_mag) {
            best_mag = mag;
            best_slot = s;
            best_dx = dx;
            best_dy = dy;
        }
    }

    g_syn_count++;

    if (best_slot < 0 || best_mag < 5) return;

    double screen_dy = (double)best_dy * g_px_per_y;
    double screen_dx = (double)best_dx * g_px_per_x;

    pthread_mutex_lock(&g_mutex);
    g_yaw   += screen_dy * g_sens;
    g_pitch -= screen_dx * g_sens;
    if (g_pitch > PITCH_MAX) g_pitch = PITCH_MAX;
    if (g_pitch < PITCH_MIN) g_pitch = PITCH_MIN;
    while (g_yaw >  360.0) g_yaw -= 360.0;
    while (g_yaw < -360.0) g_yaw += 360.0;
    pthread_mutex_unlock(&g_mutex);
}

static void *reader_thread(void *arg)
{
    (void)arg;
    struct pollfd pfd = { .fd = g_fd, .events = POLLIN };
    struct input_event ev;

    while (g_running) {
        int ret = poll(&pfd, 1, 100);
        if (ret <= 0) continue;

        ssize_t n = read(g_fd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev)) {
            if (!g_running) break;
            continue;
        }

        if (ev.type == EV_ABS) {
            switch (ev.code) {
            case ABS_MT_SLOT:
                if (ev.value >= 0 && ev.value < MAX_SLOTS)
                    g_cur_slot = ev.value;
                break;

            case ABS_MT_TRACKING_ID:
                if (ev.value >= 0) {
                    g_slots[g_cur_slot].active = 1;
                    g_slots[g_cur_slot].has_pos = 0;
                } else {
                    g_slots[g_cur_slot].active = 0;
                }
                break;

            case ABS_MT_POSITION_X:
                g_slots[g_cur_slot].x = ev.value;
                if (!g_slots[g_cur_slot].has_pos)
                    g_slots[g_cur_slot].last_x = ev.value;
                break;

            case ABS_MT_POSITION_Y:
                g_slots[g_cur_slot].y = ev.value;
                if (!g_slots[g_cur_slot].has_pos) {
                    g_slots[g_cur_slot].last_y = ev.value;
                    g_slots[g_cur_slot].has_pos = 1;
                }
                break;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            process_syn();
        }
    }
    return NULL;
}

int touch_init(void)
{
    g_fd = find_touchscreen();
    if (g_fd < 0) {
        fprintf(stderr, "[touch] touchscreen non trovato!\n");
        return -1;
    }

    struct input_absinfo abs_x, abs_y;
    if (ioctl(g_fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) < 0 ||
        ioctl(g_fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) < 0) {
        fprintf(stderr, "[touch] EVIOCGABS fallito\n");
        close(g_fd);
        g_fd = -1;
        return -1;
    }

    g_x_max = abs_x.maximum > 0 ? abs_x.maximum : 1;
    g_y_max = abs_y.maximum > 0 ? abs_y.maximum : 1;

    /* Portrait phone: touch X = short axis (1440px), touch Y = long axis (3120px).
     * This holds even when both axes report the same range (e.g. 0-4095). */
    g_px_per_x = PORTRAIT_W / (double)g_x_max;
    g_px_per_y = PORTRAIT_H / (double)g_y_max;

    fprintf(stderr, "[touch] X: 0-%d  Y: 0-%d\n", g_x_max, g_y_max);
    fprintf(stderr, "[touch] px/unit: X=%.3f Y=%.3f\n", g_px_per_x, g_px_per_y);
    fprintf(stderr, "[touch] sensitivity: %.3f deg/px\n", g_sens);

    memset(g_slots, 0, sizeof(g_slots));
    g_cur_slot = 0;
    g_yaw = 0.0;
    g_pitch = 0.0;
    g_syn_count = 0;

    g_running = 1;
    if (pthread_create(&g_thread, NULL, reader_thread, NULL) != 0) {
        fprintf(stderr, "[touch] pthread_create fallito\n");
        close(g_fd);
        g_fd = -1;
        return -1;
    }

    fprintf(stderr, "[touch] reader avviato\n");
    return 0;
}

void touch_stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
    if (g_fd >= 0) { close(g_fd); g_fd = -1; }
    fprintf(stderr, "[touch] stopped\n");
}

void touch_get(double *yaw, double *pitch)
{
    pthread_mutex_lock(&g_mutex);
    *yaw = g_yaw;
    *pitch = g_pitch;
    pthread_mutex_unlock(&g_mutex);
}

void touch_reset(void)
{
    pthread_mutex_lock(&g_mutex);
    g_yaw = 0.0;
    g_pitch = 0.0;
    pthread_mutex_unlock(&g_mutex);
}

int touch_events(void)
{
    return g_syn_count;
}
