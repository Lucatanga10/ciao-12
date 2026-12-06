#define _GNU_SOURCE

#include "chain.h"
#include "ipc.h"
#include "memread.h"
#include "offsets.h"
#include "protocol.h"
#include "selftest.h"
#include "vecmath.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define OJBS_DEFAULT_PACKAGE "com.epicgames.fortnite"
#define OJBS_DEFAULT_FPS 60
#define OJBS_DEFAULT_MAX_METERS 300.0
#define OJBS_BOX_COLOR ((int32_t)0xFFFF4848)
#define OJBS_RECONNECT_SLEEP_NS 500000000L

static volatile sig_atomic_t g_stop;

static void on_signal(int signal_number)
{
    (void)signal_number;
    g_stop = 1;
}

typedef struct {
    const char *package;
    const char *module;
    const char *socket_name;
    int fps;
    double max_meters;
    bool selftest;
    bool demo;
} cli_options;

static void print_usage(const char *argv0)
{
    fprintf(stderr,
        "uso: %s [opzioni]\n"
        "  --selftest          verifica matematica e protocollo, poi esce\n"
        "  --demo              manda box sintetici, non legge nessun processo\n"
        "  --package <nome>    pacchetto target (default %s)\n"
        "  --module <nome>     modulo da cui parte GWorld (default dal config)\n"
        "  --socket <nome>     abstract socket dell'APK (default %s)\n"
        "  --fps <n>           frame al secondo (default %d)\n"
        "  --max-dist <m>      distanza massima in metri (default %.0f)\n"
        "  --help              questo testo\n",
        argv0, OJBS_DEFAULT_PACKAGE, OJBS_SOCKET_NAME,
        OJBS_DEFAULT_FPS, OJBS_DEFAULT_MAX_METERS);
}

static bool parse_args(int argc, char **argv, cli_options *options)
{
    int i;

    options->package = OJBS_DEFAULT_PACKAGE;
    options->module = NULL;
    options->socket_name = OJBS_SOCKET_NAME;
    options->fps = OJBS_DEFAULT_FPS;
    options->max_meters = OJBS_DEFAULT_MAX_METERS;
    options->selftest = false;
    options->demo = false;

    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];

        if (strcmp(arg, "--selftest") == 0) {
            options->selftest = true;
        } else if (strcmp(arg, "--demo") == 0) {
            options->demo = true;
        } else if (strcmp(arg, "--help") == 0) {
            return false;
        } else if (strcmp(arg, "--package") == 0 && i + 1 < argc) {
            options->package = argv[++i];
        } else if (strcmp(arg, "--module") == 0 && i + 1 < argc) {
            options->module = argv[++i];
        } else if (strcmp(arg, "--socket") == 0 && i + 1 < argc) {
            options->socket_name = argv[++i];
        } else if (strcmp(arg, "--fps") == 0 && i + 1 < argc) {
            options->fps = atoi(argv[++i]);
        } else if (strcmp(arg, "--max-dist") == 0 && i + 1 < argc) {
            options->max_meters = atof(argv[++i]);
        } else {
            fprintf(stderr, "[args] opzione sconosciuta: %s\n", arg);
            return false;
        }
    }

    if (options->fps < 1) {
        options->fps = 1;
    }
    if (options->fps > 240) {
        options->fps = 240;
    }
    if (!(options->max_meters > 0.0)) {
        options->max_meters = OJBS_DEFAULT_MAX_METERS;
    }

    return true;
}

static void sleep_ns(long nanoseconds)
{
    struct timespec request;

    if (nanoseconds <= 0) {
        return;
    }

    request.tv_sec = nanoseconds / 1000000000L;
    request.tv_nsec = nanoseconds % 1000000000L;

    while (nanosleep(&request, &request) != 0) {
        if (errno != EINTR || g_stop) {
            return;
        }
    }
}

static long now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long)(ts.tv_sec * 1000000000L + ts.tv_nsec);
}

/* Attende che l'APK stia ascoltando. Torna false solo se arriva un segnale. */
static bool wait_for_link(ipc_link *link, const char *socket_name)
{
    bool announced = false;

    while (!g_stop) {
        if (ipc_connect(link, socket_name)) {
            fprintf(stderr, "[ipc] collegato a @%s, superficie %ux%u\n",
                    socket_name, link->screen_width, link->screen_height);
            return true;
        }

        if (!announced) {
            fprintf(stderr, "[ipc] @%s non in ascolto, riprovo\n", socket_name);
            announced = true;
        }

        sleep_ns(OJBS_RECONNECT_SLEEP_NS);
    }

    return false;
}

static int build_demo_boxes(esp_box *out, int capacity,
                            uint32_t screen_width, uint32_t screen_height,
                            double tick)
{
    const int count = (capacity < 5) ? capacity : 5;
    const double width = (double)screen_width;
    const double height = (double)screen_height;
    int i;

    for (i = 0; i < count; ++i) {
        const double phase = tick + i * 1.7;
        const double swing = (sin(phase) + 1.0) * 0.5;
        const double bob = sin(phase * 1.9);
        const double depth = (cos(phase * 0.8) + 1.0) * 0.5;

        const double center_x = width * (0.18 + 0.64 * swing);
        const double center_y = height * (0.45 + 0.08 * bob);
        const double box_h = height * 0.26 * (0.7 + 0.3 * depth);
        const double box_w = box_h * 0.5;

        memset(&out[i], 0, sizeof(out[i]));
        out[i].left = (float)(center_x - box_w * 0.5);
        out[i].top = (float)(center_y - box_h * 0.5);
        out[i].right = (float)(center_x + box_w * 0.5);
        out[i].bottom = (float)(center_y + box_h * 0.5);
        out[i].argb = (i % 2 == 0) ? OJBS_BOX_COLOR : (int32_t)0xFF78AAFF;
        out[i].health = (float)((sin(phase * 0.6) + 1.0) * 0.5);
        snprintf(out[i].name, sizeof(out[i].name), "demo_%d", i);
    }

    return count;
}

static int build_live_boxes(const chain_ctx *ctx, const chain_camera *camera,
                            const chain_actor *actors, int actor_count,
                            uint32_t screen_width, uint32_t screen_height,
                            esp_box *out, int capacity)
{
    const basis3 basis = rot_to_basis(camera->rotation);
    const double pawn_height = ctx->off->pawn_height;
    int produced = 0;
    int i;

    for (i = 0; i < actor_count && produced < capacity; ++i) {
        vec3 feet = actors[i].position;
        vec3 head = vec3_add(feet, vec3_make(0.0, 0.0, pawn_height));
        vec2 feet_screen;
        vec2 head_screen;
        double box_h;
        double box_w;

        if (!world_to_screen(feet, camera->position, basis, camera->fov,
                             (double)screen_width, (double)screen_height,
                             &feet_screen)) {
            continue;
        }
        if (!world_to_screen(head, camera->position, basis, camera->fov,
                             (double)screen_width, (double)screen_height,
                             &head_screen)) {
            continue;
        }

        box_h = feet_screen.y - head_screen.y;
        if (!(box_h > 1.0)) {
            continue;
        }
        box_w = box_h * 0.5;

        memset(&out[produced], 0, sizeof(out[produced]));
        out[produced].left = (float)(feet_screen.x - box_w * 0.5);
        out[produced].top = (float)head_screen.y;
        out[produced].right = (float)(feet_screen.x + box_w * 0.5);
        out[produced].bottom = (float)feet_screen.y;
        out[produced].argb = OJBS_BOX_COLOR;
        out[produced].health = -1.0f;
        snprintf(out[produced].name, sizeof(out[produced].name),
                 "%.0fm", actors[i].distance / 100.0);

        produced += 1;
    }

    return produced;
}

static int run_demo(const cli_options *options)
{
    ipc_link link;
    esp_box boxes[8];
    uint8_t frame[OJBS_MAX_FRAME];
    const long budget = 1000000000L / options->fps;
    double tick = 0.0;

    ipc_init(&link);

    if (!wait_for_link(&link, options->socket_name)) {
        ipc_close(&link);
        return 0;
    }

    fprintf(stderr, "[demo] box sintetici, nessun processo letto\n");

    while (!g_stop) {
        const long started = now_ns();
        int count;
        size_t length;
        long spent;

        count = build_demo_boxes(boxes, (int)(sizeof(boxes) / sizeof(boxes[0])),
                                 link.screen_width, link.screen_height, tick);

        length = proto_encode_frame(boxes, (uint16_t)count, frame, sizeof(frame));
        if (length == 0) {
            fprintf(stderr, "[demo] encode fallito, mi fermo\n");
            break;
        }

        if (!ipc_send(&link, frame, length)) {
            fprintf(stderr, "[ipc] link caduto, riprovo\n");
            if (!wait_for_link(&link, options->socket_name)) {
                break;
            }
        }

        tick += 0.03;

        spent = now_ns() - started;
        sleep_ns(budget - spent);
    }

    ipc_close(&link);
    return 0;
}

