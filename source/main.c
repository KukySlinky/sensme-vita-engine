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
#define ARTWORK_DIR "ux0:download/Artwork"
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
            (uint8_t)lerp_f(175.0f, (float)((tint >> 0) & 0xFF), 0.35f),
            (uint8_t)lerp_f(210.0f, (float)((tint >> 8) & 0xFF), 0.35f),
            (uint8_t)lerp_f(245.0f, (float)((tint >> 16) & 0xFF), 0.35f),
            (uint8_t)alpha_f
        );

        vita2d_draw_rectangle(shimmer_x - 50.0f, y + band_h * 0.2f, SCREEN_W + 100.0f, band_h * 0.45f, ripple_col);
    }

    uint32_t line_col = RGBA8(225, 245, 255, (uint8_t)(75.0f * (1.0f - 0.6f * zoom_fade)));
    vita2d_draw_rectangle(0.0f, WATER_Y, SCREEN_W, 2.0f, line_col);
}

static void draw_card_content(SectionCard *card, float left, float top, float cw, float ch, uint8_t card_alpha, vita2d_pgf *font) {
    uint32_t body = RGBA8(
        (uint8_t)((card->card_color >> 0) & 0xFF),
        (uint8_t)((card->card_color >> 8) & 0xFF),
        (uint8_t)((card->card_color >> 16) & 0xFF),
        card_alpha
    );
    vita2d_draw_rectangle(left, top, cw, ch, body);

    if (card->cover) {
        float tex_w = (float)vita2d_texture_get_width(card->cover);
        float tex_h = (float)vita2d_texture_get_height(card->cover);
        float pad = 6.0f;
        float avail_w = cw - pad * 2.0f;
        float avail_h = ch - pad * 2.0f;

        float draw_w = 0.0f;
        float draw_h = 0.0f;
        calc_aspect_rect(tex_w, tex_h, avail_w, avail_h, &draw_w, &draw_h);

        float img_x = left + (cw - draw_w) * 0.5f;
        float img_y = top + (ch - draw_h) * 0.5f;
        float scale_x = draw_w / tex_w;
        float scale_y = draw_h / tex_h;

        vita2d_draw_texture_tint_scale(
            card->cover,
            img_x,
            img_y,
            scale_x,
            scale_y,
            RGBA8(255, 255, 255, card_alpha)
        );
    } else if (font) {
        uint8_t txt_a = (uint8_t)((card_alpha * 220) / 255);
        vita2d_pgf_draw_text(font, left + 12.0f, top + ch * 0.55f, RGBA8(255, 255, 255, txt_a), 1.0f, card->label);
    }

    // Subtle top aero-glass sheen
    uint8_t sheen_a = (uint8_t)((card_alpha * 42) / 255);
    vita2d_draw_rectangle(left + 2.0f, top + 2.0f, cw - 4.0f, ch * 0.25f, RGBA8(255, 255, 255, sheen_a));
}

static void draw_card_reflection(SectionCard *card, float cx, float cw, float ch, float phase, float strength) {
    if (strength <= 0.01f) return;

    float angle = phase * 2.0f * PI_F;
    int slices = 10;
    float ref_total_h = ch * 0.52f;
    float slice_h = ref_total_h / (float)slices;

    for (int i = 0; i < slices; i++) {
        float t = (float)i / (float)slices;
        float ry = WATER_Y + 4.0f + i * slice_h;
        if (ry >= SCREEN_H) break;

        float ripple_dx = sinf(angle * 2.0f + t * 11.0f) * (3.0f + t * 9.0f);
        float rx = cx - (cw * 0.5f) + ripple_dx;
        float alpha = (1.0f - t) * 65.0f * strength;

        if (card->cover) {
            float tex_w = (float)vita2d_texture_get_width(card->cover);
            float tex_h = (float)vita2d_texture_get_height(card->cover);
            float draw_w = 0.0f;
            float draw_h = 0.0f;
            calc_aspect_rect(tex_w, tex_h, cw, ch, &draw_w, &draw_h);

            float sx = draw_w / tex_w;
            float sy = (slice_h * 0.75f) / tex_h;
            float src_y = tex_h * (1.0f - t * 0.35f) - (tex_h * 0.1f);
            if (src_y < 0.0f) src_y = 0.0f;

            vita2d_draw_texture_tint_part_scale(
                card->cover,
                rx + (cw - draw_w) * 0.5f,
                ry,
                0.0f,
                src_y,
                tex_w,
                tex_h * 0.1f,
                sx,
                sy,
                RGBA8(255, 255, 255, (uint8_t)alpha)
            );
        } else {
            uint32_t r_col = RGBA8(
                (uint8_t)((card->card_color >> 0) & 0xFF),
                (uint8_t)((card->card_color >> 8) & 0xFF),
                (uint8_t)((card->card_color >> 16) & 0xFF),
                (uint8_t)alpha
            );
            vita2d_draw_rectangle(rx, ry, cw, slice_h * 0.75f, r_col);
        }
    }
}

