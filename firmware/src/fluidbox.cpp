#include "fluidbox.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

#include "display_cfg.h"
#include "imu.h"
#include "theme.h"

#define FB_W 480
#define FB_H 480
#define FB_D 74.0f
#define FB_PARTICLES 900
#define FB_FRAME_MS 24
#define FB_BAND_ROWS 40
#define FB_BAND_COUNT ((FB_H + FB_BAND_ROWS - 1) / FB_BAND_ROWS)

#define FB_RADIUS 6.5f
#define FB_DISC_MAX_R 10
#define FB_REST_DIST 17.0f
#define FB_SMOOTH_RADIUS 28.0f
#define FB_GRID_X 18
#define FB_GRID_Y 18
#define FB_GRID_Z 2
#define FB_GRID_CELLS (FB_GRID_X * FB_GRID_Y * FB_GRID_Z)
#define FB_CELL_W ((float)FB_W / (float)FB_GRID_X)
#define FB_CELL_H ((float)FB_H / (float)FB_GRID_Y)
#define FB_CELL_D ((float)FB_D / (float)FB_GRID_Z)

#define FB_TIME_SCALE 0.100f
#define FB_SIM_DT_MAX 0.0022f
#define FB_GRAVITY_ACCEL 273650.0f
#define FB_WALL_BOUNCE 0.24f
#define FB_WALL_FRICTION 0.96f
#define FB_MAX_SPEED 12000.0f
#define FB_INPUT_SMOOTH 0.18f
#define FB_PROJ_FOCAL 220.0f
#define FB_K_PRESSURE 400000.0f
#define FB_K_NEAR_PRESSURE 800000.0f
#define FB_MAX_DISPLACEMENT 4.0f
#define FB_VISC_SIGMA 45.0f
#define FB_VISC_BETA 0.03f
#define FB_WALL_JITTER 0.35f
#define FB_CORNER_R 57.0f
#define FB_BACK_FILLET 25.0f
#define FB_FRONT_FILLET 6.25f
#define FB_WALL_MARGIN 5.0f
#define FB_DEPTH_LEVELS 16
#define FB_SPEED_LEVELS 64
#define FB_SPEED_COLOR_MAX 5000.0f
#define FB_GRAVITY_LP_HZ 1.2f
#define FB_SHAKE_GAIN 1.6f
#define FB_ROTATION_GAIN 1.0f
#define FB_PI 3.14159265358979323846f
#define FB_BEER_BUBBLES 52
#define FB_FOAM_PROFILE_SIZE 1536
#define FB_FOAM_PROFILE_CENTER (FB_FOAM_PROFILE_SIZE / 2)
#define FB_GLASS_X0 24
#define FB_GLASS_Y0 16
#define FB_GLASS_X1 455
#define FB_GLASS_Y1 466
#define FB_GLASS_R 62
#define FB_GLASS_INSET 7
#define FB_BEER_FILL 0.62f

struct fluid_particle_t {
    float x;
    float y;
    float z;
    float vx;
    float vy;
    float vz;
    float ox;
    float oy;
    float oz;
};

struct beer_bubble_t {
    float x;
    float y;
    float z;
    float speed;
    float phase;
    uint8_t radius;
};

static lv_obj_t* fb_container = nullptr;
static uint16_t* fb_band_buf = nullptr;
static fluid_particle_t fb_particles[FB_PARTICLES];
static float fb_density[FB_PARTICLES];
static float fb_density_near[FB_PARTICLES];
static float fb_visc_dx[FB_PARTICLES];
static float fb_visc_dy[FB_PARTICLES];
static float fb_visc_dz[FB_PARTICLES];
static uint16_t fb_order[FB_PARTICLES];
static int16_t fb_next[FB_PARTICLES];
static int16_t fb_head[FB_GRID_CELLS];
static int16_t fb_sx[FB_PARTICLES];
static int16_t fb_sy[FB_PARTICLES];
static uint8_t fb_sr[FB_PARTICLES];
static uint16_t fb_sc[FB_PARTICLES];
static uint16_t fb_sh[FB_PARTICLES];
static beer_bubble_t fb_beer_bubbles[FB_BEER_BUBBLES];
static int16_t fb_bubble_sx[FB_BEER_BUBBLES];
static int16_t fb_bubble_sy[FB_BEER_BUBBLES];
static uint8_t fb_bubble_sr[FB_BEER_BUBBLES];
static int8_t fb_foam_top_profile[FB_FOAM_PROFILE_SIZE];
static uint8_t fb_foam_depth_profile[FB_FOAM_PROFILE_SIZE];
static uint8_t fb_disc_span[FB_DISC_MAX_R + 1][2 * FB_DISC_MAX_R + 1];
static uint16_t fb_color_lut[FB_DEPTH_LEVELS * FB_SPEED_LEVELS];
static uint16_t fb_highlight_lut[FB_DEPTH_LEVELS * FB_SPEED_LEVELS];
static bool fb_band_used[FB_BAND_COUNT];
static bool fb_band_used_prev[FB_BAND_COUNT];
static uint32_t fb_last_ms = 0;
static uint32_t fb_rng = 0x4d595df4u;
static bool fb_visible = false;
static bool fb_beer_mode = false;
static bool fb_render_tables_ready = false;
static int8_t fb_render_theme = -1;
static bool fb_rest_density_ready = false;
static float fb_rest_density = 0.0f;
static float fb_gx = 0.0f;
static float fb_gy = 1.0f;
static float fb_gz = 0.0f;
static float fb_grav_lpx = 0.0f;
static float fb_grav_lpy = 1.0f;
static float fb_grav_lpz = 0.0f;
static float fb_wx = 0.0f;
static float fb_wy = 0.0f;
static float fb_wz = 0.0f;
static float fb_prev_wx = 0.0f;
static float fb_prev_wy = 0.0f;
static float fb_prev_wz = 0.0f;
static float fb_beer_surface = 120.0f;
static float fb_beer_gx = 0.0f;
static float fb_beer_gy = 1.0f;
static float fb_foam_time = 0.0f;
static float fb_foam_heave = 0.0f;
static bool fb_foam_profile_ready = false;

static uint32_t fb_rand(void) {
    fb_rng ^= fb_rng << 13;
    fb_rng ^= fb_rng >> 17;
    fb_rng ^= fb_rng << 5;
    return fb_rng;
}

