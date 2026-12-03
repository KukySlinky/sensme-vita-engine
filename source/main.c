#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/motion.h>
#include <psp2/touch.h>
#include <vita2d.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCREEN_W 960.0f
#define SCREEN_H 544.0f
#define WATER_Y 372.0f
#define ARTWORK_DIR "ux0:downloads/Artwork"
#define LOG_FILE_PATH "ux0:downloads/Artwork/launcher.log"
#define LOOP_PERIOD_SEC 30.0f
#define LOOP_PERIOD_US (30ULL * 1000ULL * 1000ULL)
#define PARALLAX_IDLE_DELAY_US 3600000ULL
#define PI_F 3.14159265f
#define MAX_COVERS 128

typedef struct {
    char title_id[32];
    char full_path[192];
    vita2d_texture *tex;
    int loaded;
} GameCoverItem;

typedef struct {
    const char *label;
    uint32_t card_color;
    uint32_t ambient_tint;
    int is_games_section;
} SectionCard;

typedef enum {
    VIEW_SECTIONS = 0,
    VIEW_ZOOM_IN,
    VIEW_SECTION_ITEMS,
    VIEW_ZOOM_OUT
} ViewState;

static SceUID g_log_fd = -1;

static void log_init(void) {
    if (g_log_fd >= 0) return;
    g_log_fd = sceIoOpen(LOG_FILE_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (g_log_fd >= 0) {
        const char *hdr = "\n=== SensMe Launcher Session Start ===\n";
        sceIoWrite(g_log_fd, hdr, strlen(hdr));
    }
}

static void log_msg(const char *fmt, ...) {
    if (g_log_fd < 0) return;
    char buf[256];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, args);
    va_end(args);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    sceIoWrite(g_log_fd, buf, (size_t)(n + 1));
}

static void log_close(void) {
    if (g_log_fd >= 0) {
        const char *ftr = "=== SensMe Launcher Session End ===\n";
        sceIoWrite(g_log_fd, ftr, strlen(ftr));
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
}

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float smoothstep01(float t) {
    t = clamp01(t);
    return t * t * (3.0f - 2.0f * t);
}

static float lerp_f(float a, float b, float t) {
    return a + (b - a) * t;
}

static uint8_t lerp_u8(uint8_t a, uint8_t b, float t) {
    return (uint8_t)lerp_f((float)a, (float)b, clamp01(t));
}

static uint32_t blend_rgba(uint32_t c1, uint32_t c2, float t) {
    t = clamp01(t);
    uint8_t r = lerp_u8(c1 & 0xFF, c2 & 0xFF, t);
    uint8_t g = lerp_u8((c1 >> 8) & 0xFF, (c2 >> 8) & 0xFF, t);
    uint8_t b = lerp_u8((c1 >> 16) & 0xFF, (c2 >> 16) & 0xFF, t);
    uint8_t a = lerp_u8((c1 >> 24) & 0xFF, (c2 >> 24) & 0xFF, t);
    return RGBA8(r, g, b, a);
}

static int ends_with_ci(const char *str, const char *ext) {
    size_t slen = strlen(str);
    size_t elen = strlen(ext);
    if (slen < elen) return 0;
    const char *p = str + (slen - elen);
    for (size_t i = 0; i < elen; i++) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)ext[i])) {
            return 0;
        }
    }
    return 1;
}

static void strip_extension_upper_id(const char *filename, char *out_id, size_t out_sz) {
    size_t len = strlen(filename);
    const char *dot = strrchr(filename, '.');
    size_t base_len = dot ? (size_t)(dot - filename) : len;
    if (base_len >= out_sz) base_len = out_sz - 1;
    for (size_t i = 0; i < base_len; i++) {
        out_id[i] = (char)toupper((unsigned char)filename[i]);
    }
    out_id[base_len] = '\0';
}

