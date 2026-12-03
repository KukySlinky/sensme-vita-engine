#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/motion.h>
#include <psp2/rtc.h>
#include <psp2/system_param.h>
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
#define WATER_Y 376.0f
#define ARTWORK_DIR "ux0:downloads/Artwork"
#define LOG_FILE_PATH "ux0:downloads/Artwork/launcher.log"
#define STATE_FILE_PATH "ux0:downloads/Artwork/launcher_state.dat"
#define LOOP_PERIOD_SEC 30.0f
#define LOOP_PERIOD_US (30ULL * 1000ULL * 1000ULL)
#define PARALLAX_IDLE_DELAY_US 3600000ULL
#define RECENT_MAX_AGE_SEC (7ULL * 24ULL * 3600ULL)
#define PI_F 3.14159265f
#define MAX_COVERS 128
#define MAX_SECTIONS 8
#define ALPHA_THRESHOLD_U8 8

typedef enum {
    SEC_GAME = 0,
    SEC_FAVORITES,
    SEC_RECENT,
    SEC_PSP_PS1,
    SEC_PORTS,
    SEC_HOMEBREW,
    SEC_MEDIA,
    SEC_EXTRAS
} SectionKind;

typedef struct {
    char title_id[32];
    char full_path[192];
    vita2d_texture *tex;
    int loaded;
    int is_favorite;
    int played;
    uint64_t detected_unix_sec;
} GameCoverItem;

typedef struct {
    SectionKind kind;
    const char *label;
    uint32_t card_color;
    uint32_t ambient_tint;
} SectionCard;

typedef enum {
    VIEW_SECTIONS = 0,
    VIEW_ZOOM_IN,
    VIEW_SECTION_ITEMS,
    VIEW_ZOOM_OUT
} ViewState;

typedef struct {
    char title_id[32];
    int is_favorite;
    int played;
    uint64_t detected_unix_sec;
} SavedTitleRecord;

typedef struct {
    uint32_t magic;
    uint32_t count;
    SavedTitleRecord records[MAX_COVERS];
} PersistedStateV2;

typedef struct {
    float curve_radius;
    float item_spacing;
    float x_compress;
    float viewport_half_width;
    float fade_margin;
    float depth_z_far;
    float depth_z_near;
    float scale_center;
    float scale_edge;
    float perspective_fov;
} ConcaveCarouselConfig;

typedef struct {
    float screen_x;
    float screen_y;
    float depth_z;
    float scale;
    float alpha;
    int visible;
} ConcaveItemPose;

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

static uint64_t get_current_unix_sec(void) {
    SceDateTime dt;
    if (sceRtcGetCurrentClockLocalTime(&dt) >= 0) {
        SceRtcTick tick;
        if (sceRtcConvertDateTimeToTick(&dt, &tick) >= 0) {
            // Vita RTC epoch starts at year 0001; Unix epoch offset is 62135596800s
            uint64_t secs = tick.tick / 1000000ULL;
            if (secs > 62135596800ULL) {
                return secs - 62135596800ULL;
            }
            return secs;
        }
    }
    return sceKernelGetProcessTimeWide() / 1000000ULL;
}