static float fb_rand_unit(void) {
    return (float)(fb_rand() & 0xffffu) / 65535.0f;
}

static uint16_t rgb565(int r, int g, int b) {
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

static bool inside_rounded_rect(float x, float y, float x0, float y0,
                                float x1, float y1, float radius) {
    if (x < x0 || x > x1 || y < y0 || y > y1) return false;
    float cx = x < x0 + radius ? x0 + radius : (x > x1 - radius ? x1 - radius : x);
    float cy = y < y0 + radius ? y0 + radius : (y > y1 - radius ? y1 - radius : y);
    float dx = x - cx;
    float dy = y - cy;
    return dx * dx + dy * dy <= radius * radius;
}

static int foam_profile_index(float tangent) {
    int index = (int)tangent + FB_FOAM_PROFILE_CENTER;
    if (index < 0) index = 0;
    else if (index >= FB_FOAM_PROFILE_SIZE) index = FB_FOAM_PROFILE_SIZE - 1;
    return index;
}

static void build_foam_profile(void) {
    if (fb_foam_profile_ready) return;
    for (int i = 0; i < FB_FOAM_PROFILE_SIZE; ++i) {
        float t = (float)(i - FB_FOAM_PROFILE_CENTER);
        float top = 2.8f * sinf(t * 0.034f) + 1.6f * sinf(t * 0.079f + 1.1f);
        float depth = 52.0f + 10.0f * sinf(t * 0.021f + 0.7f) +
                      6.0f * sinf(t * 0.061f - 0.9f);
        if (depth < 36.0f) depth = 36.0f;
        else if (depth > 68.0f) depth = 68.0f;
        fb_foam_top_profile[i] = (int8_t)top;
        fb_foam_depth_profile[i] = (uint8_t)depth;
    }
    fb_foam_profile_ready = true;
}

static float beer_tangent_at(float x, float y) {
    return -fb_beer_gy * x + fb_beer_gx * y;
}

static float beer_surface_at(float x, float y) {
    float tangent = beer_tangent_at(x, y);
    int index = foam_profile_index(tangent + fb_foam_time * 13.0f);
    return fb_beer_surface + fb_foam_heave + fb_foam_top_profile[index];
}

static float beer_foam_depth_at(float x, float y) {
    float tangent = beer_tangent_at(x, y);
    int index = foam_profile_index(tangent - fb_foam_time * 7.0f);
    return (float)fb_foam_depth_profile[index];
}

static uint16_t beer_foam_pixel(float tangent, float depth, float foam_depth) {
    float vertical = depth / foam_depth;
    int base_r = (int)(253 - 25 * vertical);
    int base_g = (int)(249 - 57 * vertical);
    int base_b = (int)(226 - 116 * vertical);

    int u = (int)(tangent + fb_foam_time * 10.0f) + FB_FOAM_PROFILE_CENTER;
    int v = (int)(depth + fb_foam_time * 4.0f);
    if (u < 0) u = 0;
    int cell_x = u / 9;
    int cell_y = v / 9;
    int local_x = u - cell_x * 9;
    int local_y = v - cell_y * 9;
    uint32_t hash = (uint32_t)(cell_x * 73856093u) ^
                    (uint32_t)(cell_y * 19349663u) ^ 0x9e3779b9u;

    if ((hash & 0xffu) < 205u) {
        int center_x = 2 + (int)((hash >> 8) & 3u);
        int center_y = 2 + (int)((hash >> 10) & 3u);
        int radius = 1 + (int)((hash >> 12) % 3u);
        int dx = local_x - center_x;
        int dy = local_y - center_y;
        int d2 = dx * dx + dy * dy;
        int r2 = radius * radius;
        if (d2 <= r2) {
            int inner = radius - 1;
            if (inner < 0) inner = 0;
            if (d2 > inner * inner) return rgb565(202, 165, 99);
            if (((hash >> 16) & 7u) == 0u) return rgb565(194, 126, 34);
            return rgb565(255, 252, 232);
        }
    }

    return rgb565(base_r, base_g, base_b);
}

static void update_beer_surface(void) {
    float len = sqrtf(fb_gx * fb_gx + fb_gy * fb_gy);
    if (len > 0.16f) {
        float target_x = fb_gx / len;
        float target_y = fb_gy / len;
        fb_beer_gx += (target_x - fb_beer_gx) * 0.22f;
        fb_beer_gy += (target_y - fb_beer_gy) * 0.22f;
        float smooth_len = sqrtf(fb_beer_gx * fb_beer_gx + fb_beer_gy * fb_beer_gy);
        if (smooth_len > 0.001f) {
            fb_beer_gx /= smooth_len;
            fb_beer_gy /= smooth_len;
        }
    }

    const float x0 = FB_GLASS_X0 + FB_GLASS_INSET;
    const float y0 = FB_GLASS_Y0 + FB_GLASS_INSET;
    const float x1 = FB_GLASS_X1 - FB_GLASS_INSET;
    const float y1 = FB_GLASS_Y1 - FB_GLASS_INSET;
    float corners[4] = {
        x0 * fb_beer_gx + y0 * fb_beer_gy,
        x1 * fb_beer_gx + y0 * fb_beer_gy,
        x0 * fb_beer_gx + y1 * fb_beer_gy,
        x1 * fb_beer_gx + y1 * fb_beer_gy,
    };
    float min_c = corners[0];
    float max_c = corners[0];
    for (int i = 1; i < 4; ++i) {
        if (corners[i] < min_c) min_c = corners[i];
        if (corners[i] > max_c) max_c = corners[i];
    }
    fb_beer_surface = max_c - FB_BEER_FILL * (max_c - min_c);
}

static void speed_color(float t, int* r, int* g, int* b) {
    if (t > 1.0f) t = 1.0f;
    if (t < 0.0f) t = 0.0f;

    if (fb_beer_mode) {
        if (t < 0.55f) {
            float f = t / 0.55f;
            *r = (int)(185 + (232 - 185) * f);
            *g = (int)(72 + (119 - 72) * f);
            *b = (int)(4 + (8 - 4) * f);
        } else {
            float f = (t - 0.55f) / 0.45f;
            *r = (int)(232 + (255 - 232) * f);
            *g = (int)(119 + (183 - 119) * f);
            *b = (int)(8 + (28 - 8) * f);
        }
        return;
    }

    if (t < 0.45f) {
        float f = t / 0.45f;
        *r = (int)(10 + (40 - 10) * f);
        *g = (int)(45 + (125 - 45) * f);
        *b = (int)(165 + (235 - 165) * f);
    } else if (t < 0.78f) {
        float f = (t - 0.45f) / (0.78f - 0.45f);
        *r = (int)(40 + (150 - 40) * f);
        *g = (int)(125 + (205 - 125) * f);
        *b = (int)(235 + (250 - 235) * f);
    } else {
        float f = (t - 0.78f) / (1.0f - 0.78f);
        *r = (int)(150 + (255 - 150) * f);
        *g = (int)(205 + (255 - 205) * f);
        *b = (int)(250 + (255 - 250) * f);
    }
}

static void build_render_tables(void) {
    build_foam_profile();
    if (!fb_render_tables_ready) {
        for (int r = 0; r <= FB_DISC_MAX_R; ++r) {
            for (int dy = -r; dy <= r; ++dy) {
                fb_disc_span[r][dy + r] =
                    (uint8_t)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
            }
        }
        for (int b = 0; b < FB_BAND_COUNT; ++b) fb_band_used_prev[b] = true;
        fb_render_tables_ready = true;
    }

    int8_t theme = fb_beer_mode ? 1 : 0;
    if (fb_render_theme == theme) return;

    for (int d = 0; d < FB_DEPTH_LEVELS; ++d) {
        float depth_t = (FB_DEPTH_LEVELS > 1) ?
            (float)d / (float)(FB_DEPTH_LEVELS - 1) : 0.0f;
        float dim = (fb_beer_mode ? 0.72f : 0.60f) +
                    (fb_beer_mode ? 0.28f : 0.40f) * (1.0f - depth_t);
        for (int s = 0; s < FB_SPEED_LEVELS; ++s) {
            float linear = (FB_SPEED_LEVELS > 1) ?
                (float)s / (float)(FB_SPEED_LEVELS - 1) : 0.0f;
            float speed_t = sqrtf(linear);
            int r0, g0, b0;
            speed_color(speed_t, &r0, &g0, &b0);
            fb_color_lut[d * FB_SPEED_LEVELS + s] =
                rgb565((int)(r0 * dim), (int)(g0 * dim), (int)(b0 * dim));

            float highlight = fb_beer_mode ? 0.34f : 0.55f;
            int hr = (int)((r0 + (255 - r0) * highlight) * dim);
            int hg = (int)((g0 + (255 - g0) * highlight) * dim);
            int hb = (int)((b0 + (255 - b0) * highlight) * dim);
            fb_highlight_lut[d * FB_SPEED_LEVELS + s] = rgb565(hr, hg, hb);
        }
    }
    fb_render_theme = theme;
}

static void draw_disc_band(int cx, int cy, int r, uint16_t color, int band_y0, int band_h) {
    if (!fb_band_buf) return;
    if (r < 1) r = 1;
    if (r > FB_DISC_MAX_R) r = FB_DISC_MAX_R;

    const uint8_t* spans = fb_disc_span[r];
    int dy0 = -r;
    int dy1 = r;
    if (cy + dy0 < band_y0) dy0 = band_y0 - cy;
    if (cy + dy1 >= band_y0 + band_h) dy1 = band_y0 + band_h - 1 - cy;

    for (int dy = dy0; dy <= dy1; ++dy) {
        int yy = cy + dy;
        if (yy < 0 || yy >= FB_H) continue;
        int span = spans[dy + r];
        int x0 = cx - span;
        int x1 = cx + span;
        if (x0 < 0) x0 = 0;
        if (x1 >= FB_W) x1 = FB_W - 1;
        uint16_t* row = fb_band_buf + (yy - band_y0) * FB_W;
        for (int x = x0; x <= x1; ++x) row[x] = color;
    }
}

static void draw_beer_glass_band(int band_y0, int band_h) {
    const float ix0 = FB_GLASS_X0 + FB_GLASS_INSET;
    const float iy0 = FB_GLASS_Y0 + FB_GLASS_INSET;
    const float ix1 = FB_GLASS_X1 - FB_GLASS_INSET;
    const float iy1 = FB_GLASS_Y1 - FB_GLASS_INSET;
    const float inner_r = FB_GLASS_R - FB_GLASS_INSET;

    for (int row = 0; row < band_h; ++row) {
        int y = band_y0 + row;
        uint16_t* dst = fb_band_buf + row * FB_W;
        for (int x = 0; x < FB_W; ++x) {
            bool outer = inside_rounded_rect((float)x, (float)y, FB_GLASS_X0, FB_GLASS_Y0,
                                             FB_GLASS_X1, FB_GLASS_Y1, FB_GLASS_R);
            if (!outer) {
                dst[x] = 0x0000;
                continue;
            }

            bool inner = inside_rounded_rect((float)x, (float)y, ix0, iy0, ix1, iy1, inner_r);
            if (!inner) {
                int edge = 105;
                if (x < FB_GLASS_X0 + 11 || y < FB_GLASS_Y0 + 11) edge = 188;
                else if (x > FB_GLASS_X1 - 11 || y > FB_GLASS_Y1 - 11) edge = 66;
                dst[x] = rgb565(edge, edge + 7, edge + 5);
                continue;
            }

            float coord = x * fb_beer_gx + y * fb_beer_gy;
            float local_surface = beer_surface_at((float)x, (float)y);
            if (coord < local_surface) {
                dst[x] = rgb565(3, 2, 1);
                continue;
            }

            float depth = coord - local_surface;
            float foam_depth = beer_foam_depth_at((float)x, (float)y);
            if (depth < foam_depth) {
                dst[x] = beer_foam_pixel(beer_tangent_at((float)x, (float)y),
                                         depth, foam_depth);
                continue;
            }

            float beer_depth = (depth - foam_depth) / 330.0f;
            if (beer_depth > 1.0f) beer_depth = 1.0f;
            float side = fabsf(x - FB_W * 0.5f) / 214.0f;
            if (side > 1.0f) side = 1.0f;
            float shade = 1.0f - 0.24f * side;
            int r = (int)((236 - 45 * beer_depth) * shade);
            int g = (int)((112 - 50 * beer_depth) * shade);
            int b = (int)((7 - 4 * beer_depth) * shade);
            if (x >= 53 && x <= 62) {
                r += 18;
                g += 11;
                b += 5;
            }
            dst[x] = rgb565(r, g, b);
        }
    }
}

static void sort_particles_back_to_front(void) {
    for (int i = 0; i < FB_PARTICLES; ++i) fb_order[i] = (uint16_t)i;

    for (int gap = FB_PARTICLES / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < FB_PARTICLES; ++i) {
            uint16_t v = fb_order[i];
            float z = fb_particles[v].z;
            int j = i;
            while (j >= gap && fb_particles[fb_order[j - gap]].z < z) {
                fb_order[j] = fb_order[j - gap];
                j -= gap;
            }
            fb_order[j] = v;
        }
    }
}