static int run_live(const cli_options *options, const ue_offsets *off)
{
    chain_ctx ctx;
    ipc_link link;
    ue_offsets mutable_off;
    chain_actor actors[OJBS_MAX_ACTORS];
    esp_box boxes[OJBS_MAX_BOXES];
    uint8_t frame[OJBS_MAX_FRAME];
    const char *module_name;
    const long budget = 1000000000L / options->fps;
    bool camera_ready;
    bool walk_ready;
    bool self_filter_ready;
    char missing[512];
    pid_t pid;

    bool position_locked = false;
    bool levels_found = false;
    bool camera_scanned = false;
    bool world_dumped = false;
    uint32_t levels_offset = 0;
    int scan_cooldown = 0;
    int levels_cooldown = 0;
    int diag_tick = 0;
    int diag_count = 0;
    const int diag_limit = 60;
    uint64_t last_world = 0;

    uint64_t match_tarray_obj = 0;
    bool match_actors_avail = false;
    bool ftransform_locked = false;
    uint32_t ftransform_trans_off = 0;
    bool ftransform_is_float = false;

    uint64_t guobj_objects = 0;
    int guobj_item_size = 0;
    bool guobj_found = false;
    bool guobj_direct = false;
    uint64_t real_pawn = 0;
    uint32_t pawn_rc_off = 0;
    uint32_t pawn_loc_off = 0;
    bool pawn_loc_float = false;
    bool pawn_pos_locked = false;
    uint32_t ps_pos_offset = 0;
    bool ps_pos_is_float = false;
    int cam_fb_diag = 0;

    memcpy(&mutable_off, off, sizeof(mutable_off));
    memset(&ctx, 0, sizeof(ctx));
    ctx.off = &mutable_off;

    module_name = (options->module != NULL) ? options->module : mutable_off.module_name;

    walk_ready = offsets_feature_ready(&mutable_off, FEAT_ACTOR_WALK,
                                       missing, sizeof(missing));
    camera_ready = walk_ready &&
                   offsets_feature_ready(&mutable_off, FEAT_LOCAL_CAMERA,
                                         missing, sizeof(missing));
    self_filter_ready = offsets_feature_ready(&mutable_off, FEAT_SELF_FILTER,
                                              NULL, 0);

    ipc_init(&link);
    if (!wait_for_link(&link, options->socket_name)) {
        ipc_close(&link);
        return 0;
    }

    if (!walk_ready || !camera_ready) {
        fprintf(stderr, "[gate] nessun box: mancano %s\n", missing);
        fprintf(stderr, "[gate] mando frame vuoti; --demo per provare il disegno\n");

        while (!g_stop) {
            size_t length = proto_encode_frame(NULL, 0, frame, sizeof(frame));
            if (length == 0 || !ipc_send(&link, frame, length)) {
                if (!wait_for_link(&link, options->socket_name)) {
                    break;
                }
            }
            sleep_ns(500000000L);
        }

        ipc_close(&link);
        return 2;
    }

    pid = mem_find_pid(options->package);
    if (pid <= 0) {
        fprintf(stderr, "[proc] pacchetto %s non in esecuzione\n", options->package);
        ipc_close(&link);
        return 3;
    }

    if (!mem_find_module(pid, module_name, &ctx.target)) {
        fprintf(stderr, "[proc] modulo %s non mappato nel pid %d\n",
                module_name, (int)pid);
        ipc_close(&link);
        return 4;
    }

    fprintf(stderr, "[proc] pid %d, %s base 0x%llx size 0x%llx\n",
            (int)pid, ctx.target.module_name,
            (unsigned long long)ctx.target.module_base,
            (unsigned long long)(ctx.target.module_end - ctx.target.module_base));

    fprintf(stderr, "[wait] 5 secondi — torna su Fortnite\n");
    sleep_ns(5000000000L);
    fprintf(stderr, "[wait] via!\n");

    while (!g_stop) {
        const long started = now_ns();
        uint64_t world = 0;
        uint64_t controller = 0;
        uint64_t self_pawn = 0;
        chain_camera camera;
        int actor_count = 0;
        int box_count = 0;
        size_t length;
        long spent;
        bool chain_ok = false;

        memset(&camera, 0, sizeof(camera));

        {
            bool step_world = chain_resolve_world(&ctx, &world);
            bool step_ctrl = false;
            bool step_cam = false;
            if (step_world)
                step_ctrl = chain_local_controller(&ctx, world, &controller);
            if (step_ctrl)
                step_cam = chain_read_camera(&ctx, controller, &camera);
            if (step_cam)
                chain_ok = true;

            if (!chain_ok && diag_tick < 5) {
                fprintf(stderr,
                    "[chain] world=%d(0x%llx) ctrl=%d(0x%llx) cam=%d\n",
                    step_world, (unsigned long long)world,
                    step_ctrl, (unsigned long long)controller,
                    step_cam);
                if (step_ctrl && !step_cam) {
                    uint64_t pcm = 0;
                    mem_read_ptr(&ctx.target,
                        controller + ctx.off->apc_player_camera_manager,
                        &pcm);
                    fprintf(stderr,
                        "[chain] PCM=0x%llx cache_off=0x%x pov_off=0x%x "
                        "fov_off=0x%x\n",
                        (unsigned long long)pcm,
                        ctx.off->apcm_camera_cache_private,
                        ctx.off->apcm_pov_in_cache_entry,
                        ctx.off->fmvi_fov);
                    if (pcm != 0) {
                        uint64_t pov_base = pcm
                            + ctx.off->apcm_camera_cache_private
                            + ctx.off->apcm_pov_in_cache_entry;
                        float fov_test = 0;
                        uint8_t raw[64];
                        mem_read_f32(&ctx.target,
                            pov_base + ctx.off->fmvi_fov,
                            &fov_test);
                        fprintf(stderr,
                            "[chain] pov_base=0x%llx fov_at=0x%llx "
                            "fov_val=%.2f\n",
                            (unsigned long long)pov_base,
                            (unsigned long long)(pov_base + ctx.off->fmvi_fov),
                            fov_test);
                        if (mem_read(&ctx.target, pov_base, raw, 64)) {
                            int ri;
                            fprintf(stderr, "[chain] raw cache+0x00: ");
                            for (ri = 0; ri < 32; ri++)
                                fprintf(stderr, "%02x", raw[ri]);
                            fprintf(stderr, "\n[chain] raw cache+0x20: ");
                            for (ri = 32; ri < 64; ri++)
                                fprintf(stderr, "%02x", raw[ri]);
                            fprintf(stderr, "\n");
                        }
                    }
                }
            }
        }

        /* camera fallback: PCM zeros → read pawn position
         * SDK: RootComponent at pawn+0x1B0 (confirmed).
         * ComponentToWorld.Translation at RC+0x110 (derived:
         * FTransform at RC+0xF0, Translation = +0x20 into it).
         * RelativeLocation at RC+0x140 as secondary. */
        if (chain_ok &&
            vec3_length(camera.position) < 1.0 &&
            real_pawn != 0) {
            bool cam_got = false;
            uint64_t rc = 0;
            mem_read_u64(&ctx.target, real_pawn + 0x1B0, &rc);
            if (rc == 0 || !mem_ptr_plausible(rc)) {
                mem_read_u64(&ctx.target, real_pawn + 0x100, &rc);
            }
            if (rc != 0 && mem_ptr_plausible(rc)) {
                /* try 1: ComponentToWorld.Translation RC+0x110 */
                double ctw[3];
                if (mem_read(&ctx.target,
                             rc + 0x110, ctw, 24)) {
                    vec3 p = vec3_make(
                        ctw[0], ctw[1], ctw[2]);
                    if (vec3_plausible(p, 2e7) &&
                        vec3_length(p) > 100.0 &&
                        fabs(p.x) > 1.0 &&
                        fabs(p.y) > 1.0) {
                        camera.position = p;
                        cam_got = true;
                    }
                }
                /* try 2: RelativeLocation RC+0x140 */
                if (!cam_got) {
                    double xyz[3];
                    if (mem_read(&ctx.target,
                                 rc + 0x140, xyz, 24)) {
                        vec3 p = vec3_make(
                            xyz[0], xyz[1], xyz[2]);
                        if (vec3_plausible(p, 2e7) &&
                            vec3_length(p) > 100.0 &&
                            fabs(p.x) > 1.0) {
                            camera.position = p;
                            cam_got = true;
                        } else if (cam_fb_diag < 3) {
                            fprintf(stderr,
                                "[cam-fb] RC+0x140 plaus "
                                "fail (%.0f,%.0f,%.0f)\n",
                                p.x, p.y, p.z);
                            cam_fb_diag++;
                        }
                    }
                }
            }
            /* try 2: FRepMovement.Location scan at pawn+0xD0 */
            if (!cam_got) {
                uint8_t rm[0x88];
                if (mem_read(&ctx.target,
                             real_pawn + 0xD0, rm, 0x88)) {
                    uint32_t roff;
                    for (roff = 0; roff + 24 <= 0x88;
                         roff += 8) {
                        double d[3];
                        memcpy(d, rm + roff, 24);
                        vec3 p = vec3_make(
                            d[0], d[1], d[2]);
                        if (vec3_plausible(p, 2e7) &&
                            vec3_length(p) > 500.0 &&
                            fabs(p.x) > 1.0 &&
                            fabs(p.y) > 1.0) {
                            camera.position = p;
                            cam_got = true;
                            if (cam_fb_diag < 3) {
                                fprintf(stderr,
                                    "[cam-fb] FRepMov+"
                                    "0x%x (%.0f,%.0f,"
                                    "%.0f)\n",
                                    roff, p.x, p.y,
                                    p.z);
                                cam_fb_diag++;
                            }
                            break;
                        }
                    }
                }
            }
            /* try 3: pawn probe offsets (legacy) */
            if (!cam_got && pawn_pos_locked) {
                uint64_t prc = 0;
                mem_read_ptr(&ctx.target,
                    real_pawn + pawn_rc_off, &prc);
                if (prc != 0 && mem_ptr_plausible(prc)) {
                    double xyz[3];
                    if (mem_read(&ctx.target,
                                 prc + pawn_loc_off,
                                 xyz, 24)) {
                        vec3 p = vec3_make(
                            xyz[0], xyz[1], xyz[2]);
                        if (vec3_plausible(p, 2e7) &&
                            vec3_length(p) > 100.0 &&
                            fabs(p.x) > 1.0) {
                            camera.position = p;
                        }
                    }
                }
            }
        } else if (chain_ok && ftransform_locked &&
            vec3_length(camera.position) < 1.0) {
            uint64_t pc_rc = 0;
            mem_read_ptr(&ctx.target, controller + 0x100, &pc_rc);
            if (pc_rc != 0 && mem_ptr_plausible(pc_rc)) {
                if (ftransform_is_float) {
                    float fxyz[3];
                    if (mem_read(&ctx.target,
                                 pc_rc + ftransform_trans_off,
                                 fxyz, sizeof(fxyz))) {
                        vec3 p = vec3_make((double)fxyz[0],
                                           (double)fxyz[1],
                                           (double)fxyz[2]);
                        if (vec3_plausible(p, 2e7) &&
                            vec3_length(p) > 100.0) {
                            camera.position = p;
                        }
                    }
                } else {
                    double xyz[3];
                    if (mem_read(&ctx.target,
                                 pc_rc + ftransform_trans_off,
                                 xyz, sizeof(xyz))) {
                        vec3 p = vec3_make(
                            xyz[0], xyz[1], xyz[2]);
                        if (vec3_plausible(p, 2e7) &&
                            vec3_length(p) > 100.0) {
                            camera.position = p;
                        }
                    }
                }
            }
        }

        /* camera yaw fallback: PC+0x320 confirmed as yaw float */
        {
            bool yaw_cond = chain_ok &&
                fabs(camera.rotation.yaw) < 0.1 &&
                fabs(camera.rotation.pitch) < 0.1;
            if (diag_tick < 3) {
                fprintf(stderr,
                    "[yaw] tick=%d cond=%d chain=%d "
                    "rot=(%.2f,%.2f)\n",
                    diag_tick, yaw_cond, chain_ok,
                    camera.rotation.yaw,
                    camera.rotation.pitch);
            }
            if (yaw_cond) {
                float yaw_f = 0;
                bool yaw_ok = mem_read_f32(&ctx.target,
                    controller + 0x320, &yaw_f);
                if (diag_tick < 5) {
                    fprintf(stderr,
                        "[yaw] PC+0x320 read=%s val=%.2f "
                        "ctrl=0x%llx\n",
                        yaw_ok ? "ok" : "FAIL",
                        yaw_f,
                        (unsigned long long)controller);
                }
                if (yaw_ok && isfinite(yaw_f) &&
                    yaw_f != 0.0f &&
                    yaw_f > -360.0f && yaw_f < 360.0f) {
                    camera.rotation.yaw = (double)yaw_f;
                }
                {
                    float pitch_f = 0;
                    if (mem_read_f32(&ctx.target,
                            controller + 0x324, &pitch_f)) {
                        if (isfinite(pitch_f) &&
                            pitch_f > -90.0f &&
                            pitch_f < 90.0f) {
                            camera.rotation.pitch =
                                (double)pitch_f;
                        }
                    }
                }
            }
        }

        if (chain_ok) {
            diag_tick++;

            /* GWorld change detection — re-dump on new world */
            if (world != last_world) {
                if (last_world != 0) {
                    fprintf(stderr,
                            "[watch] GWorld CAMBIATO: 0x%llx -> 0x%llx\n",
                            (unsigned long long)last_world,
                            (unsigned long long)world);
                    /* Reset everything for new world */
                    position_locked = false;
                    levels_found = false;
                    camera_scanned = false;
                    levels_offset = 0;
                    scan_cooldown = 0;
                    levels_cooldown = 0;
                    match_tarray_obj = 0;
                    match_actors_avail = false;
                    ftransform_locked = false;
                    ftransform_trans_off = 0;
                    guobj_objects = 0;
                    guobj_item_size = 0;
                    guobj_found = false;
                    guobj_direct = false;
                    real_pawn = 0;
                    pawn_pos_locked = false;
                    ps_pos_offset = 0;
                    ps_pos_is_float = false;
                    chain_set_ps_direct_offset(0, false);
                    cam_fb_diag = 0;
                }
                last_world = world;
                world_dumped = false;
            }

            /* --- One-time world structure dump --- */
            if (!world_dumped) {
                uint64_t persistent_level = 0;
                uint64_t pcm = 0;
                uint32_t doff;

                mem_read_ptr(&ctx.target,
                             world + mutable_off.uworld_persistent_level,
                             &persistent_level);
                mem_read_ptr(&ctx.target,
                             controller + mutable_off.apc_player_camera_manager,
                             &pcm);
                fprintf(stderr,
                        "[dump] world=0x%llx persistent_level=0x%llx "
                        "pcm=0x%llx\n",
                        (unsigned long long)world,
                        (unsigned long long)persistent_level,
                        (unsigned long long)pcm);

                fprintf(stderr, "[dump] --- TArray scan world+0x0..0x500 ---\n");
                for (doff = 0x0; doff <= 0x500; doff += 8) {
                    uint64_t d_data = 0;
                    int32_t d_num = 0, d_max = 0;
                    int d_check, d_valid, d_i;
                    bool d_has_pl;

                    if (!mem_read_ptr(&ctx.target, world + doff, &d_data)) {
                        continue;
                    }
                    if (!mem_read_i32(&ctx.target, world + doff + 8, &d_num)) {
                        continue;
                    }
                    if (!mem_read_i32(&ctx.target, world + doff + 12, &d_max)) {
                        continue;
                    }
                    if (d_num <= 0 || d_num > 50000 || d_max < d_num
                        || d_max > 100000) {
                        continue;
                    }

                    d_check = d_num < 30 ? d_num : 30;
                    d_valid = 0;
                    d_has_pl = false;
                    for (d_i = 0; d_i < d_check; ++d_i) {
                        uint64_t elem = 0;
                        if (!mem_read_ptr(&ctx.target,
                                          d_data + (uint64_t)d_i * 8,
                                          &elem)) {
                            continue;
                        }
                        if (elem == persistent_level) {
                            d_has_pl = true;
                        }
                        if (mem_looks_like_uobject(&ctx.target, elem)) {
                            d_valid++;
                        }
                    }

                    fprintf(stderr,
                            "[dump] +0x%03x: data=0x%llx num=%d max=%d "
                            "uobj=%d/%d%s\n",
                            doff, (unsigned long long)d_data,
                            d_num, d_max, d_valid, d_check,
                            d_has_pl ? " <-- HAS PL" : "");
                }

                mem_read_ptr(&ctx.target,
                             controller + mutable_off.apc_player_camera_manager,
                             &pcm);
                /* --- Match detector: pawn raw read --- */
                {
                    uint64_t pawn_raw = 0;
                    mem_read_u64(&ctx.target, controller + 0x80,
                                 &pawn_raw);
                    fprintf(stderr,
                            "[dump] pawn_raw(PC+0x80)=0x%llx %s\n",
                            (unsigned long long)pawn_raw,
                            pawn_raw == 0 ? "LOBBY" : "IN-MATCH");
                }

                /* --- GUObjectArray scan --- */
                if (!guobj_found) {
                    fprintf(stderr,
                        "[dump] --- GUObjectArray scan ---\n");
                    if (chain_find_guobjectarray(&ctx,
                            mutable_off.gworld_rva,
                            &guobj_objects,
                            &guobj_item_size)) {
                        guobj_found = true;
                        ctx.guobj_objects = guobj_objects;
                        ctx.guobj_item_size = guobj_item_size;
                        ctx.guobj_direct = false;
                        ctx.guobj_available = true;
                        fprintf(stderr,
                            "[dump] GUOBJ FOUND: Objects="
                            "0x%llx isz=%d\n",
                            (unsigned long long)guobj_objects,
                            guobj_item_size);

                        /* resolve the pawn handle */
                        {
                            uint64_t pawn_h = 0;
                            mem_read_u64(&ctx.target,
                                controller + 0x80, &pawn_h);
                            if (pawn_h != 0) {
                                uint64_t rp = 0;
                                if (chain_resolve_fobjectptr(
                                        &ctx, guobj_objects,
                                        guobj_item_size,
                                        pawn_h, &rp,
                                        false)) {
                                    real_pawn = rp;
                                    fprintf(stderr,
                                        "[dump] PAWN: "
                                        "0x%llx->0x%llx\n",
                                        (unsigned long long)
                                        pawn_h,
                                        (unsigned long long)
                                        real_pawn);

                                    /* probe pawn for RC */
                                    uint32_t rco;
                                    for (rco = 0x100;
                                         rco <= 0x300;
                                         rco += 8) {
                                        uint64_t rc = 0;
                                        bool got_rc2 = false;
                                        mem_read_ptr(
                                            &ctx.target,
                                            real_pawn + rco,
                                            &rc);
                                        if (rc != 0
                                            && mem_ptr_plausible(rc)) {
                                            got_rc2 = true;
                                        } else if (ctx.guobj_available) {
                                            uint64_t raw2 = 0;
                                            mem_read_u64(&ctx.target,
                                                real_pawn + rco, &raw2);
                                            uint32_t lo2 = (uint32_t)(raw2 & 0xFFFFFFFF);
                                            uint32_t hi2 = (uint32_t)(raw2 >> 32);
                                            if (lo2 >= 2 && lo2 <= 500000 && hi2 == lo2) {
                                                uint64_t res2 = 0;
                                                if (chain_resolve_fobjectptr(&ctx,
                                                        ctx.guobj_objects, ctx.guobj_item_size,
                                                        raw2, &res2, ctx.guobj_direct)
                                                    && res2 != 0 && mem_ptr_plausible(res2)) {
                                                    rc = res2;
                                                    got_rc2 = true;
                                                }
                                            }
                                        }
                                        if (!got_rc2) continue;
                                        if (!mem_looks_like_uobject(
                                                &ctx.target, rc))
                                            continue;
                                        /* try position */
                                        uint32_t lo;
                                        for (lo = 0x100;
                                             lo <= 0x300;
                                             lo += 8) {
                                            double xyz[3];
                                            if (!mem_read(
                                                    &ctx.target,
                                                    rc + lo,
                                                    xyz, 24))
                                                continue;
                                            vec3 p = vec3_make(
                                                xyz[0], xyz[1],
                                                xyz[2]);
                                            if (vec3_finite(p)
                                                && vec3_plausible(
                                                       p, 2e7)
                                                && vec3_length(p)
                                                   > 1000.0) {
                                                fprintf(stderr,
                                                    "[dump] "
                                                    "PAWN POS: "
                                                    "rc=+0x%x "
                                                    "loc=+0x%x "
                                                    "(%.0f,"
                                                    "%.0f,"
                                                    "%.0f)\n",
                                                    rco, lo,
                                                    p.x, p.y,
                                                    p.z);
                                                pawn_rc_off = rco;
                                                pawn_loc_off = lo;
                                                pawn_loc_float
                                                    = false;
                                                pawn_pos_locked
                                                    = true;
                                                goto pawn_done;
                                            }
                                        }
                                        /* float attempt */
                                        for (lo = 0x100;
                                             lo <= 0x300;
                                             lo += 4) {
                                            float fxyz[3];
                                            if (!mem_read(
                                                    &ctx.target,
                                                    rc + lo,
                                                    fxyz, 12))
                                                continue;
                                            vec3 p = vec3_make(
                                                (double)fxyz[0],
                                                (double)fxyz[1],
                                                (double)fxyz[2]);
                                            if (vec3_finite(p)
                                                && vec3_plausible(
                                                       p, 2e7)
                                                && vec3_length(p)
                                                   > 1000.0) {
                                                fprintf(stderr,
                                                    "[dump] "
                                                    "PAWN POS "
                                                    "(float): "
                                                    "rc=+0x%x "
                                                    "loc=+0x%x "
                                                    "(%.0f,"
                                                    "%.0f,"
                                                    "%.0f)\n",
                                                    rco, lo,
                                                    p.x, p.y,
                                                    p.z);
                                                pawn_rc_off = rco;
                                                pawn_loc_off = lo;
                                                pawn_loc_float
                                                    = true;
                                                pawn_pos_locked
                                                    = true;
                                                goto pawn_done;
                                            }
                                        }
                                    }
                                    fprintf(stderr,
                                        "[dump] pawn: "
                                        "no position found "
                                        "in RC scan\n");
                                    pawn_done:;
                                } else {
                                    fprintf(stderr,
                                        "[dump] pawn "
                                        "resolve failed: "
                                        "0x%llx\n",
                                        (unsigned long long)
                                        pawn_h);
                                }
                            }
                        }
                    } else {
                        fprintf(stderr,
                            "[dump] GUObjectArray not found\n");
                    }

                    /* --- chunk finder via UObject index --- */
                    if (!guobj_found) {
                        fprintf(stderr,
                            "[dump] --- GUObj chunk finder "
                            "(index scan) ---\n");
                        /* auto-detect InternalIndex offset
                           by scanning +0x08..+0x14 */
                        int32_t gw_idx = -1, pc_idx = -1;
                        int32_t pcm_idx = -1, gs_idx = -1;
                        uint32_t best_off = 0x0C;
                        int best_score = 0;
                        uint32_t idx_off;
                        for (idx_off = 0x08;
                             idx_off <= 0x14; idx_off += 4) {
                            int32_t vg = -1, vp = -1, vm = -1;
                            int score = 0;
                            int distinct = 0;
                            mem_read(&ctx.target,
                                world + idx_off, &vg, 4);
                            mem_read(&ctx.target,
                                controller + idx_off, &vp, 4);
                            if (pcm != 0)
                                mem_read(&ctx.target,
                                    pcm + idx_off, &vm, 4);
                            if (vg > 0 && vg < 2000000) {
                                score++;
                                fprintf(stderr,
                                    "[dump] GW+0x%02x idx=%d\n",
                                    idx_off, vg);
                            }
                            if (vp > 0 && vp < 2000000) {
                                score++;
                                fprintf(stderr,
                                    "[dump] PC+0x%02x idx=%d\n",
                                    idx_off, vp);
                            }
                            if (vm > 0 && vm < 2000000) {
                                score++;
                                fprintf(stderr,
                                    "[dump] PCM+0x%02x idx=%d\n",
                                    idx_off, vm);
                            }
                            /* bonus for diversity —
                               same value across all 3
                               is suspicious */
                            if (vg > 0 && vp > 0 && vg != vp)
                                distinct++;
                            if (vg > 0 && vm > 0 && vg != vm)
                                distinct++;
                            if (vp > 0 && vm > 0 && vp != vm)
                                distinct++;
                            score += distinct;
                            if (score > best_score) {
                                best_score = score;
                                best_off = idx_off;
                            }
                        }
                        fprintf(stderr,
                            "[dump] best index offset: "
                            "+0x%02x (score=%d)\n",
                            best_off, best_score);
                        mem_read(&ctx.target,
                            world + best_off, &gw_idx, 4);
                        mem_read(&ctx.target,
                            controller + best_off,
                            &pc_idx, 4);
                        if (pcm != 0)
                            mem_read(&ctx.target,
                                pcm + best_off, &pcm_idx, 4);
                        {
                            uint64_t gs2 = 0;
                            mem_read_ptr(&ctx.target,
                                world + 0x270, &gs2);
                            if (gs2 != 0)
                                mem_read(&ctx.target,
                                    gs2 + best_off,
                                    &gs_idx, 4);
                        }
                        fprintf(stderr,
                            "[dump] indexes @+0x%02x: "
                            "GW=%d PC=%d PCM=%d GS=%d\n",
                            best_off,
                            gw_idx, pc_idx, pcm_idx, gs_idx);

                        /* heap scan: find GWorld value
                           in memory, verify UObj neighbors
                           to locate the GUObjectArray chunk */
                        {
                            char mp2[64];
                            snprintf(mp2, sizeof(mp2),
                                "/proc/%d/maps", (int)pid);
                            FILE *mf = fopen(mp2, "r");
                            if (!mf) {
                                fprintf(stderr,
                                    "[dump] maps open fail\n");
                            } else {
                                uint64_t needle = world;
                                fprintf(stderr,
                                    "[dump] heap scan for "
                                    "0x%llx\n",
                                    (unsigned long long)
                                    needle);
                                char ml2[512];
                                int mt = 0;
                                bool hf = false;
                                while (fgets(ml2,
                                       sizeof(ml2), mf)
                                       && !hf
                                       && mt < 800) {
                                    uint64_t ms, me;
                                    char mp[5];
                                    if (sscanf(ml2,
                                            "%lx-%lx %4s",
                                            (unsigned long *)
                                            &ms,
                                            (unsigned long *)
                                            &me,
                                            mp) != 3)
                                        continue;
                                    if (mp[0] != 'r'
                                        || mp[1] != 'w')
                                        continue;
                                    if (ms >= ctx.target
                                            .module_base
                                        && ms < ctx.target
                                            .module_end)
                                        continue;
                                    uint64_t msz = me - ms;
                                    if (msz < 0x10000)
                                        continue;
                                    mt++;
                                    uint8_t pg[32768];
                                    uint64_t pa;
                                    for (pa = ms;
                                         pa < me && !hf;
                                         pa += sizeof(pg)) {
                                        size_t rs =
                                            sizeof(pg);
                                        if (pa + rs > me)
                                            rs = (size_t)
                                            (me - pa);
                                        if (!mem_read(
                                                &ctx.target,
                                                pa, pg, rs))
                                            continue;
                                        uint32_t pi;
                                        for (pi = 0;
                                             pi + 8 <= rs
                                             && !hf;
                                             pi += 8) {
                                            uint64_t v;
                                            memcpy(&v,
                                                pg + pi, 8);
                                            if (v != needle)
                                                continue;
                                            uint64_t hit =
                                                pa + pi;
                                            fprintf(stderr,
                                                "[dump] "
                                                "NEEDLE "
                                                "0x%llx\n",
                                                (unsigned
                                                long long)
                                                hit);
                                            static const
                                                int isz[]
                                                = {24, 16,
                                                   20, 32};
                                            int si;
                                            for (si = 0;
                                                 si < 4
                                                 && !hf;
                                                 si++) {
                                                int S =
                                                    isz[si];
                                                int uc = 0;
                                                int ck;
                                                for (ck = -3;
                                                     ck <= 3;
                                                     ck++) {
                                                    if (!ck) {
                                                        uc++;
                                                        continue;
                                                    }
                                                    uint64_t
                                                        na =
                                                        hit
                                                        + (int64_t)
                                                        ck * S;
                                                    uint64_t
                                                        nv = 0;
                                                    if (!mem_read_u64(
                                                            &ctx
                                                            .target,
                                                            na,
                                                            &nv))
                                                        continue;
                                                    if (nv == 0)
                                                    { uc++;
                                                      continue;
                                                    }
                                                    if (mem_ptr_plausible(
                                                            nv)
                                                        && mem_looks_like_uobject(
                                                            &ctx
                                                            .target,
                                                            nv))
                                                        uc++;
                                                }
                                                if (uc < 5)
                                                    continue;
                                                fprintf(stderr,
                                                    "[dump] "
                                                    "CHUNK "
                                                    "isz=%d "
                                                    "nb=%d/7"
                                                    "\n",
                                                    S, uc);
                                                /* backward
                                                   scan to
                                                   find chunk
                                                   base */
                                                int gs = 0;
                                                int nl = 0;
                                                uint64_t sa
                                                    = hit;
                                                while (gs
                                                       < 65536
                                                       && nl
                                                       < 5) {
                                                    sa -= S;
                                                    uint64_t
                                                        sv = 0;
                                                    if (!mem_read_u64(
                                                            &ctx
                                                            .target,
                                                            sa,
                                                            &sv)
                                                        || sv
                                                        == 0) {
                                                        nl++;
                                                    } else {
                                                        nl = 0;
                                                    }
                                                    gs++;
                                                }
                                                gs -= nl;
                                                uint64_t cb
                                                    = hit
                                                    - (uint64_t)
                                                    gs * S;
                                                fprintf(stderr,
                                                    "[dump] "
                                                    "cbase="
                                                    "0x%llx "
                                                    "gw_slot"
                                                    "=%d\n",
                                                    (unsigned
                                                    long long)
                                                    cb, gs);
                                                /* dump
                                                   slots near
                                                   hit */
                                                int d2;
                                                for (d2 = -2;
                                                     d2 <= 5;
                                                     d2++) {
                                                    uint64_t
                                                        da2 =
                                                        hit
                                                        + (int64_t)
                                                        d2 * S;
                                                    uint64_t
                                                        dv2
                                                        = 0;
                                                    mem_read_u64(
                                                        &ctx
                                                        .target,
                                                        da2,
                                                        &dv2);
                                                    fprintf(
                                                        stderr,
                                                        "[dump]"
                                                        " [gw"
                                                        "%+d]"
                                                        "=0x"
                                                        "%llx"
                                                        "%s\n",
                                                        d2,
                                                        (unsigned
                                                        long
                                                        long)
                                                        dv2,
                                                        (dv2
                                                        && mem_ptr_plausible(
                                                            dv2)
                                                        && mem_looks_like_uobject(
                                                            &ctx
                                                            .target,
                                                            dv2))
                                                        ? " UObj"
                                                        : "");
                                                }
                                                /* resolve
                                                   pawn from
                                                   handle */
                                                uint64_t
                                                    ph = 0;
                                                mem_read_u64(
                                                    &ctx.target,
                                                    controller
                                                    + 0x80,
                                                    &ph);
                                                uint32_t pidx
                                                    = (uint32_t)
                                                    (ph
                                                    & 0xFFFFFFFF);
                                                fprintf(stderr,
                                                    "[dump] "
                                                    "pawn "
                                                    "h=0x%llx"
                                                    " idx=%u"
                                                    "\n",
                                                    (unsigned
                                                    long long)
                                                    ph, pidx);
                                                if (pidx
                                                    < 65536) {
                                                    uint64_t
                                                        ppa =
                                                        cb
                                                        + (uint64_t)
                                                        pidx
                                                        * S;
                                                    uint64_t
                                                        pp = 0;
                                                    mem_read_u64(
                                                        &ctx
                                                        .target,
                                                        ppa,
                                                        &pp);
                                                    fprintf(
                                                        stderr,
                                                        "[dump]"
                                                        " slot"
                                                        "[%u]"
                                                        "=0x"
                                                        "%llx"
                                                        "\n",
                                                        pidx,
                                                        (unsigned
                                                        long
                                                        long)
                                                        pp);
                                                    if (pp != 0
                                                        && mem_ptr_plausible(
                                                            pp)
                                                        && mem_looks_like_uobject(
                                                            &ctx
                                                            .target,
                                                            pp))
                                                    {
                                                        fprintf(
                                                            stderr,
                                                            "[dump]"
                                                            " PAWN"
                                                            " RESOLVED"
                                                            ": 0x"
                                                            "%llx"
                                                            "\n",
                                                            (unsigned
                                                            long
                                                            long)
                                                            pp);
                                                        real_pawn
                                                            = pp;
                                                        guobj_found
                                                            = true;
                                                        guobj_direct
                                                            = true;
                                                        guobj_item_size
                                                            = S;
                                                        guobj_objects
                                                            = cb;
                                                    }
                                                }
                                                /* also try
                                                   upper 32
                                                   bits */
                                                if (!guobj_found
                                                    && ph != 0) {
                                                    uint32_t
                                                        pidx2 =
                                                        (uint32_t)
                                                        (ph >> 32);
                                                    if (pidx2
                                                        != pidx
                                                        && pidx2
                                                        < 65536)
                                                    {
                                                        uint64_t
                                                            pp2a =
                                                            cb
                                                            + (uint64_t)
                                                            pidx2
                                                            * S;
                                                        uint64_t
                                                            pp2
                                                            = 0;
                                                        mem_read_u64(
                                                            &ctx
                                                            .target,
                                                            pp2a,
                                                            &pp2);
                                                        fprintf(
                                                            stderr,
                                                            "[dump]"
                                                            " hi"
                                                            " slot"
                                                            "[%u]"
                                                            "=0x"
                                                            "%llx"
                                                            "\n",
                                                            pidx2,
                                                            (unsigned
                                                            long
                                                            long)
                                                            pp2);
                                                        if (pp2
                                                            != 0
                                                            && mem_ptr_plausible(
                                                                pp2)
                                                            && mem_looks_like_uobject(
                                                                &ctx
                                                                .target,
                                                                pp2))
                                                        {
                                                            fprintf(
                                                                stderr,
                                                                "[dump]"
                                                                " PAWN"
                                                                " via"
                                                                " hi"
                                                                ": 0x"
                                                                "%llx"
                                                                "\n",
                                                                (unsigned
                                                                long
                                                                long)
                                                                pp2);
                                                            real_pawn
                                                                = pp2;
                                                            guobj_found
                                                                = true;
                                                            guobj_direct
                                                                = true;
                                                            guobj_item_size
                                                                = S;
                                                            guobj_objects
                                                                = cb;
                                                        }
                                                    }
                                                }
                                                /* Phase 2: backward scan may
                                                   have overshot into heap
                                                   noise. Forward-scan from
                                                   cb to find where the real
                                                   chunk starts. */
                                                if (!guobj_found
                                                    && pidx < 65536
                                                    && pidx >= 2
                                                    && gs > (int)pidx
                                                       + 10) {
                                                    int ncand =
                                                        gs
                                                        - (int)pidx;
                                                    fprintf(stderr,
                                                        "[dump] "
                                                        "pawn scan:"
                                                        " %d cand "
                                                        "from cb+"
                                                        "0x%llx\n",
                                                        ncand,
                                                        (unsigned
                                                        long long)
                                                        ((uint64_t)
                                                        pidx * S));
                                                    uint64_t sa =
                                                        cb
                                                        + (uint64_t)
                                                        pidx * S;
                                                    int chk = 0;
                                                    while (sa < hit
                                                           && !guobj_found
                                                           && chk
                                                           < 500) {
                                                        uint64_t sv
                                                            = 0;
                                                        if (!mem_read_u64(
                                                                &ctx
                                                                .target,
                                                                sa,
                                                                &sv)) {
                                                            sa += S;
                                                            continue;
                                                        }
                                                        if (sv == 0
                                                            || !mem_ptr_plausible(
                                                                sv)) {
                                                            sa += S;
                                                            continue;
                                                        }
                                                        if (!mem_looks_like_uobject(
                                                                &ctx
                                                                .target,
                                                                sv)) {
                                                            sa += S;
                                                            continue;
                                                        }
                                                        chk++;
                                                        /* verify 10
                                                           neighbors */
                                                        int vok = 0;
                                                        int vi;
                                                        for (vi = 1;
                                                             vi <= 10;
                                                             vi++) {
                                                            uint64_t
                                                                na2 =
                                                                sa
                                                                + (uint64_t)
                                                                vi * S;
                                                            uint64_t
                                                                nv2
                                                                = 0;
                                                            if (!mem_read_u64(
                                                                    &ctx
                                                                    .target,
                                                                    na2,
                                                                    &nv2))
                                                                continue;
                                                            if (nv2
                                                                == 0)
                                                            { vok++;
                                                              continue;
                                                            }
                                                            if (mem_ptr_plausible(
                                                                    nv2)
                                                                && mem_looks_like_uobject(
                                                                    &ctx
                                                                    .target,
                                                                    nv2))
                                                                vok++;
                                                        }
                                                        if (vok < 5) {
                                                            sa += S;
                                                            continue;
                                                        }
                                                        uint64_t
                                                            ncb =
                                                            sa
                                                            - (uint64_t)
                                                            pidx * S;
                                                        int ngw =
                                                            (int)(
                                                            (hit
                                                            - ncb)
                                                            / (uint64_t)
                                                            S);
                                                        fprintf(
                                                            stderr,
                                                            "[dump]"
                                                            " PAWN"
                                                            " (scan)"
                                                            ": 0x"
                                                            "%llx "
                                                            "base=0x"
                                                            "%llx "
                                                            "gw=%d "
                                                            "chk=%d"
                                                            "\n",
                                                            (unsigned
                                                            long long)
                                                            sv,
                                                            (unsigned
                                                            long long)
                                                            ncb,
                                                            ngw,
                                                            chk);
                                                        real_pawn
                                                            = sv;
                                                        guobj_found
                                                            = true;
                                                        guobj_direct
                                                            = true;
                                                        guobj_item_size
                                                            = S;
                                                        guobj_objects
                                                            = ncb;
                                                    }
                                                    if (!guobj_found)
                                                        fprintf(
                                                            stderr,
                                                            "[dump]"
                                                            " pawn"
                                                            " scan:"
                                                            " miss"
                                                            " (%d"
                                                            " chk)"
                                                            "\n",
                                                            chk);
                                                }
                                                hf = true;
                                            }
                                        }
                                    }
                                }
                                fclose(mf);
                                if (!hf) {
                                    fprintf(stderr,
                                        "[dump] needle "
                                        "not found in "
                                        "%d maps\n",
                                        mt);
                                }
                            }
                        }
                    }
                }

                /* sync ctx with any heap-scan updates */
                if (guobj_found) {
                    ctx.guobj_objects = guobj_objects;
                    ctx.guobj_item_size = guobj_item_size;
                    ctx.guobj_direct = guobj_direct;
                    ctx.guobj_available = true;
                }

                /* --- pawn RC probe (after heap scan) --- */
                if (real_pawn != 0 && !pawn_pos_locked) {
                    fprintf(stderr,
                        "[dump] probing pawn 0x%llx "
                        "for RC+pos (wide)\n",
                        (unsigned long long)real_pawn);
                    int rc_cand = 0;
                    uint32_t rco;
                    for (rco = 0x100; rco <= 0x400;
                         rco += 8) {
                        uint64_t rc = 0;
                        bool got_rc = false;
                        mem_read_ptr(&ctx.target,
                            real_pawn + rco, &rc);
                        if (rc != 0
                            && mem_ptr_plausible(rc)) {
                            got_rc = true;
                        } else if (ctx.guobj_available) {
                            uint64_t raw = 0;
                            mem_read_u64(&ctx.target,
                                real_pawn + rco, &raw);
                            uint32_t lo32 =
                                (uint32_t)(raw & 0xFFFFFFFF);
                            uint32_t hi32 =
                                (uint32_t)(raw >> 32);
                            if (lo32 >= 2
                                && lo32 <= 500000
                                && hi32 == lo32) {
                                uint64_t resolved = 0;
                                if (chain_resolve_fobjectptr(
                                        &ctx,
                                        ctx.guobj_objects,
                                        ctx.guobj_item_size,
                                        raw, &resolved,
                                        ctx.guobj_direct)
                                    && resolved != 0
                                    && mem_ptr_plausible(
                                           resolved)) {
                                    rc = resolved;
                                    got_rc = true;
                                }
                            }
                        }
                        if (!got_rc) continue;
                        if (!mem_looks_like_uobject(
                                &ctx.target, rc))
                            continue;
                        rc_cand++;
                        if (rc_cand <= 8) {
                            fprintf(stderr,
                                "[dump] pawn+0x%x -> "
                                "UObj 0x%llx\n",
                                rco,
                                (unsigned long long)rc);
                        }
                        uint32_t lo;
                        for (lo = 0x40; lo <= 0x500;
                             lo += 8) {
                            double xyz[3];
                            if (!mem_read(&ctx.target,
                                    rc + lo, xyz, 24))
                                continue;
                            vec3 p = vec3_make(
                                xyz[0], xyz[1], xyz[2]);
                            int nz = 0;
                            if (fabs(p.x) > 10.0) nz++;
                            if (fabs(p.y) > 10.0) nz++;
                            if (fabs(p.z) > 10.0) nz++;
                            if (vec3_finite(p)
                                && vec3_plausible(p, 2e7)
                                && vec3_length(p)
                                   > 1000.0
                                && nz >= 2) {
                                fprintf(stderr,
                                    "[dump] PAWN POS: "
                                    "rc=+0x%x "
                                    "loc=+0x%x "
                                    "(%.0f,%.0f,%.0f)"
                                    "\n",
                                    rco, lo,
                                    p.x, p.y, p.z);
                                pawn_rc_off = rco;
                                pawn_loc_off = lo;
                                pawn_loc_float = false;
                                pawn_pos_locked = true;
                                goto pawn_probe_done;
                            }
                        }
                        for (lo = 0x40; lo <= 0x500;
                             lo += 4) {
                            float fxyz[3];
                            if (!mem_read(&ctx.target,
                                    rc + lo, fxyz, 12))
                                continue;
                            vec3 p = vec3_make(
                                (double)fxyz[0],
                                (double)fxyz[1],
                                (double)fxyz[2]);
                            int nz = 0;
                            if (fabs(p.x) > 10.0) nz++;
                            if (fabs(p.y) > 10.0) nz++;
                            if (fabs(p.z) > 10.0) nz++;
                            if (vec3_finite(p)
                                && vec3_plausible(p, 2e7)
                                && vec3_length(p)
                                   > 1000.0
                                && nz >= 2) {
                                fprintf(stderr,
                                    "[dump] PAWN POS "
                                    "(float): "
                                    "rc=+0x%x "
                                    "loc=+0x%x "
                                    "(%.0f,%.0f,%.0f)"
                                    "\n",
                                    rco, lo,
                                    p.x, p.y, p.z);
                                pawn_rc_off = rco;
                                pawn_loc_off = lo;
                                pawn_loc_float = true;
                                pawn_pos_locked = true;
                                goto pawn_probe_done;
                            }
                        }
                    }
                    fprintf(stderr,
                        "[dump] pawn: no position "
                        "found (%d RC candidates)\n",
                        rc_cand);
                    pawn_probe_done:;
                    if (pawn_pos_locked) {
                        fprintf(stderr,
                            "[dump] pawn pos candidate "
                            "(rc=+0x%x loc=+0x%x %s) "
                            "— NOT overriding global "
                            "offsets (pawn-specific, "
                            "unreliable across actors)\n",
                            pawn_rc_off, pawn_loc_off,
                            pawn_loc_float
                                ? "float" : "double");
                    }
                }

                /* --- SDK RC FTransform: resolve pawn+0x1B0
                   handle, find ComponentToWorld.Translation,
                   verify on match actors --- */
                if (real_pawn != 0) {
                    uint64_t p1b0 = 0;
                    mem_read(&ctx.target,
                        real_pawn + 0x1B0, &p1b0, 8);
                    uint64_t sdk_rc = 0;
                    if (p1b0 != 0
                        && mem_ptr_plausible(p1b0)) {
                        sdk_rc = p1b0;
                    } else if (guobj_found && p1b0 != 0) {
                        uint32_t hlo =
                            (uint32_t)(p1b0 & 0xFFFFFFFF);
                        uint32_t hhi =
                            (uint32_t)(p1b0 >> 32);
                        if (hlo >= 2 && hlo <= 500000
                            && hhi == hlo) {
                            uint64_t hr = 0;
                            if (chain_resolve_fobjectptr(
                                    &ctx, guobj_objects,
                                    guobj_item_size,
                                    p1b0, &hr, guobj_direct)
                                && hr != 0
                                && mem_ptr_plausible(hr))
                                sdk_rc = hr;
                        }
                    }
                    if (sdk_rc != 0) {
                        fprintf(stderr,
                            "[dump] pawn+0x1B0=0x%llx "
                            "-> RC 0x%llx\n",
                            (unsigned long long)p1b0,
                            (unsigned long long)sdk_rc);
                        uint32_t ft_off = 0;
                        bool ft_fl = false;
                        vec3 ft_pos = {0};
                        if (chain_find_ftransform_in_rc(
                                &ctx, sdk_rc, 0x2000,
                                &ft_off, &ft_fl, &ft_pos)) {
                            fprintf(stderr,
                                "[dump] CTW@+0x%x %s "
                                "(%.0f,%.0f,%.0f)\n",
                                ft_off,
                                ft_fl ? "flt" : "dbl",
                                ft_pos.x, ft_pos.y,
                                ft_pos.z);
                            int vok = 0;
                            if (match_actors_avail) {
                                uint64_t vd = 0;
                                int32_t vn = 0;
                                if (chain_read_tarray(&ctx,
                                        match_tarray_obj
                                            + 0x140,
                                        &vd, &vn)
                                    && vn > 5) {
                                    int vs = vn / 10;
                                    if (vs < 1) vs = 1;
                                    for (int vi = 0;
                                         vi < vn
                                         && vok < 8;
                                         vi += vs) {
                                        uint64_t ma = 0;
                                        if (!mem_read_ptr(
                                                &ctx.target,
                                                vd + (uint64_t)
                                                    vi * 8,
                                                &ma))
                                            continue;
                                        if (ma == 0)
                                            continue;
                                        if (!mem_ptr_plausible(
                                                ma)) {
                                            uint32_t ml =
                                                (uint32_t)(
                                                    ma & 0xFFFFFFFF);
                                            uint32_t mh =
                                                (uint32_t)(
                                                    ma >> 32);
                                            if (guobj_found
                                                && ml >= 2
                                                && ml <= 500000
                                                && mh == ml) {
                                                uint64_t mr = 0;
                                                if (chain_resolve_fobjectptr(
                                                        &ctx,
                                                        guobj_objects,
                                                        guobj_item_size,
                                                        ma, &mr,
                                                        guobj_direct)
                                                    && mr != 0
                                                    && mem_ptr_plausible(
                                                        mr))
                                                    ma = mr;
                                                else
                                                    continue;
                                            } else
                                                continue;
                                        }
                                        uint64_t mrc = 0;
                                        uint64_t mrc_raw = 0;
                                        mem_read(&ctx.target,
                                            ma + 0x1B0,
                                            &mrc_raw, 8);
                                        if (mrc_raw != 0
                                            && mem_ptr_plausible(
                                                mrc_raw)) {
                                            mrc = mrc_raw;
                                        } else if (guobj_found
                                            && mrc_raw != 0) {
                                            uint32_t rl =
                                                (uint32_t)(
                                                    mrc_raw
                                                    & 0xFFFFFFFF);
                                            uint32_t rh =
                                                (uint32_t)(
                                                    mrc_raw >> 32);
                                            if (rl >= 2
                                                && rl <= 500000
                                                && rh == rl) {
                                                uint64_t rr = 0;
                                                if (chain_resolve_fobjectptr(
                                                        &ctx,
                                                        guobj_objects,
                                                        guobj_item_size,
                                                        mrc_raw,
                                                        &rr,
                                                        guobj_direct)
                                                    && rr != 0
                                                    && mem_ptr_plausible(
                                                        rr))
                                                    mrc = rr;
                                            }
                                        }
                                        if (mrc == 0) continue;
                                        vec3 vp = {0};
                                        bool vp_ok = false;
                                        if (ft_fl) {
                                            float rf[3];
                                            if (mem_read(
                                                    &ctx.target,
                                                    mrc + ft_off,
                                                    rf, 12)) {
                                                vp = vec3_make(
                                                    (double)rf[0],
                                                    (double)rf[1],
                                                    (double)rf[2]);
                                                vp_ok = true;
                                            }
                                        } else {
                                            double rd[3];
                                            if (mem_read(
                                                    &ctx.target,
                                                    mrc + ft_off,
                                                    rd, 24)) {
                                                vp = vec3_make(
                                                    rd[0], rd[1],
                                                    rd[2]);
                                                vp_ok = true;
                                            }
                                        }
                                        if (vp_ok
                                            && vec3_plausible(
                                                vp, 2e7)
                                            && vec3_length(vp)
                                                > 100.0) {
                                            if (vok < 3)
                                                fprintf(stderr,
                                                    "[dump] CTW "
                                                    "v[%d] "
                                                    "(%.0f,%.0f,"
                                                    "%.0f)\n",
                                                    vi,
                                                    vp.x, vp.y,
                                                    vp.z);
                                            vok++;
                                        }
                                    }
                                }
                            }
                            if (vok >= 2) {
                                fprintf(stderr,
                                    "[dump] CTW LOCKED "
                                    "rc=0x1B0 loc=+0x%x "
                                    "%s (%d verified)\n",
                                    ft_off,
                                    ft_fl ? "flt" : "dbl",
                                    vok);
                                mutable_off
                                    .aactor_root_component
                                    = 0x1B0;
                                mutable_off
                                    .uscene_relative_location
                                    = ft_off;
                                mutable_off
                                    .uscene_location_is_float
                                    = ft_fl;
                            } else {
                                fprintf(stderr,
                                    "[dump] CTW: %d "
                                    "verified (need 2)\n",
                                    vok);
                            }
                        } else {
                            fprintf(stderr,
                                "[dump] CTW: no FTransform "
                                "in SDK RC\n");
                        }
                    } else {
                        fprintf(stderr,
                            "[dump] CTW: pawn+0x1B0=0x%llx "
                            "unresolvable\n",
                            (unsigned long long)p1b0);
                    }
                }

                /* --- UWorld UObject map (all ptrs) --- */
                fprintf(stderr,
                        "[dump] --- UWorld UObject ptrs ---\n");
                for (doff = 0x0; doff <= 0x500; doff += 8) {
                    uint64_t wo = 0;
                    if (!mem_read_ptr(&ctx.target, world + doff, &wo)) {
                        continue;
                    }
                    if (wo == 0) continue;
                    if (!mem_looks_like_uobject(&ctx.target, wo)) continue;
                    fprintf(stderr, "[dump] w+0x%03x=0x%llx",
                            doff, (unsigned long long)wo);
                    /* quick check for TArray of UObjects inside */
                    uint32_t gs_off;
                    int found_ta = 0;
                    for (gs_off = 0x28; gs_off <= 0x600 && found_ta < 3;
                         gs_off += 8) {
                        uint64_t ta_data = 0;
                        int32_t ta_num = 0, ta_max = 0;
                        int ta_valid = 0, ta_check, ta_i;
                        if (!mem_read_ptr(&ctx.target,
                                          wo + gs_off, &ta_data)) {
                            continue;
                        }
                        if (!mem_read_i32(&ctx.target,
                                          wo + gs_off + 8, &ta_num)) {
                            continue;
                        }
                        if (!mem_read_i32(&ctx.target,
                                          wo + gs_off + 12, &ta_max)) {
                            continue;
                        }
                        if (ta_num < 2 || ta_num > 200 || ta_max < ta_num
                            || ta_max > 1000) {
                            continue;
                        }
                        ta_check = ta_num < 20 ? ta_num : 20;
                        for (ta_i = 0; ta_i < ta_check; ++ta_i) {
                            uint64_t elem = 0;
                            if (!mem_read_ptr(&ctx.target,
                                              ta_data + (uint64_t)ta_i * 8,
                                              &elem)) {
                                continue;
                            }
                            if (mem_looks_like_uobject(&ctx.target, elem)) {
                                ta_valid++;
                            }
                        }
                        if (ta_valid >= 2) {
                            fprintf(stderr,
                                    " [+0x%03x:arr %d uobj=%d/%d]",
                                    gs_off, ta_num, ta_valid, ta_check);
                            found_ta++;
                        }
                    }
                    fprintf(stderr, "\n");
                }

                /* --- Actor-based GameState finder --- */
                fprintf(stderr,
                        "[dump] --- actor GameState scan ---\n");
                if (persistent_level != 0) {
                    uint64_t act_data = 0;
                    int32_t act_num = 0;
                    chain_read_tarray(&ctx, persistent_level + 0xe0,
                                      &act_data, &act_num);
                    int gs_found = 0;
                    int ai;
                    for (ai = 0; ai < act_num && ai < 280 && gs_found < 5;
                         ++ai) {
                        uint64_t actor = 0;
                        uint64_t raw = 0;
                        mem_read_u64(&ctx.target,
                                     act_data + (uint64_t)ai * 8, &raw);
                        if (raw == 0) continue;
                        /* skip encrypted handles: upper32==lower32 */
                        if ((raw >> 32) == (raw & 0xFFFFFFFF)
                            && raw < 0x100000000ULL) {
                            continue;
                        }
                        if (!mem_read_ptr(&ctx.target,
                                          act_data + (uint64_t)ai * 8,
                                          &actor)) {
                            continue;
                        }
                        if (actor == 0) continue;
                        /* scan actor for TArray of UObjects */
                        uint32_t gs_off;
                        for (gs_off = 0x28; gs_off <= 0x600;
                             gs_off += 8) {
                            uint64_t ta_data2 = 0;
                            int32_t ta_num2 = 0, ta_max2 = 0;
                            int ta_valid2 = 0, ta_check2, ta_i2;
                            if (!mem_read_ptr(&ctx.target,
                                              actor + gs_off, &ta_data2)) {
                                continue;
                            }
                            if (!mem_read_i32(&ctx.target,
                                              actor + gs_off + 8,
                                              &ta_num2)) {
                                continue;
                            }
                            if (!mem_read_i32(&ctx.target,
                                              actor + gs_off + 12,
                                              &ta_max2)) {
                                continue;
                            }
                            if (ta_num2 < 5 || ta_num2 > 200
                                || ta_max2 < ta_num2
                                || ta_max2 > 1000) {
                                continue;
                            }
                            ta_check2 = ta_num2 < 20 ? ta_num2 : 20;
                            for (ta_i2 = 0; ta_i2 < ta_check2; ++ta_i2) {
                                uint64_t elem = 0;
                                if (!mem_read_ptr(&ctx.target,
                                        ta_data2 + (uint64_t)ta_i2 * 8,
                                        &elem)) {
                                    continue;
                                }
                                if (mem_looks_like_uobject(&ctx.target,
                                                           elem)) {
                                    ta_valid2++;
                                }
                            }
                            if (ta_valid2 >= 3) {
                                fprintf(stderr,
                                        "[dump] actor[%d]=0x%llx "
                                        "+0x%03x: TArray num=%d "
                                        "uobj=%d/%d GAMESTATE?\n",
                                        ai, (unsigned long long)actor,
                                        gs_off, ta_num2,
                                        ta_valid2, ta_check2);
                                gs_found++;
                            }
                        }
                    }
                    if (gs_found == 0) {
                        fprintf(stderr,
                                "[dump] no GameState found in %d actors\n",
                                act_num < 280 ? act_num : 280);
                    }
                }

                /* --- PCM hex dump around FOV --- */
                fprintf(stderr,
                        "[dump] --- PCM hex 0x1560..0x15D0 ---\n");
                if (pcm != 0) {
                    uint8_t hbuf[0x70];
                    if (mem_read(&ctx.target, pcm + 0x1560,
                                 hbuf, sizeof(hbuf))) {
                        int hi;
                        for (hi = 0; hi < 0x70; hi += 16) {
                            fprintf(stderr, "[dump] +%04x:",
                                    0x1560 + hi);
                            int hj;
                            for (hj = 0; hj < 16 && hi + hj < 0x70;
                                 ++hj) {
                                fprintf(stderr, " %02x", hbuf[hi + hj]);
                            }
                            fprintf(stderr, "\n");
                        }
                    }
                }

                /* --- PC rotation scan --- */
                fprintf(stderr,
                        "[dump] --- PC rotation scan ---\n");
                {
                    uint8_t pc_buf[0x500];
                    if (mem_read(&ctx.target, controller,
                                 pc_buf, sizeof(pc_buf))) {
                        int pi;
                        for (pi = 0; pi + 12 <= 0x500; pi += 4) {
                            float rp, ry, rr;
                            memcpy(&rp, pc_buf + pi, 4);
                            memcpy(&ry, pc_buf + pi + 4, 4);
                            memcpy(&rr, pc_buf + pi + 8, 4);
                            if (!isfinite(rp) || !isfinite(ry)
                                || !isfinite(rr)) {
                                continue;
                            }
                            /* pitch: -90..90, yaw: -360..360 */
                            if (rp > -90.0f && rp < 90.0f
                                && rp != 0.0f
                                && ry > -360.0f && ry < 360.0f
                                && ry != 0.0f) {
                                fprintf(stderr,
                                        "[dump] PC+0x%03x rot? "
                                        "(%.2f,%.2f,%.2f)\n",
                                        pi, rp, ry, rr);
                            }
                        }
                    }
                }

                /* --- PCM float position scan --- */
                fprintf(stderr,
                        "[dump] --- PCM float scan ---\n");
                if (pcm != 0) {
                    uint8_t fbuf[0x3000];
                    if (mem_read(&ctx.target, pcm, fbuf, sizeof(fbuf))) {
                        int fi;
                        for (fi = 0; fi + 12 <= 0x3000; fi += 4) {
                            float fx, fy, fz;
                            double fmag;
                            memcpy(&fx, fbuf + fi, 4);
                            memcpy(&fy, fbuf + fi + 4, 4);
                            memcpy(&fz, fbuf + fi + 8, 4);
                            if (!isfinite(fx) || !isfinite(fy)
                                || !isfinite(fz)) {
                                continue;
                            }
                            if (fx == 0.0f && fy == 0.0f && fz == 0.0f) {
                                continue;
                            }
                            fmag = sqrt((double)fx*fx
                                      + (double)fy*fy
                                      + (double)fz*fz);
                            if (fmag > 1000.0 && fmag < 1e7) {
                                fprintf(stderr,
                                        "[dump] PCM+0x%04x flt "
                                        "(%.0f,%.0f,%.0f) mag=%.0f\n",
                                        fi, fx, fy, fz, fmag);
                            }
                        }
                        /* also try doubles at every 8 bytes */
                        for (fi = 0; fi + 24 <= 0x3000; fi += 8) {
                            double dx, dy, dz, dmag;
                            memcpy(&dx, fbuf + fi, 8);
                            memcpy(&dy, fbuf + fi + 8, 8);
                            memcpy(&dz, fbuf + fi + 16, 8);
                            if (!isfinite(dx) || !isfinite(dy)
                                || !isfinite(dz)) {
                                continue;
                            }
                            if (dx == 0.0 && dy == 0.0 && dz == 0.0) {
                                continue;
                            }
                            dmag = sqrt(dx*dx + dy*dy + dz*dz);
                            if (dmag > 1000.0 && dmag < 1e7) {
                                fprintf(stderr,
                                        "[dump] PCM+0x%04x dbl "
                                        "(%.0f,%.0f,%.0f) mag=%.0f\n",
                                        fi, dx, dy, dz, dmag);
                            }
                        }
                    }
                }

                /* --- Deep actor probe --- */
                fprintf(stderr,
                        "[dump] --- actor probe (first 10) ---\n");
                if (persistent_level != 0) {
                    uint64_t act_data = 0;
                    int32_t act_num = 0;
                    chain_read_tarray(&ctx, persistent_level + 0xe0,
                                      &act_data, &act_num);
                    fprintf(stderr, "[dump] level+0xe0 actors=%d\n",
                            act_num);

                    int ai;
                    for (ai = 0; ai < act_num && ai < 10; ++ai) {
                        uint64_t actor = 0;
                        if (!mem_read_ptr(&ctx.target,
                                          act_data + (uint64_t)ai * 8,
                                          &actor)) {
                            continue;
                        }
                        if (actor == 0) continue;

                        /* scan actor for RootComponent-like ptrs */
                        uint32_t aoff;
                        int rc_hits = 0;
                        fprintf(stderr,
                                "[dump] actor[%d]=0x%llx", ai,
                                (unsigned long long)actor);
                        for (aoff = 0x100; aoff <= 0x500 && rc_hits < 3;
                             aoff += 8) {
                            uint64_t maybe_rc = 0;
                            if (!mem_read_ptr(&ctx.target,
                                              actor + aoff, &maybe_rc)) {
                                continue;
                            }
                            if (maybe_rc == 0) continue;
                            if (!mem_looks_like_uobject(&ctx.target,
                                                        maybe_rc)) {
                                continue;
                            }
                            /* check if RC has position-like data */
                            double pos[3] = {0};
                            mem_read(&ctx.target, maybe_rc + 0x140,
                                     pos, sizeof(pos));
                            double mag = sqrt(pos[0]*pos[0]
                                            + pos[1]*pos[1]
                                            + pos[2]*pos[2]);
                            if (mag > 10.0 && mag < 1e8) {
                                fprintf(stderr,
                                        " RC+0x%x=0x%llx "
                                        "pos(%.0f,%.0f,%.0f)",
                                        aoff,
                                        (unsigned long long)maybe_rc,
                                        pos[0], pos[1], pos[2]);
                                rc_hits++;
                            }
                            /* try float position too */
                            float fpos[3] = {0};
                            mem_read(&ctx.target, maybe_rc + 0x140,
                                     fpos, sizeof(fpos));
                            double fmag = sqrt((double)fpos[0]*fpos[0]
                                             + (double)fpos[1]*fpos[1]
                                             + (double)fpos[2]*fpos[2]);
                            if (fmag > 10.0 && fmag < 1e8 && mag <= 10.0) {
                                fprintf(stderr,
                                        " RC+0x%x=0x%llx "
                                        "fpos(%.0f,%.0f,%.0f)",
                                        aoff,
                                        (unsigned long long)maybe_rc,
                                        fpos[0], fpos[1], fpos[2]);
                                rc_hits++;
                            }
                        }
                        fprintf(stderr, "%s\n",
                                rc_hits == 0 ? " no-RC" : "");
                    }
                }

                /* --- PCM data map (which regions have data) --- */
                fprintf(stderr,
                        "[dump] --- PCM=0x%llx data map ---\n",
                        (unsigned long long)pcm);
                if (pcm != 0) {
                    uint8_t chunk[0x100];
                    for (doff = 0x0; doff <= 0x3000; doff += 0x100) {
                        int nonzero = 0;
                        int ci;
                        if (!mem_read(&ctx.target, pcm + doff,
                                      chunk, sizeof(chunk))) {
                            continue;
                        }
                        for (ci = 0; ci < 0x100; ++ci) {
                            if (chunk[ci] != 0) nonzero++;
                        }
                        if (nonzero > 16) {
                            fprintf(stderr,
                                    "[dump] PCM+0x%04x..%04x: "
                                    "%d/256 non-zero",
                                    doff, doff + 0xFF, nonzero);
                            /* check for position doubles */
                            int di;
                            for (di = 0; di + 24 <= 0x100; di += 8) {
                                double d3[3];
                                double dm;
                                memcpy(d3, chunk + di, 24);
                                if (d3[0] == 0.0 && d3[1] == 0.0
                                    && d3[2] == 0.0) {
                                    continue;
                                }
                                dm = sqrt(d3[0]*d3[0]
                                        + d3[1]*d3[1]
                                        + d3[2]*d3[2]);
                                if (dm > 100.0 && dm < 1e8
                                    && isfinite(d3[0])
                                    && isfinite(d3[1])
                                    && isfinite(d3[2])) {
                                    fprintf(stderr,
                                            " d+0x%x(%.0f,%.0f,%.0f)",
                                            di, d3[0], d3[1], d3[2]);
                                    break;
                                }
                            }
                            /* check float FOV in chunk */
                            for (di = 0; di + 4 <= 0x100; di += 4) {
                                float fv;
                                memcpy(&fv, chunk + di, 4);
                                if (fv > 50.0f && fv < 140.0f) {
                                    fprintf(stderr,
                                            " f+0x%x=%.1f",
                                            di, fv);
                                    break;
                                }
                            }
                            fprintf(stderr, "\n");
                        }
                    }
                }

                /* --- Scan A: GameInstance world scan --- */
                fprintf(stderr,
                        "[dump] --- GameInstance world scan ---\n");
                {
                    uint64_t gi = 0;
                    mem_read_ptr(&ctx.target,
                                 world + mutable_off.uworld_owning_game_instance,
                                 &gi);
                    fprintf(stderr, "[dump] GI=0x%llx\n",
                            (unsigned long long)gi);
                    if (gi != 0) {
                        uint32_t gi_off;
                        for (gi_off = 0x0; gi_off <= 0x800; gi_off += 8) {
                            uint64_t cand = 0;
                            uint64_t cand_level = 0;
                            uint64_t cand_act_data = 0;
                            int32_t cand_act_num = 0;

                            if (!mem_read_ptr(&ctx.target, gi + gi_off,
                                              &cand)) {
                                continue;
                            }
                            if (cand == 0 || cand == world) continue;
                            if (!mem_looks_like_uobject(&ctx.target, cand)) {
                                continue;
                            }

                            /* Candidato: check PersistentLevel pattern */
                            if (!mem_read_ptr(&ctx.target, cand + 0x20,
                                              &cand_level)) {
                                continue;
                            }
                            if (cand_level == 0) continue;
                            if (!mem_looks_like_uobject(&ctx.target,
                                                        cand_level)) {
                                continue;
                            }

                            /* Actors nel level */
                            if (!mem_read_ptr(&ctx.target,
                                              cand_level + 0xe0,
                                              &cand_act_data)) {
                                continue;
                            }
                            if (!mem_read_i32(&ctx.target,
                                              cand_level + 0xe0 + 8,
                                              &cand_act_num)) {
                                continue;
                            }
                            if (cand_act_num <= 0 || cand_act_num > 100000) {
                                continue;
                            }

                            fprintf(stderr,
                                    "[dump] GI+0x%03x -> world=0x%llx "
                                    "level=0x%llx actors=%d\n",
                                    gi_off, (unsigned long long)cand,
                                    (unsigned long long)cand_level,
                                    cand_act_num);
                        }
                    }
                }

                /* --- Scan B: GWorld RVA vicinity (+-0x2000) --- */
                fprintf(stderr,
                        "[dump] --- GWorld RVA vicinity scan ---\n");
                {
                    uint8_t rva_buf[0x4000];
                    uint64_t rva_base = ctx.target.module_base
                                      + mutable_off.gworld_rva - 0x2000;
                    if (mem_read(&ctx.target, rva_base,
                                 rva_buf, sizeof(rva_buf))) {
                        int ri;
                        for (ri = 0; ri < 0x4000; ri += 8) {
                            uint64_t cand = 0;
                            uint64_t cand_level = 0;
                            uint64_t cand_act_data = 0;
                            int32_t cand_act_num = 0;

                            if (ri == 0x2000) continue; /* skip GWorld */

                            memcpy(&cand, rva_buf + ri, 8);
                            if (cand == 0 || cand == world) continue;
                            if (!mem_ptr_plausible(cand)) continue;
                            if (!mem_looks_like_uobject(&ctx.target, cand)) {
                                continue;
                            }

                            if (!mem_read_ptr(&ctx.target, cand + 0x20,
                                              &cand_level)) {
                                continue;
                            }
                            if (cand_level == 0) continue;
                            if (!mem_looks_like_uobject(&ctx.target,
                                                        cand_level)) {
                                continue;
                            }
                            if (!mem_read_ptr(&ctx.target,
                                              cand_level + 0xe0,
                                              &cand_act_data)) {
                                continue;
                            }
                            if (!mem_read_i32(&ctx.target,
                                              cand_level + 0xe0 + 8,
                                              &cand_act_num)) {
                                continue;
                            }
                            if (cand_act_num <= 0 || cand_act_num > 100000) {
                                continue;
                            }

                            fprintf(stderr,
                                    "[dump] RVA%+d (0x%llx) -> "
                                    "world=0x%llx level=0x%llx actors=%d\n",
                                    ri - 0x2000,
                                    (unsigned long long)(rva_base + ri),
                                    (unsigned long long)cand,
                                    (unsigned long long)cand_level,
                                    cand_act_num);
                        }
                    } else {
                        fprintf(stderr,
                                "[dump] RVA bulk read failed\n");
                    }
                }

                /* --- Scan C: check se GWorld cambia tra i frame --- */
                fprintf(stderr,
                        "[dump] --- GWorld value=0x%llx ---\n",
                        (unsigned long long)world);

                /* --- Scan D: PlayerState diff-scan for position --- */
                fprintf(stderr,
                        "[dump] --- PS diff-scan "
                        "(w+0x270 -> +0x138, 1.5s gap) ---\n");
                {
                    uint64_t gs_obj = 0;
                    mem_read_ptr(&ctx.target, world + 0x270,
                                 &gs_obj);
                    fprintf(stderr, "[dump] GS=0x%llx\n",
                            (unsigned long long)gs_obj);
                    if (gs_obj != 0) {
                        uint64_t pa_data = 0;
                        int32_t pa_num = 0;
                        chain_read_tarray(&ctx, gs_obj + 0x138,
                                          &pa_data, &pa_num);
                        fprintf(stderr,
                                "[dump] PA: data=0x%llx num=%d\n",
                                (unsigned long long)pa_data,
                                pa_num);

                        #define PSD_N 15
                        #define PSD_SZ 0x1000
                        static uint8_t psd1[PSD_N][PSD_SZ];
                        static uint8_t psd2[PSD_N][PSD_SZ];
                        uint64_t psd_addr[PSD_N];
                        int psd_idx[PSD_N];
                        int psd_cnt = 0;
                        int pi;

                        /* stride check: count UObjects at stride 8 */
                        int s8_ok = 0, s8_tot = 0;
                        for (pi = 0; pi < pa_num
                             && pi < 40; pi++) {
                            uint64_t v = 0;
                            mem_read_ptr(&ctx.target,
                                pa_data + (uint64_t)pi * 8, &v);
                            if (v != 0 && mem_ptr_plausible(v)) {
                                s8_tot++;
                                if (mem_looks_like_uobject(
                                        &ctx.target, v))
                                    s8_ok++;
                            }
                        }
                        fprintf(stderr,
                            "[dump] PA stride8: %d/%d UObj\n",
                            s8_ok, s8_tot);

                        /* collect valid PSes for diff */
                        for (pi = 0; pi < pa_num
                             && psd_cnt < PSD_N; pi++) {
                            uint64_t ps = 0;
                            if (!mem_read_ptr(&ctx.target,
                                    pa_data + (uint64_t)pi * 8,
                                    &ps))
                                continue;
                            if (ps == 0
                                || !mem_ptr_plausible(ps))
                                continue;
                            if (!mem_looks_like_uobject(
                                    &ctx.target, ps))
                                continue;
                            psd_addr[psd_cnt] = ps;
                            psd_idx[psd_cnt] = pi;
                            memset(psd1[psd_cnt], 0, PSD_SZ);
                            mem_read(&ctx.target, ps,
                                     psd1[psd_cnt], PSD_SZ);
                            psd_cnt++;
                        }

                        fprintf(stderr,
                            "[dump] PS snap1: %d valid,"
                            " sleep 1.5s\n",
                            psd_cnt);
                        sleep_ns(1500000000L);

                        for (pi = 0; pi < psd_cnt; pi++) {
                            memset(psd2[pi], 0, PSD_SZ);
                            mem_read(&ctx.target,
                                     psd_addr[pi],
                                     psd2[pi], PSD_SZ);
                        }

                        /* find changing position offsets */
                        #define PSD_MAXC 64
                        struct {
                            uint32_t off;
                            int votes;
                            bool is_float;
                        } psc[PSD_MAXC];
                        int npc = 0;
                        int ps_movers = 0;

                        for (pi = 0; pi < psd_cnt; pi++) {
                            uint32_t si;
                            int hits = 0;
                            /* doubles */
                            for (si = 0x40;
                                 si + 24 <= PSD_SZ
                                 && hits < 5;
                                 si += 8) {
                                double a[3], b[3];
                                memcpy(a, psd1[pi] + si, 24);
                                memcpy(b, psd2[pi] + si, 24);
                                if (a[0] == b[0]
                                    && a[1] == b[1]
                                    && a[2] == b[2])
                                    continue;
                                if (!isfinite(b[0])
                                    || !isfinite(b[1])
                                    || !isfinite(b[2]))
                                    continue;
                                double m = sqrt(
                                    b[0]*b[0] + b[1]*b[1]
                                    + b[2]*b[2]);
                                if (m < 500.0 || m > 1e7)
                                    continue;
                                int nz = (fabs(b[0]) > 1.0)
                                       + (fabs(b[1]) > 1.0)
                                       + (fabs(b[2]) > 1.0);
                                if (nz < 2) continue;
                                fprintf(stderr,
                                    "[dump] PSD[%d/%d]+0x%03x"
                                    " dbl MOVE "
                                    "(%.0f,%.0f,%.0f)->"
                                    "(%.0f,%.0f,%.0f)\n",
                                    pi, psd_idx[pi], si,
                                    a[0], a[1], a[2],
                                    b[0], b[1], b[2]);
                                hits++;
                                int ci;
                                bool fnd = false;
                                for (ci = 0; ci < npc; ci++) {
                                    if (psc[ci].off == si
                                        && !psc[ci].is_float) {
                                        psc[ci].votes++;
                                        fnd = true;
                                        break;
                                    }
                                }
                                if (!fnd && npc < PSD_MAXC) {
                                    psc[npc].off = si;
                                    psc[npc].votes = 1;
                                    psc[npc].is_float = false;
                                    npc++;
                                }
                            }
                            /* floats */
                            for (si = 0x40;
                                 si + 12 <= PSD_SZ
                                 && hits < 8;
                                 si += 4) {
                                float a[3], b[3];
                                memcpy(a, psd1[pi] + si, 12);
                                memcpy(b, psd2[pi] + si, 12);
                                if (a[0] == b[0]
                                    && a[1] == b[1]
                                    && a[2] == b[2])
                                    continue;
                                if (!isfinite(b[0])
                                    || !isfinite(b[1])
                                    || !isfinite(b[2]))
                                    continue;
                                double m = sqrt(
                                    (double)b[0]*b[0]
                                    + (double)b[1]*b[1]
                                    + (double)b[2]*b[2]);
                                if (m < 500.0 || m > 1e7)
                                    continue;
                                int nz =
                                    (fabsf(b[0]) > 1.0f)
                                  + (fabsf(b[1]) > 1.0f)
                                  + (fabsf(b[2]) > 1.0f);
                                if (nz < 2) continue;
                                fprintf(stderr,
                                    "[dump] PSD[%d/%d]+0x%03x"
                                    " flt MOVE "
                                    "(%.0f,%.0f,%.0f)->"
                                    "(%.0f,%.0f,%.0f)\n",
                                    pi, psd_idx[pi], si,
                                    a[0], a[1], a[2],
                                    b[0], b[1], b[2]);
                                hits++;
                                int ci;
                                bool fnd = false;
                                for (ci = 0; ci < npc; ci++) {
                                    if (psc[ci].off == si
                                        && psc[ci].is_float) {
                                        psc[ci].votes++;
                                        fnd = true;
                                        break;
                                    }
                                }
                                if (!fnd && npc < PSD_MAXC) {
                                    psc[npc].off = si;
                                    psc[npc].votes = 1;
                                    psc[npc].is_float = true;
                                    npc++;
                                }
                            }
                            if (hits > 0) ps_movers++;
                            if (hits == 0 && pi < 5) {
                                fprintf(stderr,
                                    "[dump] PSD[%d/%d] "
                                    "no movement\n",
                                    pi, psd_idx[pi]);
                            }
                        }

                        /* also dump static positions (nz>=1)
                           for context */
                        for (pi = 0; pi < psd_cnt
                             && pi < 5; pi++) {
                            uint32_t si;
                            int sh = 0;
                            for (si = 0x40;
                                 si + 24 <= PSD_SZ
                                 && sh < 3;
                                 si += 8) {
                                double d[3];
                                memcpy(d, psd2[pi] + si, 24);
                                if (!isfinite(d[0])
                                    || !isfinite(d[1])
                                    || !isfinite(d[2]))
                                    continue;
                                int nz = (d[0] != 0.0)
                                       + (d[1] != 0.0)
                                       + (d[2] != 0.0);
                                if (nz < 1) continue;
                                double m = sqrt(
                                    d[0]*d[0] + d[1]*d[1]
                                    + d[2]*d[2]);
                                if (m > 500.0 && m < 1e7) {
                                    fprintf(stderr,
                                        "[dump] PS[%d]+0x%03x"
                                        " dbl (%.1f,%.1f,"
                                        "%.1f) m=%.0f\n",
                                        psd_idx[pi], si,
                                        d[0], d[1], d[2], m);
                                    sh++;
                                }
                            }
                        }

                        /* pick best offset */
                        uint32_t best_off = 0;
                        int best_v = 0;
                        bool best_fl = false;
                        {
                            int ci;
                            for (ci = 0; ci < npc; ci++) {
                                fprintf(stderr,
                                    "[dump] PSD cand: "
                                    "+0x%03x %s votes=%d\n",
                                    psc[ci].off,
                                    psc[ci].is_float
                                        ? "flt" : "dbl",
                                    psc[ci].votes);
                                if (psc[ci].votes > best_v) {
                                    best_v = psc[ci].votes;
                                    best_off = psc[ci].off;
                                    best_fl = psc[ci].is_float;
                                }
                            }
                        }

                        fprintf(stderr,
                            "[dump] PSD result: %d movers,"
                            " %d cands,"
                            " best=+0x%03x %s (%d votes)\n",
                            ps_movers, npc, best_off,
                            best_fl ? "flt" : "dbl", best_v);

                        if (best_v >= 2) {
                            ps_pos_offset = best_off;
                            ps_pos_is_float = best_fl;
                            chain_set_ps_direct_offset(
                                best_off, best_fl);
                        }
                    }
                }

                /* --- Scan E: deep RC double map --- */
                fprintf(stderr,
                        "[dump] --- deep RC probe "
                        "(w+0x2f0 -> +0x140) ---\n");
                {
                    uint64_t ml_obj = 0;
                    mem_read_ptr(&ctx.target, world + 0x2f0, &ml_obj);
                    if (ml_obj != 0) {
                        uint64_t ma_data = 0;
                        int32_t ma_num = 0;
                        chain_read_tarray(&ctx, ml_obj + 0x140,
                                          &ma_data, &ma_num);
                        fprintf(stderr,
                                "[dump] ML=0x%llx MA num=%d\n",
                                (unsigned long long)ml_obj, ma_num);
                        int rc_found = 0;
                        int mi2;
                        int ma_lim = ma_num < 60 ? ma_num : 60;
                        for (mi2 = 0; mi2 < ma_lim
                             && rc_found < 5; ++mi2) {
                            uint64_t actor = 0;
                            if (!mem_read_ptr(&ctx.target,
                                    ma_data + (uint64_t)mi2 * 8,
                                    &actor)) {
                                continue;
                            }
                            if (actor == 0) continue;
                            if (!mem_looks_like_uobject(&ctx.target,
                                                        actor)) {
                                continue;
                            }
                            /* read actor to find RC ptrs */
                            uint8_t ab[0x300];
                            if (!mem_read(&ctx.target, actor,
                                          ab, sizeof(ab))) {
                                continue;
                            }
                            /* find first UObject ptr in
                               +0x100..+0x280 = RC candidate */
                            uint32_t roff;
                            uint64_t rc = 0;
                            for (roff = 0x100; roff <= 0x280;
                                 roff += 8) {
                                uint64_t cand = 0;
                                memcpy(&cand, ab + roff, 8);
                                if (cand == 0) continue;
                                if (!mem_ptr_plausible(cand)) continue;
                                if (!mem_looks_like_uobject(
                                         &ctx.target, cand)) {
                                    continue;
                                }
                                rc = cand;
                                break;
                            }
                            if (rc == 0) continue;
                            rc_found++;
                            fprintf(stderr,
                                    "[dump] MA[%d]=0x%llx "
                                    "RC+0x%03x=0x%llx\n",
                                    mi2,
                                    (unsigned long long)actor,
                                    roff,
                                    (unsigned long long)rc);
                            /* read full RC 0x600 bytes */
                            uint8_t rb[0x600];
                            if (!mem_read(&ctx.target, rc,
                                          rb, sizeof(rb))) {
                                fprintf(stderr,
                                        "[dump]  RC read fail\n");
                                continue;
                            }
                            /* dump INDIVIDUAL doubles
                               |val| 50..500000 */
                            int dhit = 0;
                            uint32_t di;
                            for (di = 0x28; di + 8 <= 0x600
                                 && dhit < 20; di += 8) {
                                double dv;
                                memcpy(&dv, rb + di, 8);
                                if (!isfinite(dv)) continue;
                                double av = dv < 0 ? -dv : dv;
                                if (av >= 50.0 && av <= 500000.0) {
                                    fprintf(stderr,
                                            "[dump]  RC+0x%03x "
                                            "d=%.2f\n",
                                            di, dv);
                                    dhit++;
                                }
                            }
                            /* dump INDIVIDUAL floats
                               |val| 50..500000 */
                            int fhit = 0;
                            for (di = 0x28; di + 4 <= 0x600
                                 && fhit < 20; di += 4) {
                                float fv;
                                memcpy(&fv, rb + di, 4);
                                if (!isfinite(fv)) continue;
                                double av = fv < 0 ? -fv : fv;
                                if (av >= 50.0 && av <= 500000.0) {
                                    fprintf(stderr,
                                            "[dump]  RC+0x%03x "
                                            "f=%.2f\n",
                                            di, fv);
                                    fhit++;
                                }
                            }
                            if (dhit == 0 && fhit == 0) {
                                fprintf(stderr,
                                        "[dump]  no coords\n");
                            }
                            /* also dump actor itself
                               for individual doubles */
                            uint8_t abig[0xC00];
                            if (mem_read(&ctx.target, actor,
                                         abig, sizeof(abig))) {
                                int ahit = 0;
                                for (di = 0x80; di + 8 <= 0xC00
                                     && ahit < 10; di += 8) {
                                    double dv;
                                    memcpy(&dv, abig + di, 8);
                                    if (!isfinite(dv)) continue;
                                    double av = dv < 0 ? -dv : dv;
                                    if (av >= 500.0
                                        && av <= 500000.0) {
                                        fprintf(stderr,
                                            "[dump]  ACT+0x%03x "
                                            "d=%.2f\n",
                                            di, dv);
                                        ahit++;
                                    }
                                }
                            }
                        }
                        if (rc_found == 0) {
                            fprintf(stderr,
                                    "[dump] no RC found in "
                                    "first %d actors\n", ma_lim);
                        }
                    }
                }

                /* --- Scan E2: LocalPlayer chain
                       for ViewProjectionMatrix --- */
                fprintf(stderr,
                        "[dump] --- LP ViewProjection scan ---\n");
                {
                    uint64_t gi2 = 0;
                    uint64_t lp_arr = 0;
                    uint64_t lp = 0;
                    mem_read_ptr(&ctx.target,
                        world + mutable_off.uworld_owning_game_instance,
                        &gi2);
                    if (gi2 != 0) {
                        mem_read_ptr(&ctx.target,
                            gi2 + mutable_off.ugameinstance_local_players,
                            &lp_arr);
                    }
                    if (lp_arr != 0) {
                        mem_read_ptr(&ctx.target, lp_arr, &lp);
                    }
                    fprintf(stderr, "[dump] LP=0x%llx\n",
                            (unsigned long long)lp);
                    if (lp != 0) {
                        /* scan LP for UObject ptrs
                           (ViewportClient) */
                        uint8_t lpb[0x300];
                        if (mem_read(&ctx.target, lp,
                                     lpb, sizeof(lpb))) {
                            fprintf(stderr,
                                    "[dump] LP UObj ptrs:\n");
                            uint32_t li;
                            for (li = 0x28; li + 8 <= 0x300;
                                 li += 8) {
                                uint64_t vp = 0;
                                memcpy(&vp, lpb + li, 8);
                                if (vp == 0) continue;
                                if (!mem_ptr_plausible(vp)) continue;
                                if (!mem_looks_like_uobject(
                                         &ctx.target, vp)) {
                                    continue;
                                }
                                fprintf(stderr,
                                        "[dump]  LP+0x%03x"
                                        "=0x%llx",
                                        li,
                                        (unsigned long long)vp);
                                /* check if this obj has a
                                   4x4 float matrix anywhere
                                   (16 floats, det != 0) */
                                uint8_t vb[0x800];
                                if (mem_read(&ctx.target, vp,
                                             vb, sizeof(vb))) {
                                    uint32_t mi3;
                                    for (mi3 = 0x40;
                                         mi3 + 64 <= 0x800;
                                         mi3 += 0x10) {
                                        float m[16];
                                        memcpy(m, vb + mi3, 64);
                                        bool ok = true;
                                        int mj;
                                        int nzm = 0;
                                        for (mj = 0; mj < 16;
                                             ++mj) {
                                            if (!isfinite(m[mj])) {
                                                ok = false;
                                                break;
                                            }
                                            if (m[mj] != 0.0f)
                                                nzm++;
                                        }
                                        if (!ok || nzm < 6) continue;
                                        /* check if looks like
                                           view matrix:
                                           row magnitudes ~1 */
                                        double r0 = sqrt(
                                            (double)m[0]*m[0]
                                            + (double)m[1]*m[1]
                                            + (double)m[2]*m[2]);
                                        double r1 = sqrt(
                                            (double)m[4]*m[4]
                                            + (double)m[5]*m[5]
                                            + (double)m[6]*m[6]);
                                        if (r0 > 0.1 && r0 < 10.0
                                            && r1 > 0.1
                                            && r1 < 10.0) {
                                            fprintf(stderr,
                                                " MAT+0x%03x "
                                                "r0=%.3f r1=%.3f "
                                                "[%.4f %.4f %.4f "
                                                "%.4f / %.4f %.4f "
                                                "%.4f %.4f]",
                                                mi3,
                                                r0, r1,
                                                m[0], m[1],
                                                m[2], m[3],
                                                m[4], m[5],
                                                m[6], m[7]);
                                            break;
                                        }
                                    }
                                }
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                }

                /* --- Scan F: PC ControlRotation scan --- */
                fprintf(stderr,
                        "[dump] --- PC ControlRotation ---\n");
                {
                    uint64_t pc = 0;
                    uint64_t lp = 0;
                    uint64_t lp_arr = 0;
                    uint64_t gi_f = 0;
                    mem_read_ptr(&ctx.target,
                                 world + mutable_off.uworld_owning_game_instance,
                                 &gi_f);
                    if (gi_f != 0) {
                        mem_read_ptr(&ctx.target,
                                     gi_f + mutable_off.ugameinstance_local_players,
                                     &lp_arr);
                    }
                    if (lp_arr != 0) {
                        mem_read_ptr(&ctx.target, lp_arr, &lp);
                    }
                    if (lp != 0) {
                        mem_read_ptr(&ctx.target,
                                     lp + mutable_off.ulocalplayer_player_controller,
                                     &pc);
                    }
                    fprintf(stderr, "[dump] PC=0x%llx\n",
                            (unsigned long long)pc);
                    if (pc != 0) {
                        uint8_t pc_buf[0x600];
                        if (mem_read(&ctx.target, pc,
                                     pc_buf, sizeof(pc_buf))) {
                            /* scan for FRotator (3 doubles)
                               with plausible angle range
                               -PI..PI or -180..180 */
                            int ci;
                            fprintf(stderr,
                                    "[dump] PC angle scan "
                                    "(doubles):\n");
                            for (ci = 0; ci + 24 <= 0x600;
                                 ci += 8) {
                                double a[3];
                                memcpy(a, pc_buf + ci, 24);
                                if (!isfinite(a[0])
                                    || !isfinite(a[1])
                                    || !isfinite(a[2])) {
                                    continue;
                                }
                                int nz = (a[0] != 0.0)
                                       + (a[1] != 0.0)
                                       + (a[2] != 0.0);
                                if (nz < 1) continue;
                                /* degrees: -360..360 */
                                bool deg = true;
                                int di;
                                for (di = 0; di < 3; ++di) {
                                    if (a[di] != 0.0
                                        && (a[di] < -360.0
                                            || a[di] > 360.0)) {
                                        deg = false;
                                    }
                                }
                                if (deg && nz >= 1) {
                                    fprintf(stderr,
                                            "[dump] PC+0x%03x "
                                            "deg? (%.2f,%.2f,%.2f)\n",
                                            ci, a[0], a[1], a[2]);
                                }
                            }
                            /* also float angles */
                            fprintf(stderr,
                                    "[dump] PC angle scan "
                                    "(floats):\n");
                            for (ci = 0; ci + 12 <= 0x600;
                                 ci += 4) {
                                float a[3];
                                memcpy(a, pc_buf + ci, 12);
                                if (!isfinite(a[0])
                                    || !isfinite(a[1])
                                    || !isfinite(a[2])) {
                                    continue;
                                }
                                int nz = (a[0] != 0.0f)
                                       + (a[1] != 0.0f)
                                       + (a[2] != 0.0f);
                                if (nz < 2) continue;
                                bool deg = true;
                                int di;
                                for (di = 0; di < 3; ++di) {
                                    if (a[di] != 0.0f
                                        && (a[di] < -360.0f
                                            || a[di] > 360.0f)) {
                                        deg = false;
                                    }
                                }
                                if (deg) {
                                    fprintf(stderr,
                                            "[dump] PC+0x%03x "
                                            "fdeg? "
                                            "(%.2f,%.2f,%.2f)\n",
                                            ci,
                                            a[0], a[1], a[2]);
                                }
                            }
                        }
                    }
                }

                /* --- Scan G: FTransform hunt via Scale3D --- */
                fprintf(stderr,
                        "[dump] --- FTransform hunt (Scale3D) ---\n");
                {
                    uint64_t ml_obj = 0;
                    mem_read_ptr(&ctx.target, world + 0x2f0, &ml_obj);
                    if (ml_obj != 0) {
                        uint64_t ma_data = 0;
                        int32_t ma_num = 0;
                        chain_read_tarray(&ctx, ml_obj + 0x140,
                                          &ma_data, &ma_num);
                        fprintf(stderr,
                                "[dump] ML=0x%llx MA=%d\n",
                                (unsigned long long)ml_obj, ma_num);
                        if (ma_num > 10) {
                            match_tarray_obj = ml_obj;
                            match_actors_avail = true;

                            int ft_hits = 0;
                            uint32_t ft_consensus = 0;
                            int ft_agree = 0;
                            bool ft_float = false;
                            int ft_step = ma_num > 40
                                        ? (ma_num / 20) : 2;
                            int mi;
                            for (mi = 5;
                                 mi < ma_num && ft_hits < 20;
                                 mi += ft_step) {
                                uint64_t actor = 0;
                                uint64_t rc = 0;
                                uint32_t t_off = 0;
                                bool t_float = false;
                                vec3 t_pos;
                                if (!mem_read_u64(&ctx.target,
                                        ma_data + (uint64_t)mi * 8,
                                        &actor)) {
                                    continue;
                                }
                                if (actor == 0) continue;
                                if (!mem_ptr_plausible(actor)) {
                                    uint32_t al =
                                        (uint32_t)(actor & 0xFFFFFFFF);
                                    uint32_t ah =
                                        (uint32_t)(actor >> 32);
                                    if (guobj_found && al >= 2
                                        && al <= 500000
                                        && ah == al) {
                                        uint64_t ar = 0;
                                        if (chain_resolve_fobjectptr(
                                                &ctx, guobj_objects,
                                                guobj_item_size,
                                                actor, &ar,
                                                guobj_direct)
                                            && ar != 0
                                            && mem_ptr_plausible(ar))
                                            actor = ar;
                                        else
                                            continue;
                                    } else
                                        continue;
                                }
                                /* try RC at +0x1B0 (Win SDK),
                                 * fallback +0x100 (Android empirical) */
                                {
                                    static const uint32_t rc_try[] =
                                        {0x1B0, 0x100};
                                    int ri;
                                    for (ri = 0; ri < 2 && rc == 0;
                                         ri++) {
                                        uint64_t rc_raw = 0;
                                        mem_read_u64(&ctx.target,
                                            actor + rc_try[ri],
                                            &rc_raw);
                                        if (rc_raw != 0
                                            && mem_ptr_plausible(
                                                rc_raw)) {
                                            rc = rc_raw;
                                        }
                                    }
                                }
                                if (rc == 0
                                    || !mem_ptr_plausible(rc)) {
                                    continue;
                                }
                                if (!chain_find_ftransform_in_rc(
                                        &ctx, rc, 0xC00,
                                        &t_off, &t_float, &t_pos)) {
                                    continue;
                                }
                                fprintf(stderr,
                                    "[dump] MA[%d] FT@RC+0x%03x "
                                    "%s (%.0f,%.0f,%.0f)\n",
                                    mi, t_off,
                                    t_float ? "float" : "double",
                                    t_pos.x, t_pos.y, t_pos.z);
                                ft_hits++;
                                if (ft_consensus == 0) {
                                    ft_consensus = t_off;
                                    ft_float = t_float;
                                    ft_agree = 1;
                                } else if (t_off == ft_consensus) {
                                    ft_agree++;
                                }
                            }
                            fprintf(stderr,
                                "[dump] FT: hits=%d off=0x%x "
                                "agree=%d %s\n",
                                ft_hits, ft_consensus, ft_agree,
                                ft_float ? "float" : "double");
                            if (ft_agree >= 3) {
                                ftransform_trans_off = ft_consensus;
                                ftransform_is_float = ft_float;
                                ftransform_locked = true;
                                mutable_off.aactor_root_component
                                    = 0x1B0;
                                mutable_off.has_aactor_root_component
                                    = true;
                                mutable_off.uscene_relative_location
                                    = ft_consensus;
                                mutable_off.has_uscene_relative_location
                                    = true;
                                mutable_off.uscene_location_is_float
                                    = ft_float;
                                position_locked = true;
                                fprintf(stderr,
                                    "[dump] LOCKED rc=+0x1B0 "
                                    "loc=RC+0x%x %s\n",
                                    ft_consensus,
                                    ft_float ? "float" : "double");
                            }

                            /* --- MA vec3 autoscan via RC+0x1B0 --- */
                            {
                                fprintf(stderr,
                                    "[dump] --- MA vec3 autoscan ---\n");
                                #define MAS_N 20
                                uint64_t mas_rc[MAS_N];
                                int mas_count = 0;
                                int mas_step = ma_num > 60
                                    ? (ma_num / 20) : 3;
                                for (int si = 3;
                                     si < ma_num && mas_count < MAS_N;
                                     si += mas_step) {
                                    uint64_t sa = 0;
                                    if (!mem_read_ptr(&ctx.target,
                                            ma_data + (uint64_t)si * 8,
                                            &sa))
                                        continue;
                                    if (sa == 0
                                        || !mem_ptr_plausible(sa))
                                        continue;
                                    uint64_t sr = 0;
                                    mem_read_ptr(&ctx.target,
                                        sa + 0x1B0, &sr);
                                    if (sr == 0
                                        || !mem_ptr_plausible(sr)) {
                                        sr = 0;
                                        mem_read_ptr(&ctx.target,
                                            sa + 0x100, &sr);
                                    }
                                    if (sr == 0
                                        || !mem_ptr_plausible(sr))
                                        continue;
                                    mas_rc[mas_count++] = sr;
                                }
                                fprintf(stderr,
                                    "[dump] MAS: %d RCs via +0x1B0\n",
                                    mas_count);
                                if (mas_count >= 5) {
                                    uint32_t best_off = 0;
                                    int best_count = 0;
                                    bool best_float = true;
                                    /* float scan */
                                    for (uint32_t lo = 0x40;
                                         lo + 12 <= 0xC00; lo += 4) {
                                        vec3 pv[MAS_N];
                                        int pc = 0;
                                        for (int ri = 0;
                                             ri < mas_count; ri++) {
                                            float fv[3];
                                            if (!mem_read(&ctx.target,
                                                    mas_rc[ri] + lo,
                                                    fv, 12))
                                                continue;
                                            vec3 p = vec3_make(
                                                (double)fv[0],
                                                (double)fv[1],
                                                (double)fv[2]);
                                            if (!vec3_finite(p))
                                                continue;
                                            if (!vec3_plausible(
                                                    p, 2e7))
                                                continue;
                                            double len =
                                                vec3_length(p);
                                            if (len < 100.0
                                                || len > 1e7)
                                                continue;
                                            int nz = 0;
                                            if (fabs(p.x) > 10.0)
                                                nz++;
                                            if (fabs(p.y) > 10.0)
                                                nz++;
                                            if (fabs(p.z) > 10.0)
                                                nz++;
                                            if (nz < 2) continue;
                                            pv[pc++] = p;
                                        }
                                        if (pc < 3) continue;
                                        int diverse = 0;
                                        for (int da = 0;
                                             da < pc - 1
                                             && diverse < 3; da++) {
                                            for (int db = da + 1;
                                                 db < pc; db++) {
                                                vec3 dd = vec3_sub(
                                                    pv[da], pv[db]);
                                                if (vec3_length(dd)
                                                    > 500.0) {
                                                    diverse++;
                                                    break;
                                                }
                                            }
                                        }
                                        if (diverse >= 3
                                            && pc > best_count) {
                                            best_off = lo;
                                            best_count = pc;
                                            best_float = true;
                                        }
                                    }
                                    /* double scan */
                                    for (uint32_t lo = 0x40;
                                         lo + 24 <= 0xC00; lo += 8) {
                                        vec3 pv[MAS_N];
                                        int pc = 0;
                                        for (int ri = 0;
                                             ri < mas_count; ri++) {
                                            double dv[3];
                                            if (!mem_read(&ctx.target,
                                                    mas_rc[ri] + lo,
                                                    dv, 24))
                                                continue;
                                            vec3 p = vec3_make(
                                                dv[0], dv[1], dv[2]);
                                            if (!vec3_finite(p))
                                                continue;
                                            if (!vec3_plausible(
                                                    p, 2e7))
                                                continue;
                                            double len =
                                                vec3_length(p);
                                            if (len < 100.0
                                                || len > 1e7)
                                                continue;
                                            int nz = 0;
                                            if (fabs(p.x) > 10.0)
                                                nz++;
                                            if (fabs(p.y) > 10.0)
                                                nz++;
                                            if (fabs(p.z) > 10.0)
                                                nz++;
                                            if (nz < 2) continue;
                                            pv[pc++] = p;
                                        }
                                        if (pc < 3) continue;
                                        int diverse = 0;
                                        for (int da = 0;
                                             da < pc - 1
                                             && diverse < 3; da++) {
                                            for (int db = da + 1;
                                                 db < pc; db++) {
                                                vec3 dd = vec3_sub(
                                                    pv[da], pv[db]);
                                                if (vec3_length(dd)
                                                    > 500.0) {
                                                    diverse++;
                                                    break;
                                                }
                                            }
                                        }
                                        if (diverse >= 3
                                            && pc > best_count) {
                                            best_off = lo;
                                            best_count = pc;
                                            best_float = false;
                                        }
                                    }
                                    if (best_count >= 3) {
                                        fprintf(stderr,
                                            "[dump] MAS LOCKED: "
                                            "RC+0x1B0 "
                                            "loc=+0x%x %s "
                                            "(%d/%d actors)\n",
                                            best_off,
                                            best_float
                                                ? "float" : "double",
                                            best_count, mas_count);
                                        mutable_off
                                            .aactor_root_component
                                                = 0x1B0;
                                        mutable_off
                                            .has_aactor_root_component
                                                = true;
                                        mutable_off
                                            .uscene_relative_location
                                                = best_off;
                                        mutable_off
                                            .has_uscene_relative_location
                                                = true;
                                        mutable_off
                                            .uscene_location_is_float
                                                = best_float;
                                        position_locked = true;
                                        /* log a few sample positions */
                                        for (int si = 0;
                                             si < mas_count
                                             && si < 3; si++) {
                                            if (best_float) {
                                                float sv[3];
                                                mem_read(&ctx.target,
                                                    mas_rc[si]
                                                    + best_off,
                                                    sv, 12);
                                                fprintf(stderr,
                                                    "[dump] MAS[%d] "
                                                    "(%.0f,%.0f,"
                                                    "%.0f)\n",
                                                    si, (double)sv[0],
                                                    (double)sv[1],
                                                    (double)sv[2]);
                                            } else {
                                                double sv[3];
                                                mem_read(&ctx.target,
                                                    mas_rc[si]
                                                    + best_off,
                                                    sv, 24);
                                                fprintf(stderr,
                                                    "[dump] MAS[%d] "
                                                    "(%.0f,%.0f,"
                                                    "%.0f)\n",
                                                    si, sv[0],
                                                    sv[1], sv[2]);
                                            }
                                        }
                                    } else {
                                        fprintf(stderr,
                                            "[dump] MAS: no "
                                            "consistent offset "
                                            "(best=%d at +0x%x)\n",
                                            best_count, best_off);
                                    }
                                }
                            }
                        }
                    } else {
                        fprintf(stderr,
                                "[dump] w+0x2f0 null, no match actors\n");
                    }

                    /* try PC RC for camera position */
                    {
                        uint64_t pc_rc = 0;
                        uint32_t pc_t = 0;
                        bool pc_fl = false;
                        vec3 pc_pos;
                        mem_read_ptr(&ctx.target,
                                     controller + 0x100, &pc_rc);
                        if (pc_rc != 0 && mem_ptr_plausible(pc_rc)
                            && chain_find_ftransform_in_rc(
                                   &ctx, pc_rc, 0xC00,
                                   &pc_t, &pc_fl, &pc_pos)) {
                            fprintf(stderr,
                                "[dump] PC-cam: RC+0x%03x "
                                "(%.0f,%.0f,%.0f)\n",
                                pc_t, pc_pos.x, pc_pos.y, pc_pos.z);
                        } else {
                            fprintf(stderr,
                                "[dump] PC RC: no FTransform\n");
                        }
                    }
                }

                /* --- Scan H: Differential position hunt --- */
                if (match_actors_avail && match_tarray_obj != 0) {
                    fprintf(stderr,
                        "[dump] --- Diff scan (1.5s gap) ---\n");
                    #define DS_N 20
                    #define DS_SZ 0x600
                    #define DS_RSZ 0x400
                    static uint8_t ds_a1[DS_N][DS_SZ];
                    static uint8_t ds_a2[DS_N][DS_SZ];
                    static uint8_t ds_r1[DS_N][DS_RSZ];
                    static uint8_t ds_r2[DS_N][DS_RSZ];
                    uint64_t ds_act[DS_N];
                    uint64_t ds_rc[DS_N];
                    int ds_orig[DS_N];
                    int ds_cnt = 0;

                    uint64_t ds_data = 0;
                    int32_t ds_num = 0;
                    chain_read_tarray(&ctx,
                        match_tarray_obj + 0x140,
                        &ds_data, &ds_num);

                    /* spread across the whole array */
                    int ds_step = ds_num > DS_N
                        ? ds_num / DS_N : 1;
                    int ds_i;
                    for (ds_i = 0; ds_i < ds_num
                         && ds_cnt < DS_N; ds_i += ds_step) {
                        uint64_t a = 0;
                        uint64_t r = 0;
                        mem_read_ptr(&ctx.target,
                            ds_data + (uint64_t)ds_i * 8,
                            &a);
                        if (a == 0 || !mem_ptr_plausible(a))
                            continue;
                        mem_read_ptr(&ctx.target,
                            a + 0x1B0, &r);
                        if (r == 0 || !mem_ptr_plausible(r)) {
                            r = 0;
                            mem_read_ptr(&ctx.target,
                                a + 0x100, &r);
                        }
                        ds_act[ds_cnt] = a;
                        ds_orig[ds_cnt] = ds_i;
                        ds_rc[ds_cnt] = (r != 0
                            && mem_ptr_plausible(r)) ? r : 0;
                        memset(ds_a1[ds_cnt], 0, DS_SZ);
                        mem_read(&ctx.target, a,
                            ds_a1[ds_cnt], DS_SZ);
                        if (ds_rc[ds_cnt]) {
                            memset(ds_r1[ds_cnt], 0, DS_RSZ);
                            mem_read(&ctx.target, r,
                                ds_r1[ds_cnt], DS_RSZ);
                        }
                        ds_cnt++;
                    }
                    fprintf(stderr,
                        "[dump] DS: %d/%d actors sampled"
                        " (step=%d)\n",
                        ds_cnt, ds_num, ds_step);

                    fprintf(stderr,
                        "[dump] snap1 %d actors,"
                        " sleep 1.5s\n",
                        ds_cnt);
                    sleep_ns(1500000000L);

                    {
                        int di;
                        for (di = 0; di < ds_cnt; di++) {
                            memset(ds_a2[di], 0, DS_SZ);
                            mem_read(&ctx.target,
                                ds_act[di], ds_a2[di], DS_SZ);
                            if (ds_rc[di]) {
                                memset(ds_r2[di], 0, DS_RSZ);
                                mem_read(&ctx.target,
                                    ds_rc[di], ds_r2[di],
                                    DS_RSZ);
                            }
                        }

                        int ds_movers = 0;
                        for (di = 0; di < ds_cnt; di++) {
                            int hits = 0;
                            uint32_t doff;

                            for (doff = 0;
                                 doff + 8 <= DS_SZ
                                 && hits < 10;
                                 doff += 8) {
                                double v1, v2;
                                memcpy(&v1,
                                    ds_a1[di] + doff, 8);
                                memcpy(&v2,
                                    ds_a2[di] + doff, 8);
                                if (v1 == v2) continue;
                                if (!isfinite(v1)
                                    || !isfinite(v2))
                                    continue;
                                double av = fabs(v2);
                                if (av > 50.0
                                    && av < 2e7) {
                                    if (hits == 0) {
                                        fprintf(stderr,
                                            "[dump] DS[%d]"
                                            " MOVE act:\n",
                                            ds_orig[di]);
                                    }
                                    fprintf(stderr,
                                        "[dump]  +0x%03x"
                                        " d: %.1f->%.1f\n",
                                        doff, v1, v2);
                                    hits++;
                                }
                            }

                            for (doff = 0;
                                 doff + 4 <= DS_SZ
                                 && hits < 15;
                                 doff += 4) {
                                float f1, f2;
                                memcpy(&f1,
                                    ds_a1[di] + doff, 4);
                                memcpy(&f2,
                                    ds_a2[di] + doff, 4);
                                if (f1 == f2) continue;
                                if (!isfinite(f1)
                                    || !isfinite(f2))
                                    continue;
                                double af =
                                    fabs((double)f2);
                                if (af > 50.0
                                    && af < 2e7) {
                                    if (hits == 0) {
                                        fprintf(stderr,
                                            "[dump] DS[%d]"
                                            " MOVE act:\n",
                                            ds_orig[di]);
                                    }
                                    fprintf(stderr,
                                        "[dump]  +0x%03x"
                                        " f: %.1f->%.1f\n",
                                        doff, f1, f2);
                                    hits++;
                                }
                            }

                            if (ds_rc[di]) {
                                int rh = 0;
                                for (doff = 0;
                                     doff + 8 <= DS_RSZ
                                     && rh < 10;
                                     doff += 8) {
                                    double v1, v2;
                                    memcpy(&v1,
                                        ds_r1[di] + doff,
                                        8);
                                    memcpy(&v2,
                                        ds_r2[di] + doff,
                                        8);
                                    if (v1 == v2) continue;
                                    if (!isfinite(v1)
                                        || !isfinite(v2))
                                        continue;
                                    double av = fabs(v2);
                                    if (av > 50.0
                                        && av < 2e7) {
                                        if (rh == 0) {
                                            fprintf(stderr,
                                                "[dump]"
                                                " DS[%d]"
                                                " MOVE"
                                                " rc:\n",
                                                ds_orig
                                                    [di]);
                                        }
                                        fprintf(stderr,
                                            "[dump]  RC+"
                                            "0x%03x d:"
                                            " %.1f->%.1f"
                                            "\n",
                                            doff,
                                            v1, v2);
                                        rh++;
                                        hits++;
                                    }
                                }
                            }

                            if (hits > 0) ds_movers++;
                        }
                        fprintf(stderr,
                            "[dump] DS summary: %d/%d"
                            " actors moved\n",
                            ds_movers, ds_cnt);
                    }
                }

                /* --- Pawn finder: scan PC and PlayerStates for
                   UObject pointers with RootComponent + position --- */
                fprintf(stderr,
                    "[dump] --- Pawn finder (PC + PlayerState) ---\n");
                {
                    int pf_total = 0;
                    /* Part A: scan PC 0x0..0xC00 */
                    fprintf(stderr, "[dump] PF-A: scanning PC "
                            "0x%llx +0x0..0xC00\n",
                            (unsigned long long)controller);
                    {
                        uint8_t pc_buf[0xC00];
                        if (mem_read(&ctx.target, controller,
                                     pc_buf, sizeof(pc_buf))) {
                            uint32_t poff;
                            for (poff = 0; poff + 8 <= 0xC00;
                                 poff += 8) {
                                uint64_t cand;
                                memcpy(&cand, pc_buf + poff, 8);
                                if (cand == 0) continue;
                                if (!mem_ptr_plausible(cand))
                                    continue;
                                if (cand == controller) continue;
                                if (cand >= ctx.target.module_base
                                    && cand < ctx.target.module_end)
                                    continue;
                                if (!mem_looks_like_uobject(
                                        &ctx.target, cand))
                                    continue;
                                /* try RC at several offsets */
                                uint64_t rc = 0;
                                uint32_t rc_off = 0;
                                {
                                    static const uint32_t rc_try[]
                                        = {0x1B0, 0x100, 0x130,
                                           0x150, 0x168, 0x180,
                                           0x198, 0x1A0};
                                    int _ri;
                                    for (_ri = 0;
                                         _ri < (int)(sizeof(rc_try)
                                            /sizeof(rc_try[0]));
                                         _ri++) {
                                        uint64_t tmp = 0;
                                        mem_read_ptr(&ctx.target,
                                            cand + rc_try[_ri],
                                            &tmp);
                                        if (tmp != 0
                                            && mem_ptr_plausible(
                                                tmp)) {
                                            rc = tmp;
                                            rc_off = rc_try[_ri];
                                            break;
                                        }
                                    }
                                }
                                if (rc == 0) continue;
                                /* scan RC for position doubles
                                   at several offsets */
                                bool got_pos = false;
                                static const uint32_t pos_offs[]
                                    = {0x110, 0x120, 0x130, 0x140,
                                       0x150, 0x160, 0x1D0, 0x1E0,
                                       0x1F0, 0x200, 0x210, 0x220};
                                int qi;
                                for (qi = 0;
                                     qi < (int)(sizeof(pos_offs)
                                            /sizeof(pos_offs[0]));
                                     qi++) {
                                    double dd[3];
                                    if (!mem_read(&ctx.target,
                                            rc + pos_offs[qi],
                                            dd, sizeof(dd)))
                                        continue;
                                    if (!isfinite(dd[0])
                                        || !isfinite(dd[1])
                                        || !isfinite(dd[2]))
                                        continue;
                                    int nz = (dd[0]!=0.0)
                                           + (dd[1]!=0.0)
                                           + (dd[2]!=0.0);
                                    double mag = sqrt(dd[0]*dd[0]
                                        + dd[1]*dd[1]
                                        + dd[2]*dd[2]);
                                    if (nz >= 2
                                        && mag > 500.0
                                        && mag < 2e7) {
                                        got_pos = true;
                                        fprintf(stderr,
                                            "[dump] PF PC+0x%03x "
                                            "-> 0x%llx RC+0x%x "
                                            "= 0x%llx "
                                            "pos@0x%x "
                                            "(%.1f,%.1f,%.1f)\n",
                                            poff,
                                            (unsigned long long)
                                                cand,
                                            rc_off,
                                            (unsigned long long)rc,
                                            pos_offs[qi],
                                            dd[0], dd[1], dd[2]);
                                        pf_total++;
                                        break;
                                    }
                                }
                                /* also try floats */
                                if (!got_pos) {
                                    for (qi = 0;
                                         qi < (int)(sizeof(pos_offs)
                                                /sizeof(pos_offs[0]));
                                         qi++) {
                                        float ff[3];
                                        if (!mem_read(&ctx.target,
                                                rc + pos_offs[qi],
                                                ff, sizeof(ff)))
                                            continue;
                                        if (!isfinite(ff[0])
                                            || !isfinite(ff[1])
                                            || !isfinite(ff[2]))
                                            continue;
                                        int nz = (ff[0]!=0.0f)
                                               + (ff[1]!=0.0f)
                                               + (ff[2]!=0.0f);
                                        double mag = sqrt(
                                            (double)ff[0]*ff[0]
                                            + (double)ff[1]*ff[1]
                                            + (double)ff[2]*ff[2]);
                                        if (nz >= 2
                                            && mag > 500.0
                                            && mag < 2e7) {
                                            fprintf(stderr,
                                                "[dump] PF PC"
                                                "+0x%03x "
                                                "-> 0x%llx "
                                                "RC+0x%x "
                                                "= 0x%llx "
                                                "fpos@0x%x "
                                                "(%.1f,%.1f,"
                                                "%.1f)\n",
                                                poff,
                                                (unsigned long long)
                                                    cand,
                                                rc_off,
                                                (unsigned long long)
                                                    rc,
                                                pos_offs[qi],
                                                ff[0], ff[1],
                                                ff[2]);
                                            pf_total++;
                                            break;
                                        }
                                    }
                                }
                            }
                        } else {
                            fprintf(stderr,
                                "[dump] PF-A: PC read failed\n");
                        }
                    }

                    /* Part B: scan PlayerStates for pawn ptrs */
                    fprintf(stderr,
                        "[dump] PF-B: scanning PlayerStates\n");
                    {
                        uint64_t gs_obj = 0;
                        mem_read_ptr(&ctx.target,
                                     world + 0x270, &gs_obj);
                        if (gs_obj != 0) {
                            uint64_t pa_data = 0;
                            int32_t pa_num = 0;
                            chain_read_tarray(&ctx,
                                gs_obj + 0x138,
                                &pa_data, &pa_num);
                            int pi;
                            int ps_lim = pa_num < 40 ? pa_num
                                                     : 40;
                            for (pi = 1; pi < ps_lim
                                 && pf_total < 20;
                                 pi += 2) {
                                uint64_t ps = 0;
                                if (!mem_read_ptr(&ctx.target,
                                        pa_data
                                        + (uint64_t)pi * 8,
                                        &ps))
                                    continue;
                                if (ps == 0) continue;
                                uint8_t ps_buf[0x600];
                                if (!mem_read(&ctx.target, ps,
                                        ps_buf,
                                        sizeof(ps_buf)))
                                    continue;
                                uint32_t soff;
                                bool ps_found = false;
                                for (soff = 0x200;
                                     soff + 8 <= 0x600
                                     && !ps_found;
                                     soff += 8) {
                                    uint64_t cand;
                                    memcpy(&cand,
                                           ps_buf + soff, 8);
                                    if (cand == 0) continue;
                                    if (!mem_ptr_plausible(cand))
                                        continue;
                                    if (cand == ps) continue;
                                    if (cand >= ctx.target
                                            .module_base
                                        && cand < ctx.target
                                            .module_end)
                                        continue;
                                    if (!mem_looks_like_uobject(
                                            &ctx.target, cand))
                                        continue;
                                    uint64_t rc = 0;
                                    uint32_t rc_off = 0;
                                    uint64_t tmp = 0;
                                    mem_read_ptr(&ctx.target,
                                        cand + 0x1B0, &tmp);
                                    if (tmp != 0 && mem_ptr_plausible(tmp)) {
                                        rc = tmp;
                                        rc_off = 0x1B0;
                                    } else {
                                        tmp = 0;
                                        mem_read_ptr(&ctx.target,
                                            cand + 0x100, &tmp);
                                        if (tmp != 0 && mem_ptr_plausible(tmp)) {
                                            rc = tmp;
                                            rc_off = 0x100;
                                        }
                                    }
                                    if (rc == 0) continue;
                                    static const uint32_t
                                        pos_offs2[] =
                                        {0x120, 0x130, 0x140,
                                         0x150, 0x160, 0x1D0,
                                         0x1E0, 0x1F0, 0x200,
                                         0x210, 0x220};
                                    int qi;
                                    for (qi = 0;
                                         qi < (int)(sizeof(
                                            pos_offs2)
                                            /sizeof(
                                            pos_offs2[0]));
                                         qi++) {
                                        double dd[3];
                                        if (!mem_read(&ctx.target,
                                                rc + pos_offs2[qi],
                                                dd, sizeof(dd)))
                                            continue;
                                        if (!isfinite(dd[0])
                                            || !isfinite(dd[1])
                                            || !isfinite(dd[2]))
                                            continue;
                                        int nz = (dd[0]!=0.0)
                                               + (dd[1]!=0.0)
                                               + (dd[2]!=0.0);
                                        double mag = sqrt(
                                            dd[0]*dd[0]
                                            + dd[1]*dd[1]
                                            + dd[2]*dd[2]);
                                        if (nz >= 2
                                            && mag > 500.0
                                            && mag < 2e7) {
                                            fprintf(stderr,
                                                "[dump] PF "
                                                "PS[%d]+0x%03x"
                                                " -> 0x%llx "
                                                "RC+0x%x "
                                                "= 0x%llx "
                                                "pos@0x%x "
                                                "(%.1f,%.1f,"
                                                "%.1f)\n",
                                                pi, soff,
                                                (unsigned
                                                long long)cand,
                                                rc_off,
                                                (unsigned
                                                long long)rc,
                                                pos_offs2[qi],
                                                dd[0], dd[1],
                                                dd[2]);
                                            pf_total++;
                                            ps_found = true;
                                            break;
                                        }
                                    }
                                    /* floats */
                                    if (!ps_found) {
                                        for (qi = 0;
                                             qi < (int)(sizeof(
                                                pos_offs2)
                                                /sizeof(
                                                pos_offs2[0]));
                                             qi++) {
                                            float ff[3];
                                            if (!mem_read(
                                                    &ctx.target,
                                                    rc
                                                    + pos_offs2
                                                        [qi],
                                                    ff,
                                                    sizeof(ff)))
                                                continue;
                                            if (!isfinite(ff[0])
                                                || !isfinite(
                                                    ff[1])
                                                || !isfinite(
                                                    ff[2]))
                                                continue;
                                            int nz =
                                                (ff[0]!=0.0f)
                                              + (ff[1]!=0.0f)
                                              + (ff[2]!=0.0f);
                                            double mag = sqrt(
                                                (double)ff[0]
                                                    *ff[0]
                                                + (double)ff[1]
                                                    *ff[1]
                                                + (double)ff[2]
                                                    *ff[2]);
                                            if (nz >= 2
                                                && mag > 500.0
                                                && mag < 2e7) {
                                                fprintf(stderr,
                                                    "[dump] PF "
                                                    "PS[%d]"
                                                    "+0x%03x"
                                                    " -> 0x%llx"
                                                    " RC+0x%x"
                                                    " = 0x%llx"
                                                    " fpos"
                                                    "@0x%x "
                                                    "(%.1f,"
                                                    "%.1f,"
                                                    "%.1f)\n",
                                                    pi, soff,
                                                    (unsigned
                                                    long long)
                                                        cand,
                                                    rc_off,
                                                    (unsigned
                                                    long long)
                                                        rc,
                                                    pos_offs2
                                                        [qi],
                                                    ff[0],
                                                    ff[1],
                                                    ff[2]);
                                                pf_total++;
                                                ps_found = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    fprintf(stderr,
                        "[dump] PF total: %d pawns found\n",
                        pf_total);
                }

                /* --- Reverse PC lookup: scan all accessible actors
                   for fields pointing back to PC or PCM.
                   Any actor referencing the controller is likely
                   the pawn or a closely related object. --- */
                fprintf(stderr,
                    "[dump] --- Reverse PC lookup ---\n");
                {
                    uint64_t pcm_addr = 0;
                    mem_read_ptr(&ctx.target,
                        controller
                        + mutable_off.apc_player_camera_manager,
                        &pcm_addr);

                    uint64_t needle[3];
                    int n_needles = 0;
                    needle[n_needles++] = controller;
                    if (pcm_addr != 0)
                        needle[n_needles++] = pcm_addr;
                    /* first valid PlayerState as extra needle */
                    {
                        uint64_t gs_tmp = 0;
                        mem_read_ptr(&ctx.target,
                            world + 0x270, &gs_tmp);
                        if (gs_tmp != 0) {
                            uint64_t pa_d = 0;
                            int32_t pa_n = 0;
                            chain_read_tarray(&ctx,
                                gs_tmp + 0x138,
                                &pa_d, &pa_n);
                            if (pa_n > 1) {
                                uint64_t ps1 = 0;
                                mem_read_ptr(&ctx.target,
                                    pa_d + 8, &ps1);
                                if (ps1 != 0
                                    && mem_ptr_plausible(ps1))
                                    needle[n_needles++] = ps1;
                            }
                        }
                    }

                    fprintf(stderr,
                        "[dump] RL needles: PC=0x%llx",
                        (unsigned long long)controller);
                    if (n_needles > 1)
                        fprintf(stderr, " PCM=0x%llx",
                            (unsigned long long)pcm_addr);
                    if (n_needles > 2)
                        fprintf(stderr, " PS1=0x%llx",
                            (unsigned long long)needle[2]);
                    fprintf(stderr, "\n");

                    int rl_hits = 0;

                    /* helper: scan one actor array */
                    #define RL_SCAN_ARRAY(label, arr_data, arr_num) \
                    do { \
                        int _si, _step = (arr_num) > 100 \
                            ? ((arr_num) / 50) : 1; \
                        for (_si = 0; _si < (arr_num) \
                             && rl_hits < 30; _si += _step) { \
                            uint64_t _a = 0; \
                            if (!mem_read_ptr(&ctx.target, \
                                    (arr_data) \
                                    + (uint64_t)_si * 8, &_a)) \
                                continue; \
                            if (_a == 0 \
                                || !mem_ptr_plausible(_a)) \
                                continue; \
                            if (_a == controller \
                                || _a == pcm_addr) \
                                continue; \
                            uint8_t _buf[0x400]; \
                            if (!mem_read(&ctx.target, \
                                    _a, _buf, sizeof(_buf))) \
                                continue; \
                            uint32_t _off; \
                            for (_off = 0; \
                                 _off + 8 <= 0x400; \
                                 _off += 8) { \
                                uint64_t _v; \
                                memcpy(&_v, _buf + _off, 8); \
                                int _ni; \
                                for (_ni = 0; \
                                     _ni < n_needles; _ni++) { \
                                    if (_v == needle[_ni]) { \
                                        const char *_nm = \
                                            _ni == 0 ? "PC" : \
                                            _ni == 1 ? \
                                            (n_needles > 2 \
                                             ? "PCM" : "PS1") \
                                            : "PS1"; \
                                        fprintf(stderr, \
                                            "[dump] RL %s[%d]" \
                                            "+0x%03x -> %s " \
                                            "actor=0x%llx", \
                                            (label), _si, _off, \
                                            _nm, \
                                            (unsigned long long) \
                                                _a); \
                                        /* check if UObject */ \
                                        if (mem_looks_like_uobject( \
                                                &ctx.target, _a)) \
                                            fprintf(stderr, \
                                                " UObj"); \
                                        /* try position read */ \
                                        uint32_t _rco; \
                                        for (_rco = 0x100; \
                                             _rco <= 0x200; \
                                             _rco += 0x10) { \
                                            uint64_t _rc = 0; \
                                            mem_read_ptr( \
                                                &ctx.target, \
                                                _a + _rco, \
                                                &_rc); \
                                            if (_rc == 0 \
                                                || !mem_ptr_plausible(_rc)) \
                                                continue; \
                                            double _d[3]; \
                                            if (mem_read( \
                                                    &ctx.target, \
                                                    _rc + 0x110, \
                                                    _d, 24) \
                                                && isfinite(_d[0]) \
                                                && isfinite(_d[1]) \
                                                && isfinite(_d[2])) { \
                                                double _m = sqrt( \
                                                    _d[0]*_d[0] \
                                                    + _d[1]*_d[1] \
                                                    + _d[2]*_d[2]); \
                                                if (_m > 100.0 \
                                                    && _m < 2e7) { \
                                                    fprintf(stderr, \
                                                        " RC+0x%x" \
                                                        " pos=(%.0f," \
                                                        "%.0f,%.0f)", \
                                                        _rco, \
                                                        _d[0], _d[1], \
                                                        _d[2]); \
                                                    break; \
                                                } \
                                            } \
                                            if (mem_read( \
                                                    &ctx.target, \
                                                    _rc + 0x140, \
                                                    _d, 24) \
                                                && isfinite(_d[0]) \
                                                && isfinite(_d[1]) \
                                                && isfinite(_d[2])) { \
                                                double _m = sqrt( \
                                                    _d[0]*_d[0] \
                                                    + _d[1]*_d[1] \
                                                    + _d[2]*_d[2]); \
                                                if (_m > 100.0 \
                                                    && _m < 2e7) { \
                                                    fprintf(stderr, \
                                                        " RC+0x%x" \
                                                        " relpos=" \
                                                        "(%.0f," \
                                                        "%.0f,%.0f)", \
                                                        _rco, \
                                                        _d[0], _d[1], \
                                                        _d[2]); \
                                                    break; \
                                                } \
                                            } \
                                        } \
                                        fprintf(stderr, "\n"); \
                                        rl_hits++; \
                                    } \
                                } \
                            } \
                        } \
                    } while (0)

                    /* scan match actors */
                    if (match_actors_avail
                        && match_tarray_obj != 0) {
                        uint64_t ma_d = 0;
                        int32_t ma_n = 0;
                        chain_read_tarray(&ctx,
                            match_tarray_obj + 0x140,
                            &ma_d, &ma_n);
                        if (ma_n > 0) {
                            fprintf(stderr,
                                "[dump] RL scanning MA "
                                "(%d actors)\n", ma_n);
                            RL_SCAN_ARRAY("MA", ma_d, ma_n);
                        }
                    }

                    /* scan persistent level actors */
                    if (persistent_level != 0) {
                        uint64_t pl_d = 0;
                        int32_t pl_n = 0;
                        chain_read_tarray(&ctx,
                            persistent_level + 0xe0,
                            &pl_d, &pl_n);
                        if (pl_n > 0) {
                            fprintf(stderr,
                                "[dump] RL scanning PL "
                                "(%d actors)\n", pl_n);
                            RL_SCAN_ARRAY("PL", pl_d, pl_n);
                        }
                    }

                    /* scan streaming levels actors */
                    if (levels_found) {
                        uint64_t ll_d = 0;
                        int32_t ll_n = 0;
                        chain_read_tarray(&ctx,
                            world + levels_offset,
                            &ll_d, &ll_n);
                        int lli;
                        for (lli = 0;
                             lli < ll_n && lli < 10
                             && rl_hits < 30;
                             lli++) {
                            uint64_t lvl = 0;
                            mem_read_ptr(&ctx.target,
                                ll_d + (uint64_t)lli * 8,
                                &lvl);
                            if (lvl == 0
                                || lvl == persistent_level)
                                continue;
                            uint64_t la_d = 0;
                            int32_t la_n = 0;
                            chain_read_tarray(&ctx,
                                lvl + 0xe0,
                                &la_d, &la_n);
                            if (la_n > 0) {
                                char lbl[32];
                                snprintf(lbl, sizeof(lbl),
                                    "SL%d", lli);
                                RL_SCAN_ARRAY(lbl,
                                    la_d, la_n);
                            }
                        }
                    }

                    #undef RL_SCAN_ARRAY

                    fprintf(stderr,
                        "[dump] RL total: %d hits\n",
                        rl_hits);

                    /* if we found a hit that refs PC and
                       has a position, set it as pawn */
                    /* (handled in next iteration after
                       user reports results) */
                }

                fprintf(stderr, "[dump] --- fine ---\n");
                world_dumped = true;
            }

            /* --- Scan 1: UWorld::Levels TArray --- */
            if (!levels_found && levels_cooldown <= 0) {
                if (chain_scan_levels_offset(&ctx, world, &levels_offset)) {
                    uint64_t ld = 0;
                    int32_t lc = 0;
                    int li;
                    levels_found = true;
                    chain_read_tarray(&ctx, world + levels_offset, &ld, &lc);
                    fprintf(stderr,
                            "[scan] levels: world+0x%x, %d livelli\n",
                            levels_offset, lc);
                    for (li = 0; li < lc && li < 20; ++li) {
                        uint64_t lvl = 0;
                        uint64_t la_d = 0;
                        int32_t la_n = 0;
                        if (!mem_read_ptr(&ctx.target,
                                          ld + (uint64_t)li * 8, &lvl)) {
                            continue;
                        }
                        chain_read_tarray(&ctx,
                                          lvl + mutable_off.ulevel_actors,
                                          &la_d, &la_n);
                        fprintf(stderr,
                                "[scan]   [%d] 0x%llx actors=%d\n",
                                li, (unsigned long long)lvl, la_n);
                    }
                } else {
                    levels_cooldown = options->fps * 5;
                }
            }
            if (levels_cooldown > 0) {
                levels_cooldown--;
            }

            /* --- Scan 2: camera non-zero nel PCM --- */
            if (!camera_scanned &&
                vec3_length(camera.position) < 1.0) {
                uint64_t pcm = 0;
                mem_read_ptr(&ctx.target,
                             controller + mutable_off.apc_player_camera_manager,
                             &pcm);
                if (pcm != 0) {
                    uint32_t cam_off = 0;
                    if (chain_scan_camera_offset(&ctx, pcm, &cam_off)) {
                        uint32_t old_cache = mutable_off.apcm_camera_cache_private;
                        bool old_float = mutable_off.fmvi_location_is_float;
                        uint32_t old_fov_off = mutable_off.fmvi_fov;
                        uint32_t old_loc_off = mutable_off.fmvi_location;
                        uint32_t old_rot_off = mutable_off.fmvi_rotation;
                        mutable_off.apcm_camera_cache_private = cam_off;
                        mutable_off.apcm_pov_in_cache_entry = 0;
                        /* try double layout first */
                        mutable_off.fmvi_location_is_float = false;
                        mutable_off.fmvi_location = 0x0;
                        mutable_off.fmvi_rotation = 0x18;
                        mutable_off.fmvi_fov = 0x30;
                        if (chain_read_camera(&ctx, controller, &camera)
                            && (camera.position.x != 0.0
                                || camera.position.y != 0.0
                                || camera.position.z != 0.0)
                            && vec3_plausible(camera.position, 1e7)
                            && vec3_length(camera.position) > 50.0) {
                            fprintf(stderr,
                                    "[scan] camera dbl: PCM+0x%x "
                                    "pos=(%.0f,%.0f,%.0f) fov=%.1f\n",
                                    cam_off,
                                    camera.position.x, camera.position.y,
                                    camera.position.z, camera.fov);
                        } else {
                            /* try float layout: loc(12)+rot(12)+fov(4) */
                            mutable_off.fmvi_location_is_float = true;
                            mutable_off.fmvi_location = 0x0;
                            mutable_off.fmvi_rotation = 0x0C;
                            mutable_off.fmvi_fov = 0x18;
                            if (chain_read_camera(&ctx, controller, &camera)
                                && (camera.position.x != 0.0
                                    || camera.position.y != 0.0
                                    || camera.position.z != 0.0)
                                && vec3_plausible(camera.position, 1e7)
                                && vec3_length(camera.position) > 50.0) {
                                fprintf(stderr,
                                        "[scan] camera flt: PCM+0x%x "
                                        "pos=(%.0f,%.0f,%.0f) fov=%.1f\n",
                                        cam_off,
                                        camera.position.x, camera.position.y,
                                        camera.position.z, camera.fov);
                            } else {
                                mutable_off.apcm_camera_cache_private = old_cache;
                                mutable_off.fmvi_location_is_float = old_float;
                                mutable_off.fmvi_location = old_loc_off;
                                mutable_off.fmvi_rotation = old_rot_off;
                                mutable_off.fmvi_fov = old_fov_off;
                                fprintf(stderr,
                                        "[scan] camera: PCM+0x%x trovato ma "
                                        "read fallita, ripristino 0x%x\n",
                                        cam_off, old_cache);
                            }
                        }
                    } else {
                        fprintf(stderr,
                                "[scan] camera: nessun dato non-zero nel PCM\n");
                    }
                    camera_scanned = true;
                }
            }

            /* --- Scan 3: RootComponent + RelativeLocation --- */
            if (!position_locked && scan_cooldown <= 0) {
                bool found_pos = false;

                if (levels_found) {
                    uint64_t ld = 0;
                    int32_t lc = 0;
                    int li;
                    chain_read_tarray(&ctx, world + levels_offset, &ld, &lc);
                    for (li = 0; li < lc && !found_pos; ++li) {
                        uint64_t lvl = 0;
                        uint32_t rc_off = 0, loc_off = 0;
                        bool is_float = false;
                        if (!mem_read_ptr(&ctx.target,
                                          ld + (uint64_t)li * 8, &lvl)) {
                            continue;
                        }
                        if (chain_autoscan_position_level(&ctx, lvl,
                                &rc_off, &loc_off, &is_float)) {
                            mutable_off.aactor_root_component = rc_off;
                            mutable_off.has_aactor_root_component = true;
                            mutable_off.uscene_relative_location = loc_off;
                            mutable_off.has_uscene_relative_location = true;
                            mutable_off.uscene_location_is_float = is_float;
                            position_locked = true;
                            found_pos = true;
                            fprintf(stderr,
                                    "[scan] posizione: levels[%d] "
                                    "rc=+0x%x loc=+0x%x %s\n",
                                    li, rc_off, loc_off,
                                    is_float ? "float" : "double");
                        }
                    }
                }

                if (!found_pos) {
                    uint32_t rc_off = 0, loc_off = 0;
                    bool is_float = false;
                    if (chain_autoscan_position(&ctx, world,
                            &rc_off, &loc_off, &is_float)) {
                        mutable_off.aactor_root_component = rc_off;
                        mutable_off.has_aactor_root_component = true;
                        mutable_off.uscene_relative_location = loc_off;
                        mutable_off.has_uscene_relative_location = true;
                        mutable_off.uscene_location_is_float = is_float;
                        position_locked = true;
                        found_pos = true;
                        fprintf(stderr,
                                "[scan] posizione (persistent): "
                                "rc=+0x%x loc=+0x%x %s\n",
                                rc_off, loc_off,
                                is_float ? "float" : "double");
                    }
                }

                /* try match-tarray actors (streaming level w+0x2f0)
                 * uses Outer validation: RC->Outer(+0x20) == Actor */
                if (!found_pos && match_actors_avail
                    && match_tarray_obj != 0) {
                    uint64_t ta_d = 0;
                    int32_t ta_n = 0;
                    chain_read_tarray(&ctx, match_tarray_obj + 0x140,
                                      &ta_d, &ta_n);
                    if (ta_n > 10) {
                        uint64_t ap[20];
                        int tc = 0, stp = ta_n / 20;
                        int si;
                        if (stp < 1) stp = 1;
                        for (si = 3; si < ta_n && tc < 20;
                             si += stp) {
                            uint64_t a = 0;
                            if (mem_read_ptr(&ctx.target,
                                    ta_d + (uint64_t)si * 8, &a)
                                && a != 0
                                && mem_ptr_plausible(a))
                                ap[tc++] = a;
                        }
                        uint32_t rco, lo;
                        for (rco = 0x100; rco <= 0x300
                             && !found_pos; rco += 8) {
                            uint64_t co[20];
                            int vld = 0;
                            memset(co, 0, sizeof(co));
                            for (si = 0; si < tc; si++) {
                                uint64_t c = 0, outer = 0;
                                if (!mem_read_ptr(&ctx.target,
                                        ap[si] + rco, &c)
                                    || c == 0
                                    || !mem_ptr_plausible(c))
                                    continue;
                                if (!mem_read_ptr(&ctx.target,
                                        c + 0x20, &outer))
                                    continue;
                                if (outer == ap[si]) {
                                    co[si] = c;
                                    vld++;
                                }
                            }
                            if (vld < 3) continue;
                            fprintf(stderr,
                                "[scan] match-tarray RC +0x%x: "
                                "%d/%d outer-ok\n", rco, vld, tc);

                            /* try RelativeLocation doubles */
                            for (lo = 0x40; lo <= 0x500
                                 && !found_pos; lo += 8) {
                                vec3 fst = {0};
                                bool hf = false;
                                int pc = 0;
                                for (si = 0; si < tc; si++) {
                                    double xyz[3];
                                    if (co[si] == 0) continue;
                                    if (!mem_read(&ctx.target,
                                            co[si] + lo, xyz, 24))
                                        continue;
                                    vec3 p = vec3_make(
                                        xyz[0], xyz[1], xyz[2]);
                                    if (!vec3_finite(p)) continue;
                                    if (!vec3_plausible(p, 2e7))
                                        continue;
                                    if (p.x == 0 && p.y == 0
                                        && p.z == 0) continue;
                                    if (!hf) { fst = p; hf = true; }
                                    pc++;
                                    if (pc >= 3
                                        && vec3_length(
                                            vec3_sub(p, fst))
                                            > 100.0)
                                        found_pos = true;
                                }
                                if (found_pos) {
                                    mutable_off.aactor_root_component = rco;
                                    mutable_off.has_aactor_root_component = true;
                                    mutable_off.uscene_relative_location = lo;
                                    mutable_off.has_uscene_relative_location = true;
                                    mutable_off.uscene_location_is_float = false;
                                    position_locked = true;
                                    fprintf(stderr,
                                        "[scan] posizione "
                                        "(match-tarray dbl): "
                                        "rc=+0x%x loc=+0x%x\n",
                                        rco, lo);
                                }
                            }

                            /* try FTransform fallback */
                            if (!found_pos) {
                                uint32_t ft_off_arr[20];
                                int ft_hits = 0;
                                uint32_t best_ft = 0;
                                memset(ft_off_arr, 0, sizeof(ft_off_arr));
                                for (si = 0; si < tc; si++) {
                                    uint32_t to = 0;
                                    bool tf = false;
                                    vec3 tp;
                                    if (co[si] == 0) continue;
                                    if (chain_find_ftransform_in_rc(
                                            &ctx, co[si], 0xC00,
                                            &to, &tf, &tp)) {
                                        ft_off_arr[si] = to;
                                        ft_hits++;
                                        if (ft_hits == 1) best_ft = to;
                                    }
                                }
                                if (ft_hits >= 2) {
                                    int cons = 0;
                                    for (si = 0; si < tc; si++) {
                                        if (ft_off_arr[si] == best_ft
                                            && ft_off_arr[si] != 0)
                                            cons++;
                                    }
                                    if (cons >= 2) {
                                        mutable_off.aactor_root_component = rco;
                                        mutable_off.has_aactor_root_component = true;
                                        mutable_off.uscene_relative_location = best_ft;
                                        mutable_off.has_uscene_relative_location = true;
                                        mutable_off.uscene_location_is_float = false;
                                        position_locked = true;
                                        found_pos = true;
                                        fprintf(stderr,
                                            "[scan] posizione "
                                            "(match-tarray FT): "
                                            "rc=+0x%x trans=+0x%x "
                                            "(%d/%d)\n",
                                            rco, best_ft,
                                            cons, ft_hits);
                                    }
                                }
                            }
                        }
                    }
                    if (!found_pos) {
                        scan_cooldown = options->fps * 2;
                    }
                } else if (!found_pos) {
                    scan_cooldown = options->fps * 2;
                }
            }
            if (scan_cooldown > 0) {
                scan_cooldown--;
            }

            /* --- Self filter --- */
            if (self_filter_ready) {
                chain_local_pawn(&ctx, controller, &self_pawn);
            }

            /* --- Raccolta attori --- */
            bool cam_at_origin = vec3_length(camera.position) < 1.0
                || !vec3_plausible(camera.position, 1e7);
            double collect_dist = cam_at_origin
                ? 1e9
                : options->max_meters * 100.0;
            if (cam_at_origin && vec3_length(camera.position) >= 1.0)
                camera.position = vec3_make(0, 0, 0);

            /* Primary: PlayerArray raw-pointer scan (no GUObjectArray) */
            actor_count = chain_collect_via_playerarray(
                &ctx, world, real_pawn, camera.position,
                collect_dist, actors, OJBS_MAX_ACTORS);

            /* Fallback chain */
            if (actor_count == 0 && guobj_found) {
                actor_count = chain_collect_via_guobj(
                    &ctx, world, guobj_objects,
                    guobj_item_size,
                    mutable_off.aactor_root_component,
                    mutable_off.uscene_relative_location,
                    mutable_off.uscene_location_is_float,
                    real_pawn, camera.position,
                    collect_dist,
                    actors, OJBS_MAX_ACTORS,
                    guobj_direct);
            }
            if (actor_count == 0 && match_actors_avail) {
                actor_count =
                    chain_collect_actors_from_tarray(
                        &ctx, match_tarray_obj + 0x140,
                        self_pawn, camera.position,
                        collect_dist,
                        actors, OJBS_MAX_ACTORS);
            }
            if (actor_count == 0) {
                actor_count = chain_collect_actors(
                    &ctx, world, real_pawn,
                    camera.position,
                    collect_dist,
                    actors, OJBS_MAX_ACTORS);
            }
            if (actor_count == 0 && levels_found) {
                actor_count = chain_collect_actors_all_levels(
                    &ctx, world, levels_offset,
                    self_pawn, camera.position,
                    collect_dist,
                    actors, OJBS_MAX_ACTORS);
            }
            if (actor_count == 0) {
                actor_count = chain_collect_actors(
                    &ctx, world, self_pawn,
                    camera.position,
                    collect_dist,
                    actors, OJBS_MAX_ACTORS);
            }

            /* last-resort camera: use first actor position */
            if (actor_count > 0 &&
                vec3_length(camera.position) < 1.0) {
                camera.position = actors[0].position;
                camera.position.z += 500.0;
            }

            /* --- Disegno ESP --- */
            box_count = build_live_boxes(&ctx, &camera, actors, actor_count,
                                         link.screen_width, link.screen_height,
                                         boxes, OJBS_MAX_BOXES);

            /* --- Diagnostica periodica --- */
            if (diag_count < diag_limit &&
                diag_tick % (options->fps * 3) == 1) {
                int32_t raw_actors = 0;
                uint64_t pawn_raw = 0;
                {
                    uint64_t pl = 0;
                    mem_read_ptr(&ctx.target,
                                 world + mutable_off.uworld_persistent_level,
                                 &pl);
                    if (pl != 0) {
                        mem_read_i32(&ctx.target, pl + 0xe0 + 8,
                                     &raw_actors);
                    }
                    mem_read_u64(&ctx.target, controller + 0x80,
                                 &pawn_raw);
                }
                fprintf(stderr,
                        "[diag] w=0x%llx pawn=0x%llx "
                        "cam=(%.0f,%.0f,%.0f) yaw=%.1f "
                        "fov=%.1f act=%d box=%d "
                        "gu=%s(isz=%d) pp=%s\n",
                        (unsigned long long)world,
                        (unsigned long long)pawn_raw,
                        camera.position.x, camera.position.y,
                        camera.position.z, camera.rotation.yaw,
                        camera.fov,
                        actor_count, box_count,
                        guobj_found ? "si" : "no",
                        guobj_item_size,
                        pawn_pos_locked ? "si" : "no");
                if (actor_count > 0 && diag_count < 3) {
                    int ai;
                    int show = actor_count < 5 ? actor_count : 5;
                    for (ai = 0; ai < show; ai++) {
                        fprintf(stderr,
                            "[diag] actor[%d] "
                            "pos=(%.0f,%.0f,%.0f) "
                            "dist=%.0f\n",
                            ai,
                            actors[ai].position.x,
                            actors[ai].position.y,
                            actors[ai].position.z,
                            actors[ai].distance);
                    }
                }
                diag_count++;
            }
        } else {
            diag_tick++;
            if (diag_count < diag_limit &&
                diag_tick % (options->fps * 3) == 1) {
                fprintf(stderr, "[diag] catena fallita, riprovo\n");
                diag_count++;
            }
        }

        length = proto_encode_frame(boxes, (uint16_t)box_count,
                                     frame, sizeof(frame));
        if (length == 0) {
            length = proto_encode_frame(NULL, 0, frame, sizeof(frame));
        }

        if (length == 0 || !ipc_send(&link, frame, length)) {
            fprintf(stderr, "[ipc] link caduto, riprovo\n");
            if (!wait_for_link(&link, options->socket_name)) {
                break;
            }
        }

        if (kill(pid, 0) != 0 && errno == ESRCH) {
            fprintf(stderr, "[proc] il target e' uscito\n");
            break;
        }

        spent = now_ns() - started;
        sleep_ns(budget - spent);
    }

    ipc_close(&link);
    return 0;
}

int main(int argc, char **argv)
{
    cli_options options;
    const ue_offsets *off;

    if (!parse_args(argc, argv, &options)) {
        print_usage(argv[0]);
        return 1;
    }

    if (options.selftest) {
        return (selftest_run() == 0) ? 0 : 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    off = offsets_default();
    offsets_report(off);

    if (options.demo) {
        return run_demo(&options);
    }

    return run_live(&options, off);
}