int main(void) {
    vita2d_init();
    vita2d_set_clear_color(RGBA8(12, 24, 48, 255));
    vita2d_set_vblank_wait(1);

    vita2d_pgf *font = vita2d_load_default_pgf();
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    SectionCard cards[6] = {
        { "Energetic", "PCSE00001", RGBA8(225, 175, 40, 255), RGBA8(45, 120, 210, 255), NULL, 0 },
        { "Mellow",    "PCSF00007", RGBA8(55, 110, 175, 255), RGBA8(35, 95, 165, 255), NULL, 0 },
        { "Emotional", "GTASA0000", RGBA8(165, 65, 125, 255), RGBA8(155, 55, 120, 255), NULL, 0 },
        { "Upbeat",    "PCSB00001", RGBA8(210, 80, 145, 255), RGBA8(190, 65, 130, 255), NULL, 0 },
        { "Lounge",    "PCSE00002", RGBA8(185, 85, 45, 255),  RGBA8(120, 65, 55, 255),  NULL, 0 },
        { "Dance",     "PCSF00001", RGBA8(95, 70, 165, 255),  RGBA8(90, 55, 140, 255),  NULL, 0 }
    };
    const int num_cards = 6;

    for (int i = 0; i < num_cards; i++) {
        cards[i].cover = load_card_cover(cards[i].title_id);
        cards[i].cover_checked = 1;
    }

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

        draw_sky_gradient(cards[selected].ambient_tint);
        draw_water_surface(phase, cards[selected].ambient_tint, z);

        float base_cx = SCREEN_W * 0.5f;
        float base_cy = 215.0f;

        for (int i = 0; i < num_cards; i++) {
            float rel = (float)i - smooth_selected;
            if (fabsf(rel) > 3.2f) continue;

            float theta = rel * 0.34f;
            float curve_x = sinf(theta) * 320.0f;
            float depth_scale = cosf(theta);
            float scale = lerp_f(0.55f, 1.05f, clamp01(depth_scale)) * (1.0f - 0.35f * z);

            float row_offset_y = ((i % 2 == 0) ? -42.0f : 42.0f) * scale;
            float cx = base_cx + curve_x;
            float cy = base_cy + row_offset_y - z * 35.0f;

            float cw = 190.0f * scale;
            float ch = 105.0f * scale;

            if (i == selected && z > 0.0f) {
                cx = lerp_f(cx, 245.0f, z);
                cy = lerp_f(cy, 240.0f, z);
                cw = lerp_f(cw, 320.0f, z);
                ch = lerp_f(ch, 310.0f, z);
            }

            float left = cx - cw * 0.5f;
            float top = cy - ch * 0.5f;

            uint8_t card_alpha = (uint8_t)lerp_f(140.0f, 255.0f, clamp01(depth_scale) * (1.0f - 0.65f * z));
            if (i == selected) card_alpha = 255;

            draw_card_content(&cards[i], left, top, cw, ch, card_alpha, font);

            if (i == selected) {
                uint32_t glow = RGBA8(235, 248, 255, (uint8_t)(230.0f * (1.0f - 0.5f * z)));
                draw_border_rect(left - 2.0f, top - 2.0f, cw + 4.0f, ch + 4.0f, 3.0f, glow);
                draw_card_reflection(&cards[i], cx, cw, ch, phase, 1.0f - z);
            }
        }

        if (font) {
            vita2d_pgf_draw_text(font, 360.0f, 355.0f, RGBA8(245, 250, 255, 240), 1.2f, cards[selected].label);
        }

        if (z > 0.05f) {
            uint8_t panel_a = (uint8_t)(210.0f * z);
            vita2d_draw_rectangle(450.0f, 150.0f, 440.0f, 180.0f, RGBA8(15, 25, 45, panel_a));
            vita2d_draw_rectangle(450.0f, 336.0f, 440.0f, 2.0f, RGBA8(240, 245, 255, panel_a));
            if (font) {
                vita2d_pgf_draw_text(font, 470.0f, 185.0f, RGBA8(255, 255, 255, panel_a), 1.2f, cards[selected].label);
                vita2d_pgf_draw_text(font, 470.0f, 220.0f, RGBA8(210, 230, 255, panel_a), 0.9f, cards[selected].title_id);
            }
        }

        vita2d_end_drawing();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
    }

    for (int i = 0; i < num_cards; i++) {
        if (cards[i].cover) {
            vita2d_free_texture(cards[i].cover);
        }
    }
    if (font) {
        vita2d_free_pgf(font);
    }
    vita2d_fini();
    return 0;
}