static void reset_beer_bubble(int i) {
    beer_bubble_t* bubble = &fb_beer_bubbles[i];
    const float ix0 = FB_GLASS_X0 + FB_GLASS_INSET + 4.0f;
    const float iy0 = FB_GLASS_Y0 + FB_GLASS_INSET + 4.0f;
    const float ix1 = FB_GLASS_X1 - FB_GLASS_INSET - 4.0f;
    const float iy1 = FB_GLASS_Y1 - FB_GLASS_INSET - 4.0f;
    bubble->x = FB_W * 0.5f;
    bubble->y = iy1 - 40.0f;
    for (int attempt = 0; attempt < 24; ++attempt) {
        float x = ix0 + fb_rand_unit() * (ix1 - ix0);
        float y = iy0 + fb_rand_unit() * (iy1 - iy0);
        float c = x * fb_beer_gx + y * fb_beer_gy;
        if (c > beer_surface_at(x, y) + beer_foam_depth_at(x, y) + 18.0f &&
            inside_rounded_rect(x, y, ix0, iy0, ix1, iy1,
                                FB_GLASS_R - FB_GLASS_INSET - 4.0f)) {
            bubble->x = x;
            bubble->y = y;
            break;
        }
    }
    bubble->z = 5.0f + fb_rand_unit() * (FB_D - 10.0f);
    bubble->speed = 30.0f + fb_rand_unit() * 42.0f;
    bubble->phase = fb_rand_unit() * 2.0f * FB_PI;
    bubble->radius = (uint8_t)(2 + (fb_rand() % 3));
}

