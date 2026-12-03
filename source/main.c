#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <vita2d.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCREEN_W 960.0f
#define SCREEN_H 544.0f
#define WATER_Y 372.0f
#define ARTWORK_DIR "ux0:downloads/Artwork"
#define LOOP_PERIOD_SEC 30.0f
#define LOOP_PERIOD_US (30ULL * 1000ULL * 1000ULL)
#define PI_F 3.14159265f

typedef struct {
    const char *label;
    const char *title_id;
    uint32_t card_color;
    uint32_t ambient_tint;
    vita2d_texture *cover;
    int cover_checked;
} SectionCard;

typedef enum {
    VIEW_CAROUSEL = 0,
    VIEW_ZOOM_IN,
    VIEW_SECTION,
    VIEW_ZOOM_OUT
} ViewState;

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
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

static int file_exists(const char *path) {
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    return sceIoGetstat(path, &st) >= 0;
}

static vita2d_texture *load_card_cover(const char *title_id) {
    char path[160];
    vita2d_texture *tex = NULL;

    snprintf(path, sizeof(path), "%s/%s.png", ARTWORK_DIR, title_id);
    if (file_exists(path)) {
        tex = vita2d_load_PNG_file(path);
    }

    if (!tex) {
        snprintf(path, sizeof(path), "%s/%s.jpg", ARTWORK_DIR, title_id);
        if (file_exists(path)) {
            tex = vita2d_load_JPEG_file(path);
        }
    }

    if (tex) {
        vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    }

    return tex;
}

// Fits texture inside [box_w, box_h] preserving exact aspect ratio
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

static void draw_sky_gradient(uint32_t tint) {
    int steps = 12;
    float h = WATER_Y / (float)steps;
    uint32_t top_col = blend_rgba(RGBA8(8, 22, 48, 255), tint, 0.25f);
    uint32_t bot_col = blend_rgba(RGBA8(42, 118, 198, 255), tint, 0.55f);

    for (int i = 0; i < steps; i++) {
        float t = (float)i / (float)(steps - 1);
        uint32_t col = blend_rgba(top_col, bot_col, t);
        vita2d_draw_rectangle(0.0f, i * h, SCREEN_W, h + 1.0f, col);
    }
}

// 30-second seamless phase [0.0, 1.0) so t=30s matches t=0s with zero jump
static float get_loop_phase(uint64_t start_us) {
    uint64_t now_us = sceKernelGetProcessTimeWide();
    uint64_t mod_us = (now_us - start_us) % LOOP_PERIOD_US;
    return (float)mod_us / (float)LOOP_PERIOD_US;
}

static void draw_water_surface(float phase, uint32_t tint, float zoom_fade) {
    float two_pi = 2.0f * PI_F;
    float angle = phase * two_pi;
    int bands = 14;
    float water_h = SCREEN_H - WATER_Y;
    float band_h = water_h / (float)bands;

    uint32_t top_water = blend_rgba(RGBA8(18, 46, 86, 255), tint, 0.45f);
    uint32_t bot_water = blend_rgba(RGBA8(5, 14, 28, 255), tint, 0.20f);

    for (int i = 0; i < bands; i++) {
        float norm_y = (float)i / (float)bands;
        float y = WATER_Y + i * band_h;

        uint32_t bg = blend_rgba(top_water, bot_water, norm_y);
        vita2d_draw_rectangle(0.0f, y, SCREEN_W, band_h + 1.0f, bg);

        float wave_a = sinf(angle * 2.0f + norm_y * 10.0f);
        float wave_b = cosf(angle * 3.0f - norm_y * 7.0f);
        float shimmer_x = (wave_a * 24.0f + wave_b * 12.0f) * (0.3f + norm_y);

        float alpha_f = (1.0f - norm_y * 0.78f) * (28.0f + 14.0f * wave_a) * (1.0f - 0.5f * zoom_fade);
        if (alpha_f < 0.0f) alpha_f = 0.0f;
        if (alpha_f > 255.0f) alpha_f = 255.0f;

        uint32_t ripple_col = RGBA8(
            (uint8_t)lerp_f(175.0f,