static uint8_t apply_threshold_u8(int val) {
    if (val < ALPHA_THRESHOLD_U8) return 0;
    if (val > 255) return 255;
    return (uint8_t)val;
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

static float smoothstep_edge(float edge0, float edge1, float x) {
    if (edge1 <= edge0) return (x >= edge1) ? 1.0f : 0.0f;
    return smoothstep01((x - edge0) / (edge1 - edge0));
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

static ConcaveItemPose calc_concave_pose(
    const ConcaveCarouselConfig *cfg,
    float rel_pos,
    float base_cx,
    float base_cy,
    float zoom_factor,
    int is_selected
) {
    ConcaveItemPose pose;
    memset(&pose, 0, sizeof(pose));

    float angle = rel_pos * cfg->item_spacing;
    float arc_x = cfg->curve_radius * sinf(angle) * cfg->x_compress;
    float edge_factor = clamp01(fabsf(arc_x) / cfg->viewport_half_width);

    float z_span = cfg->depth_z_far - cfg->depth_z_near;
    pose.depth_z = cfg->depth_z_far - z_span * edge_factor;
    if (pose.depth_z < 1.0f) pose.depth_z = 1.0f;

    float persp_factor = (cfg->perspective_fov > 1.0f) ? (cfg->depth_z_far / pose.depth_z) : 1.0f;
    float persp_mod = lerp_f(1.0f, persp_factor, 0.30f);
    float lateral_scale = lerp_f(cfg->scale_center, cfg->scale_edge, edge_factor);

    // Selected item pops forward and slightly larger than adjacent items
    float focus_boost = is_selected ? (0.16f * (1.0f - edge_factor * 0.4f)) : 0.0f;
    pose.scale = (lateral_scale * persp_mod + focus_boost) * lerp_f(0.82f, 1.0f, zoom_factor);

    float projected_dx = arc_x * lerp_f(1.0f, persp_factor, 0.14f);
    pose.screen_x = base_cx + projected_dx;

    float concave_arc_y = cfg->curve_radius * (1.0f - cosf(angle)) * 0.10f;
    float pop_y = is_selected ? (-7.0f * zoom_factor) : 0.0f;
    pose.screen_y = base_cy + concave_arc_y + pop_y - zoom_factor * 14.0f;

    float abs_dx = fabsf(projected_dx);
    if (abs_dx >= cfg->viewport_half_width) {
        pose.alpha = 0.0f;
        pose.visible = 0;
    } else {
        float fade_start = cfg->viewport_half_width - cfg->fade_margin;
        if (fade_start < 0.0f) fade_start = 0.0f;
        pose.alpha = 1.0f - smoothstep_edge(fade_start, cfg->viewport_half_width, abs_dx);
        pose.visible = (pose.alpha > 0.02f) ? 1 : 0;
    }

    return pose;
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

static int is_item_recently_added(const GameCoverItem *item, uint64_t now_unix_sec) {
    if (!item || item->played) return 0;
    if (now_unix_sec >= item->detected_unix_sec) {
        if ((now_unix_sec - item->detected_unix_sec) >= RECENT_MAX_AGE_SEC) {
            return 0;
        }
    }
    return 1;
}

static void save_persistent_state(GameCoverItem *covers, int cover_count) {
    PersistedStateV2 st;
    memset(&st, 0, sizeof(st));
    st.magic = 0x534D5632U; // "SMV2"

    for (int i = 0; i < cover_count && (int)st.count < MAX_COVERS; i++) {
        snprintf(st.records[st.count].title_id, 32, "%s", covers[i].title_id);
        st.records[st.count].is_favorite = covers[i].is_favorite;
        st.records[st.count].played = covers[i].played;
        st.records[st.count].detected_unix_sec = covers[i].detected_unix_sec;
        st.count++;
    }

    SceUID fd = sceIoOpen(STATE_FILE_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, &st, sizeof(st));
        sceIoClose(fd);
    }
}

static void load_and_sync_state(GameCoverItem *covers, int cover_count, uint64_t now_unix_sec) {
    SceUID fd = sceIoOpen(STATE_FILE_PATH, SCE_O_RDONLY, 0);
    PersistedStateV2 st;
    memset(&st, 0, sizeof(st));
    int has_saved = 0;

    if (fd >= 0) {
        int rd = sceIoRead(fd, &st, sizeof(st));
        sceIoClose(fd);
        if (rd == (int)sizeof(st) && st.magic == 0x534D5632U) {
            has_saved = 1;
        }
    }

    for (int i = 0; i < cover_count; i++) {
        int found = 0;
        if (has_saved) {
            for (uint32_t r = 0; r < st.count; r++) {
                if (strcmp(st.records[r].title_id, covers[i].title_id) == 0) {
                    covers[i].is_favorite = st.records[r].is_favorite;
                    covers[i].played = st.records[r].played;
                    covers[i].detected_unix_sec = st.records[r].detected_unix_sec;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            covers[i].is_favorite = 0;
            covers[i].played = 0;
            covers[i].detected_unix_sec = now_unix_sec;
        }
    }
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

static void draw_rounded_rect(float x, float y, float w, float h, float r, uint32_t color) {
    if (w <= 0.0f || h <= 0.0f) return;
    if (((color >> 24) & 0xFF) < ALPHA_THRESHOLD_U8) return;

    float max_r = 0.5f * (w < h ? w : h);
    if (r > max_r) r = max_r;
    if (r < 1.0f) {
        vita2d_draw_rectangle(x, y, w, h, color);
        return;
    }

    int steps = 4;
    float band_h = r / (float)steps;

    vita2d_draw_rectangle(x, y + r, w, h - r * 2.0f, color);

    for (int i = 0; i < steps; i++) {
        float t = ((float)i + 0.5f) / (float)steps;
        float inset = r * (1.0f - sqrtf(clamp01(1.0f - (1.0f - t) * (1.0f - t))));
        float cur_w = w - inset * 2.0f;
        if (cur_w > 0.0f) {
            vita2d_draw_rectangle(x + inset, y + i * band_h, cur_w, band_h + 0.5f, color);
            vita2d_draw_rectangle(x + inset, y + h - (i + 1) * band_h, cur_w, band_h + 0.5f, color);
        }
    }
}

// Draws section title below card spanning card width, with edge fade animation if overflowing
static void draw_section_caption_and_reflection(
    const char *label,
    float cx,
    float card_bottom_y,
    float box_w,
    float scale,
    float phase,
    uint8_t alpha
) {
    uint8_t base_a = apply_threshold_u8((int)alpha);
    if (base_a == 0 || !label) return;

    size_t len = strlen(label);
    float char_w = 11.5f * scale;
    float char_h = 15.0f * scale;
    float gap = 3.5f * scale;
    float text_w = (float)len * (char_w + gap);

    float cap_y = card_bottom_y + 7.0f * scale;
    float left_bound = cx - box_w * 0.5f;
    float right_bound = cx + box_w * 0.5f;

    float scroll_x = 0.0f;
    float fade_edge_w = 18.0f * scale;
    int overflows = (text_w > box_w) ? 1 : 0;

    if (overflows) {
        float travel = (text_w - box_w) + 24.0f * scale;
        float ping = 0.5f - 0.5f * cosf(phase * 2.0f * PI_F * 2.0f);
        scroll_x = -ping * travel;
    }

    float start_x = overflows ? (left_bound + scroll_x) : (cx - text_w * 0.5f);

    // Draw caption bars + inverted reflection over water with 25% attenuation
    for (size_t c = 0; c < len; c++) {
        float gx = start_x + (float)c * (char_w + gap);
        float g_center = gx + char_w * 0.5f;

        float edge_alpha_mul = 1.0f;
        if (overflows) {
            if (g_center < left_bound + fade_edge_w) {
                edge_alpha_mul *= clamp01((g_center - left_bound) / fade_edge_w);
            }
            if (g_center > right_bound - fade_edge_w) {
                edge_alpha_mul *= clamp01((right_bound - g_center) / fade_edge_w);
            }
        }

        uint8_t glyph_a = apply_threshold_u8((int)((float)base_a * edge_alpha_mul));
        if (glyph_a == 0) continue;

        uint32_t col = RGBA8(238, 248, 255, glyph_a);
        // Minimalist crisp bar representing each character across width
        vita2d_draw_rectangle(gx, cap_y, char_w, 2.2f * scale, col);
        vita2d_draw_rectangle(gx, cap_y + char_h * 0.45f, char_w * 0.78f, 2.0f * scale, col);
        vita2d_draw_rectangle(gx, cap_y + char_h - 2.2f * scale, char_w, 2.2f * scale, col);

        // Reflected caption below WATER_Y (25% max attenuation)
        float ref_y = WATER_Y + 4.0f + (cap_y + char_h - WATER_Y);
        if (ref_y >= WATER_Y + 2.0f && ref_y < SCREEN_H - 4.0f) {
            float wave_dx = sinf(phase * 2.0f * PI_F * 5.0f + (float)c * 0.7f) * 4.5f;
            uint8_t ref_a = apply_threshold_u8((int)((float)glyph_a * 0.25f));
            if (ref_a > 0) {
                uint32_t rcol = RGBA8(225, 244, 255, ref_a);
                vita2d_draw_rectangle(gx + wave_dx, ref_y, char_w, 2.0f * scale, rcol);
                vita2d_draw_rectangle(gx + wave_dx, ref_y + 4.0f * scale, char_w * 0.8f, 1.8f * scale, rcol);
            }
        }
    }
}

static void draw_sky_gradient(uint32_t tint, float px, float py) {
    int steps = 16;
    float h = WATER_Y / (float)steps;
    uint32_t top_col = blend_rgba(RGBA8(6, 16, 38, 255), tint, 0.20f);
    uint32_t bot_col = blend_rgba(RGBA8(44, 122, 204, 255), tint, 0.52f);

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

// Volumetric multi-layered water surface with depth shading and 30s seamless loop
static void draw_volumetric_water(float phase, uint32_t tint, float zoom_fade, float px) {
    float two_pi = 2.0f * PI_F;
    float angle = phase * two_pi;
    int bands = 36;
    float water_h = SCREEN_H - WATER_Y;

    uint32_t shallow_col = blend_rgba(RGBA8(22, 58, 102, 255), tint, 0.48f);
    uint32_t deep_col = blend_rgba(RGBA8(3, 9, 18, 255), tint, 0.14f);

    float y_cursor = WATER_Y;
    float p_shift = px * 24.0f;

    for (int i = 0; i < bands; i++) {
        float t0 = (float)i / (float)bands;
        float ir = sinf((float)i * 2.47f + 0.85f);
        // Perspective band growth gives volumetric depth from horizon to foreground
        float seg_h = (water_h / (float)bands) * lerp_f(0.48f, 1.65f, t0 * t0) * (0.82f + 0.25f * ir);
        if (y_cursor + seg_h > SCREEN_H) {
            seg_h = SCREEN_H - y_cursor;
        }
        if (seg_h <= 0.0f) break;

        uint32_t bg = blend_rgba(shallow_col, deep_col, powf(t0, 0.85f));
        vita2d_draw_rectangle(0.0f, y_cursor, SCREEN_W, seg_h + 1.0f, bg);

        // Volumetric depth shadow ribbon beneath crest
        uint8_t shad_a = apply_threshold_u8((int)((1.0f - t0 * 0.5f) * 34.0f));
        if (shad_a > 0) {
            vita2d_draw_rectangle(0.0f, y_cursor + seg_h * 0.55f, SCREEN_W, seg_h * 0.45f, RGBA8(2, 7, 15, shad_a));
        }

        float w1 = sinf(angle * 5.0f + t0 * 21.0f + ir * 1.5f);
        float w2 = cosf(angle * 8.0f - t0 * 17.0f + w1 * 0.85f);
        float w3 = sinf(angle * 13.0f + t0 * 29.0f - ir * 2.3f);
        float shift_x = (w1 * 38.0f + w2 * 24.0f + w3 * 13.0f) * lerp_f(0.30f, 1.40f, t0) + p_shift * (0.25f + t0);

        float spec = clamp01(0.5f + 0.45f * w1 + 0.30f * w2 + 0.25f * w3);
        int raw_alpha = (int)((1.0f - t0 * 0.65f) * (16.0f + 34.0f * spec) * (1.0f - 0.50f * zoom_fade));
        uint8_t alpha_u8 = apply_threshold_u8(raw_alpha);

        if (alpha_u8 > 0) {
            uint8_t r = (uint8_t)lerp_f(190.0f, (float)((tint >> 0) & 0xFF), 0.28f);
            uint8_t g = (uint8_t)lerp_f(226.0f, (float)((tint >> 8) & 0xFF), 0.28f);
            uint8_t b = (uint8_t)lerp_f(255.0f, (float)((tint >> 16) & 0xFF), 0.28f);
            uint32_t ripple_col = RGBA8(r, g, b, alpha_u8);

            float rib_h = seg_h * lerp_f(0.24f, 0.56f, spec);
            vita2d_draw_rectangle(shift_x - 95.0f, y_cursor + (seg_h - rib_h) * 0.45f, SCREEN_W + 190.0f, rib_h, ripple_col);
        }

        y_cursor += seg_h;
    }

    uint8_t line_a = apply_threshold_u8((int)(88.0f * (1.0f - 0.55f * zoom_fade)));
    if (line_a > 0) {
        vita2d_draw_rectangle(0.0f, WATER_Y, SCREEN_W, 2.0f, RGBA8(230, 248, 255, line_a));
    }
}

static void draw_texture_aspect_fit(vita2d_texture *tex, float left, float top, float cw, float ch, uint32_t tint) {
    if (!tex) return;
    if (((tint >> 24) & 0xFF) < ALPHA_THRESHOLD_U8) return;

    float tex_w = (float)vita2d_texture_get_width(tex);
    float tex_h = (float)vita2d_texture_get_height(tex);

    float draw_w = 0.0f;
    float draw_h = 0.0f;
    calc_aspect_rect(tex_w, tex_h, cw, ch, &draw_w, &draw_h);

    float img_x = left + (cw - draw_w) * 0.5f;
    float img_y = top + (ch - draw_h) * 0.5f;
    float sx = draw_w / tex_w;
    float sy = draw_h / tex_h;

    vita2d_draw_texture_tint_scale(tex, img_x, img_y, sx, sy, tint);
}

// Inverted cover reflection with 25% maximum attenuation (max alpha ~64) and threshold
static void draw_cover_reflection_25pct(vita2d_texture *tex, float cx, float cw, float ch, float phase, float strength) {
    if (!tex || strength <= 0.02f) return;

    float angle = phase * 2.0f * PI_F;
    int slices = 24;
    float tex_w = (float)vita2d_texture_get_width(tex);
    float tex_h = (float)vita2d_texture_get_height(tex);

    float draw_w = 0.0f;
    float draw_h = 0.0f;
    calc_aspect_rect(tex_w, tex_h, cw, ch, &draw_w, &draw_h);

    float ref_total_h = draw_h * 0.80f;
    float base_slice_h = ref_total_h / (float)slices;
    float y_pos = WATER_Y + 2.0f;

    for (int i = 0; i < slices; i++) {
        float t = (float)i / (float)slices;
        if (y_pos >= SCREEN_H) break;

        float ir = sinf((float)i * 2.13f + 0.5f);
        float w1 = sinf(angle * 5.0f + t * 22.0f + ir * 1.4f);
        float w2 = cosf(angle * 8.0f - t * 18.0f + w1 * 0.8f);

        float slice_h = base_slice_h * (1.0f + 0.28f * w2);
        if (y_pos + slice_h > SCREEN_H) {
            slice_h = SCREEN_H - y_pos;
        }
        if (slice_h <= 0.5f) break;

        float ripple_dx = (w1 * 10.5f + w2 * 5.5f) * (0.25f + t * 1.75f);

        float sample_h = tex_h / (float)slices;
        float inv_pos = 1.0f - t + 0.04f * w1;
        float src_y = clampf(inv_pos * tex_h - sample_h, 0.0f, tex_h - sample_h);

        float sx = draw_w / tex_w;
        float sy = slice_h / sample_h;
        float img_rx = cx - (draw_w * 0.5f) + ripple_dx;

        // 25% attenuation cap (64 / 255) fading smoothly downward
        float atten = 0.25f * (1.0f - t * 0.78f);
        int raw_a = (int)(255.0f * atten * strength);
        if (raw_a > 64) raw_a = 64;
        uint8_t alpha_u8 = apply_threshold_u8(raw_a);

        if (alpha_u8 > 0) {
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
                RGBA8(255, 255, 255, alpha_u8)
            );
        }

        y_pos += slice_h;
    }
}

static void launch_game_title_id(GameCoverItem *item, int cover_count, GameCoverItem *all_covers) {
    if (!item || item->title_id[0] == '\0') return;
    item->played = 1;
    save_persistent_state(all_covers, cover_count);

    char uri[96];
    snprintf(uri, sizeof(uri), "psgm:play?titleid=%s", item->title_id);
    log_msg("Launching Title ID: %s (%s)", item->title_id, uri);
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

static int count_favorites(GameCoverItem *covers, int cover_count) {
    int c = 0;
    for (int i = 0; i < cover_count; i++) {
        if (covers[i].is_favorite) c++;
    }
    return c;
}

static int count_recent(GameCoverItem *covers, int cover_count, uint64_t now_unix_sec) {
    int c = 0;
    for (int i = 0; i < cover_count; i++) {
        if (is_item_recently_added(&covers[i], now_unix_sec)) c++;
    }
    return c;
}

static void rebuild_visible_sections(
    SectionCard *all_sec,
    SectionCard *vis_sec,
    int *vis_count,
    int fav_count,
    int recent_count
) {
    int n = 0;
    for (int i = 0; i < MAX_SECTIONS; i++) {
        int show = 1;
        if (all_sec[i].kind == SEC_FAVORITES && fav_count <= 0) {
            show = 0;
        }
        if (all_sec[i].kind == SEC_RECENT && recent_count <= 0) {
            show = 0;
        }
        if (show) {
            vis_sec[n] = all_sec[i];
            n++;
        }
    }
    if (n == 0) {
        vis_sec[0] = all_sec[0];
        n = 1;
    }
    *vis_count = n;
}

static int build_section_item_indices(
    SectionKind kind,
    GameCoverItem *covers,
    int cover_count,
    uint64_t now_unix_sec,
    int *out_indices
) {
    int cnt = 0;
    for (int i = 0; i < cover_count; i++) {
        int match = 0;
        if (kind == SEC_GAME) {
            match = 1;
        } else if (kind == SEC_FAVORITES) {
            match = covers[i].is_favorite ? 1 : 0;
        } else if (kind == SEC_RECENT) {
            match = is_item_recently_added(&covers[i], now_unix_sec) ? 1 : 0;
        }
        if (match && cnt < MAX_COVERS) {
            out_indices[cnt++] = i;
        }
    }
    return cnt;
}

int main(void) {
    log_init();
    log_msg("Initializing vita2d, apputil, and inputs");

    vita2d_init();
    vita2d_set_clear_color(RGBA8(12, 24, 48, 255));
    vita2d_set_vblank_wait(1);

    SceAppUtilInitParam appUtilParam;
    SceAppUtilBootParam appUtilBootParam;
    memset(&appUtilParam, 0, sizeof(appUtilParam));
    memset(&appUtilBootParam, 0, sizeof(appUtilBootParam));
    sceAppUtilInit(&appUtilParam, &appUtilBootParam);

    int enter_button_assign = SCE_SYSTEM_PARAM_ENTER_BUTTON_CROSS;
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &enter_button_assign);

    uint32_t btn_accept = (enter_button_assign == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE) ? SCE_CTRL_CIRCLE : SCE_CTRL_CROSS;
    uint32_t btn_back   = (enter_button_assign == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE) ? SCE_CTRL_CROSS  : SCE_CTRL_CIRCLE;

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

    int motion_ok = (sceMotionStartSampling() >= 0);

    // Tighter spacing & larger base scale for bigger, closer covers
    ConcaveCarouselConfig sec_cfg = {
        .curve_radius = 580.0f,
        .item_spacing = 0.22f,
        .x_compress = 0.86f,
        .viewport_half_width = SCREEN_W * 0.49f,
        .fade_margin = 75.0f,
        .depth_z_far = 800.0f,
        .depth_z_near = 310.0f,
        .scale_center = 0.74f,
        .scale_edge = 1.24f,
        .perspective_fov = 560.0f
    };

    ConcaveCarouselConfig cov_cfg = {
        .curve_radius = 600.0f,
        .item_spacing = 0.21f,
        .x_compress = 0.84f,
        .viewport_half_width = SCREEN_W * 0.50f,
        .fade_margin = 80.0f,
        .depth_z_far = 820.0f,
        .depth_z_near = 290.0f,
        .scale_center = 0.80f,
        .scale_edge = 1.32f,
        .perspective_fov = 560.0f
    };

    SectionCard all_sections[MAX_SECTIONS] = {
        { SEC_GAME,      "GAME",            RGBA8(42, 112, 196, 255), RGBA8(45, 130, 225, 255) },
        { SEC_FAVORITES, "FAVORITES",       RGBA8(195, 75, 135, 255), RGBA8(185, 65, 130, 255) },
        { SEC_RECENT,    "RECENTLY ADDED",  RGBA8(45, 155, 165, 255), RGBA8(40, 140, 160, 255) },
        { SEC_PSP_PS1,   "PSP / PS1",       RGBA8(55, 110, 175, 255), RGBA8(35, 95, 165, 255)  },
        { SEC_PORTS,     "PORTS",           RGBA8(165, 65, 125, 255), RGBA8(155, 55, 120, 255) },
        { SEC_HOMEBREW,  "HOMEBREW",        RGBA8(210, 80, 145, 255), RGBA8(190, 65, 130, 255) },
        { SEC_MEDIA,     "MEDIA",           RGBA8(185, 85, 45, 255),  RGBA8(120, 65, 55, 255)  },
        { SEC_EXTRAS,    "EXTRAS",          RGBA8(95, 70, 165, 255),  RGBA8(90, 55, 140, 255)  }
    };

    uint64_t now_us = sceKernelGetProcessTimeWide();
    uint64_t now_unix_sec = get_current_unix_sec();

    GameCoverItem covers[MAX_COVERS];
    memset(covers, 0, sizeof(covers));
    int cover_count = scan_artwork_directory(covers, MAX_COVERS);
    load_and_sync_state(covers, cover_count, now_unix_sec);
    save_persistent_state(covers, cover_count);

    SectionCard vis_sections[MAX_SECTIONS];
    int vis_sec_count = 0;
    rebuild_visible_sections(
        all_sections,
        vis_sections,
        &vis_sec_count,
        count_favorites(covers, cover_count),
        count_recent(covers, cover_count, now_unix_sec)
    );

    int selected_section = 0;
    float smooth_section = 0.0f;

    int item_indices[MAX_COVERS];
    int item_count = build_section_item_indices(vis_sections[selected_section].kind, covers, cover_count, now_unix_sec, item_indices);
    int selected_item = 0;
    float smooth_item = 0.0f;

    ViewState view_state = VIEW_SECTIONS;
    float zoom_t = 0.0f;

    float parallax_x = 0.0f;
    float parallax_y = 0.0f;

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
        now_unix_sec = get_current_unix_sec();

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
                touch_velocity = clampf(dx * 0.028f, -0.48f, 0.48f);

                if (view_state == VIEW_SECTIONS) {
                    smooth_section = clampf(smooth_section - dx * 0.0095f, 0.0f, (float)(vis_sec_count - 1));
                } else if (view_state == VIEW_SECTION_ITEMS && item_count > 0) {
                    smooth_item = clampf(smooth_item - dx * 0.0105f, 0.0f, (float)(item_count - 1));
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

        SectionKind cur_kind = vis_sections[selected_section].kind;
        int has_items_section = (cur_kind == SEC_GAME || cur_kind == SEC_FAVORITES || cur_kind == SEC_RECENT);

        if (view_state == VIEW_SECTIONS) {
            if (pressed & SCE_CTRL_RIGHT) {
                selected_section = (selected_section + 1) % vis_sec_count;
                touch_velocity = 0.0f;
                moved_this_frame = 1;
            }
            if (pressed & SCE_CTRL_LEFT) {
                selected_section = (selected_section - 1 + vis_sec_count) % vis_sec_count;
                touch_velocity = 0.0f;
                moved_this_frame = 1;
            }
            if (pressed & btn_accept) {
                if (has_items_section) {
                    item_count = build_section_item_indices(vis_sections[selected_section].kind, covers, cover_count, now_unix_sec, item_indices);
                    selected_item = 0;
                    smooth_item = 0.0f;
                    if (item_count > 0) ensure_cover_loaded(&covers[item_indices[0]]);
                    view_state = VIEW_ZOOM_IN;
                    moved_this_frame = 1;
                }
            }
        } else if (view_state == VIEW_SECTION_ITEMS) {
            if (pressed & btn_back) {
                view_state = VIEW_ZOOM_OUT;
                moved_this_frame = 1;
            }
            if (item_count > 0) {
                if (pressed & SCE_CTRL_RIGHT) {
                    selected_item = (selected_item + 1) % item_count;
                    touch_velocity = 0.0f;
                    moved_this_frame = 1;
                }
                if (pressed & SCE_CTRL_LEFT) {
                    selected_item = (selected_item - 1 + item_count) % item_count;
                    touch_velocity = 0.0f;
                    moved_this_frame = 1;
                }
                if (pressed & SCE_CTRL_UP) {
                    int g_idx = item_indices[selected_item];
                    if (!covers[g_idx].is_favorite) {
                        covers[g_idx].is_favorite = 1;
                        save_persistent_state(covers, cover_count);
                        rebuild_visible_sections(
                            all_sections,
                            vis_sections,
                            &vis_sec_count,
                            count_favorites(covers, cover_count),
                            count_recent(covers, cover_count, now_unix_sec)
                        );
                    }
                }
                if (pressed & SCE_CTRL_DOWN) {
                    if (cur_kind == SEC_FAVORITES) {
                        int g_idx = item_indices[selected_item];
                        covers[g_idx].is_favorite = 0;
                        save_persistent_state(covers, cover_count);

                        rebuild_visible_sections(
                            all_sections,
                            vis_sections,
                            &vis_sec_count,
                            count_favorites(covers, cover_count),
                            count_recent(covers, cover_count, now_unix_sec)
                        );
                        item_count = build_section_item_indices(SEC_FAVORITES, covers, cover_count, now_unix_sec, item_indices);

                        if (item_count <= 0) {
                            selected_section = 0;
                            smooth_section = 0.0f;
                            selected_item = 0;
                            smooth_item = 0.0f;
                            view_state = VIEW_ZOOM_OUT;
                        } else {
                            if (selected_item >= item_count) selected_item = item_count - 1;
                            smooth_item = (float)selected_item;
                            for (int s = 0; s < vis_sec_count; s++) {
                                if (vis_sections[s].kind == SEC_FAVORITES) {
                                    selected_section = s;
                                    smooth_section = (float)s;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (pressed & btn_accept) {
                    int g_idx = item_indices[selected_item];
                    launch_game_title_id(&covers[g_idx], cover_count, covers);
                }
            } else {
                if (pressed & btn_accept) {
                    view_state = VIEW_ZOOM_OUT;
                    moved_this_frame = 1;
                }
            }
        }

        if (!touch_active && fabsf(touch_velocity) > 0.001f) {
            moved_this_frame = 1;
            if (view_state == VIEW_SECTIONS) {
                smooth_section = clampf(smooth_section - touch_velocity, 0.0f, (float)(vis_sec_count - 1));
                selected_section = (int)roundf(smooth_section);
            } else if (view_state == VIEW_SECTION_ITEMS && item_count > 0) {
                smooth_item = clampf(smooth_item - touch_velocity, 0.0f, (float)(item_count - 1));
                selected_item = (int)roundf(smooth_item);
            }
            touch_velocity *= 0.84f;
        } else if (!touch_active) {
            if (view_state == VIEW_SECTIONS) {
                float diff = (float)selected_section - smooth_section;
                if (fabsf(diff) > 0.01f) moved_this_frame = 1;
                smooth_section += diff * 0.26f;
            } else if (view_state == VIEW_SECTION_ITEMS && item_count > 0) {
                float diff = (float)selected_item - smooth_item;
                if (fabsf(diff) > 0.01f) moved_this_frame = 1;
                smooth_item += diff * 0.26f;
            }
        }

        if (view_state == VIEW_ZOOM_IN) {
            moved_this_frame = 1;
            zoom_t += 0.11f;
            if (zoom_t >= 1.0f) {
                zoom_t = 1.0f;
                view_state = VIEW_SECTION_ITEMS;
            }
        } else if (view_state == VIEW_ZOOM_OUT) {
            moved_this_frame = 1;
            zoom_t -= 0.11f;
            if (zoom_t <= 0.0f) {
                zoom_t = 0.0f;
                view_state = VIEW_SECTIONS;
                rebuild_visible_sections(
                    all_sections,
                    vis_sections,
                    &vis_sec_count,
                    count_favorites(covers, cover_count),
                    count_recent(covers, cover_count, now_unix_sec)
                );
                if (selected_section >= vis_sec_count) selected_section = 0;
            }
        }

        if (moved_this_frame || touch_active) {
            last_motion_us = now_us;
        }

        int carousel_settled = (!touch_active && !moved_this_frame && fabsf(touch_velocity) <= 0.002f);
        int parallax_allowed = (carousel_settled && ((now_us - last_motion_us) >= PARALLAX_IDLE_DELAY_US));

        float target_px = 0.0f;
        float target_py = 0.0f;
        if (parallax_allowed && motion_ok) {
            SceMotionState mstate;
            memset(&mstate, 0, sizeof(mstate));
            if (sceMotionGetState(&mstate) >= 0) {
                target_px = clampf(mstate.acceleration.x * 2.2f, -1.0f, 1.0f);
                target_py = clampf((mstate.acceleration.y + 0.6f) * 1.9f, -1.0f, 1.0f);
            }
        }
        parallax_x += (target_px - parallax_x) * (parallax_allowed ? 0.15f : 0.26f);
        parallax_y += (target_py - parallax_y) * (parallax_allowed ? 0.15f : 0.26f);

        if (has_items_section && item_count > 0 && (view_state == VIEW_ZOOM_IN || view_state == VIEW_SECTION_ITEMS)) {
            int center_idx_in_list = (int)roundf(smooth_item);
            for (int k = center_idx_in_list - 2; k <= center_idx_in_list + 2; k++) {
                if (k >= 0 && k < item_count) {
                    ensure_cover_loaded(&covers[item_indices[k]]);
                }
            }
            for (int i = 0; i < cover_count; i++) {
                if (!covers[i].loaded || !covers[i].tex) continue;
                int keep = 0;
                for (int k = center_idx_in_list - 2; k <= center_idx_in_list + 2; k++) {
                    if (k >= 0 && k < item_count && item_indices[k] == i) {
                        keep = 1;
                        break;
                    }
                }
                if (!keep) {
                    vita2d_free_texture(covers[i].tex);
                    covers[i].tex = NULL;
                    covers[i].loaded = 0;
                }
            }
        } else if (view_state == VIEW_SECTIONS) {
            unload_distant_covers(covers, cover_count, -100, 0);
        }

        float z = smoothstep01(zoom_t);
        float phase = get_loop_phase(start_us);

        vita2d_start_drawing();
        vita2d_clear_screen();

        uint32_t active_tint = vis_sections[selected_section].ambient_tint;
        draw_sky_gradient(active_tint, parallax_x, parallax_y);
        draw_volumetric_water(phase, active_tint, z, parallax_x);

        float base_cx = SCREEN_W * 0.5f;
        float base_cy = 208.0f;

        // Concave sections carousel with caption below & reflection
        if (view_state == VIEW_SECTIONS || view_state == VIEW_ZOOM_IN || view_state == VIEW_ZOOM_OUT) {
            float sec_fade = 1.0f - z;
            for (int i = 0; i < vis_sec_count; i++) {
                float rel = (float)i - smooth_section;
                if (fabsf(rel) > 4.2f) continue;

                ConcaveItemPose pose = calc_concave_pose(&sec_cfg, rel, base_cx, base_cy, 1.0f - z * 0.25f, i == selected_section);
                if (!pose.visible) continue;

                float sec_axis = (float)(i + 1) * 0.25f;
                float cx = pose.screen_x - parallax_x * (12.0f * pose.scale) * (0.75f + 0.25f * sinf(sec_axis));
                float cy = pose.screen_y - parallax_y * (7.0f * pose.scale);

                float cw = 196.0f * pose.scale;
                float ch = 108.0f * pose.scale;
                float left = cx - cw * 0.5f;
                float top = cy - ch * 0.5f;

                if (tap_detected && view_state == VIEW_SECTIONS && point_in_rect(tap_x, tap_y, left, top, cw, ch)) {
                    if (i == selected_section) {
                        if (vis_sections[i].kind == SEC_GAME || vis_sections[i].kind == SEC_FAVORITES || vis_sections[i].kind == SEC_RECENT) {
                            item_count = build_section_item_indices(vis_sections[i].kind, covers, cover_count, now_unix_sec, item_indices);
                            selected_item = 0;
                            smooth_item = 0.0f;
                            if (item_count > 0) ensure_cover_loaded(&covers[item_indices[0]]);
                            view_state = VIEW_ZOOM_IN;
                            last_motion_us = now_us;
                        }
                    } else {
                        selected_section = i;
                        touch_velocity = 0.0f;
                        last_motion_us = now_us;
                    }
                    tap_detected = 0;
                }

                uint8_t card_a = apply_threshold_u8((int)(255.0f * pose.alpha * sec_fade));
                if (card_a > 0) {
                    uint32_t body = RGBA8(
                        (uint8_t)((vis_sections[i].card_color >> 0) & 0xFF),
                        (uint8_t)((vis_sections[i].card_color >> 8) & 0xFF),
                        (uint8_t)((vis_sections[i].card_color >> 16) & 0xFF),
                        card_a
                    );
                    draw_rounded_rect(left, top, cw, ch, 12.0f * pose.scale, body);
                    draw_section_caption_and_reflection(
                        vis_sections[i].label,
                        cx,
                        top + ch,
                        cw,
                        pose.scale,
                        phase,
                        card_a
                    );
                }
            }
        }

        // Concave covers view: larger, closer, no blue backing rectangle, direct tap launch, 25% reflection
        if ((view_state == VIEW_ZOOM_IN || view_state == VIEW_SECTION_ITEMS || view_state == VIEW_ZOOM_OUT) &&
            has_items_section && item_count > 0) {

            int order[MAX_COVERS];
            float z_key[MAX_COVERS];
            ConcaveItemPose poses[MAX_COVERS];
            int active_count = 0;

            for (int k = 0; k < item_count; k++) {
                float rel = (float)k - smooth_item;
                if (fabsf(rel) > 4.4f) continue;
                ConcaveItemPose p = calc_concave_pose(&cov_cfg, rel, base_cx, 206.0f, z, k == selected_item);
                if (!p.visible) continue;
                order[active_count] = k;
                z_key[active_count] = p.depth_z;
                poses[active_count] = p;
                active_count++;
            }

            for (int a = 0; a < active_count - 1; a++) {
                for (int b = a + 1; b < active_count; b++) {
                    if (z_key[b] > z_key[a]) {
                        float tz = z_key[a];
                        z_key[a] = z_key[b];
                        z_key[b] = tz;

                        int ti = order[a];
                        order[a] = order[b];
                        order[b] = ti;

                        ConcaveItemPose tp = poses[a];
                        poses[a] = poses[b];
                        poses[b] = tp;
                    }
                }
            }

            for (int idx = 0; idx < active_count; idx++) {
                int k = order[idx];
                int g_idx = item_indices[k];
                ConcaveItemPose p = poses[idx];

                float cov_axis = (float)(g_idx + 1) * 0.37f;
                float cx = p.screen_x - parallax_x * (14.0f * p.scale) * (0.72f + 0.28f * cosf(cov_axis));
                float cy = p.screen_y - parallax_y * (8.0f * p.scale) * (0.75f + 0.25f * sinf(cov_axis));

                float cw = 248.0f * p.scale;
                float ch = 158.0f * p.scale;
                float left = cx - cw * 0.5f;
                float top = cy - ch * 0.5f;

                // Direct tap on any cover launches it immediately
                if (tap_detected && view_state == VIEW_SECTION_ITEMS && point_in_rect(tap_x, tap_y, left, top, cw, ch)) {
                    selected_item = k;
                    ensure_cover_loaded(&covers[g_idx]);
                    launch_game_title_id(&covers[g_idx], cover_count, covers);
                    tap_detected = 0;
                }

                uint8_t cov_a = apply_threshold_u8((int)(255.0f * p.alpha * z));
                if (cov_a > 0 && covers[g_idx].loaded && covers[g_idx].tex) {
                    draw_texture_aspect_fit(covers[g_idx].tex, left, top, cw, ch, RGBA8(255, 255, 255, cov_a));
                    draw_cover_reflection_25pct(covers[g_idx].tex, cx, cw, ch, phase, p.alpha * z);
                }
            }

            if (tap_detected && view_state == VIEW_SECTION_ITEMS && tap_y > WATER_Y + 8.0f) {
                view_state = VIEW_ZOOM_OUT;
                last_motion_us = now_us;
                tap_detected = 0;
            }
        }

        uint8_t bar_a = apply_threshold_u8((int)(200.0f * (1.0f - 0.5f * z)));
        if (bar_a > 0) {
            vita2d_draw_rectangle(380.0f, 356.0f, 200.0f, 3.0f, RGBA8(235, 248, 255, bar_a));
        }

        vita2d_end_drawing();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
    }

    save_persistent_state(covers, cover_count);
    free_all_covers(covers, cover_count);
    vita2d_fini();
    sceAppUtilShutdown();
    log_close();
    return 0;
}