static void reset_beer_bubbles(void) {
    update_beer_surface();
    for (int i = 0; i < FB_BEER_BUBBLES; ++i) reset_beer_bubble(i);
}

static void update_beer_bubbles(float dt) {
    if (!fb_beer_mode) return;
    fb_foam_time += dt;
    if (fb_foam_time > 120.0f) fb_foam_time -= 120.0f;
    fb_foam_heave = 2.2f * sinf(fb_foam_time * 1.15f);
    update_beer_surface();
    float tangent_x = -fb_beer_gy;
    float tangent_y = fb_beer_gx;

    for (int i = 0; i < FB_BEER_BUBBLES; ++i) {
        beer_bubble_t* bubble = &fb_beer_bubbles[i];
        bubble->phase += dt * (1.7f + 0.03f * bubble->speed);
        float drift = sinf(bubble->phase) * 7.0f;
        bubble->x += (-fb_beer_gx * bubble->speed + tangent_x * drift) * dt;
        bubble->y += (-fb_beer_gy * bubble->speed + tangent_y * drift) * dt;
        bubble->z += cosf(bubble->phase * 0.73f) * 3.0f * dt;

        float c = bubble->x * fb_beer_gx + bubble->y * fb_beer_gy;
        float foam_bottom = beer_surface_at(bubble->x, bubble->y) +
                            beer_foam_depth_at(bubble->x, bubble->y);
        bool in_glass = inside_rounded_rect(
            bubble->x, bubble->y,
            FB_GLASS_X0 + FB_GLASS_INSET + 3.0f,
            FB_GLASS_Y0 + FB_GLASS_INSET + 3.0f,
            FB_GLASS_X1 - FB_GLASS_INSET - 3.0f,
            FB_GLASS_Y1 - FB_GLASS_INSET - 3.0f,
            FB_GLASS_R - FB_GLASS_INSET - 3.0f);
        if (c <= foam_bottom + 2.0f || !in_glass ||
            bubble->z < 4.0f || bubble->z > FB_D - 4.0f) {
            reset_beer_bubble(i);
        }
    }
}

static void project_particles(void) {
    memset(fb_band_used, 0, sizeof(fb_band_used));
    const float speed_scale = (float)(FB_SPEED_LEVELS - 1) / FB_SPEED_COLOR_MAX;
    const float depth_scale = (float)(FB_DEPTH_LEVELS - 1) / FB_D;

    for (int i = 0; i < FB_PARTICLES; ++i) {
        const fluid_particle_t* p = &fb_particles[i];
        float s = FB_PROJ_FOCAL / (FB_PROJ_FOCAL + p->z);
        int x = (int)((FB_W * 0.5f) + (p->x - FB_W * 0.5f) * s + 0.5f);
        int y = (int)((FB_H * 0.5f) + (p->y - FB_H * 0.5f) * s + 0.5f);
        int r = (int)(FB_RADIUS * s + 0.5f);
        if (r < 1) r = 1;
        if (r > FB_DISC_MAX_R) r = FB_DISC_MAX_R;

        float speed = sqrtf(p->vx * p->vx + p->vy * p->vy + p->vz * p->vz);
        int sl = (int)(speed * speed_scale);
        if (sl < 0) sl = 0; else if (sl >= FB_SPEED_LEVELS) sl = FB_SPEED_LEVELS - 1;
        int dl = (int)(p->z * depth_scale + 0.5f);
        if (dl < 0) dl = 0; else if (dl >= FB_DEPTH_LEVELS) dl = FB_DEPTH_LEVELS - 1;

        int lut = dl * FB_SPEED_LEVELS + sl;
        fb_sx[i] = (int16_t)x;
        fb_sy[i] = (int16_t)y;
        fb_sr[i] = (uint8_t)r;
        fb_sc[i] = fb_color_lut[lut];
        fb_sh[i] = fb_highlight_lut[lut];

        int top = y - r;
        int bottom = y + r;
        if (bottom < 0 || top >= FB_H) continue;
        int b0 = top < 0 ? 0 : top / FB_BAND_ROWS;
        int b1 = bottom >= FB_H ? (FB_BAND_COUNT - 1) : bottom / FB_BAND_ROWS;
        for (int b = b0; b <= b1; ++b) fb_band_used[b] = true;
    }

}

