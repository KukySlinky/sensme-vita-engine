#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <vita2d.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define SCREEN_W 960.0f
#define SCREEN_H 544.0f
#define WATER_Y 372.0f
#define LOOP_PERIOD_SEC 30.0f
#define LOOP_PERIOD_US (30ULL * 1000ULL * 1000ULL)
#define PI_F 3.14159265f

typedef struct {
    const char *label;
    uint32_t card_color;
    uint32_t ambient_tint;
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

static void draw_border_rect(float x, float y, float w, float h, float thickness, uint32_t color) {
    vita2d_draw_rectangle(x, y, w, thickness, color);
    vita2d_draw_rectangle(x, y + h - thickness, w, thickness, color);
    vita2d_draw_rectangle(x, y + thickness, thickness, h - thickness * 2.0f, color);
    vita2d_draw_rectangle(x + w - thickness, y + thickness, thickness, h - thickness * 2.0f, color);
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
    int bands = 22;
    float water_h = SCREEN_H - WATER_Y;
    float band_h = water_h / (float)bands;

    // Base water gradient/tint
    uint32_t base_col = blend_rgba(RGBA8(14, 24, 46, 255), tint, 0.45f);
    vita2d_draw_rectangle(0.0f, WATER_Y, SCREEN_W, water_h, base_col);

    // Lightweight horizontal ripple bands (no per-pixel shader or heavy frame buffer)
    for (int i = 0; i < bands; i++) {
        float norm_y = (float)i / (float)bands;
        float y = WATER_Y + i * band_h;

        float wave_a = sinf(angle * 2.0f + norm_y * 14.0f);
        float wave_b = cosf(angle * 3.0f - norm_y * 9.0f);
        float shimmer_x = (wave_a * 28.0f + wave_b * 14.0f) * (0.35f + norm_y);

        float alpha_f = (1.0f - norm_y * 0.72f) * (55.0f + 25.0f * wave_a) * (1.0f - 0.5f * zoom_fade);
        if (alpha_f < 0.0f) alpha_f = 0.0f;
        if (alpha_f > 255.0f) alpha_f = 255.0f;

        uint32_t ripple_col = RGBA8(
            (uint8_t)lerp_f(140.0f, (float)((tint >> 0) & 0xFF), 0.4f),
            (uint8_t)lerp_f(185.0f, (float)((tint >> 8) & 0xFF), 0.4f),
            (uint8_t)lerp_f(235.0f, (float)((tint >> 16) & 0xFF), 0.4f),
            (uint8_t)alpha_f
        );

        vita2d_draw_rectangle(shimmer_x - 40.0f, y, SCREEN_W + 80.0f, band_h * 0.65f, ripple_col);
    }

    // Horizon reflection highlight line
    uint32_t line_col = RGBA8(220, 240, 255, (uint8_t)(90.0f * (1.0f - 0.6f * zoom_fade)));
    vita2d_draw_rectangle(0.0f, WATER_Y, SCREEN_W, 2.0f, line_col);
}

static void draw_card_reflection(float cx, float cy, float w, float h, float phase, uint32_t col, float strength) {
    (void)cy;
    if (strength <= 0.01f) return;

    float angle = phase * 2.0f * PI_F;
    int slices = 10;
    float ref_total_h = h * 0.55f;
    float slice_h = ref_total_h / (float)slices;

    for (int i = 0; i < slices; i++) {
        float t = (float)i / (float)slices;
        float ry = WATER_Y + 4.0f + i * slice_h;
        if (ry >= SCREEN_H) break;

        float ripple_dx = sinf(angle * 2.0f + t * 12.0f) * (4.0f + t * 10.0f);
        float rx = cx - (w * 0.5f) + ripple_dx;
        float alpha = (1.0f - t) * 75.0f * strength;

        uint32_t r_col = RGBA8(
            (uint8_t)((col >> 0) & 0xFF),
            (uint8_t)((col >> 8) & 0xFF),
            (uint8_t)((col >> 16) & 0xFF),
            (uint8_t)alpha
        );
        vita2d_draw_rectangle(rx, ry, w, slice_h * 0.75f, r_col);
    }
}

int main(void) {
    vita2d_init();
    vita2d_set_clear_color(RGBA8(12, 24, 48, 255));
    vita2d_set_vblank_wait(1);

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    SectionCard cards[6] = {
        { "Energetic", RGBA8(225, 175, 40, 255), RGBA8(45, 120, 210, 255) },
        { "Mellow",    RGBA8(55, 110, 175, 255), RGBA8(35, 95, 165, 255) },
        { "Emotional", RGBA8(165, 65, 125, 255), RGBA8(155, 55, 120, 255) },
        { "Upbeat",    RGBA8(210, 80, 145, 255), RGBA8(190, 65, 130, 255) },
        { "Lounge",    RGBA8(185, 85, 45, 255),  RGBA8(120, 65, 55, 255) },
        { "Dance",     RGBA8(95, 70, 165, 255),  RGBA8(90, 55, 140, 255) }
    };
    const int num_cards = 6;

    int selected = 1;
    float smooth_selected = 1.0f;

    ViewState state = VIEW_CAROUSEL;
    float zoom_t = 0.0f;

    uint32_t prev_buttons = 0;
    uint64_t start_us = sceKernelGetProcessTimeWide();

    while (1) {
        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);

        uint32_t pressed = pad.buttons & ~prev_buttons;
        prev_buttons = pad.buttons;

        float phase = get_loop_phase(start_us);

        if (state == VIEW_CAROUSEL) {
            if (pressed & SCE_CTRL_RIGHT) {
                selected = (selected + 1) % num_cards;
            }
            if (pressed & SCE_CTRL_LEFT) {
                selected = (selected - 1 + num_cards) % num_cards;
            }
            if (pressed & SCE_CTRL_CROSS) {
                state = VIEW_ZOOM_IN;
            }
        } else if (state == VIEW_SECTION) {
            if (pressed & SCE_CTRL_CIRCLE) {
                state = VIEW_ZOOM_OUT;
            }
        }

        if (state == VIEW_ZOOM_IN) {
            zoom_t += 0.06f;
            if (zoom_t >= 1.0f) {
                zoom_t = 1.0f;
                state = VIEW_SECTION;
            }
        } else if (state == VIEW_ZOOM_OUT) {
            zoom_t -= 0.06f;
            if (zoom_t <= 0.0f) {
                zoom_t = 0.0f;
                state = VIEW_CAROUSEL;
            }
        }

        smooth_selected += ((float)selected - smooth_selected) * 0.16f;
        float z = smoothstep01(zoom_t);

        vita2d_start_drawing();
        vita2d_clear_screen();

        // Sky / ambient backdrop
        uint32_t sky_col = blend_rgba(RGBA8(22, 68, 138, 255), cards[selected].ambient_tint, 0.55f);
        vita2d_draw_rectangle(0.0f, 0.0f, SCREEN_W, WATER_Y, sky_col);

        // 30s seamless water surface
        draw_water_surface(phase, cards[selected].ambient_tint, z);

        // Curved cylinder carousel
        float base_cx = SCREEN_W * 0.5f;
        float base_cy = 215.0f;

        for (int i = 0; i < num_cards; i++) {
            float rel = (float)i - smooth_selected;
            if (fabsf(rel) > 3.2f) continue;

            // Cylinder curve projection
            float theta = rel * 0.34f;
            float curve_x = sinf(theta) * 320.0f;
            float depth_scale = cosf(theta);
            float scale = lerp_f(0.55f, 1.05f, clamp01(depth_scale)) * (1.0f - 0.35f * z);

            float row_offset_y = ((i % 2 == 0) ? -42.0f : 42.0f) * scale;
            float cx = base_cx + curve_x;
            float cy = base_cy + row_offset_y - z * 35.0f;

            float cw = 190.0f * scale;
            float ch = 105.0f * scale;

            // Active card zooms toward section view
            if (i == selected && z > 0.0f) {
                cx = lerp_f(cx, 245.0f, z);
                cy = lerp_f(cy, 240.0f, z);
                cw = lerp_f(cw, 320.0f, z);
                ch = lerp_f(ch, 310.0f, z);
            }

            float left = cx - cw * 0.5f;
            float top = cy - ch * 0.5f;

            uint8_t card_alpha = (uint8_t)lerp_f(135.0f, 255.0f, clamp01(depth_scale) * (1.0f - 0.65f * z));
            if (i == selected) card_alpha = 255;

            uint32_t body = RGBA8(
                (uint8_t)((cards[i].card_color >> 0) & 0xFF),
                (uint8_t)((cards[i].card_color >> 8) & 0xFF),
                (uint8_t)((cards[i].card_color >> 16) & 0xFF),
                card_alpha
            );

            vita2d_draw_rectangle(left, top, cw, ch, body);

            // Aero-glass highlight frame on active card
            if (i == selected) {
                uint32_t glow = RGBA8(235, 248, 255, (uint8_t)(230.0f * (1.0f - 0.5f * z)));
                draw_border_rect(left - 2.0f, top - 2.0f, cw + 4.0f, ch + 4.0f, 3.0f, glow);
                draw_card_reflection(cx, cy, cw, ch, phase, cards[i].card_color, 1.0f - z);
            }
        }

        // Section detail panel when zoomed in
        if (z > 0.05f) {
            uint8_t panel_a = (uint8_t)(210.0f * z);
            vita2d_draw_rectangle(450.0f, 150.0f, 440.0f, 180.0f, RGBA8(15, 25, 45, panel_a));
            vita2d_draw_rectangle(450.0f, 336.0f, 440.0f, 2.0f, RGBA8(240, 245, 255, panel_a));
        }

        vita2d_end_drawing();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
    }

    vita2d_fini();
    return 0;
}