static int scan_artwork_directory(GameCoverItem *items, int max_items) {
    SceUID dfd = sceIoDopen(ARTWORK_DIR);
    if (dfd < 0) {
        log_msg("ERROR: sceIoDopen(%s) failed: 0x%08x", ARTWORK_DIR, dfd);
        return 0;
    }

    int count = 0;
    SceIoDirent entry;

    while (count < max_items) {
        memset(&entry, 0, sizeof(entry));
        int res = sceIoDread(dfd, &entry);
        if (res <= 0) break;

        if (SCE_S_ISDIR(entry.d_stat.st_mode)) continue;
        if (entry.d_name[0] == '\0') continue;

        if (ends_with_ci(entry.d_name, ".png") || ends_with_ci(entry.d_name, ".jpg") || ends_with_ci(entry.d_name, ".jpeg")) {
            char tid[32];
            strip_extension_upper_id(entry.d_name, tid, sizeof(tid));
            if (tid[0] == '\0') continue;

            int dup = 0;
            for (int k = 0; k < count; k++) {
                if (strcmp(items[k].title_id, tid) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (dup) continue;

            snprintf(items[count].title_id, sizeof(items[count].title_id), "%s", tid);
            snprintf(items[count].full_path, sizeof(items[count].full_path), "%s/%s", ARTWORK_DIR, entry.d_name);
            items[count].tex = NULL;
            items[count].loaded = 0;
            count++;
        }
    }

    sceIoDclose(dfd);
    log_msg("Scanned %s: found %d covers", ARTWORK_DIR, count);
    return count;
}

static void ensure_cover_loaded(GameCoverItem *item) {
    if (!item || item->loaded) return;

    vita2d_texture *tex = NULL;
    if (ends_with_ci(item->full_path, ".png")) {
        tex = vita2d_load_PNG_file(item->full_path);
    } else {
        tex = vita2d_load_JPEG_file(item->full_path);
    }

    if (tex) {
        vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        log_msg("Loaded cover %s (%ux%u)", item->title_id, vita2d_texture_get_width(tex), vita2d_texture_get_height(tex));
    } else {
        log_msg("WARN: Failed to load cover %s", item->full_path);
    }
    item->tex = tex;
    item->loaded = 1;
}

static void unload_distant_covers(GameCoverItem *items, int count, int center_idx, int radius) {
    for (int i = 0; i < count; i++) {
        if (items[i].loaded && items[i].tex) {
            if (abs(i - center_idx) > radius) {
                vita2d_free_texture(items[i].tex);
                items[i].tex = NULL;
                items[i].loaded = 0;
            }
        }
    }
}

static void free_all_covers(GameCoverItem *items, int count) {
    for (int i = 0; i < count; i++) {
        if (items[i].tex) {
            vita2d_free_texture(items[i].tex);
            items[i].tex = NULL;
        }
        items[i].loaded = 0;
    }
}

static void calc_aspect_rect(float tex_w, float tex_h, float box_w, float box_h, float *out_w, float *out_h) {
    if (tex_w <= 0.0f || tex_h <= 0.0f || box_w <= 0.0f || box_h <= 0.0f) {
        *out_w = box_w;
        *out_h = box_h;
        return;
    }

    float tex_ar = tex_w / tex_h;
    float box_ar = box_w / box_h;

    if (tex_ar > box_ar) {
        *out_w = box_w;
        *out_h = box_w / tex_ar;
    } else {
        *out_h = box_h;
        *out_w = box_h * tex_ar;
    }
}

static void draw_border_rect(float x, float y, float w, float h, float thickness, uint32_t color) {
    vita2d_draw_rectangle(x, y, w, thickness, color);
    vita2d_draw_rectangle(x, y + h - thickness, w, thickness, color);
    vita2d_draw_rectangle(x, y + thickness, thickness, h - thickness * 2.0f, color);
    vita2d_draw_rectangle(x + w - thickness, y + thickness, thickness, h - thickness * 2.0f, color);
}

static void draw_glowing_game_label(float cx, float cy, float scale, uint8_t alpha) {
    if (alpha == 0) return;

    float halo_w = 132.0f * scale;
    float halo_h = 34.0f * scale;

    for (int layer = 3; layer >= 1; layer--) {
        float pad = (float)layer * 6.0f * scale;
        uint8_t la = (uint8_t)((alpha * (32 / layer)) / 255);
        vita2d_draw_rectangle(
            cx - (halo_w + pad * 2.0f) * 0.5f,
            cy - (halo_h + pad * 2.0f) * 0.5f,
            halo_w + pad * 2.0f,
            halo_h + pad * 2.0f,
            RGBA8(150, 222, 255, la)
        );
    }

    vita2d_draw_rectangle(cx - halo_w * 0.5f, cy - halo_h * 0.5f, halo_w, halo_h, RGBA8(15, 32, 62, (uint8_t)((alpha * 175) / 255)));
    draw_border_rect(cx - halo_w * 0.5f, cy - halo_h * 0.5f, halo_w, halo_h, 2.0f * scale, RGBA8(220, 245, 255, alpha));

    float lw = 22.0f * scale;
    float lh = 20.0f * scale;
    float gap = 8.0f * scale;
    float total_letters_w = lw * 4.0f + gap * 3.0f;
    float start_x = cx - total_letters_w * 0.5f;
    float top_y = cy - lh * 0.5f;
    float t = 3.2f * scale;
    uint32_t bright = RGBA8(245, 252, 255, alpha);

    // G
    float gx = start_x;
    vita2d_draw_rectangle(gx, top_y, lw, t, bright);
    vita2d_draw_rectangle(gx, top_y, t, lh, bright);
    vita2d_draw_rectangle(gx, top_y + lh - t, lw, t, bright);
    vita2d_draw_rectangle(gx + lw - t, top_y + lh * 0.45f, t, lh * 0.55f, bright);
    vita2d_draw_rectangle(gx + lw * 0.45f, top_y + lh * 0.45f, lw * 0.55f, t, bright);

    // A
    float ax = start_x + (lw + gap);
    vita2d_draw_rectangle(ax, top_y, lw, t, bright);
    vita2d_draw_rectangle(ax, top_y, t, lh, bright);
    vita2d_draw_rectangle(ax + lw - t, top_y, t, lh, bright);
    vita2d_draw_rectangle(ax, top_y + lh * 0.48f, lw, t, bright);

    // M
    float mx = start_x + (lw + gap) * 2.0f;
    vita2d_draw_rectangle(mx, top_y, t, lh, bright);
    vita2d_draw_rectangle(mx + lw - t, top_y, t, lh, bright);
    vita2d_draw_rectangle(mx + lw * 0.5f - t * 0.5f, top_y, t, lh * 0.65f, bright);
    vita2d_draw_rectangle(mx, top_y, lw, t, bright);

    // E
    float ex = start_x + (lw + gap) * 3.0f;
    vita2d_draw_rectangle(ex, top_y, lw, t, bright);
    vita2d_draw_rectangle(ex, top_y, t, lh, bright);
    vita2d_draw_rectangle(ex, top_y + lh * 0.48f, lw * 0.8f, t, bright);
    vita2d_draw_rectangle(ex, top_y + lh - t, lw, t, bright);
}

static void draw_sky_gradient(uint32_t tint, float px, float py) {
    int steps = 14;
    float h = WATER_Y / (float)steps;
    uint32_t top_col = blend_rgba(RGBA8(7, 18, 42, 255), tint, 0.22f);
    uint32_t bot_col = blend_rgba(RGBA8(46, 124, 206, 255), tint, 0.55f);

    float shift_y = clampf(py * 12.0f, -14.0f, 14.0f);
    for (int i = 0; i < steps; i++) {
        float t = (float)i / (float)(steps - 1);
        uint32_t col = blend_rgba(top_col, bot_col, t);
        vita2d_draw_rectangle(0.0f, i * h + shift_y * 0.30f, SCREEN_W, h + 16.0f, col);
    }
    (void)px;
}

static float get_loop_phase(uint64_t start_us) {
    uint64_t now_us = sceKernelGetProcessTimeWide();
    uint64_t mod_us = (now_us - start_us) % LOOP_PERIOD_US;
    return (float)mod_us / (float)LOOP_PERIOD_US;
}

static void draw_water_surface(float phase, uint32_t tint, float zoom_fade, float px) {
    float two_pi = 2.0f * PI_F;
    float angle = phase * two_pi;
    int bands = 26;
    float water_h = SCREEN_H - WATER_Y;

    uint32_t top_water = blend_rgba(RGBA8(16, 42, 78, 255), tint, 0.45f);
    uint32_t bot_water = blend_rgba(RGBA8(4, 11, 22, 255), tint, 0.18f);

    float y_cursor = WATER_Y;
    float p_shift = px * 20.0f;

    for (int i = 0; i < bands; i++) {
        float t0 = (float)i / (float)bands;
        float seg_h = (water_h / (float)bands) * lerp_f(0.60f, 1.50f, t0);
        if (y_cursor + seg_h > SCREEN_H) {
            seg_h = SCREEN_H - y_cursor;
        }
        if (seg_h <= 0.0f) break;

        uint32_t bg = blend_rgba(top_water, bot_water, t0);
        vita2d_draw_rectangle(0.0f, y_cursor, SCREEN_W, seg_h + 1.0f, bg);

        float w1 = sinf(angle * 2.0f + t0 * 14.0f);
        float w2 = cosf(angle * 3.0f - t0 * 9.0f + w1 * 0.45f);
        float shift_x = (w1 * 32.0f + w2 * 18.0f) * lerp_f(0.25f, 1.25f, t0) + p_shift * (0.25f + t0);

        float spec = 0.5f + 0.5f * (0.65f * w1 + 0.35f * w2);
        float alpha_f = (1.0f - t0 * 0.72f) * (14.0f + 28.0f * spec) * (1.0f - 0.55f * zoom_fade);
        if (alpha_f < 0.0f) alpha_f = 0.0f;
        if (alpha_f > 255.0f) alpha_f = 255.0f;

        uint8_t r = (uint8_t)lerp_f(180.0f, (float)((tint >> 0) & 0xFF), 0.30f);
        uint8_t g = (uint8_t)lerp_f(218.0f, (float)((tint >> 8) & 0xFF), 0.30f);
        uint8_t b = (uint8_t)lerp_f(250.0f, (float)((tint >> 16) & 0xFF), 0.30f);
        uint32_t ripple_col = RGBA8(r, g, b, (uint8_t)alpha_f);

        float rib_h = seg_h * lerp_f(0.25f, 0.55f, spec);
        vita2d_draw_rectangle(shift_x - 80.0f, y_cursor + (seg_h - rib_h) * 0.5f, SCREEN_W + 160.0f, rib_h, ripple_col);

        y_cursor += seg_h;
    }

    uint32_t line_col = RGBA8(225, 246, 255, (uint8_t)(85.0f * (1.0f - 0.6f * zoom_fade)));
    vita2d_draw_rectangle(0.0f, WATER_Y, SCREEN_W, 2.0f, line_col);
}

static void draw_texture_aspect_fit(vita2d_texture *tex, float left, float top, float cw, float ch, float pad, uint32_t tint) {
    if (!tex) return;
    float tex_w = (float)vita2d_texture_get_width(tex);
    float tex_h = (float)vita2d_texture_get_height(tex);
    float avail_w = cw - pad * 2.0f;
    float avail_h = ch - pad * 2.0f;

    float draw_w = 0.0f;
    float draw_h = 0.0f;
    calc_aspect_rect(tex_w, tex_h, avail_w, avail_h, &draw_w, &draw_h);

    float img_x = left + (cw - draw_w) * 0.5f;
    float img_y = top + (ch - draw_h) * 0.5f;
    float sx = draw_w / tex_w;
    float sy = draw_h / tex_h;

    vita2d_draw_texture_tint_scale(tex, img_x, img_y, sx, sy, tint);
}

// Accurate water reflection of the active cover with horizontal & vertical wave distortion
static void draw_cover_water_reflection(vita2d_texture *tex, uint32_t fallback_col, float cx, float cw, float ch, float phase, float strength) {
    if (strength <= 0.01f) return;

    float angle = phase * 2.0f * PI_F;
    int slices = 22;
    float ref_total_h = ch * 0.78f;
    float base_slice_h = ref_total_h / (float)slices;

    float draw_w = cw;
    float draw_h = ch;
    if (tex) {
        float tex_w = (float)vita2d_texture_get_width(tex);
        float tex_h = (float)vita2d_texture_get_height(tex);
        calc_aspect_rect(tex_w, tex_h, cw, ch, &draw_w, &draw_h);
    }

    float y_pos = WATER_Y + 3.0f;
    for (int i = 0; i < slices; i++) {
        float t = (float)i / (float)slices;
        if (y_pos >= SCREEN_H) break;

        float wave1 = sinf(angle * 2.0f + t * 16.0f);
        float wave2 = cosf(angle * 3.0f - t * 11.0f);

        // Vertical wave modulation of slice thickness
        float v_wave = 1.0f + 0.24f * wave2;
        float slice_h = base_slice_h * v_wave;
        if (y_pos + slice_h > SCREEN_H) {
            slice_h = SCREEN_H - y_pos;
        }
        if (slice_h <= 0.5f) break;

        // Horizontal wave displacement increases with depth into the water
        float ripple_dx = (wave1 * 9.5f + wave2 * 4.5f) * (0.20f + t * 1.65f);

        float fade = (1.0f - t) * (1.0f - t);
        float alpha = fade * (88.0f + 22.0f * wave1) * strength;
        if (alpha < 0.0f) alpha = 0.0f;
        if (alpha > 255.0f) alpha = 255.0f;

        if (tex) {
            float tex_w = (float)vita2d_texture_get_width(tex);
            float tex_h = (float)vita2d_texture_get_height(tex);

            // Mirror sample from bottom upward as reflection goes deeper
            float sample_h = tex_h * 0.07f;
            float src_y = tex_h * (0.93f - t * 0.55f) + wave1 * (tex_h * 0.025f);
            if (src_y < 0.0f) src_y = 0.0f;
            if (src_y + sample_h > tex_h) src_y = tex_h - sample_h;

            float sx = draw_w / tex_w;
            float sy = slice_h / sample_h;
            float img_rx = cx - (draw_w * 0.5f) + ripple_dx;

            vita2d_draw_texture_tint_part_scale(
                tex,
                img_rx,
                y_pos,
                0.0f,
                src_y,
                tex_w,
                sample_h,
                sx,
                sy,
                RGBA8(220, 240, 255, (uint8_t)alpha)
            );
        } else {
            float slice_w = cw * (1.0f + t * 0.06f);
            float rx = cx - (slice_w * 0.5f) + ripple_dx;
            uint32_t r_col = RGBA8(
                (uint8_t)((fallback_col >> 0) & 0xFF),
                (uint8_t)((fallback_col >> 8) & 0xFF),
                (uint8_t)((fallback_col >> 16) & 0xFF),
                (uint8_t)alpha
            );
            vita2d_draw_rectangle(rx, y_pos, slice_w, slice_h * 0.85f, r_col);
        }

        y_pos += slice_h;
    }
}

static void launch_game_title_id(const char *title_id) {
    if (!title_id || title_id[0] == '\0') return;
    char uri[96];
    snprintf(uri, sizeof(uri), "psgm:play?titleid=%s", title_id);
    log_msg("Launching Title ID: %s (%s)", title_id, uri);
    log_close();
    int ret = sceAppMgrLaunchAppByUri(0, uri);
    if (ret < 0) {
        log_init();
        log_msg("ERROR: sceAppMgrLaunchAppByUri(%s) returned 0x%08x", uri, ret);
    }
}

static int point_in_rect(float px, float py, float x, float y, float w, float h) {
    return (px >= x && px <= (x + w) && py >= y && py <= (y + h));
}

int main(void) {
    log_init();
    log_msg("Initializing vita2d and inputs");

    vita2d_init();
    vita2d_set_clear_color(RGBA8(12, 24, 48, 255));
    vita2d_set_vblank_wait(1);

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

    int motion_ok = (sceMotionStartSampling() >= 0);
    log_msg("Motion sampling active: %d", motion_ok);

    SectionCard sections[6] = {
        { "Game",     RGBA8(42, 112, 196, 255), RGBA8(45, 130, 225, 255), 1 },
        { "PSP/PS1",  RGBA8(55, 110, 175, 255), RGBA8(35, 95, 165, 255),  0 },
        { "Ports",    RGBA8(165, 65, 125, 255), RGBA8(155, 55, 120, 255), 0 },
        { "Homebrew", RGBA8(210, 80, 145, 255), RGBA8(190, 65, 130, 255), 0 },
        { "Media",    RGBA8(185, 85, 45, 255),  RGBA8(120, 65, 55, 255),  0 },
        { "Extras",   RGBA8(95, 70, 165, 255),  RGBA8(90, 55, 140, 255),  0 }
    };
    const int num_sections = 6;

    GameCoverItem covers[MAX_COVERS];
    memset(covers, 0, sizeof(covers));
    int cover_count = scan_artwork_directory(covers, MAX_COVERS);

    int selected_section = 0;
    float smooth_section = 0.0f;

    int selected_cover = 0;
    float smooth_cover = 0.0f;

    ViewState view_state = VIEW_SECTIONS;
    float zoom_t = 0.0f;

    float parallax_x = 0.0f;
    float parallax_y = 0.0f;

    uint64_t now_us = sceKernelGetProcessTimeWide();
    uint64_t last_motion_us = now_us;
    uint64_t start_us = now_us;

    int touch_active = 0;
    float touch_start_x = 0.0f;
    float touch_start_y = 0.0f;
    float touch_last_x = 0.0f;
    float touch_moved_dist = 0.0f;
    float touch_velocity = 0.0f;

    uint32_t prev_buttons = 0;

    while (1) {
        now_us = sceKernelGetProcessTimeWide();

        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);

        uint32_t pressed = pad.buttons & ~prev_buttons;
        prev_buttons = pad.buttons;

        SceTouchData touch;
        memset(&touch, 0, sizeof(touch));
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1);

        int tap_detected = 0;
        float tap_x = 0.0f;
        float tap_y = 0.0f;
        int moved_this_frame = 0;

        if (touch.reportNum > 0) {
            float tx = clampf((float)touch.report[0].x * (SCREEN_W / 1920.0f), 0.0f, SCREEN_W);
            float ty = clampf((float)touch.report[0].y * (SCREEN_H / 1088.0f), 0.0f, SCREEN_H);

            if (!touch_active) {
                touch_active = 1;
                touch_start_x = tx;
                touch_start_y = ty;
                touch_last_x = tx;
                touch_moved_dist = 0.0f;
                touch_velocity = 0.0f;
            } else {
                float dx = tx - touch_last_x;
                if (fabsf(dx) > 0.5f) {
                    moved_this_frame = 1;
                }
                touch_moved_dist += fabsf(dx) + fabsf(ty - touch_start_y) * 0.15f;
                touch_velocity = clampf(dx * 0.022f, -0.35f, 0.35f);

                if (view_state == VIEW_SECTIONS) {
                    smooth_section = clampf(smooth_section - dx * 0.0080f, 0.0f, (float)(num_sections - 1));
                } else if (view_state == VIEW_SECTION_ITEMS && cover_count > 0) {
                    smooth_cover = clampf(smooth_cover - dx * 0.0090f, 0.0f, (float)(cover_count - 1));
                }

                touch_last_x = tx;
            }
        } else {
            if (touch_active) {
                if (touch_moved_dist < 14.0f) {
                    tap_detected = 1;
                    tap_x = touch_start_x;
                    tap_y = touch_start_y;
                }
                touch_active = 0;
            }
        }

        if (view_state == VIEW_SECTIONS) {
            if (pressed & SCE_CTRL_RIGHT) {
                selected_section = (selected_section + 1) % num_sections;
                touch_velocity = 0.0f;
                moved_this_frame = 1;
            }
            if (pressed & SCE_CTRL_LEFT) {
                selected_section = (selected_section - 1 + num_sections) % num_sections;
                touch_velocity = 0.0f;
                moved_this_frame = 1;
            }
            if (pressed & SCE_CTRL_CROSS) {
                // Only "Game" enters section items; other sections do not redirect
                if (sections[selected_section].is_games_section) {
                    if (cover_count > 0) {
                        ensure_cover_loaded(&covers[selected_cover]);
                    }
                    view_state = VIEW_ZOOM_IN;
                    moved_this_frame = 1;
                    log_msg("Entering Game section");
                }
            }
        } else if (view_state == VIEW_SECTION_ITEMS) {
            if (pressed & SCE_CTRL_CIRCLE) {
                view_state = VIEW_ZOOM_OUT;
                moved_this_frame = 1;
                log_msg("Returning to sections");
            }
            if (cover_count > 0) {
                if (pressed & SCE_CTRL_RIGHT) {
                    selected_cover = (selected_cover + 1) % cover_count;
                    touch_velocity = 0.0f;
                    moved_this_frame = 1;
                }
                if (pressed & SCE_CTRL_LEFT) {
                    selected_cover = (selected_cover - 1 + cover_count) % cover_count;
                    touch_velocity = 0.0f;
                    moved_this_frame = 1;
                }
                if (pressed & SCE_CTRL_CROSS) {
                    launch_game_title_id(covers[selected_cover].title_id);
                }
            } else {
                if (pressed & SCE_CTRL_CROSS) {
                    view_state = VIEW_ZOOM_OUT;
                    moved_this_frame = 1;
                }
            }
        }

        if (!touch_active && fabsf(touch_velocity) > 0.001f) {
            moved_this_frame = 1;
            if (view_state == VIEW_SECTIONS) {
                smooth_section = clampf(smooth_section - touch_velocity, 0.0f, (float)(num_sections - 1));
                selected_section = (int)roundf(smooth_section);
            } else if (view_state == VIEW_SECTION_ITEMS && cover_count > 0) {
                smooth_cover = clampf(smooth_cover - touch_velocity, 0.0f, (float)(cover_count - 1));
                selected_cover = (int)roundf(smooth_cover);
            }
            touch_velocity *= 0.86f;
        } else if (!touch_active) {
            if (view_state == VIEW_SECTIONS) {
                float diff = (float)selected_section - smooth_section;
                if (fabsf(diff) > 0.01f) moved_this_frame = 1;
                smooth_section += diff * 0.16f;
            } else if (view_state == VIEW_SECTION_ITEMS && cover_count > 0) {
                float diff = (float)selected_cover - smooth_cover;
                if (fabsf(diff) > 0.01f) moved_this_frame = 1;
                smooth_cover += diff * 0.16f;
            }
        }

        if (view_state == VIEW_ZOOM_IN) {
            moved_this_frame = 1;
            zoom_t += 0.06f;
            if (zoom_t >= 1.0f) {
                zoom_t = 1.0f;
                view_state = VIEW_SECTION_ITEMS;
            }
        } else if (view_state == VIEW_ZOOM_OUT) {
            moved_this_frame = 1;
            zoom_t -= 0.06f;
            if (zoom_t <= 0.0f) {
                zoom_t = 0.0f;
                view_state = VIEW_SECTIONS;
            }
        }

        if (moved_this_frame || touch_active) {
            last_motion_us = now_us;
        }

        // Parallax activates only after carousel/items stop moving and 3.6s pass
        int carousel_settled = (!touch_active && !moved_this_frame && fabsf(touch_velocity) <= 0.002f);
        int parallax_allowed = (carousel_settled && ((now_us - last_motion_us) >= PARALLAX_IDLE_DELAY_US));

        float target_px = 0.0f;
        float target_py = 0.0f;
        if (parallax_allowed && motion_ok) {
            SceMotionState mstate;
            memset(&mstate, 0, sizeof(mstate));
            if (sceMotionGetState(&mstate) >= 0) {
                target_px = clampf(mstate.acceleration.x * 2.1f, -1.0f, 1.0f);
                target_py = clampf((mstate.acceleration.y + 0.6f) * 1.8f, -1.0f, 1.0f);
            }
        }
        parallax_x += (target_px - parallax_x) * (parallax_allowed ? 0.12f : 0.22f);
        parallax_y += (target_py - parallax_y) * (parallax_allowed ? 0.12f : 0.22f);

        // Keep memory lean: only load covers near active index
        if (sections[selected_section].is_games_section && cover_count > 0 && (view_state == VIEW_ZOOM_IN || view_state == VIEW_SECTION_ITEMS)) {
            int center_c = (int)roundf(smooth_cover);
            for (int k = center_c - 2; k <= center_c + 2; k++) {
                if (k >= 0 && k < cover_count) {
                    ensure_cover_loaded(&covers[k]);
                }
            }
            unload_distant_covers(covers, cover_count, center_c, 2);
        } else if (view_state == VIEW_SECTIONS) {
            unload_distant_covers(covers, cover_count, -100, 0);
        }

        float z = smoothstep01(zoom_t);
        float phase = get_loop_phase(start_us);

        vita2d_start_drawing();
        vita2d_clear_screen();

        uint32_t active_tint = sections[selected_section].ambient_tint;
        draw_sky_gradient(active_tint, parallax_x, parallax_y);
        draw_water_surface(phase, active_tint, z, parallax_x);

        float base_cx = SCREEN_W * 0.5f;
        float base_cy = 215.0f;

        // Sections view (hidden once inside Game covers view)
        if (view_state == VIEW_SECTIONS || view_state == VIEW_ZOOM_IN || view_state == VIEW_ZOOM_OUT) {
            float sec_fade = 1.0f - z;
            for (int i = 0; i < num_sections; i++) {
                float rel = (float)i - smooth_section;
                if (fabsf(rel) > 3.2f) continue;

                float theta = rel * 0.34f;
                float curve_x = sinf(theta) * 320.0f;
                float depth_scale = cosf(theta);
                float scale = lerp_f(0.55f, (i == selected_section) ? 1.15f : 1.0f, clamp01(depth_scale)) * (1.0f - 0.35f * z);

                float p_card_x = -parallax_x * lerp_f(14.0f, 28.0f, clamp01(depth_scale));
                float p_card_y = -parallax_y * 11.0f;

                float row_offset_y = ((i % 2 == 0) ? -42.0f : 42.0f) * scale;
                float cx = base_cx + curve_x + p_card_x;
                float cy = base_cy + row_offset_y + p_card_y - z * 35.0f;

                float cw = 190.0f * scale;
                float ch = 105.0f * scale;
                float left = cx - cw * 0.5f;
                float top = cy - ch * 0.5f;

                if (tap_detected && view_state == VIEW_SECTIONS && point_in_rect(tap_x, tap_y, left, top, cw, ch)) {
                    if (i == selected_section) {
                        if (sections[i].is_games_section) {
                            if (cover_count > 0) ensure_cover_loaded(&covers[selected_cover]);
                            view_state = VIEW_ZOOM_IN;
                            last_motion_us = now_us;
                            log_msg("Tapped Game section -> zoom in");
                        }
                    } else {
                        selected_section = i;
                        touch_velocity = 0.0f;
                        last_motion_us = now_us;
                    }
                    tap_detected = 0;
                }

                uint8_t card_a = (uint8_t)(lerp_f(140.0f, 255.0f, clamp01(depth_scale)) * sec_fade);
                if (i == selected_section) card_a = (uint8_t)(255.0f * sec_fade);

                uint32_t body = RGBA8(
                    (uint8_t)((sections[i].card_color >> 0) & 0xFF),
                    (uint8_t)((sections[i].card_color >> 8) & 0xFF),
                    (uint8_t)((sections[i].card_color >> 16) & 0xFF),
                    card_a
                );
                vita2d_draw_rectangle(left, top, cw, ch, body);

                if (i == selected_section) {
                    uint32_t glow = RGBA8(235, 248, 255, (uint8_t)(230.0f * sec_fade));
                    draw_border_rect(left - 2.0f, top - 2.0f, cw + 4.0f, ch + 4.0f, 3.0f, glow);
                    draw_cover_water_reflection(NULL, sections[i].card_color, cx, cw, ch, phase, sec_fade);
                }

                if (sections[i].is_games_section) {
                    draw_glowing_game_label(cx, cy, scale, card_a);
                }
            }
        }

        // Game covers view: only covers rendered, front-most overlapping behind covers
        if ((view_state == VIEW_ZOOM_IN || view_state == VIEW_SECTION_ITEMS || view_state == VIEW_ZOOM_OUT) &&
            sections[selected_section].is_games_section && cover_count > 0) {

            int order[MAX_COVERS];
            float depth_key[MAX_COVERS];
            int active_count = 0;

            for (int i = 0; i < cover_count; i++) {
                float rel = (float)i - smooth_cover;
                if (fabsf(rel) > 3.4f) continue;
                order[active_count] = i;
                depth_key[active_count] = cosf(rel * 0.36f);
                active_count++;
            }

            // Sort back-to-front by depth_key (ascending) so front covers overlap back covers
            for (int a = 0; a < active_count - 1; a++) {
                for (int b = a + 1; b < active_count; b++) {
                    if (depth_key[b] < depth_key[a]) {
                        float tmp_d = depth_key[a];
                        depth_key[a] = depth_key[b];
                        depth_key[b] = tmp_d;

                        int tmp_idx = order[a];
                        order[a] = order[b];
                        order[b] = tmp_idx;
                    }
                }
            }

            for (int idx = 0; idx < active_count; idx++) {
                int i = order[idx];
                float rel = (float)i - smooth_cover;
                float theta = rel * 0.36f;
                float curve_x = sinf(theta) * 330.0f;
                float depth_scale = cosf(theta);
                float scale = lerp_f(0.55f, (i == selected_cover) ? 1.15f : 1.0f, clamp01(depth_scale)) * lerp_f(0.65f, 1.0f, z);

                float p_cov_x = -parallax_x * lerp_f(16.0f, 32.0f, clamp01(depth_scale));
                float p_cov_y = -parallax_y * 13.0f;

                float cx = base_cx + curve_x + p_cov_x;
                float cy = 212.0f + p_cov_y;
                float cw = 210.0f * scale;
                float ch = 135.0f * scale;
                float left = cx - cw * 0.5f;
                float top = cy - ch * 0.5f;

                if (tap_detected && view_state == VIEW_SECTION_ITEMS && point_in_rect(tap_x, tap_y, left, top, cw, ch)) {
                    if (i == selected_cover) {
                        launch_game_title_id(covers[i].title_id);
                    } else {
                        selected_cover = i;
                        touch_velocity = 0.0f;
                        last_motion_us = now_us;
                    }
                    tap_detected = 0;
                }

                uint8_t cov_a = (uint8_t)(lerp_f(155.0f, 255.0f, clamp01(depth_scale)) * z);
                if (i == selected_cover) cov_a = (uint8_t)(255.0f * z);

                if (covers[i].loaded && covers[i].tex) {
                    draw_texture_aspect_fit(covers[i].tex, left, top, cw, ch, 2.0f, RGBA8(255, 255, 255, cov_a));
                }

                if (i == selected_cover) {
                    uint32_t glow = RGBA8(235, 248, 255, (uint8_t)(235.0f * z));
                    draw_border_rect(left - 2.0f, top - 2.0f, cw + 4.0f, ch + 4.0f, 2.5f, glow);
                    draw_cover_water_reflection(
                        covers[i].loaded ? covers[i].tex : NULL,
                        sections[selected_section].card_color,
                        cx,
                        cw,
                        ch,
                        phase,
                        z
                    );
                }
            }

            if (tap_detected && view_state == VIEW_SECTION_ITEMS && tap_y > 385.0f) {
                view_state = VIEW_ZOOM_OUT;
                last_motion_us = now_us;
                tap_detected = 0;
                log_msg("Tapped water area -> zoom out");
            }
        }

        uint8_t bar_a = (uint8_t)(210.0f * (1.0f - 0.5f * z));
        vita2d_draw_rectangle(380.0f, 352.0f, 200.0f, 3.0f, RGBA8(235, 248, 255, bar_a));

        vita2d_end_drawing();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
    }

    free_all_covers(covers, cover_count);
    vita2d_fini();
    log_close();
    return 0;
}