static void project_beer_bubbles(void) {
    update_beer_surface();
    for (int band = 0; band < FB_BAND_COUNT; ++band) fb_band_used[band] = true;
    for (int i = 0; i < FB_BEER_BUBBLES; ++i) {
        const beer_bubble_t* bubble = &fb_beer_bubbles[i];
        float s = FB_PROJ_FOCAL / (FB_PROJ_FOCAL + bubble->z);
        int x = (int)((FB_W * 0.5f) + (bubble->x - FB_W * 0.5f) * s + 0.5f);
        int y = (int)((FB_H * 0.5f) + (bubble->y - FB_H * 0.5f) * s + 0.5f);
        int radius = (int)(bubble->radius * s + 0.5f);
        if (radius < 1) radius = 1;
        float c = x * fb_beer_gx + y * fb_beer_gy;
        bool visible = c >= beer_surface_at((float)x, (float)y) +
                            beer_foam_depth_at((float)x, (float)y) + 1.0f &&
            inside_rounded_rect((float)x, (float)y,
                FB_GLASS_X0 + FB_GLASS_INSET + 2.0f,
                FB_GLASS_Y0 + FB_GLASS_INSET + 2.0f,
                FB_GLASS_X1 - FB_GLASS_INSET - 2.0f,
                FB_GLASS_Y1 - FB_GLASS_INSET - 2.0f,
                FB_GLASS_R - FB_GLASS_INSET - 2.0f);
        fb_bubble_sx[i] = (int16_t)x;
        fb_bubble_sy[i] = (int16_t)y;
        fb_bubble_sr[i] = visible ? (uint8_t)radius : 0;
    }
}

static void draw_frame(void) {
    if (!fb_band_buf || !gfx) return;
    build_render_tables();
    if (fb_beer_mode) {
        project_beer_bubbles();
    } else {
        sort_particles_back_to_front();
        project_particles();
    }

    for (int band = 0; band < FB_BAND_COUNT; ++band) {
        if (!fb_band_used[band] && !fb_band_used_prev[band]) continue;
        int band_y0 = band * FB_BAND_ROWS;
        int band_h = FB_H - band_y0;
        if (band_h > FB_BAND_ROWS) band_h = FB_BAND_ROWS;
        memset(fb_band_buf, 0, FB_W * band_h * sizeof(uint16_t));

        if (fb_beer_mode) draw_beer_glass_band(band_y0, band_h);

        if (!fb_band_used[band]) {
            gfx->draw16bitRGBBitmap(0, band_y0, fb_band_buf, FB_W, band_h);
            continue;
        }

        if (!fb_beer_mode) {
            for (int oi = 0; oi < FB_PARTICLES; ++oi) {
                int idx = fb_order[oi];
                int x = fb_sx[idx];
                int y = fb_sy[idx];
                int r = fb_sr[idx];
                if (y + r < band_y0 || y - r >= band_y0 + band_h) continue;
                draw_disc_band(x, y, r, fb_sc[idx], band_y0, band_h);
                if (r >= 3) {
                    draw_disc_band(x - r / 3, y - r / 3, r / 2,
                                   fb_sh[idx], band_y0, band_h);
                }
            }
        }

        if (fb_beer_mode) {
            for (int i = 0; i < FB_BEER_BUBBLES; ++i) {
                int x = fb_bubble_sx[i];
                int y = fb_bubble_sy[i];
                int r = fb_bubble_sr[i];
                if (r < 1) continue;
                if (y + r < band_y0 || y - r >= band_y0 + band_h) continue;
                draw_disc_band(x, y, r + 1, rgb565(255, 218, 92), band_y0, band_h);
                draw_disc_band(x, y, r, rgb565(255, 245, 188), band_y0, band_h);
                if (r >= 2) {
                    draw_disc_band(x + 1, y + 1, r - 1, rgb565(221, 119, 8), band_y0, band_h);
                }
            }

        }

        gfx->draw16bitRGBBitmap(0, band_y0, fb_band_buf, FB_W, band_h);
    }

    memcpy(fb_band_used_prev, fb_band_used, sizeof(fb_band_used_prev));
}

void fluidbox_reset(void) {
    int cols = 24;
    int depth_cols = 5;
    float spacing = FB_REST_DIST;
    float start_x = (FB_W - (cols - 1) * spacing) * 0.5f;
    float start_y = FB_H - FB_CORNER_R - 12.0f;

    for (int i = 0; i < FB_PARTICLES; ++i) {
        int col = i % cols;
        int layer = i / cols;
        int zslot = layer % depth_cols;
        int row = layer / depth_cols;
        fb_particles[i].x = start_x + col * spacing + (fb_rand_unit() - 0.5f) * 2.0f;
        fb_particles[i].y = start_y - row * spacing + (fb_rand_unit() - 0.5f) * 2.0f;
        fb_particles[i].z = 8.0f + zslot * (FB_D - 16.0f) / (float)(depth_cols - 1) +
                            (fb_rand_unit() - 0.5f) * 3.0f;
        fb_particles[i].vx = 0.0f;
        fb_particles[i].vy = 0.0f;
        fb_particles[i].vz = 0.0f;
        fb_particles[i].ox = fb_particles[i].x;
        fb_particles[i].oy = fb_particles[i].y;
        fb_particles[i].oz = fb_particles[i].z;
    }
    if (fb_visible) draw_frame();
}

static void calibrate_rest_density(void) {
    if (fb_rest_density_ready) return;
    const float h = FB_SMOOTH_RADIUS;
    const int reach = (int)ceilf(h / FB_REST_DIST);
    float rho = 0.0f;

    for (int z = -reach; z <= reach; ++z) {
        for (int y = -reach; y <= reach; ++y) {
            for (int x = -reach; x <= reach; ++x) {
                if (x == 0 && y == 0 && z == 0) continue;
                float d = FB_REST_DIST * sqrtf((float)(x * x + y * y + z * z));
                if (d >= h) continue;
                float q = 1.0f - d / h;
                rho += q * q;
            }
        }
    }

    fb_rest_density = rho;
    fb_rest_density_ready = true;
}

static int cell_index(float x, float y, float z) {
    int cx = (int)(x / FB_CELL_W);
    int cy = (int)(y / FB_CELL_H);
    int cz = (int)(z / FB_CELL_D);
    if (cx < 0) cx = 0; else if (cx >= FB_GRID_X) cx = FB_GRID_X - 1;
    if (cy < 0) cy = 0; else if (cy >= FB_GRID_Y) cy = FB_GRID_Y - 1;
    if (cz < 0) cz = 0; else if (cz >= FB_GRID_Z) cz = FB_GRID_Z - 1;
    return ((cz * FB_GRID_Y) + cy) * FB_GRID_X + cx;
}

static void rebuild_grid(void) {
    for (int i = 0; i < FB_GRID_CELLS; ++i) fb_head[i] = -1;
    for (int i = 0; i < FB_PARTICLES; ++i) {
        int c = cell_index(fb_particles[i].x, fb_particles[i].y, fb_particles[i].z);
        fb_next[i] = fb_head[c];
        fb_head[c] = (int16_t)i;
    }
}

static void for_each_neighbor_pair(void (*fn)(int, int, float), float dt) {
    for (int cz = 0; cz < FB_GRID_Z; ++cz) {
        for (int cy = 0; cy < FB_GRID_Y; ++cy) {
            for (int cx = 0; cx < FB_GRID_X; ++cx) {
                int c = ((cz * FB_GRID_Y) + cy) * FB_GRID_X + cx;
                for (int i = fb_head[c]; i >= 0; i = fb_next[i]) {
                    for (int oz = -1; oz <= 1; ++oz) {
                        int nz = cz + oz;
                        if (nz < 0 || nz >= FB_GRID_Z) continue;
                        for (int oy = -1; oy <= 1; ++oy) {
                            int ny = cy + oy;
                            if (ny < 0 || ny >= FB_GRID_Y) continue;
                            for (int ox = -1; ox <= 1; ++ox) {
                                int nx = cx + ox;
                                if (nx < 0 || nx >= FB_GRID_X) continue;
                                int nc = ((nz * FB_GRID_Y) + ny) * FB_GRID_X + nx;
                                for (int j = fb_head[nc]; j >= 0; j = fb_next[j]) {
                                    if (j <= i) continue;
                                    fn(i, j, dt);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

static void density_viscosity_pair(int i, int j, float dt) {
    fluid_particle_t* a = &fb_particles[i];
    fluid_particle_t* b = &fb_particles[j];
    float dx = b->x - a->x;
    float dy = b->y - a->y;
    float dz = b->z - a->z;
    float d2 = dx * dx + dy * dy + dz * dz;
    const float h2 = FB_SMOOTH_RADIUS * FB_SMOOTH_RADIUS;
    if (d2 >= h2 || d2 < 0.0001f) return;

    float d = sqrtf(d2);
    float inv_d = 1.0f / d;
    float q = 1.0f - d / FB_SMOOTH_RADIUS;
    float q2 = q * q;

    fb_density[i] += q2;
    fb_density[j] += q2;
    fb_density_near[i] += q2 * q;
    fb_density_near[j] += q2 * q;

    float nx = dx * inv_d;
    float ny = dy * inv_d;
    float nz = dz * inv_d;
    float u = (a->vx - b->vx) * nx + (a->vy - b->vy) * ny + (a->vz - b->vz) * nz;
    if (u <= 0.0f) return;

    float dv = 0.5f * dt * q * (FB_VISC_SIGMA * u + FB_VISC_BETA * u * u);
    if (dv > 0.5f * u) dv = 0.5f * u;
    float imp = dv * dt;

    fb_visc_dx[i] -= imp * nx;
    fb_visc_dy[i] -= imp * ny;
    fb_visc_dz[i] -= imp * nz;
    fb_visc_dx[j] += imp * nx;
    fb_visc_dy[j] += imp * ny;
    fb_visc_dz[j] += imp * nz;
}

static void relaxation_pair(int i, int j, float dt) {
    fluid_particle_t* a = &fb_particles[i];
    fluid_particle_t* b = &fb_particles[j];
    float dx = b->x - a->x;
    float dy = b->y - a->y;
    float dz = b->z - a->z;
    float d2 = dx * dx + dy * dy + dz * dz;
    const float h2 = FB_SMOOTH_RADIUS * FB_SMOOTH_RADIUS;
    if (d2 >= h2 || d2 < 0.0001f) return;

    float d = sqrtf(d2);
    float inv_d = 1.0f / d;
    float q = 1.0f - d / FB_SMOOTH_RADIUS;
    float q2 = q * q;

    float p_a = FB_K_PRESSURE * (fb_density[i] - fb_rest_density);
    float p_b = FB_K_PRESSURE * (fb_density[j] - fb_rest_density);
    float pn_a = FB_K_NEAR_PRESSURE * fb_density_near[i];
    float pn_b = FB_K_NEAR_PRESSURE * fb_density_near[j];
    float push = 0.5f * dt * dt * ((p_a + p_b) * q + (pn_a + pn_b) * q2);
    if (push > FB_MAX_DISPLACEMENT) push = FB_MAX_DISPLACEMENT;
    else if (push < -FB_MAX_DISPLACEMENT) push = -FB_MAX_DISPLACEMENT;

    float sx = dx * inv_d * push;
    float sy = dy * inv_d * push;
    float sz = dz * inv_d * push;
    a->x -= sx;
    a->y -= sy;
    a->z -= sz;
    b->x += sx;
    b->y += sy;
    b->z += sz;
}

static void solve_fluid(float dt) {
    memset(fb_density, 0, sizeof(fb_density));
    memset(fb_density_near, 0, sizeof(fb_density_near));
    memset(fb_visc_dx, 0, sizeof(fb_visc_dx));
    memset(fb_visc_dy, 0, sizeof(fb_visc_dy));
    memset(fb_visc_dz, 0, sizeof(fb_visc_dz));

    for_each_neighbor_pair(density_viscosity_pair, dt);

    for (int i = 0; i < FB_PARTICLES; ++i) {
        fluid_particle_t* p = &fb_particles[i];
        p->x += fb_visc_dx[i];
        p->y += fb_visc_dy[i];
        p->z += fb_visc_dz[i];
    }

    for_each_neighbor_pair(relaxation_pair, dt);
}

static void resolve_walls(void) {
    const float lo_z = FB_WALL_MARGIN;
    const float hi_z = FB_D - FB_WALL_MARGIN;
    const float arc_lo_x = FB_CORNER_R;
    const float arc_hi_x = FB_W - FB_CORNER_R;
    const float arc_lo_y = FB_CORNER_R;
    const float arc_hi_y = FB_H - FB_CORNER_R;
    const float side_r = FB_CORNER_R - FB_WALL_MARGIN;

    for (int i = 0; i < FB_PARTICLES; ++i) {
        fluid_particle_t* p = &fb_particles[i];
        float ax = p->x < arc_lo_x ? arc_lo_x : (p->x > arc_hi_x ? arc_hi_x : p->x);
        float ay = p->y < arc_lo_y ? arc_lo_y : (p->y > arc_hi_y ? arc_hi_y : p->y);
        float ux = p->x - ax;
        float uy = p->y - ay;
        float radial = sqrtf(ux * ux + uy * uy);
        if (radial > 0.0001f) {
            ux /= radial;
            uy /= radial;
        } else {
            ux = 0.0f;
            uy = 0.0f;
        }

        float fillet;
        float cz;
        if (p->z < lo_z + FB_FRONT_FILLET) {
            fillet = FB_FRONT_FILLET;
            cz = lo_z + FB_FRONT_FILLET;
        } else if (p->z > hi_z - FB_BACK_FILLET) {
            fillet = FB_BACK_FILLET;
            cz = hi_z - FB_BACK_FILLET;
        } else {
            fillet = 0.0f;
            cz = p->z;
        }

        float lim = side_r - fillet;
        float cr = radial < lim ? radial : lim;
        float dr = radial - cr;
        float dz = p->z - cz;
        float dd2 = dr * dr + dz * dz;
        if (dd2 <= fillet * fillet) continue;

        float dd = sqrtf(dd2);
        float nr = dr / dd;
        float nz = dz / dd;
        float inset = fillet - FB_WALL_JITTER * fb_rand_unit();
        p->x = ax + ux * (cr + nr * inset);
        p->y = ay + uy * (cr + nr * inset);
        p->z = cz + nz * inset;

        float nx = ux * nr;
        float ny = uy * nr;
        float vn = p->vx * nx + p->vy * ny + p->vz * nz;
        if (vn > 0.0f) {
            float k = (1.0f + FB_WALL_BOUNCE) * vn;
            p->vx -= k * nx;
            p->vy -= k * ny;
            p->vz -= k * nz;
        }

        float keep = p->vx * nx + p->vy * ny + p->vz * nz;
        float restore = keep * (1.0f - FB_WALL_FRICTION);
        p->vx = p->vx * FB_WALL_FRICTION + restore * nx;
        p->vy = p->vy * FB_WALL_FRICTION + restore * ny;
        p->vz = p->vz * FB_WALL_FRICTION + restore * nz;
    }
}

static void step_sim(float dt) {
    calibrate_rest_density();
    float real_dt = dt;
    float sim_dt = dt * FB_TIME_SCALE;
    if (sim_dt > FB_SIM_DT_MAX) sim_dt = FB_SIM_DT_MAX;
    if (sim_dt <= 0.0001f || real_dt <= 0.0001f) return;

    float ax = 0.0f, ay = 0.0f, az = -1.0f;
    bool ok = imu_get_accel(&ax, &ay, &az);

    float raw_x = ok ? ay : 0.0f;
    float raw_y = ok ? ax : 1.0f;
    float raw_z = ok ? az : 0.0f;

    float lp_alpha = 1.0f - expf(-2.0f * FB_PI * FB_GRAVITY_LP_HZ * real_dt);
    if (lp_alpha < 0.0f) lp_alpha = 0.0f; else if (lp_alpha > 1.0f) lp_alpha = 1.0f;
    fb_grav_lpx += (raw_x - fb_grav_lpx) * lp_alpha;
    fb_grav_lpy += (raw_y - fb_grav_lpy) * lp_alpha;
    fb_grav_lpz += (raw_z - fb_grav_lpz) * lp_alpha;

    float target_gx = fb_grav_lpx;
    float target_gy = fb_grav_lpy;
    float target_gz = fb_grav_lpz;
    float len = sqrtf(target_gx * target_gx + target_gy * target_gy + target_gz * target_gz);
    if (len > 0.025f) {
        target_gx /= len;
        target_gy /= len;
        target_gz /= len;
    } else {
        target_gx = fb_gx;
        target_gy = fb_gy;
        target_gz = fb_gz;
    }

    fb_gx += (target_gx - fb_gx) * FB_INPUT_SMOOTH;
    fb_gy += (target_gy - fb_gy) * FB_INPUT_SMOOTH;
    fb_gz += (target_gz - fb_gz) * FB_INPUT_SMOOTH;
    float glen = sqrtf(fb_gx * fb_gx + fb_gy * fb_gy + fb_gz * fb_gz);
    if (glen > 0.001f) {
        fb_gx /= glen;
        fb_gy /= glen;
        fb_gz /= glen;
    }

    float shake_x = (raw_x - fb_grav_lpx) * FB_GRAVITY_ACCEL * FB_SHAKE_GAIN;
    float shake_y = (raw_y - fb_grav_lpy) * FB_GRAVITY_ACCEL * FB_SHAKE_GAIN;
    float shake_z = (raw_z - fb_grav_lpz) * FB_GRAVITY_ACCEL * FB_SHAKE_GAIN;
    float force_x = fb_gx * FB_GRAVITY_ACCEL + shake_x;
    float force_y = fb_gy * FB_GRAVITY_ACCEL + shake_y;
    float force_z = fb_gz * FB_GRAVITY_ACCEL + shake_z;

    float ggx = 0.0f, ggy = 0.0f, ggz = 0.0f;
    float omega_x = 0.0f, omega_y = 0.0f, omega_z = 0.0f;
    float alpha_x = 0.0f, alpha_y = 0.0f, alpha_z = 0.0f;
    if (imu_get_gyro(&ggx, &ggy, &ggz)) {
        const float deg_to_rad = FB_PI / 180.0f;
        omega_x = ggy * deg_to_rad;
        omega_y = ggx * deg_to_rad;
        omega_z = ggz * deg_to_rad;
        alpha_x = (omega_x - fb_prev_wx) / real_dt;
        alpha_y = (omega_y - fb_prev_wy) / real_dt;
        alpha_z = (omega_z - fb_prev_wz) / real_dt;
        fb_prev_wx = omega_x;
        fb_prev_wy = omega_y;
        fb_prev_wz = omega_z;
    }
    fb_wx = omega_x * FB_TIME_SCALE;
    fb_wy = omega_y * FB_TIME_SCALE;
    fb_wz = omega_z * FB_TIME_SCALE;
    alpha_x *= FB_TIME_SCALE * FB_TIME_SCALE;
    alpha_y *= FB_TIME_SCALE * FB_TIME_SCALE;
    alpha_z *= FB_TIME_SCALE * FB_TIME_SCALE;

    const float center_x = FB_W * 0.5f;
    const float center_y = FB_H * 0.5f;
    const float center_z = FB_D * 0.5f;
    const float w2 = fb_wx * fb_wx + fb_wy * fb_wy + fb_wz * fb_wz;
    const bool rotating = (w2 > 1e-8f ||
        (alpha_x * alpha_x + alpha_y * alpha_y + alpha_z * alpha_z) > 1e-8f);

    if (fb_beer_mode) {
        update_beer_bubbles(real_dt);
        return;
    }

    for (int i = 0; i < FB_PARTICLES; ++i) {
        fluid_particle_t* p = &fb_particles[i];
        p->ox = p->x;
        p->oy = p->y;
        p->oz = p->z;

        float acc_x = force_x;
        float acc_y = force_y;
        float acc_z = force_z;

        if (rotating) {
            float rx = p->x - center_x;
            float ry = p->y - center_y;
            float rz = p->z - center_z;
            float wdotr = fb_wx * rx + fb_wy * ry + fb_wz * rz;

            acc_x += FB_ROTATION_GAIN * (rx * w2 - fb_wx * wdotr);
            acc_y += FB_ROTATION_GAIN * (ry * w2 - fb_wy * wdotr);
            acc_z += FB_ROTATION_GAIN * (rz * w2 - fb_wz * wdotr);

            acc_x -= FB_ROTATION_GAIN * (alpha_y * rz - alpha_z * ry);
            acc_y -= FB_ROTATION_GAIN * (alpha_z * rx - alpha_x * rz);
            acc_z -= FB_ROTATION_GAIN * (alpha_x * ry - alpha_y * rx);

            acc_x -= FB_ROTATION_GAIN * 2.0f * (fb_wy * p->vz - fb_wz * p->vy);
            acc_y -= FB_ROTATION_GAIN * 2.0f * (fb_wz * p->vx - fb_wx * p->vz);
            acc_z -= FB_ROTATION_GAIN * 2.0f * (fb_wx * p->vy - fb_wy * p->vx);
        }

        p->vx += acc_x * sim_dt;
        p->vy += acc_y * sim_dt;
        p->vz += acc_z * sim_dt;

        float sp = sqrtf(p->vx * p->vx + p->vy * p->vy + p->vz * p->vz);
        if (sp > FB_MAX_SPEED) {
            float scale = FB_MAX_SPEED / sp;
            p->vx *= scale;
            p->vy *= scale;
            p->vz *= scale;
        }

        p->x += p->vx * sim_dt;
        p->y += p->vy * sim_dt;
        p->z += p->vz * sim_dt;
    }

    rebuild_grid();
    solve_fluid(sim_dt);

    float inv_dt = 1.0f / sim_dt;
    for (int i = 0; i < FB_PARTICLES; ++i) {
        fluid_particle_t* p = &fb_particles[i];
        p->vx = (p->x - p->ox) * inv_dt;
        p->vy = (p->y - p->oy) * inv_dt;
        p->vz = (p->z - p->oz) * inv_dt;
    }

    resolve_walls();
}

void fluidbox_init(lv_obj_t* parent) {
    build_render_tables();

    fb_container = lv_obj_create(parent);
    lv_obj_set_size(fb_container, 480, 480);
    lv_obj_set_pos(fb_container, 0, 0);
    lv_obj_set_style_bg_color(fb_container, THEME_BG, 0);
    lv_obj_set_style_bg_opa(fb_container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(fb_container, 0, 0);
    lv_obj_set_style_pad_all(fb_container, 0, 0);
    lv_obj_clear_flag(fb_container, LV_OBJ_FLAG_SCROLLABLE);

    fb_band_buf = (uint16_t*)heap_caps_malloc(FB_W * FB_BAND_ROWS * sizeof(uint16_t),
                                              MALLOC_CAP_SPIRAM);
    if (fb_band_buf) {
        Serial.println("fluidbox: direct band renderer ready");
    } else {
        Serial.println("fluidbox: failed to allocate band buffer");
    }

    fluidbox_reset();
    lv_obj_add_flag(fb_container, LV_OBJ_FLAG_HIDDEN);
}

static void fluidbox_show_mode(bool beer_mode) {
    fb_beer_mode = beer_mode;
    fb_visible = true;
    fb_last_ms = lv_tick_get();
    fb_gx = 0.0f;
    fb_gy = 1.0f;
    fb_gz = 0.0f;
    fb_grav_lpx = 0.0f;
    fb_grav_lpy = 1.0f;
    fb_grav_lpz = 0.0f;
    fb_wx = fb_wy = fb_wz = 0.0f;
    fb_prev_wx = fb_prev_wy = fb_prev_wz = 0.0f;
    for (int b = 0; b < FB_BAND_COUNT; ++b) fb_band_used_prev[b] = true;
    if (fb_beer_mode) {
        fb_foam_time = 0.0f;
        fb_foam_heave = 0.0f;
        reset_beer_bubbles();
    }
    imu_lock_rotation(true);
    if (fb_container) lv_obj_clear_flag(fb_container, LV_OBJ_FLAG_HIDDEN);
    if (gfx) gfx->fillScreen(0x0000);
    draw_frame();
}

void fluidbox_show(void) {
    fluidbox_show_mode(false);
}

void fluidbox_show_beer(void) {
    fluidbox_show_mode(true);
}

void fluidbox_hide(void) {
    fb_visible = false;
    imu_lock_rotation(false);
    if (fb_container) lv_obj_add_flag(fb_container, LV_OBJ_FLAG_HIDDEN);
}

void fluidbox_tick(void) {
    if (!fb_visible || !fb_band_buf) return;
    uint32_t now = lv_tick_get();
    if (now - fb_last_ms < FB_FRAME_MS) return;
    float dt = (float)(now - fb_last_ms) * 0.001f;
    if (dt > 0.04f) dt = 0.04f;
    fb_last_ms = now;

    step_sim(dt);
    draw_frame();
}
