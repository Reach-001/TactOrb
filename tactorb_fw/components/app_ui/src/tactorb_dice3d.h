#pragma once

/* 白瓷骰子使用双分辨率渲染，物理按固定步长更新，每轮只绘制最后一帧。 */

#include "app_ui_theme.h"
#include "bsp_audio.h"
#include "bsp_haptic.h"
#include "bsp_imu.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* 骰子第二页物理调参开关：0 = 关闭（发布态，使用下方固化参数），1 = 开启（右边缘左滑或点底部胶囊调参并 NVS 持久化） */
#ifndef DICE3D_ENABLE_TUNER_PAGE
#define DICE3D_ENABLE_TUNER_PAGE 0
#endif

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lvgl.h"
#if DICE3D_ENABLE_TUNER_PAGE
#include "nvs.h"
#endif

#define DICE_CANVAS_SZ 466
#define DICE_CANVAS_OX 0
#define DICE_CANVAS_OY 0
#define DICE_BOWL_R 114.0f
#define DICE_CEIL_Z 1.00f

typedef struct {
    float x, y, z;
} d3_vec3_t;
typedef struct {
    float w, x, y, z;
} d3_quat_t;
typedef struct {
    int face_id;
    d3_vec3_t n;
} d3_face_meta_t;

static const d3_face_meta_t s_d3_face_meta[6] = {
    {1, {0, 0, 1}},  /* +Z */
    {6, {0, 0, -1}}, /* -Z */
    {2, {1, 0, 0}},  /* +X */
    {5, {-1, 0, 0}}, /* -X */
    {3, {0, 1, 0}},  /* +Y */
    {4, {0, -1, 0}}, /* -Y */
};

static const d3_quat_t s_d3_face_quats[6] = {
    {1.0f, 0.0f, 0.0f, 0.0f},                /* Face 1 (+Z) */
    {0.0f, 0.0f, 1.0f, 0.0f},                /* Face 6 (-Z) */
    {0.70710678f, 0.0f, -0.70710678f, 0.0f}, /* Face 2 (+X) */
    {0.70710678f, 0.0f, 0.70710678f, 0.0f},  /* Face 5 (-X) */
    {0.70710678f, 0.70710678f, 0.0f, 0.0f},  /* Face 3 (+Y) */
    {0.70710678f, -0.70710678f, 0.0f, 0.0f}, /* Face 4 (-Y) */
};

typedef struct {
    uint8_t count;
    float pip_r;
    float u[6];
    float v[6];
} d3_face_pips_t;

static const d3_face_pips_t s_d3_pips[7] = {
    [1] = {1, 0.168f, {0}, {0}},
    [2] = {2, 0.143f, {-0.38f, 0.38f}, {-0.38f, 0.38f}},
    [3] = {3, 0.139f, {-0.43f, 0, 0.43f}, {-0.43f, 0, 0.43f}},
    [4] = {4, 0.138f, {-0.4f, 0.4f, -0.4f, 0.4f}, {-0.4f, -0.4f, 0.4f, 0.4f}},
    [5] = {5, 0.137f, {-0.43f, 0.43f, 0, -0.43f, 0.43f}, {-0.43f, -0.43f, 0, 0.43f, 0.43f}},
    [6] = {6, 0.132f, {-0.37f, 0.37f, -0.37f, 0.37f, -0.37f, 0.37f}, {-0.46f, -0.46f, 0, 0, 0.46f, 0.46f}},
};

static uint16_t *s_d3_fb = NULL;
static uint16_t *s_d3_bg = NULL;
static bool s_d3_bg_ready = false;

static lv_obj_t *s_d3_canvas = NULL;
static lv_timer_t *s_d3_timer = NULL;

static bool s_d3_prev_valid = false;
static int s_d3_px0 = 0, s_d3_py0 = 0, s_d3_px1 = 0, s_d3_py1 = 0;

typedef enum {
    D3_IDLE = 0,
    D3_ROLLING,
} d3_state_t;

static d3_state_t s_d3_state = D3_IDLE;
static d3_quat_t s_d3_q = {1, 0, 0, 0};
static float s_d3_wx = 0, s_d3_wy = 0, s_d3_wz = 0;
static float s_d3_px = 0, s_d3_py = 0, s_d3_pz = 0;
static float s_d3_vx = 0, s_d3_vy = 0, s_d3_vz = 0;
static int s_d3_face_idx;
/* 统一世界坐标刚体状态（单位：D3_HALF，地面 z=0），与渲染坐标双向同步 */
static d3_vec3_t s_d3_rb_pos = {0, 0, 1.0f};
static d3_vec3_t s_d3_rb_vel = {0, 0, 0};
static d3_vec3_t s_d3_rb_ang = {0, 0, 0};
static d3_vec3_t s_d3_imu_acc = {0, 0, 0};
static float s_d3_energy_t = 0.0f;
static float s_d3_energy_peak = 0.0f;
static float s_d3_imu_peak_g = 0.0f;
static uint8_t s_d3_still_steps = 0;
static int64_t s_d3_last_us, s_d3_pending_us;
static uint32_t s_d3_last_fx_ms, s_d3_last_haptic_ms, s_d3_shake_hold_ms;
static bool s_d3_imu_init, s_d3_shaking, s_d3_covered;
static uint32_t s_d3_imu_seq;
static uint8_t s_d3_flip_samples;
static bool s_d3_slide_frame;
static float s_d3_gx_lp, s_d3_gy_lp, s_d3_gz_lp;
static struct {
    bool active, moved, grabbed, at_rim;
#if DICE3D_ENABLE_TUNER_PAGE
    bool from_right_edge;
#endif
    lv_point_t start, last;
    uint32_t start_ms, last_ms;
    float px, py, vx, vy;
    float peak_vx, peak_vy, peak_spd;
} s_d3_touch;

/* ---------- 骰子物理参数配置（已固化实机调校值；开启 DICE3D_ENABLE_TUNER_PAGE=1 可在第二页实时调参并存 NVS） ---------- */
#define D3_CFG_MAGIC 0x44335032U /* "D3P2" */
#define D3_PARAM_CNT 10

typedef struct {
    uint32_t magic;
    float mu_floor;    /* 桌面动摩擦 (0.05..0.85, 静摩擦自动 +0.10) */
    float e_floor;     /* 桌面弹性   (0.15..0.85) */
    float e_wall;      /* 圆壁弹性   (0.20..0.92) */
    float mu_wall;     /* 侧壁摩擦   (0.02..0.60) */
    float gravity;     /* 重力大小   (22..70) */
    float roll_damp;   /* 滚动阻尼   (0.00..1.50) */
    float flat_brake;  /* 平贴制动   (0.50..6.50) */
    float energy_gain; /* 续动补偿   (0.00..2.50, 0=纯牛顿无续动) */
    float toss_power;  /* 起抛力度   (0.50..2.00) */
    float sfx_vol;     /* 碰撞音量   (0..100%) */
} d3_phys_cfg_t;

static const d3_phys_cfg_t s_d3_cfg_default = {
    .magic = D3_CFG_MAGIC,
    .mu_floor = 0.57f,
    .e_floor = 0.20f,
    .e_wall = 0.25f,
    .mu_wall = 0.26f,
    .gravity = 44.0f,
    .roll_damp = 0.22f,
    .flat_brake = 2.40f,
    .energy_gain = 0.70f,
    .toss_power = 0.80f,
    .sfx_vol = 30.0f,
};

static d3_phys_cfg_t s_d3_cfg = {0};
#if DICE3D_ENABLE_TUNER_PAGE
static bool s_d3_cfg_loaded = false;
static bool s_d3_cfg_dirty = false;
static uint8_t s_d3_page = 0; /* 0 = 骰子桌面, 1 = 第二页物理调校 */
static lv_obj_t *s_d3_p1_dots = NULL;
static lv_obj_t *s_d3_p2 = NULL;
static lv_obj_t *s_d3_val_lbls[D3_PARAM_CNT] = {0};
static bool s_d3_p2_swiping = false;
static lv_point_t s_d3_p2_start = {0};
#endif

static bool s_d3_logged_still = false;
static bool s_d3_logged_motion = false;

static const int8_t s_d3_bayer[4] = {0, 4, 6, 2};

static inline float d3_max(float a, float b) { return a > b ? a : b; }
static inline float d3_min(float a, float b) { return a < b ? a : b; }
static inline float d3_clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline float d3_smoothstep(float e0, float e1, float x)
{
    float t = d3_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Fast IEEE-754 inverse sqrt (1 Newton step, <0.17% error, ~4x faster than libm sqrtf on LX7) */
static inline float d3_fast_invsqrt(float x)
{
    if (x <= 1e-12f) return 1e6f;
    float xhalf = 0.5f * x;
    uint32_t i;
    memcpy(&i, &x, sizeof(i));
    i = 0x5f375a86U - (i >> 1);
    float y;
    memcpy(&y, &i, sizeof(y));
    y = y * (1.5f - xhalf * y * y);
    return y;
}

static inline float d3_fast_sqrt(float x) { return (x <= 1e-12f) ? 0.0f : (x * d3_fast_invsqrt(x)); }

static inline uint16_t d3_pack565_dither(int r, int g, int b, int x, int y)
{
    int d = s_d3_bayer[(x & 1) | ((y & 1) << 1)];
    r += d;
    g += (d >> 1);
    b += d;
    if (r < 0)
        r = 0;
    else if (r > 255)
        r = 255;
    if (g < 0)
        g = 0;
    else if (g > 255)
        g = 255;
    if (b < 0)
        b = 0;
    else if (b > 255)
        b = 255;
    uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
#if LV_COLOR_16_SWAP
    return (uint16_t)((c >> 8) | (c << 8));
#else
    return c;
#endif
}

static inline void d3_unpack565(uint16_t p, int *r, int *g, int *b)
{
#if LV_COLOR_16_SWAP
    uint16_t c = (uint16_t)((p >> 8) | (p << 8));
#else
    uint16_t c = p;
#endif
    *r = (c >> 8) & 0xF8;
    *g = (c >> 3) & 0xFC;
    *b = (c << 3) & 0xF8;
}

// 阴影只从底色扣减，零覆盖率时逐位保留原始 RGB565，避免脏矩形边缘出现色差。
static inline void d3_shadow_pixel(uint16_t *pixel, int alpha, int x, int y)
{
    int r, g, b;
    d3_unpack565(*pixel, &r, &g, &b);
    uint32_t hash = x * 0x93456789u + y * 0x5deece67u;
    hash ^= hash >> 13;
    int d = (hash * 0x27d4eb2du) >> 21;
    r -= (((r - 42) * alpha + d) >> 11) * 8;
    g -= (((g - 36) * alpha + (d >> 1)) >> 10) * 4;
    b -= (((b - 53) * alpha + d) >> 11) * 8;
    *pixel = d3_pack565_dither(r, g, b, 0, 0);
}

static d3_quat_t d3_q_norm(d3_quat_t q)
{
    float n = sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (n < 1e-6f) return (d3_quat_t){1, 0, 0, 0};
    float inv = 1.0f / n;
    return (d3_quat_t){q.w * inv, q.x * inv, q.y * inv, q.z * inv};
}

static d3_quat_t d3_q_mul(d3_quat_t a, d3_quat_t b)
{
    return (d3_quat_t){
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}

static void d3_q_to_mat(d3_quat_t q, float m[9])
{
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0] = 1.0f - 2.0f * (yy + zz);
    m[1] = 2.0f * (xy - wz);
    m[2] = 2.0f * (xz + wy);
    m[3] = 2.0f * (xy + wz);
    m[4] = 1.0f - 2.0f * (xx + zz);
    m[5] = 2.0f * (yz - wx);
    m[6] = 2.0f * (xz - wy);
    m[7] = 2.0f * (yz + wx);
    m[8] = 1.0f - 2.0f * (xx + yy);
}

static inline d3_vec3_t d3_mat_mul(const float m[9], d3_vec3_t v)
{
    return (d3_vec3_t){m[0] * v.x + m[1] * v.y + m[2] * v.z, m[3] * v.x + m[4] * v.y + m[5] * v.z,
                       m[6] * v.x + m[7] * v.y + m[8] * v.z};
}

static inline d3_vec3_t d3_mat_tmul(const float m[9], d3_vec3_t v)
{
    return (d3_vec3_t){m[0] * v.x + m[3] * v.y + m[6] * v.z, m[1] * v.x + m[4] * v.y + m[7] * v.z,
                       m[2] * v.x + m[5] * v.y + m[8] * v.z};
}

// 正交镜头俯视地面。世界坐标 Z 向上，Y 朝观察者，所有长度用屏幕像素表示。
#define D3_HALF 61.0f
#define D3_FILLET 0.185f
#define D3_COS 0.8571673f
#define D3_SIN 0.5150381f
#define D3_TILE 208
#define D3_GROUND_Y 256.0f

// 采样图中 0 表示背景，1..199 为瓷体，200..255 为内凹点孔。
static uint8_t *s_d3_tile;
static uint16_t (*s_d3_tones)[256];

static void dice3d_init_bg(void)
{
    if (s_d3_bg_ready) return;
    s_d3_bg_ready = true;
    // 光源从画面左上方延伸到画外，地面与远处环境之间没有接缝。
    uint32_t seed = 1877;
    for (int y = 0; y < 466; y++) {
        float v = y / 465.0f;
        for (int x = 0; x < 466; x++) {
            float u = x / 465.0f;
            float t = 0.68f * u + 0.77f * v + 0.065f * u * u;
            float sun = 1.0f - d3_smoothstep(0.41f, 0.86f, t);
            float bounce = d3_smoothstep(0.65f, 1.48f, t);
            float warmth = (1 - u) * v;
            float sky = (1 - v) * u;
            seed = 1664525U * seed + 1013904223U;
            float noise = (int)(seed >> 24) * (1.0f / 48) - 2.66f;
            int r = 177 + 70 * sun - 24 * bounce + 41 * warmth - 27 * sky;
            int g = 169 + 63 * sun - 17 * bounce + 15 * warmth + 4 * sky;
            int b = 174 + 39 * sun - 11 * bounce - 10 * warmth + 22 * sky;
            s_d3_bg[y * 466 + x] = d3_pack565_dither(r + noise, g + noise * 0.55f, b + noise, x, y);
        }
    }
    for (int i = 1; i < 256; i++) {
        float l = i < 200 ? i / 199.0f : (i - 200) / 55.0f;
        float r = i < 200 ? 86 + 173 * l : 32 + 141 * l;
        float g = i < 200 ? 84 + 169 * l : 32 + 132 * l;
        float b = i < 200 ? 91 + 151 * l : 36 + 117 * l;
        for (int k = 0; k < 4; k++)
            s_d3_tones[k][i] = d3_pack565_dither(r, g, b, k & 1, k >> 1);
    }
}

// 瓷体采用凸曲面网格。剔除背面后每条视线只命中一个三角形，无需深度缓冲。
typedef struct {
    float x, y, tone;
} d3_vertex_t;
static void d3_triangle(d3_vertex_t a, d3_vertex_t b, d3_vertex_t c, int pitch)
{
    float det = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (det <= 0.0001f) return;
    if (a.y > b.y) {
        d3_vertex_t t = a;
        a = b;
        b = t;
    }
    if (b.y > c.y) {
        d3_vertex_t t = b;
        b = c;
        c = t;
    }
    if (a.y > b.y) {
        d3_vertex_t t = a;
        a = b;
        b = t;
    }
    int start = (int)(a.y + 0.5f), end = (int)(c.y + 0.5f);
    if (start == end) return;
    float inv = 1.0f / (c.y - a.y);
    float dx = (c.x - a.x) * inv, dt = (c.tone - a.tone) * inv;
    float span = b.x - a.x - dx * (b.y - a.y);
    if (fabsf(span) < 0.0001f) return;
    float grad = (b.tone - a.tone - dt * (b.y - a.y)) / span;
    for (int half = 0; half < 2; half++) {
        d3_vertex_t l = half ? b : a, h = half ? c : b;
        int y0 = (int)(l.y + 0.5f), y1 = (int)(h.y + 0.5f);
        if (y0 == y1) continue;
        float slope = (h.x - l.x) / (h.y - l.y);
        for (int y = y0; y < y1; y++) {
            float v = y + 0.5f - a.y;
            float x = a.x + v * dx, x2 = l.x + (y + 0.5f - l.y) * slope;
            int lo = (int)(d3_min(x, x2) + 0.5f), hi = (int)(d3_max(x, x2) + 0.5f);
            float tone = a.tone + v * dt + (lo + 0.5f - x) * grad;
            uint8_t *row = s_d3_tile + y * pitch;
            if (hi <= lo) continue;
            int value = (int)(tone * 65536) + 32768;
            int delta = (int)(d3_clampf(grad, -200, 200) * 65536);
            for (int i = lo; i < hi; i++, value += delta)
                row[i] = value >> 16;
        }
    }
}

static float d3_key(d3_vec3_t n) { return -0.571f * n.x - 0.313f * n.y + 0.759f * n.z; }

static float d3_tone(d3_vec3_t n, float z)
{
    float key = d3_key(n);
    float fill = 0.5f + 0.5f * n.z;
    float fres = 1.0f - fabsf(n.z * D3_COS + n.y * D3_SIN);
    float h = d3_max(0, -0.331f * n.x + 0.117f * n.y + 0.936f * n.z);
    h *= h;
    h *= h;
    h *= h;
    float soft = 0.5f * (key + sqrtf(key * key + 0.075f));
    float bounce = 0.245f * d3_max(0, -0.16f * n.x + 0.98f * n.y);
    float light =
        0.06f + 0.29f * fill + 0.57f * soft + 0.19f * h * h + bounce + 0.12f * fres * fres + 0.089f * z;
    return d3_clampf(light * 199, 1, 199);
}

// 点孔按面上的局部坐标投影，斜面上自然缩短，孔壁受同一主光照明。
static void d3_pits(int id, d3_vec3_t n, d3_vec3_t u, d3_vec3_t v, int pitch, float scale)
{
    float uy = u.y * D3_COS - u.z * D3_SIN, vy = v.y * D3_COS - v.z * D3_SIN;
    float det = u.x * vy - v.x * uy;
    if (det < 0.035f) return;
    float nx = 0.5f * pitch + scale * n.x, ny = 0.5f * pitch + scale * (n.y * D3_COS - n.z * D3_SIN);
    const d3_face_pips_t *f = &s_d3_pips[id];
    float r = f->pip_r * scale, inv = 1 / (r * det);
    float lu = d3_key(u), lv = d3_key(v);
    for (int j = 0; j < f->count; j++) {
        float cx = nx + scale * (u.x * f->u[j] + v.x * f->v[j]);
        float cy = ny + scale * (uy * f->u[j] + vy * f->v[j]);
        for (int y = (int)(cy - r); y <= cy + r; y++) {
            float dy = y + 0.5f - cy;
            for (int x = (int)(cx - r); x <= cx + r; x++) {
                float dx = x + 0.5f - cx;
                float a = (dx * vy - dy * v.x) * inv, b = (dy * u.x - dx * uy) * inv;
                float rr = a * a + b * b;
                if (rr > 1) continue;
                float light = -(a * lu + b * lv);
                float l = 0.23f + 0.14f * d3_key(n) + light * 0.72f - 0.14f * rr;
                if (rr > 0.68f) l += 1.35f * light;
                s_d3_tile[y * pitch + x] = 200 + (int)d3_clampf(l * 55, 0, 55);
            }
        }
    }
}

static void d3_sculpt(const float m[9], int ss)
{
    int pitch = D3_TILE * ss;
    float scale = D3_HALF * ss;
    memset(s_d3_tile, 0, pitch * pitch);
    // 六个面共享圆角边界。中心为平面，边沿按圆柱和球面法线过渡。
    int steps = ss == 1 ? 2 : 6;
    for (int face = 0; face < 6; face++) {
        d3_vec3_t axis = s_d3_face_meta[face].n;
        d3_vec3_t tu = axis.x ? (d3_vec3_t){0, 1, 0} : (d3_vec3_t){1, 0, 0};
        d3_vec3_t tv = {axis.y * tu.z - axis.z * tu.y, axis.z * tu.x - axis.x * tu.z,
                        axis.x * tu.y - axis.y * tu.x};
        d3_vec3_t n = d3_mat_mul(m, axis), u = d3_mat_mul(m, tu), v = d3_mat_mul(m, tv);
        d3_vertex_t rows[2][14];
        for (int j = 0; j <= 2 * steps + 1; j++) {
            float sy = j <= steps ? -1 : 1;
            float b = j <= steps ? (j - steps) / (float)steps : (j - steps - 1) / (float)steps;
            d3_vertex_t *row = rows[j & 1], *prev = rows[1 - (j & 1)];
            for (int i = 0; i <= 2 * steps + 1; i++) {
                float sx = i <= steps ? -1 : 1;
                float a = i <= steps ? (i - steps) / (float)steps : (i - steps - 1) / (float)steps;
                float inv = 1.0f / sqrtf(1 + a * a + b * b);
                d3_vec3_t normal = {(n.x + a * u.x + b * v.x) * inv, (n.y + a * u.y + b * v.y) * inv,
                                    (n.z + a * u.z + b * v.z) * inv};
                float x = (1 - D3_FILLET) * (n.x + sx * u.x + sy * v.x) + D3_FILLET * normal.x;
                float y = (1 - D3_FILLET) * (n.y + sx * u.y + sy * v.y) + D3_FILLET * normal.y;
                float z = (1 - D3_FILLET) * (n.z + sx * u.z + sy * v.z) + D3_FILLET * normal.z;
                row[i] =
                    (d3_vertex_t){pitch * 0.5f + scale * x,
                                  pitch * 0.5f + scale * (y * D3_COS - z * D3_SIN), d3_tone(normal, z)};
                if (i && j) {
                    d3_triangle(prev[i - 1], prev[i], row[i], pitch);
                    d3_triangle(prev[i - 1], row[i], row[i - 1], pitch);
                }
            }
        }
        d3_pits(s_d3_face_meta[face].face_id, n, u, v, pitch, scale);
    }
}

// 平行光下长方体投影是三对平行边的交集。预计算各边法向和半宽。
typedef struct {
    float nx, ny, width;
} d3_slab_t;
static void d3_shadow(const float m[9], int x0, int y0, int x1, int y1, float cx, float ground,
                      float height, bool moving)
{
    d3_slab_t edge[3];
    float a[3], b[3];
    for (int i = 0; i < 3; i++) {
        a[i] = m[i] + 0.75f * m[6 + i];
        b[i] = m[3 + i] + 0.41f * m[6 + i];
    }
    for (int i = 0; i < 3; i++) {
        float inv = 1.0f / sqrtf(a[i] * a[i] + b[i] * b[i] + 1e-9f);
        float nx = -b[i] * inv, ny = a[i] * inv;
        float radius = 0;
        for (int j = 0; j < 3; j++)
            radius += fabsf(nx * a[j] + ny * b[j]);
        edge[i] = (d3_slab_t){nx, ny, D3_HALF * ((1 - D3_FILLET) * radius + D3_FILLET)};
    }
    // 以地面采样点到倒角盒的距离估算接触遮蔽，离地时自动消散。
    float inner = (1 - D3_FILLET) * D3_HALF;
    float penumbra = 25 + height * 0.28f;
    float strength = 0.28f / (1.0f + 0.9f * s_d3_pz);
    uint8_t rows[2][120];
    // 运动时只降低低频柔影的采样率，骰面与点孔仍按屏幕像素绘制。
    const int stride = moving ? 3 : 1;
    const int step = 4 * stride;
    for (int j = 0; j <= (y1 - y0) / step + 1; j++) {
        int y = y0 + j * step;
        float dy = (y - ground) / D3_COS;
        uint8_t *row = rows[j & 1], *prev = rows[1 - (j & 1)];
        for (int i = 0; i <= (x1 - x0) / step + 1; i++) {
            float dx = x0 + i * step - cx;
            float sx = dx - 0.75f * height, sy = dy - 0.41f * height;
            float d = -1000;
            for (int k = 0; k < 3; k++)
                d = d3_max(d, fabsf(edge[k].nx * sx + edge[k].ny * sy) - edge[k].width);
            float softness = penumbra + 0.16f * sx;
            float cast = strength * d3_smoothstep(softness, -softness, d);
            cast *= d3_smoothstep(193, 118, sx) * d3_smoothstep(144, 90, sy);
            d3_vec3_t p = d3_mat_tmul(m, (d3_vec3_t){dx, dy, -height});
            float ax = d3_max(0, fabsf(p.x) - inner), ay = d3_max(0, fabsf(p.y) - inner),
                  az = d3_max(0, fabsf(p.z) - inner);
            float gap = d3_max(0, d3_fast_sqrt(ax * ax + ay * ay + az * az) - D3_HALF * D3_FILLET);
            float ao = 1.0f / (1.0f + gap * 0.10f);
            ao = (0.59f * ao * ao + 0.16f * ao) * d3_smoothstep(68, 30, gap);
            row[i] = (uint8_t)(228 * (cast + ao * (1 - cast)));
        }
        if (!j) continue;
        for (int k = 0; k < 4; k++) {
            int yy = y - step + k * stride;
            if (yy > y1) break;
            uint16_t *dst = s_d3_fb + yy * 466;
            int left = prev[0] * (4 - k) + row[0] * k;
            for (int x = x0, i = 1; x <= x1; x += step, i++) {
                int right = prev[i] * (4 - k) + row[i] * k;
                if (left || right)
                    for (int t = 0; t < 4 && x + t * stride <= x1; t++) {
                        int alpha = (left * (4 - t) + right * t) >> 4;
                        int xx = x + t * stride;
                        int edge = xx - x0;
                        if (yy - y0 < edge) edge = yy - y0;
                        if (x1 < 465 && x1 - xx < edge) edge = x1 - xx;
                        if (y1 < 465 && y1 - yy < edge) edge = y1 - yy;
                        if (edge < 28) alpha = alpha * edge / 28;
                        // 环境反射使暗部保留柔和的紫灰色。
                        if (alpha < 2) continue;
                        d3_shadow_pixel(dst + xx, alpha, xx, yy);
                        if (moving) {
                            uint16_t color = dst[xx];
                            for (int sy = 0; sy < 3 && yy + sy <= y1; sy++) {
                                uint16_t *out = dst + sy * 466 + xx;
                                out[0] = color;
                                if (xx + 1 <= x1) out[1] = color;
                                if (xx + 2 <= x1) out[2] = color;
                            }
                        }
                    }
                left = right;
            }
        }
    }
}

static void d3_conceal(void)
{
    if (!s_d3_fb || !s_d3_bg) return;
    memcpy(s_d3_fb, s_d3_bg, 466 * 466 * sizeof(uint16_t));
    s_d3_prev_valid = false;
    lv_obj_invalidate(s_d3_canvas);
}

static float d3_center_height(const float m[9])
{
    // 最低支撑点决定质心离地距离，避免斜立的棱角穿入地面。
    float support = (1 - D3_FILLET) * (fabsf(m[6]) + fabsf(m[7]) + fabsf(m[8])) + D3_FILLET;
    return D3_HALF * (support + s_d3_pz);
}

static void dice3d_render(bool moving)
{
    if (!s_d3_fb || !s_d3_bg || !s_d3_canvas || !s_d3_tile) return;
    int64_t start = esp_timer_get_time();
    float m[9];
    d3_q_to_mat(s_d3_q, m);
    float height = d3_center_height(m);
    int cx = (int)(233.5f + s_d3_px);
    float ground = D3_GROUND_Y + s_d3_py;
    int cy = (int)(ground - D3_SIN * height + 0.5f);
    int x0 = cx - 138, y0 = cy - 115, x1 = cx + 193 + (int)(0.75f * height),
        y1 = (int)ground + 140 + (int)(height * 0.36f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 465) x1 = 465;
    if (y1 > 465) y1 = 465;
    if (s_d3_prev_valid) {
        for (int y = s_d3_py0; y <= s_d3_py1; y++) {
            int pos = y * 466 + s_d3_px0;
            memcpy(s_d3_fb + pos, s_d3_bg + pos, (s_d3_px1 - s_d3_px0 + 1) * sizeof(uint16_t));
        }
    } else
        memcpy(s_d3_fb, s_d3_bg, 466 * 466 * sizeof(uint16_t));

    int64_t restored = esp_timer_get_time();
    d3_shadow(m, x0, y0, x1, y1, cx, ground, height, moving);
    int64_t shaded = esp_timer_get_time();
    int ss = moving ? 1 : 2;
    int pitch = D3_TILE * ss;
    d3_sculpt(m, ss);
    int64_t sculpted = esp_timer_get_time();
    for (int j = 0; j < D3_TILE; j++) {
        int y = cy + j - D3_TILE / 2;
        if ((unsigned)y >= 466) continue;
        uint8_t *row = s_d3_tile + j * pitch * ss;
        for (int i = 0; i < D3_TILE; i++) {
            int x = cx + i - D3_TILE / 2;
            if ((unsigned)x >= 466) continue;
            int col = i * ss;
            int k = row[col];
            uint16_t *pixel = s_d3_fb + y * 466 + x;
            const uint16_t *tones = s_d3_tones[(x & 1) + 2 * (y & 1)];
            if (ss == 1) {
                if (k) *pixel = tones[k];
            } else if (k == row[col + 1] && k == row[col + pitch] && k == row[col + pitch + 1]) {
                if (k) *pixel = tones[k];
            } else {
                int r = 0, g = 0, b = 0;
                for (int a = 0; a < 4; a++) {
                    int index = row[col + (a & 1) + (a >> 1) * pitch];
                    int cr, cg, cb;
                    d3_unpack565(index ? tones[index] : *pixel, &cr, &cg, &cb);
                    r += cr;
                    g += cg;
                    b += cb;
                }
                *pixel = d3_pack565_dither(r >> 2, g >> 2, b >> 2, x, y);
            }
        }
    }
    if (s_d3_prev_valid) {
        lv_area_t rect = {.x1 = x0 < s_d3_px0 ? x0 : s_d3_px0,
                          .y1 = y0 < s_d3_py0 ? y0 : s_d3_py0,
                          .x2 = x1 > s_d3_px1 ? x1 : s_d3_px1,
                          .y2 = y1 > s_d3_py1 ? y1 : s_d3_py1};
        lv_obj_invalidate_area(s_d3_canvas, &rect);
    } else
        lv_obj_invalidate(s_d3_canvas);
    s_d3_px0 = x0;
    s_d3_px1 = x1;
    s_d3_py0 = y0;
    s_d3_py1 = y1;
    s_d3_prev_valid = true;
    bool *logged = moving ? &s_d3_logged_motion : &s_d3_logged_still;
    if (!*logged) {
        ESP_LOGI("dice3d", "restore %d shadow %d mesh %d us", (int)(restored - start),
                 (int)(shaded - restored), (int)(sculpted - shaded));
        ESP_LOGI("dice3d", "Studio %s render %lld us", moving ? "motion" : "still",
                 (long long)(esp_timer_get_time() - start));
        *logged = true;
    }
}

static void dice3d_impact_fx(uint8_t intensity_pct, bool floor_hit)
{
    uint32_t now = lv_tick_get();
    /* 26ms 最小发声间隔配合 4 声道复音真声混音，可自然还原双角连击“哒-嗒”细节 */
    if ((uint32_t)(now - s_d3_last_fx_ms) < 26) return;
    s_d3_last_fx_ms = now;

    bsp_audio_play_dice_impact_async(intensity_pct, floor_hit);
    // 马达工作期间 IMU 会暂停采样，弱碰撞只保留声音。
    if (intensity_pct >= 46 && now - s_d3_last_haptic_ms >= 92) {
        s_d3_last_haptic_ms = now;
        bsp_haptic_play_async(floor_hit && intensity_pct >= 76 ? BSP_HAPTIC_THUMP
                              : intensity_pct >= 76            ? BSP_HAPTIC_CLICK
                                                               : BSP_HAPTIC_TICK);
    }
}

/* ---------- 物理参数加载与实时应用（DICE3D_ENABLE_TUNER_PAGE=1 时启用 NVS 持久化） ---------- */
#if DICE3D_ENABLE_TUNER_PAGE
static void d3_cfg_clamp(d3_phys_cfg_t *c)
{
    c->magic       = D3_CFG_MAGIC;
    c->mu_floor    = d3_clampf(c->mu_floor,    0.05f, 0.85f);
    c->e_floor     = d3_clampf(c->e_floor,     0.15f, 0.85f);
    c->e_wall      = d3_clampf(c->e_wall,      0.20f, 0.92f);
    c->mu_wall     = d3_clampf(c->mu_wall,     0.02f, 0.60f);
    c->gravity     = d3_clampf(c->gravity,     22.0f, 70.0f);
    c->roll_damp   = d3_clampf(c->roll_damp,   0.00f, 1.50f);
    c->flat_brake  = d3_clampf(c->flat_brake,  0.50f, 6.50f);
    c->energy_gain = d3_clampf(c->energy_gain, 0.00f, 2.50f);
    c->toss_power  = d3_clampf(c->toss_power,  0.50f, 2.00f);
    c->sfx_vol     = d3_clampf(c->sfx_vol,     0.0f,  100.0f);
}

static void d3_cfg_log(void)
{
    ESP_LOGI("dice3d",
             "cfg muF=%.2f eF=%.2f eW=%.2f muW=%.2f g=%.0f rollD=%.2f flatB=%.1f eGain=%.1f toss=%.1f vol=%.0f%%",
             s_d3_cfg.mu_floor, s_d3_cfg.e_floor, s_d3_cfg.e_wall, s_d3_cfg.mu_wall,
             s_d3_cfg.gravity, s_d3_cfg.roll_damp, s_d3_cfg.flat_brake,
             s_d3_cfg.energy_gain, s_d3_cfg.toss_power, s_d3_cfg.sfx_vol);
}

static void d3_cfg_load(void)
{
    if (s_d3_cfg_loaded) {
        bsp_audio_set_dice_gain_pct((uint8_t)lroundf(s_d3_cfg.sfx_vol));
        return;
    }
    s_d3_cfg = s_d3_cfg_default;
    nvs_handle_t h;
    if (nvs_open("dice_phys", NVS_READONLY, &h) == ESP_OK) {
        d3_phys_cfg_t tmp = {0};
        size_t sz = sizeof(tmp);
        if (nvs_get_blob(h, "cfg", &tmp, &sz) == ESP_OK &&
            sz == sizeof(tmp) && tmp.magic == D3_CFG_MAGIC) {
            s_d3_cfg = tmp;
            d3_cfg_clamp(&s_d3_cfg);
        }
        nvs_close(h);
    }
    s_d3_cfg_loaded = true;
    s_d3_cfg_dirty = false;
    bsp_audio_set_dice_gain_pct((uint8_t)lroundf(s_d3_cfg.sfx_vol));
    d3_cfg_log();
}

static void d3_cfg_save(void)
{
    if (!s_d3_cfg_dirty) return;
    d3_cfg_clamp(&s_d3_cfg);
    nvs_handle_t h;
    if (nvs_open("dice_phys", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, "cfg", &s_d3_cfg, sizeof(s_d3_cfg)) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
    s_d3_cfg_dirty = false;
    d3_cfg_log();
}
#else
static void d3_cfg_load(void)
{
    s_d3_cfg = s_d3_cfg_default;
    bsp_audio_set_dice_gain_pct((uint8_t)lroundf(s_d3_cfg.sfx_vol));
}
#endif

/* ---------- 6-DOF 刚体顺序冲量物理引擎（Baraff / Erin Catto Box2D & qu3e） ---------- */
#define D3_RB_CORE_C    (1.0f - D3_FILLET) /* 0.815，与 d3_sculpt 圆角网格几何完全一致 */
#define D3_RB_CORE_RAD  D3_FILLET          /* 0.185 倒角半径 */
#define D3_RB_CUP_R     2.98f              /* 圆形桌面碰撞边界（严格贴合 466px 圆形视野） */
#define D3_RB_CUP_H     4.65f              /* 顶部安全限高（正常抛投不撞无形天花板） */
#define D3_RB_INV_M     1.0f
#define D3_RB_INV_I     1.60f              /* 实心倒角立方体转动惯量 I = 0.625 * m * h^2 */

typedef struct {
    d3_vec3_t r, n;
    float mass_n, v_bounce, v_bias, mu, jn_acc;
    d3_vec3_t jt_acc;
} d3_contact_t;

static inline d3_vec3_t d3_v_add(d3_vec3_t a, d3_vec3_t b)
{
    return (d3_vec3_t){a.x + b.x, a.y + b.y, a.z + b.z};
}
static inline d3_vec3_t d3_v_sub(d3_vec3_t a, d3_vec3_t b)
{
    return (d3_vec3_t){a.x - b.x, a.y - b.y, a.z - b.z};
}
static inline d3_vec3_t d3_v_mul(d3_vec3_t a, float s)
{
    return (d3_vec3_t){a.x * s, a.y * s, a.z * s};
}
static inline float d3_v_dot(d3_vec3_t a, d3_vec3_t b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
static inline d3_vec3_t d3_v_cross(d3_vec3_t a, d3_vec3_t b)
{
    return (d3_vec3_t){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
static inline float d3_v_len2(d3_vec3_t a) { return a.x * a.x + a.y * a.y + a.z * a.z; }
static inline float d3_v_len(d3_vec3_t a) { return sqrtf(d3_v_len2(a)); }

static inline float d3_support_z(const float m[9])
{
    return D3_RB_CORE_C * (fabsf(m[6]) + fabsf(m[7]) + fabsf(m[8])) + D3_RB_CORE_RAD;
}

static void d3_sync_render_from_rb(void)
{
    float m[9];
    d3_q_to_mat(s_d3_q, m);
    float sup = d3_support_z(m);
    s_d3_px = s_d3_rb_pos.x * D3_HALF;
    s_d3_py = s_d3_rb_pos.y * (D3_HALF * D3_COS);
    s_d3_pz = d3_max(0.0f, s_d3_rb_pos.z - sup);
    s_d3_vx = s_d3_rb_vel.x * D3_HALF;
    s_d3_vy = s_d3_rb_vel.y * (D3_HALF * D3_COS);
    s_d3_vz = s_d3_rb_vel.z;
    s_d3_wx = s_d3_rb_ang.x;
    s_d3_wy = s_d3_rb_ang.y;
    s_d3_wz = s_d3_rb_ang.z;
}

/* power_override > 0 时按 IMU 加速度强度起抛；否则根据手势滑动速度或默认轻点计算能量 */
static void dice3d_toss_ex(float vx, float vy, float power_override)
{
    float m[9];
    d3_q_to_mat(s_d3_q, m);
    /* 从当前屏幕停留位置离地起抛（留足离地余量，避免首帧底角直接撞地吞掉自旋） */
    s_d3_rb_pos.x = s_d3_px / D3_HALF;
    s_d3_rb_pos.y = s_d3_py / (D3_HALF * D3_COS);
    float pr0 = hypotf(s_d3_rb_pos.x, s_d3_rb_pos.y);
    if (pr0 > 1.55f) {
        s_d3_rb_pos.x *= 1.55f / pr0;
        s_d3_rb_pos.y *= 1.55f / pr0;
    }
    s_d3_rb_pos.z = d3_support_z(m) + 0.36f;

    s_d3_state = D3_ROLLING;
    s_d3_still_steps = 0;
    s_d3_last_us = esp_timer_get_time();
    s_d3_pending_us = 0;
    s_d3_shake_hold_ms = lv_tick_get();
    s_d3_imu_acc = (d3_vec3_t){0, 0, 0};

    float spd_px = hypotf(vx, vy);
    float power;
    float vwx, vwy;
    if (power_override > 0.0f) {
        /* IMU 摇晃触发：方向跟随真实惯性加速度，能量与峰值 G 值正相关 */
        power = d3_clampf(power_override, 0.50f, 1.90f);
        float w_spd = (7.5f + 12.5f * power) + (float)(esp_random() % 30) * 0.1f;
        if (spd_px > 25.0f) {
            float dx = vx / spd_px, dy = vy / spd_px;
            vwx = dx * w_spd + ((int)(esp_random() % 40) - 20) * 0.09f;
            vwy = (dy / D3_COS) * w_spd + ((int)(esp_random() % 40) - 20) * 0.09f;
        } else {
            float ang = (float)(esp_random() % 3600) * (0.01745329f * 0.1f);
            vwx = cosf(ang) * w_spd;
            vwy = sinf(ang) * w_spd;
        }
    } else if (spd_px < 10.0f) {
        /* 单击轻抛：中等活力（约 2.0-2.4s，3 圈自然翻滚） */
        power = 1.12f;
        float ang = (float)(esp_random() % 3600) * (0.01745329f * 0.1f);
        float w_spd = (7.5f + 12.5f * power) + (float)(esp_random() % 30) * 0.1f;
        vwx = cosf(ang) * w_spd;
        vwy = sinf(ang) * w_spd;
    } else {
        /* 滑动甩掷：220..2200+ px/s 平滑映射到 power 0.38..1.90（轻划短滚 ~1.4s，猛甩长撞 ~3.4s+） */
        power = d3_clampf(0.32f + (spd_px - 180.0f) / 1200.0f, 0.38f, 1.90f);
        float dx = vx / spd_px, dy = vy / spd_px;
        float w_spd = 7.0f + 13.5f * power;
        vwx = dx * w_spd + ((int)(esp_random() % 40) - 20) * 0.08f;
        vwy = (dy / D3_COS) * w_spd + ((int)(esp_random() % 40) - 20) * 0.08f;
    }

    float toss_k = s_d3_cfg.toss_power;
    s_d3_rb_vel.x = vwx * toss_k;
    s_d3_rb_vel.y = vwy * toss_k;
    s_d3_rb_vel.z = ((6.5f + 5.2f * power) + (float)(esp_random() % 22) * 0.1f) * (0.70f + 0.30f * toss_k);

    /* 顺向翻滚耦合角动量，随滑动速度/加速度/起抛力度动态放大 */
    float spin_k = (1.22f + 0.36f * power) * (0.75f + 0.25f * toss_k);
    s_d3_rb_ang.x = -s_d3_rb_vel.y * spin_k + ((int)(esp_random() % 220) - 110) * (0.12f + 0.08f * power);
    s_d3_rb_ang.y = s_d3_rb_vel.x * spin_k + ((int)(esp_random() % 220) - 110) * (0.12f + 0.08f * power);
    s_d3_rb_ang.z = ((int)(esp_random() % 180) - 90) * (0.10f + 0.08f * power);
    float min_wxy = (11.0f + 18.0f * power) * (0.65f + 0.35f * toss_k);
    float wxy = hypotf(s_d3_rb_ang.x, s_d3_rb_ang.y);
    if (wxy < min_wxy) {
        if (wxy <= 0.1f) {
            s_d3_rb_ang.x = min_wxy * 0.72f;
            s_d3_rb_ang.y = min_wxy * 0.70f;
        } else {
            float sc = min_wxy / wxy;
            s_d3_rb_ang.x *= sc;
            s_d3_rb_ang.y *= sc;
        }
    }

    /* 活跃碰撞动量窗口随滑动速度 / IMU 加速度 / 续动补偿连续缩放（续动=0 为纯牛顿物理） */
    s_d3_energy_t = (s_d3_cfg.energy_gain > 0.01f)
                        ? d3_clampf((power - 0.35f) * 1.95f * s_d3_cfg.energy_gain, 0.0f, 3.20f)
                        : 0.0f;
    s_d3_energy_peak = s_d3_energy_t;

    d3_sync_render_from_rb();
    /* 起抛瞬间只给干脆触觉确认，真实落桌/撞壁清脆声严格与物理接触同步 */
    bsp_haptic_play_async(BSP_HAPTIC_TAP);
    s_d3_last_haptic_ms = lv_tick_get();
}

static void dice3d_toss(float vx, float vy)
{
    dice3d_toss_ex(vx, vy, 0.0f);
}

static bool dice3d_apply_live_imu(float dt, uint32_t now)
{
    bsp_imu_data_t imu = {0};
    if (!bsp_imu_is_ready()) return false;
    bsp_imu_get_data(&imu);
    if (!imu.ready || imu.calibrating) return false;
    if (s_d3_imu_init && imu.sample_count == s_d3_imu_seq) return false;
    s_d3_imu_seq = imu.sample_count;

    // 翻回正面后才揭晓，避免在侧立时反复显隐。
    if (s_d3_covered ? imu.az > 0.15f : imu.az < -0.65f) {
        if (++s_d3_flip_samples >= 6) {
            s_d3_covered = !s_d3_covered;
            s_d3_flip_samples = 0;
            s_d3_touch.active = false;
        }
    } else {
        s_d3_flip_samples = 0;
    }
    if (!s_d3_imu_init || s_d3_touch.active) {
        s_d3_imu_init = true;
        s_d3_shaking = imu.shaking;
        s_d3_gx_lp = imu.ax;
        s_d3_gy_lp = imu.ay;
        s_d3_gz_lp = imu.az;
        s_d3_imu_acc = (d3_vec3_t){0, 0, 0};
        s_d3_imu_peak_g = 0.0f;
        return false;
    }
    float dx = imu.ax - s_d3_gx_lp, dy = imu.ay - s_d3_gy_lp, dz = imu.az - s_d3_gz_lp;
    s_d3_gx_lp += dx * 0.16f;
    s_d3_gy_lp += dy * 0.16f;
    s_d3_gz_lp += dz * 0.16f;

    /* 实时追踪动态加速度峰值（g_norm 相对 1g 的瞬时冲击）与角速度，用于控制碰撞时长与力度 */
    float g_dyn = fabsf(imu.g_norm - 1.0f);
    float gyro_dps = hypotf(imu.gx, imu.gy);
    if (g_dyn > s_d3_imu_peak_g) {
        s_d3_imu_peak_g = g_dyn;
    } else {
        s_d3_imu_peak_g *= 0.92f;
    }

    // BSP 已完成多帧判定和马达消振。摇晃加速度越大，起抛动量与后续碰撞时长越长。
    if (imu.shaking && !s_d3_shaking) {
        float shake_power = d3_clampf(0.55f + 0.38f * s_d3_imu_peak_g + gyro_dps * 0.0009f, 0.80f, 1.90f);
        dice3d_toss_ex(-dx * 420.0f, -dy * 420.0f, shake_power);
    }
    s_d3_shaking = imu.shaking;
    if (imu.shaking && s_d3_state == D3_ROLLING) {
        float gain = 1.0f + d3_clampf(g_dyn * 0.35f, 0.0f, 1.20f);
        s_d3_shake_hold_ms = now + (uint32_t)(160.0f + d3_clampf(g_dyn * 65.0f, 0.0f, 220.0f));
        s_d3_imu_acc.x = -dx * (105.0f * gain);
        s_d3_imu_acc.y = -dy * (105.0f * gain);
        s_d3_imu_acc.z = (fabsf(dz) * 82.0f + hypotf(dx, dy) * 40.0f) * gain;
        s_d3_rb_ang.x += (-dy * 36.0f * gain + imu.gx * 0.18f) * dt;
        s_d3_rb_ang.y += (dx * 36.0f * gain + imu.gy * 0.18f) * dt;
        s_d3_rb_ang.z += imu.gz * 0.20f * dt;

        /* 持续摇晃或更高加速度冲击时，按加速度与续动补偿实时补充碰撞动量时长 */
        if (s_d3_cfg.energy_gain > 0.01f) {
            float target_e = d3_clampf((0.45f + 0.68f * s_d3_imu_peak_g + gyro_dps * 0.0012f) *
                                           s_d3_cfg.energy_gain,
                                       0.0f, 3.20f);
            if (target_e > s_d3_energy_t) {
                s_d3_energy_t += (target_e - s_d3_energy_t) * 0.35f;
                if (s_d3_energy_t > s_d3_energy_peak) s_d3_energy_peak = s_d3_energy_t;
            }
        }
    } else {
        s_d3_imu_acc = (d3_vec3_t){0, 0, 0};
    }
    if (s_d3_state != D3_IDLE || s_d3_covered) return false;

    // 静止后遵循桌面静摩擦阈值（随 mu_floor 联动），扎实又不粘滞。
    float tilt = hypotf(s_d3_gx_lp, s_d3_gy_lp);
    float tilt_th = d3_clampf(0.16f + s_d3_cfg.mu_floor * 0.36f, 0.18f, 0.44f);
    if (tilt < tilt_th) return false;
    float tx = DICE_BOWL_R * s_d3_gx_lp / tilt;
    float ty = DICE_BOWL_R * s_d3_gy_lp / tilt;
    float dist = hypotf(tx - s_d3_px, ty - s_d3_py);
    if (dist < 4.0f) return false;
    float k = d3_min(1.0f, (tilt - (tilt_th - 0.04f)) * 260.0f * dt / dist);
    s_d3_px += (tx - s_d3_px) * k;
    s_d3_py += (ty - s_d3_py) * k;
    return true;
}

// 俯视投影中腾空会向上偏移。用内核八角点加倒角半径约束整个轮廓，
// 若触发屏幕圆形边界则按含摩擦碰壁回写刚体位置与速度，保证阴影与骰体共用同一条轨迹。
static void d3_resolve_extent(void)
{
    float m[9];
    d3_q_to_mat(s_d3_q, m);
    float offset = D3_GROUND_Y - 233 - D3_SIN * d3_center_height(m);
    float radius = 230 - D3_HALF * D3_FILLET;
    if (hypotf(s_d3_px, s_d3_py + offset) + 1.733f * D3_HALF * (1 - D3_FILLET) <= radius) return;
    bool hit = false;
    float er = (s_d3_energy_t > 0.0f) ? d3_clampf(s_d3_energy_t / 0.85f, 0.0f, 1.0f) : 0.0f;
    float e_ext = d3_clampf(s_d3_cfg.e_wall + 0.22f * er, 0.20f, 0.92f);
    for (int i = 0; i < 8; i++) {
        d3_vec3_t corner = d3_mat_mul(m, (d3_vec3_t){i & 1 ? 1 : -1, i & 2 ? 1 : -1, i & 4 ? 1 : -1});
        float core = D3_HALF * (1 - D3_FILLET);
        float x = s_d3_px + core * corner.x;
        float y = s_d3_py + offset + core * (D3_COS * corner.y - D3_SIN * corner.z);
        if (x * x + y * y <= radius * radius) continue;
        float dist = sqrtf(x * x + y * y);
        float nx = x / dist, ny = y / dist;
        s_d3_px -= (dist - radius) * nx;
        s_d3_py -= (dist - radius) * ny;
        hit = true;
        float speed = nx * s_d3_vx + ny * s_d3_vy;
        if (speed > 0) {
            float tx = -ny, ty = nx;
            float vt = tx * s_d3_vx + ty * s_d3_vy;
            s_d3_vx = tx * (vt * 0.80f) - nx * (speed * e_ext);
            s_d3_vy = ty * (vt * 0.80f) - ny * (speed * e_ext);
            s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, 0.90f);
            if (speed > 80) dice3d_impact_fx((uint8_t)d3_min(92, 30 + 0.13f * speed), false);
        }
    }
    if (hit) {
        s_d3_rb_pos.x = s_d3_px / D3_HALF;
        s_d3_rb_pos.y = s_d3_py / (D3_HALF * D3_COS);
        s_d3_rb_vel.x = s_d3_vx / D3_HALF;
        s_d3_rb_vel.y = s_d3_vy / (D3_HALF * D3_COS);
    }
}

#define D3_STEP_US 16000
static void dice3d_step(uint32_t now_ms)
{
    if (s_d3_state != D3_ROLLING) return;

    const float dt = D3_STEP_US * 1e-6f;
    const int SUBS = 6;
    const float h = dt / (float)SUBS;
    float peak_floor = 0.0f, peak_wall = 0.0f;
    int last_floor_near = 0;

    for (int sub = 0; sub < SUBS; sub++) {
        if (s_d3_energy_t > 0.0f) {
            s_d3_energy_t -= h;
            if (s_d3_energy_t < 0.0f) s_d3_energy_t = 0.0f;
        }
        float er = (s_d3_energy_t > 0.0f) ? d3_clampf(s_d3_energy_t / 0.85f, 0.0f, 1.0f) : 0.0f;
        float prog = (s_d3_energy_peak > 0.05f) ? d3_clampf(s_d3_energy_t / s_d3_energy_peak, 0.0f, 1.0f) : 0.0f;
        float drive = er * (0.45f + 0.55f * prog);

        /* 1. 外力积分（真实重力 + IMU 摇晃惯性加速度）与微弱空气阻尼 */
        s_d3_rb_vel.x += s_d3_imu_acc.x * h;
        s_d3_rb_vel.y += s_d3_imu_acc.y * h;
        s_d3_rb_vel.z += (-s_d3_cfg.gravity + s_d3_imu_acc.z) * h;

        s_d3_rb_vel = d3_v_mul(s_d3_rb_vel, 1.0f - (0.045f - 0.025f * er) * h);
        s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, 1.0f - (0.055f - 0.030f * er) * h);

        float v2 = d3_v_len2(s_d3_rb_vel);
        if (v2 > 1444.0f) s_d3_rb_vel = d3_v_mul(s_d3_rb_vel, 38.0f * d3_fast_invsqrt(v2));
        float w2 = d3_v_len2(s_d3_rb_ang);
        if (w2 > 3844.0f) s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, 62.0f * d3_fast_invsqrt(w2));

        /* 2. 八核球精确接触流形：光滑陶瓷桌面 z=0 / 安全顶盖 / 圆形竖直边界 */
        float m[9];
        d3_q_to_mat(s_d3_q, m);
        d3_contact_t cs[20];
        int nc = 0, n_floor = 0, n_floor_near = 0, n_wall = 0;

        float mu_f_kin = s_d3_cfg.mu_floor;
        float mu_f_sta = d3_clampf(mu_f_kin + 0.10f, 0.05f, 0.95f);
        float e_f_cur  = d3_clampf(s_d3_cfg.e_floor + 0.22f * drive, 0.10f, 0.88f);
        float e_w_cur  = d3_clampf(s_d3_cfg.e_wall + 0.26f * drive, 0.15f, 0.94f);
        float mu_w_cur = d3_clampf(s_d3_cfg.mu_wall - 0.05f * drive, 0.02f, 0.60f);

        for (int i = 0; i < 8; i++) {
            d3_vec3_t lc = {
                (i & 1) ? D3_RB_CORE_C : -D3_RB_CORE_C,
                (i & 2) ? D3_RB_CORE_C : -D3_RB_CORE_C,
                (i & 4) ? D3_RB_CORE_C : -D3_RB_CORE_C,
            };
            d3_vec3_t off = d3_mat_mul(m, lc);
            d3_vec3_t wc = d3_v_add(s_d3_rb_pos, off);

            /* 桌面 z = 0：实时可调 Stribeck 干摩擦与弹性 */
            float pen_f = D3_RB_CORE_RAD - wc.z;
            if (pen_f > -0.025f) n_floor_near++;
            if (pen_f > 0.0f && nc < 20) {
                n_floor++;
                d3_vec3_t n = {0.0f, 0.0f, 1.0f};
                d3_vec3_t r = {off.x, off.y, off.z - D3_RB_CORE_RAD};
                d3_vec3_t vp = d3_v_add(s_d3_rb_vel, d3_v_cross(s_d3_rb_ang, r));
                float vn = d3_v_dot(vp, n);
                float vt_spd = hypotf(vp.x, vp.y);
                float mu_f = (vt_spd < 2.0f) ? (mu_f_sta - (vt_spd / 2.0f) * (mu_f_sta - mu_f_kin)) : mu_f_kin;
                float e = (-vn > (1.15f - 0.30f * er)) ? e_f_cur : 0.0f;
                if (-vn > peak_floor) peak_floor = -vn;
                d3_vec3_t rn = d3_v_cross(r, n);
                cs[nc++] = (d3_contact_t){
                    .r = r,
                    .n = n,
                    .mass_n = 1.0f / (D3_RB_INV_M + D3_RB_INV_I * d3_v_len2(rn)),
                    .v_bounce = -e * vn,
                    .v_bias = (0.24f / h) * d3_max(pen_f - 0.005f, 0.0f),
                    .mu = mu_f,
                    .jn_acc = 0.0f,
                    .jt_acc = {0, 0, 0},
                };
            }

            /* 高位安全顶盖 z = D3_RB_CUP_H */
            float pen_c = (wc.z + D3_RB_CORE_RAD) - D3_RB_CUP_H;
            if (pen_c > 0.0f && nc < 20) {
                d3_vec3_t n = {0.0f, 0.0f, -1.0f};
                d3_vec3_t r = {off.x, off.y, off.z + D3_RB_CORE_RAD};
                d3_vec3_t vp = d3_v_add(s_d3_rb_vel, d3_v_cross(s_d3_rb_ang, r));
                float vn = d3_v_dot(vp, n);
                float e = (-vn > 1.15f) ? 0.48f : 0.0f;
                if (-vn > peak_wall) peak_wall = -vn;
                d3_vec3_t rn = d3_v_cross(r, n);
                cs[nc++] = (d3_contact_t){
                    .r = r,
                    .n = n,
                    .mass_n = 1.0f / (D3_RB_INV_M + D3_RB_INV_I * d3_v_len2(rn)),
                    .v_bounce = -e * vn,
                    .v_bias = (0.24f / h) * d3_max(pen_c - 0.005f, 0.0f),
                    .mu = 0.18f,
                    .jn_acc = 0.0f,
                    .jt_acc = {0, 0, 0},
                };
            }

            /* 圆形竖直边界墙：实时可调侧壁弹性与侧壁摩擦 */
            float dxy = hypotf(wc.x, wc.y);
            float pen_w = (dxy + D3_RB_CORE_RAD) - D3_RB_CUP_R;
            if (pen_w > 0.0f && dxy > 1e-4f && nc < 20) {
                n_wall++;
                float inv_d = 1.0f / dxy;
                d3_vec3_t n = {-wc.x * inv_d, -wc.y * inv_d, 0.0f};
                d3_vec3_t r = {off.x - D3_RB_CORE_RAD * n.x, off.y - D3_RB_CORE_RAD * n.y, off.z};
                d3_vec3_t vp = d3_v_add(s_d3_rb_vel, d3_v_cross(s_d3_rb_ang, r));
                float vn = d3_v_dot(vp, n);
                float e = (-vn > (1.00f - 0.30f * er)) ? e_w_cur : 0.0f;
                if (-vn > peak_wall) peak_wall = -vn;
                d3_vec3_t rn = d3_v_cross(r, n);
                float mu_w = (-vn > 1.3f || d3_v_len(s_d3_rb_vel) > 2.0f) ? mu_w_cur : 0.01f;
                cs[nc++] = (d3_contact_t){
                    .r = r,
                    .n = n,
                    .mass_n = 1.0f / (D3_RB_INV_M + D3_RB_INV_I * d3_v_len2(rn)),
                    .v_bounce = -e * vn,
                    .v_bias = (0.24f / h) * d3_max(pen_w - 0.005f, 0.0f),
                    .mu = mu_w,
                    .jn_acc = 0.0f,
                    .jt_acc = {0, 0, 0},
                };
            }
        }

        /* 收尾靠墙低速斜倚时临时解除楔形静摩擦，避免骰子 45° 斜卡在圆壁边 */
        float pd0 = hypotf(s_d3_rb_pos.x, s_d3_rb_pos.y);
        float vmag = d3_v_len(s_d3_rb_vel);
        float wmag = d3_v_len(s_d3_rb_ang);
        bool wall_cocked = (er < 0.05f && (n_wall > 0 || pd0 > D3_RB_CUP_R - 1.70f) &&
                            n_floor > 0 && n_floor_near < 3 && vmag < 1.3f && wmag < 1.6f);
        if (wall_cocked) {
            for (int ci = 0; ci < nc; ci++) cs[ci].mu = 0.01f;
        }

        /* 3. Erin Catto 顺序冲量迭代求解（累积法向冲量钳位 + 2D 库仑摩擦锥） */
        for (int it = 0; it < 6; it++) {
            for (int ci = 0; ci < nc; ci++) {
                d3_contact_t *c = &cs[ci];
                d3_vec3_t vp = d3_v_add(s_d3_rb_vel, d3_v_cross(s_d3_rb_ang, c->r));
                float vn = d3_v_dot(vp, c->n);
                float djn = (-vn + c->v_bounce + c->v_bias) * c->mass_n;
                float jn_new = c->jn_acc + djn;
                if (jn_new < 0.0f) jn_new = 0.0f;
                djn = jn_new - c->jn_acc;
                c->jn_acc = jn_new;

                d3_vec3_t imp_n = d3_v_mul(c->n, djn);
                s_d3_rb_vel = d3_v_add(s_d3_rb_vel, d3_v_mul(imp_n, D3_RB_INV_M));
                s_d3_rb_ang = d3_v_add(s_d3_rb_ang, d3_v_mul(d3_v_cross(c->r, imp_n), D3_RB_INV_I));

                vp = d3_v_add(s_d3_rb_vel, d3_v_cross(s_d3_rb_ang, c->r));
                vn = d3_v_dot(vp, c->n);
                d3_vec3_t vt = d3_v_sub(vp, d3_v_mul(c->n, vn));
                float vtl = d3_v_len(vt);
                if (vtl > 1e-5f) {
                    d3_vec3_t t = d3_v_mul(vt, 1.0f / vtl);
                    d3_vec3_t rt = d3_v_cross(c->r, t);
                    float mass_t = 1.0f / (D3_RB_INV_M + D3_RB_INV_I * d3_v_len2(rt));
                    d3_vec3_t djt = d3_v_mul(t, -vtl * mass_t);
                    d3_vec3_t jt_new = d3_v_add(c->jt_acc, djt);
                    jt_new = d3_v_sub(jt_new, d3_v_mul(c->n, d3_v_dot(jt_new, c->n)));
                    float max_f = c->mu * c->jn_acc;
                    float jtl = d3_v_len(jt_new);
                    if (jtl > max_f && jtl > 1e-6f) jt_new = d3_v_mul(jt_new, max_f / jtl);
                    d3_vec3_t apply_t = d3_v_sub(jt_new, c->jt_acc);
                    c->jt_acc = jt_new;
                    s_d3_rb_vel = d3_v_add(s_d3_rb_vel, d3_v_mul(apply_t, D3_RB_INV_M));
                    s_d3_rb_ang = d3_v_add(s_d3_rb_ang, d3_v_mul(d3_v_cross(c->r, apply_t), D3_RB_INV_I));
                }
            }
        }

        /* 柔和的顺向动量渐变保持（仅续动补偿 > 0 时生效，不再做生硬的平贴强行起跳） */
        if (drive > 0.04f && (n_floor > 0 || n_wall > 0)) {
            float peak_k = d3_clampf(s_d3_energy_peak / 2.6f, 0.0f, 1.0f);
            float min_vh = (4.2f + 6.5f * peak_k) * drive;
            float vh = hypotf(s_d3_rb_vel.x, s_d3_rb_vel.y);
            if (vh < min_vh && vh > 0.35f) {
                float k = 1.0f + ((min_vh / vh) - 1.0f) * 0.14f;
                s_d3_rb_vel.x *= k;
                s_d3_rb_vel.y *= k;
            }
            float min_w = (6.0f + 7.5f * peak_k) * drive;
            float wm = d3_v_len(s_d3_rb_ang);
            if (wm < min_w && wm > 0.35f) {
                float k = 1.0f + ((min_w / wm) - 1.0f) * 0.14f;
                s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, k);
            }
        }

        if (wall_cocked && pd0 > 0.1f) {
            s_d3_rb_vel.x -= (s_d3_rb_pos.x / pd0) * 14.0f * h;
            s_d3_rb_vel.y -= (s_d3_rb_pos.y / pd0) * 14.0f * h;
        } else if (er < 0.05f && n_floor > 0 && n_floor_near < 3 && vmag < 0.30f && wmag < 0.35f) {
            /* 打破极低概率的 45° 棱边数学鞍点，顺重力自然倒向最近稳定面 */
            float bz = -2.0f;
            d3_vec3_t bfn = {0.0f, 0.0f, 1.0f};
            for (int f = 0; f < 6; f++) {
                d3_vec3_t fn = d3_mat_mul(m, s_d3_face_meta[f].n);
                if (fn.z > bz) {
                    bz = fn.z;
                    bfn = fn;
                }
            }
            d3_vec3_t axis = d3_v_cross(bfn, (d3_vec3_t){0.0f, 0.0f, 1.0f});
            s_d3_rb_ang = d3_v_add(s_d3_rb_ang, d3_v_mul(axis, 8.0f * h));
        }

        /* 4. 辛欧拉位置与四元数积分 */
        s_d3_rb_pos = d3_v_add(s_d3_rb_pos, d3_v_mul(s_d3_rb_vel, h));
        d3_quat_t wq = {0.0f, s_d3_rb_ang.x, s_d3_rb_ang.y, s_d3_rb_ang.z};
        d3_quat_t dq = d3_q_mul(wq, s_d3_q);
        s_d3_q.w += 0.5f * h * dq.w;
        s_d3_q.x += 0.5f * h * dq.x;
        s_d3_q.y += 0.5f * h * dq.y;
        s_d3_q.z += 0.5f * h * dq.z;
        s_d3_q = d3_q_norm(s_d3_q);

        /* 实时可调滚阻与平贴制动 */
        if (er < 0.15f) {
            if (n_floor_near >= 3 && n_floor > 0) {
                s_d3_rb_vel = d3_v_mul(s_d3_rb_vel, 1.0f - s_d3_cfg.flat_brake * h);
                s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, 1.0f - (s_d3_cfg.flat_brake * 1.15f) * h);
            } else if (n_floor > 0 && s_d3_cfg.roll_damp > 0.001f) {
                s_d3_rb_vel = d3_v_mul(s_d3_rb_vel, 1.0f - s_d3_cfg.roll_damp * h);
                s_d3_rb_ang = d3_v_mul(s_d3_rb_ang, 1.0f - (s_d3_cfg.roll_damp * 0.90f) * h);
            }
        }

        if (s_d3_rb_pos.z < D3_RB_CORE_RAD) s_d3_rb_pos.z = D3_RB_CORE_RAD;
        if (s_d3_rb_pos.z > D3_RB_CUP_H - D3_RB_CORE_RAD) s_d3_rb_pos.z = D3_RB_CUP_H - D3_RB_CORE_RAD;
        float pd = hypotf(s_d3_rb_pos.x, s_d3_rb_pos.y);
        if (pd > D3_RB_CUP_R - D3_RB_CORE_RAD) {
            float sc = (D3_RB_CUP_R - D3_RB_CORE_RAD) / pd;
            s_d3_rb_pos.x *= sc;
            s_d3_rb_pos.y *= sc;
        }
        last_floor_near = n_floor_near;
    }

    /* 5. 按真实八角碰撞瞬时冲量驱动真实录音声效与马达触感（低至 0.75 收尾轻磕也细腻还原） */
    float peak = peak_floor > peak_wall ? peak_floor : peak_wall;
    if (peak > 0.75f) {
        int pct = (int)(12.0f + peak * 5.6f);
        if (pct < 16) pct = 16;
        if (pct > 100) pct = 100;
        dice3d_impact_fx((uint8_t)pct, peak_floor >= peak_wall);
    }

    d3_sync_render_from_rb();

    /* 6. 纯牛顿力学自然休眠判定（动量窗口结束、至少 3 角平贴地面、无摇晃、极低线/角速度） */
    bool shake_done = ((int32_t)(now_ms - s_d3_shake_hold_ms) >= 0);
    if (s_d3_energy_t <= 0.0f && shake_done && last_floor_near >= 3 &&
        d3_v_len(s_d3_rb_vel) < 0.22f && d3_v_len(s_d3_rb_ang) < 0.28f && s_d3_rb_pos.z < 1.05f) {
        if (++s_d3_still_steps >= 5) {
            float m[9];
            d3_q_to_mat(s_d3_q, m);
            int best_f = 0;
            float best_z = -2.0f;
            for (int f = 0; f < 6; f++) {
                d3_vec3_t n = d3_mat_mul(m, s_d3_face_meta[f].n);
                if (n.z > best_z) {
                    best_z = n.z;
                    best_f = f;
                }
            }
            s_d3_face_idx = best_f;
            s_d3_rb_vel = (d3_vec3_t){0, 0, 0};
            s_d3_rb_ang = (d3_vec3_t){0, 0, 0};
            s_d3_rb_pos.z = 1.0f;
            s_d3_state = D3_IDLE;
            d3_sync_render_from_rb();
            s_d3_pz = 0.0f;
            bsp_haptic_play_async(BSP_HAPTIC_CLICK);
            s_d3_last_haptic_ms = now_ms;
        }
    } else {
        s_d3_still_steps = 0;
    }
}

/* ---------- 骰子第二页：物理参数实时调校面板（DICE3D_ENABLE_TUNER_PAGE=1 时编译启用） ---------- */
#if DICE3D_ENABLE_TUNER_PAGE
typedef struct {
    const char *name;
    float *ptr;
    float lo, hi, step;
    const char *fmt;
} d3_param_desc_t;

static d3_param_desc_t d3_param_desc(int idx)
{
    switch (idx) {
        case 0: return (d3_param_desc_t){"桌面摩擦", &s_d3_cfg.mu_floor,    0.05f, 0.85f, 0.03f, "%.2f"};
        case 1: return (d3_param_desc_t){"桌面弹性", &s_d3_cfg.e_floor,     0.15f, 0.85f, 0.05f, "%.2f"};
        case 2: return (d3_param_desc_t){"圆壁弹性", &s_d3_cfg.e_wall,      0.20f, 0.92f, 0.05f, "%.2f"};
        case 3: return (d3_param_desc_t){"侧壁摩擦", &s_d3_cfg.mu_wall,     0.02f, 0.60f, 0.03f, "%.2f"};
        case 4: return (d3_param_desc_t){"重力大小", &s_d3_cfg.gravity,     22.0f, 70.0f, 2.0f,  "%.0f"};
        case 5: return (d3_param_desc_t){"滚动阻尼", &s_d3_cfg.roll_damp,   0.00f, 1.50f, 0.05f, "%.2f"};
        case 6: return (d3_param_desc_t){"平贴制动", &s_d3_cfg.flat_brake,  0.50f, 6.50f, 0.30f, "%.1f"};
        case 7: return (d3_param_desc_t){"续动补偿", &s_d3_cfg.energy_gain, 0.00f, 2.50f, 0.10f, "%.1f"};
        case 8: return (d3_param_desc_t){"起抛力度", &s_d3_cfg.toss_power,  0.50f, 2.00f, 0.10f, "%.1f"};
        default:return (d3_param_desc_t){"碰撞音量", &s_d3_cfg.sfx_vol,     0.0f, 100.0f, 10.0f, "%.0f%%"};
    }
}

static void d3_p2_refresh_val(int idx)
{
    if (idx < 0 || idx >= D3_PARAM_CNT || !s_d3_val_lbls[idx]) return;
    d3_param_desc_t d = d3_param_desc(idx);
    char buf[20];
    snprintf(buf, sizeof(buf), d.fmt, (double)(*d.ptr));
    lv_label_set_text(s_d3_val_lbls[idx], buf);
}

static void dice3d_set_page(uint8_t page)
{
    if (s_d3_page == page) return;
    s_d3_page = page;
    s_d3_touch.active = false;
    s_d3_p2_swiping = false;
    if (page == 1) {
        if (s_d3_p2) lv_obj_clear_flag(s_d3_p2, LV_OBJ_FLAG_HIDDEN);
        if (s_d3_p1_dots) lv_obj_add_flag(s_d3_p1_dots, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < D3_PARAM_CNT; i++) d3_p2_refresh_val(i);
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
        bsp_audio_play_tick_async();
    } else {
        d3_cfg_save();
        if (s_d3_p2) lv_obj_add_flag(s_d3_p2, LV_OBJ_FLAG_HIDDEN);
        if (s_d3_p1_dots && !s_d3_covered) lv_obj_clear_flag(s_d3_p1_dots, LV_OBJ_FLAG_HIDDEN);
        s_d3_last_us = esp_timer_get_time();
        s_d3_pending_us = 0;
        if (!s_d3_covered) dice3d_render(s_d3_state != D3_IDLE);
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
        bsp_audio_play_tick_async();
    }
}

static void on_d3_goto_p2_clicked(lv_event_t *e)
{
    (void)e;
    if (s_d3_covered) return;
    dice3d_set_page(1);
}

static void on_d3_goto_p1_clicked(lv_event_t *e)
{
    (void)e;
    dice3d_set_page(0);
}

static void on_d3_param_step(lv_event_t *e)
{
    if (s_d3_page != 1) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_CLICKED && code != LV_EVENT_LONG_PRESSED_REPEAT) return;
    intptr_t packed = (intptr_t)lv_event_get_user_data(e);
    int idx = (int)(packed & 0xFF);
    int dir = (packed & 0x100) ? 1 : -1;
    if (idx < 0 || idx >= D3_PARAM_CNT) return;

    d3_param_desc_t d = d3_param_desc(idx);
    float old_v = *d.ptr;
    float new_v = d3_clampf(old_v + (float)dir * d.step, d.lo, d.hi);
    /* 消除浮点微误差，保证显示数值干净对齐 */
    new_v = roundf(new_v * 100.0f) * 0.01f;
    if (fabsf(new_v - old_v) < 1e-4f) {
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
        bsp_audio_play_bound_async();
        return;
    }
    *d.ptr = new_v;
    s_d3_cfg_dirty = true;
    d3_p2_refresh_val(idx);

    if (idx == 9) {
        /* 碰撞音量实时试听 */
        bsp_audio_set_dice_gain_pct((uint8_t)lroundf(s_d3_cfg.sfx_vol));
        bsp_haptic_play_async(BSP_HAPTIC_TICK);
        if (s_d3_cfg.sfx_vol > 0.5f) bsp_audio_play_dice_impact_async(78, true);
    } else {
        bsp_haptic_play_async(BSP_HAPTIC_TICK);
        bsp_audio_play_tick_async();
    }
}

static void on_d3_param_reset(lv_event_t *e)
{
    (void)e;
    if (s_d3_page != 1) return;
    s_d3_cfg = s_d3_cfg_default;
    s_d3_cfg_dirty = true;
    bsp_audio_set_dice_gain_pct((uint8_t)lroundf(s_d3_cfg.sfx_vol));
    for (int i = 0; i < D3_PARAM_CNT; i++) d3_p2_refresh_val(i);
    d3_cfg_save();
    bsp_haptic_play_async(HAP_CONFIRM);
    bsp_audio_play_bound_async();
}

static void on_d3_p2_swipe(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        if (p.x < APP_UI_DICE_BACK_WIDTH) {
            s_d3_p2_swiping = false;
            return;
        }
        s_d3_p2_swiping = true;
        s_d3_p2_start = p;
    } else if (code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED) {
        if (!s_d3_p2_swiping) return;
        int dx = p.x - s_d3_p2_start.x;
        int dy = p.y - s_d3_p2_start.y;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        /* 一旦进入纵向滚动列表，立刻取消右滑判定避免误触返回 */
        if (ady > 32 && ady > adx) {
            s_d3_p2_swiping = false;
            return;
        }
        if (dx >= 68 && dx > ady * 2) {
            s_d3_p2_swiping = false;
            dice3d_set_page(0);
            return;
        }
        if (code == LV_EVENT_RELEASED) s_d3_p2_swiping = false;
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_d3_p2_swiping = false;
    }
}

static lv_obj_t *d3_p2_step_btn(lv_obj_t *row, const char *txt, int idx, int dir,
                                const app_ui_theme_t *th)
{
    lv_obj_t *btn = lv_btn_create(row);
    lv_obj_set_size(btn, 46, 46);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, th->bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, th->accent, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, th->separator, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_font(lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(lbl, th->label, 0);
    lv_obj_center(lbl);

    intptr_t packed = (intptr_t)(idx & 0xFF) | (dir > 0 ? 0x100 : 0);
    lv_obj_add_event_cb(btn, on_d3_param_step, LV_EVENT_CLICKED, (void *)packed);
    lv_obj_add_event_cb(btn, on_d3_param_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)packed);
    return btn;
}

static void dice3d_build_p2(lv_obj_t *parent, const app_ui_theme_t *th)
{
    s_d3_p2 = lv_obj_create(parent);
    lv_obj_remove_style_all(s_d3_p2);
    lv_obj_set_size(s_d3_p2, 466, 466);
    lv_obj_set_pos(s_d3_p2, 0, 0);
    lv_obj_set_style_bg_color(s_d3_p2, th->bg, 0);
    lv_obj_set_style_bg_opa(s_d3_p2, LV_OPA_COVER, 0);
    lv_obj_set_scroll_dir(s_d3_p2, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_d3_p2, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(s_d3_p2, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_d3_p2, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(s_d3_p2, 34, 0);
    lv_obj_set_style_pad_bottom(s_d3_p2, 72, 0);
    lv_obj_set_style_pad_row(s_d3_p2, 10, 0);
    lv_obj_add_flag(s_d3_p2, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_d3_p2, on_d3_p2_swipe, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_d3_p2, on_d3_p2_swipe, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_d3_p2, on_d3_p2_swipe, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_d3_p2, on_d3_p2_swipe, LV_EVENT_PRESS_LOST, NULL);

    /* 顶部标题 + 快捷返回胶囊 */
    lv_obj_t *top_back = lv_btn_create(s_d3_p2);
    lv_obj_set_size(top_back, 136, 36);
    lv_obj_set_style_radius(top_back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(top_back, th->surface, 0);
    lv_obj_set_style_bg_opa(top_back, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(top_back, 0, 0);
    lv_obj_set_style_shadow_width(top_back, 0, 0);
    lv_obj_add_event_cb(top_back, on_d3_goto_p1_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tb_lbl = lv_label_create(top_back);
    lv_label_set_text(tb_lbl, "< 返回骰子");
    lv_obj_set_style_text_font(tb_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(tb_lbl, th->accent, 0);
    lv_obj_center(tb_lbl);

    lv_obj_t *hdr = lv_label_create(s_d3_p2);
    lv_label_set_text(hdr, "物理调校");
    lv_obj_set_style_text_font(hdr, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(hdr, th->label, 0);

    lv_obj_t *sub = lv_label_create(s_d3_p2);
    lv_label_set_text(sub, "右滑返回 · 实时生效");
    lv_obj_set_style_text_font(sub, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(sub, th->muted, 0);
    lv_obj_set_style_pad_bottom(sub, 4, 0);

    /* 10 项核心物理参数步进卡 */
    for (int i = 0; i < D3_PARAM_CNT; i++) {
        d3_param_desc_t d = d3_param_desc(i);
        lv_obj_t *row = lv_obj_create(s_d3_p2);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 344, 62);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_bg_color(row, th->surface, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);

        lv_obj_t *nm = lv_label_create(row);
        lv_label_set_text(nm, d.name);
        lv_obj_set_style_text_font(nm, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(nm, th->label, 0);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 4, -10);

        lv_obj_t *vl = lv_label_create(row);
        lv_obj_set_style_text_font(vl, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(vl, th->accent, 0);
        lv_obj_align(vl, LV_ALIGN_LEFT_MID, 4, 12);
        s_d3_val_lbls[i] = vl;
        d3_p2_refresh_val(i);

        lv_obj_t *b_sub = d3_p2_step_btn(row, "-", i, -1, th);
        lv_obj_align(b_sub, LV_ALIGN_RIGHT_MID, -56, 0);
        lv_obj_t *b_add = d3_p2_step_btn(row, "+", i, 1, th);
        lv_obj_align(b_add, LV_ALIGN_RIGHT_MID, -2, 0);
    }

    /* 底部操作双胶囊：恢复默认 + 返回骰子 */
    lv_obj_t *act = lv_obj_create(s_d3_p2);
    lv_obj_remove_style_all(act);
    lv_obj_set_size(act, 300, 56);
    lv_obj_set_style_pad_top(act, 6, 0);
    lv_obj_clear_flag(act, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *rst = lv_btn_create(act);
    lv_obj_set_size(rst, 140, 48);
    lv_obj_align(rst, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(rst, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(rst, th->surface, 0);
    lv_obj_set_style_bg_opa(rst, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(rst, 0, 0);
    lv_obj_set_style_shadow_width(rst, 0, 0);
    lv_obj_add_event_cb(rst, on_d3_param_reset, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = lv_label_create(rst);
    lv_label_set_text(rl, "恢复默认");
    lv_obj_set_style_text_font(rl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(rl, th->label, 0);
    lv_obj_center(rl);

    lv_obj_t *ret = lv_btn_create(act);
    lv_obj_set_size(ret, 140, 48);
    lv_obj_align(ret, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(ret, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ret, th->accent, 0);
    lv_obj_set_style_bg_opa(ret, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ret, 0, 0);
    lv_obj_set_style_shadow_width(ret, 0, 0);
    lv_obj_add_event_cb(ret, on_d3_goto_p1_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(ret);
    lv_label_set_text(bl, "返回骰子");
    lv_obj_set_style_text_font(bl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(bl, th->on_accent, 0);
    lv_obj_center(bl);
}
#endif /* DICE3D_ENABLE_TUNER_PAGE */

static void dice3d_phys_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_d3_canvas) return;
    int64_t us = esp_timer_get_time();
    int64_t elapsed = us - s_d3_last_us;
    s_d3_last_us = us;
#if DICE3D_ENABLE_TUNER_PAGE
    /* 第二页调参期间暂停物理与 IMU 晃动触发，避免调参时在后台误摇 */
    if (s_d3_page != 0) return;
#endif

    uint32_t now = lv_tick_get();
    // 每帧最多追赶四步，避免慢帧放大落地速度或长时间阻塞 LVGL。
    if (elapsed > 4 * D3_STEP_US) elapsed = 4 * D3_STEP_US;
    bool covered = s_d3_covered;
    bool moved = dice3d_apply_live_imu(elapsed * 1e-6f, now);
    if (!covered && s_d3_covered) {
#if DICE3D_ENABLE_TUNER_PAGE
        if (s_d3_p1_dots) lv_obj_add_flag(s_d3_p1_dots, LV_OBJ_FLAG_HIDDEN);
#endif
        d3_conceal();
    }
#if DICE3D_ENABLE_TUNER_PAGE
    else if (covered && !s_d3_covered) {
        if (s_d3_p1_dots) lv_obj_clear_flag(s_d3_p1_dots, LV_OBJ_FLAG_HIDDEN);
    }
#endif
    bool rolling = s_d3_state != D3_IDLE;
    if (rolling) {
        s_d3_pending_us += elapsed;
        while (s_d3_pending_us >= D3_STEP_US) {
            s_d3_pending_us -= D3_STEP_US;
            dice3d_step(now);
            d3_resolve_extent();
        }
    }
    if (!s_d3_covered && (covered || moved || rolling || s_d3_slide_frame)) {
        dice3d_render(moved || s_d3_state != D3_IDLE);
    }
    s_d3_slide_frame = moved;
}

static void on_dice3d_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (code == LV_EVENT_PRESS_LOST || !indev || s_d3_covered
#if DICE3D_ENABLE_TUNER_PAGE
        || s_d3_page != 0
#endif
    ) {
        if (s_d3_touch.active && s_d3_touch.grabbed && s_d3_touch.moved && !s_d3_covered
#if DICE3D_ENABLE_TUNER_PAGE
            && s_d3_page == 0
#endif
        )
            dice3d_render(false);
        s_d3_touch.active = false;
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    uint32_t now = lv_tick_get();
    if (code == LV_EVENT_PRESSED) {
        memset(&s_d3_touch, 0, sizeof(s_d3_touch));
        // 按下时确定手势归属，左侧取消返回也不能触发投掷。
        if (p.x < APP_UI_DICE_BACK_WIDTH) return;
        s_d3_touch.active = true;
        s_d3_touch.start = s_d3_touch.last = p;
        s_d3_touch.start_ms = s_d3_touch.last_ms = now;
        s_d3_touch.px = s_d3_px;
        s_d3_touch.py = s_d3_py;
#if DICE3D_ENABLE_TUNER_PAGE
        /* 右边缘（x >= 400）左滑进入第二页参数调校，与左边缘右滑返回对称无冲突 */
        s_d3_touch.from_right_edge = (p.x >= 400);
        s_d3_touch.grabbed = !s_d3_touch.from_right_edge && s_d3_state == D3_IDLE &&
#else
        s_d3_touch.grabbed = s_d3_state == D3_IDLE &&
#endif
                             fabsf(p.x - (DICE_CANVAS_OX + DICE_CANVAS_SZ / 2 + s_d3_px)) <= 78 &&
                             fabsf(p.y - (D3_GROUND_Y - D3_HALF * D3_SIN + s_d3_py)) <= 78;
        return;
    }
    if (!s_d3_touch.active) return;
    int dx = p.x - s_d3_touch.start.x, dy = p.y - s_d3_touch.start.y;
#if DICE3D_ENABLE_TUNER_PAGE
    if (s_d3_touch.from_right_edge) {
        int ady = dy < 0 ? -dy : dy;
        if (dx <= -42 && ady <= 68) {
            s_d3_touch.active = false;
            dice3d_set_page(1);
            return;
        }
        if (code == LV_EVENT_RELEASED) s_d3_touch.active = false;
        return;
    }
#endif
    int mx = p.x - s_d3_touch.last.x, my = p.y - s_d3_touch.last.y;
    uint32_t ms = now - s_d3_touch.last_ms;
    if (mx || my) {
        // 最近一段速度决定甩出方向，同时记录近期峰值甩速，避免离屏瞬间减速吃掉快划力度。
        float w = ms >= 60 ? 1.0f : 0.55f;
        float scale = 1000.0f / (ms < 10 ? 10 : ms);
        s_d3_touch.vx += (mx * scale - s_d3_touch.vx) * w;
        s_d3_touch.vy += (my * scale - s_d3_touch.vy) * w;
        float cur_spd = hypotf(s_d3_touch.vx, s_d3_touch.vy);
        if (cur_spd >= s_d3_touch.peak_spd) {
            s_d3_touch.peak_spd = cur_spd;
            s_d3_touch.peak_vx = s_d3_touch.vx;
            s_d3_touch.peak_vy = s_d3_touch.vy;
        } else {
            s_d3_touch.peak_spd *= 0.90f;
            s_d3_touch.peak_vx *= 0.90f;
            s_d3_touch.peak_vy *= 0.90f;
        }
        s_d3_touch.last = p;
        s_d3_touch.last_ms = now;
    } else if (ms >= 65) {
        s_d3_touch.vx = s_d3_touch.vy = 0;
        s_d3_touch.peak_vx = s_d3_touch.peak_vy = s_d3_touch.peak_spd = 0;
    }
    if (!s_d3_touch.moved && dx * dx + dy * dy >= 12 * 12) {
        s_d3_touch.moved = true;
        if (s_d3_touch.grabbed) bsp_haptic_play_async(BSP_HAPTIC_TAP);
    }
    if (s_d3_touch.grabbed && s_d3_touch.moved && (mx || my)) {
        float x = s_d3_touch.px + dx, y = s_d3_touch.py + dy;
        float r = hypotf(x, y);
        if (r > DICE_BOWL_R) {
            x *= DICE_BOWL_R / r;
            y *= DICE_BOWL_R / r;
            if (!s_d3_touch.at_rim) dice3d_impact_fx(52, false);
            s_d3_touch.at_rim = true;
        } else if (r < DICE_BOWL_R - 6) {
            s_d3_touch.at_rim = false;
        }
        s_d3_px = x;
        s_d3_py = y;
        if (code == LV_EVENT_PRESSING) dice3d_render(true);
    }
    if (code != LV_EVENT_RELEASED) return;
    s_d3_touch.active = false;
    float end_spd = hypotf(s_d3_touch.vx, s_d3_touch.vy);
    bool use_peak = (s_d3_touch.peak_spd > end_spd);
    float throw_vx = use_peak ? s_d3_touch.peak_vx : s_d3_touch.vx;
    float throw_vy = use_peak ? s_d3_touch.peak_vy : s_d3_touch.vy;
    float speed = use_peak ? s_d3_touch.peak_spd : end_spd;
    if (!s_d3_touch.moved && now - s_d3_touch.start_ms < 450) {
        dice3d_toss(0, 0);
    } else if (s_d3_touch.moved && speed >= 220 && dx * dx + dy * dy >= 22 * 22) {
        /* 放开至 2400 px/s 真实手势速度范围，轻划短滚、猛甩长撞 */
        float scale = d3_min(1.0f, 2400.0f / speed);
        dice3d_toss(throw_vx * scale, throw_vy * scale);
    } else if (s_d3_touch.grabbed && s_d3_touch.moved) {
        dice3d_render(false);
    }
}

static void dice3d_cleanup(void)
{
#if DICE3D_ENABLE_TUNER_PAGE
    d3_cfg_save();
#endif
    if (s_d3_timer) {
        lv_timer_del(s_d3_timer);
        s_d3_timer = NULL;
    }
    // 路由在销毁容器前调用此函数，先解除画布对像素缓冲区的引用。
    if (s_d3_canvas) lv_obj_del(s_d3_canvas);
    heap_caps_free(s_d3_fb);
    heap_caps_free(s_d3_bg);
    heap_caps_free(s_d3_tile);
    s_d3_tile = NULL;
    s_d3_tones = NULL;
    s_d3_fb = s_d3_bg = NULL;
    s_d3_bg_ready = false;
    s_d3_canvas = NULL;
#if DICE3D_ENABLE_TUNER_PAGE
    s_d3_p1_dots = NULL;
    s_d3_p2 = NULL;
    memset(s_d3_val_lbls, 0, sizeof(s_d3_val_lbls));
    s_d3_page = 0;
    s_d3_p2_swiping = false;
#endif
    s_d3_state = D3_IDLE;
    s_d3_prev_valid = false;
    s_d3_imu_init = false;
}

static void dice3d_build(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    d3_cfg_load();
#if DICE3D_ENABLE_TUNER_PAGE
    s_d3_page = 0;
    s_d3_p2_swiping = false;
#endif

    if (!s_d3_fb) {
        s_d3_fb = (uint16_t *)heap_caps_malloc(DICE_CANVAS_SZ * DICE_CANVAS_SZ * sizeof(uint16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_d3_bg) {
        s_d3_bg = (uint16_t *)heap_caps_malloc(DICE_CANVAS_SZ * DICE_CANVAS_SZ * sizeof(uint16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    // 色表和超采样缓存共用一块 PSRAM，避免挤占任务栈所需的片内 RAM。
    s_d3_tile = heap_caps_malloc(4 * D3_TILE * D3_TILE + 4 * sizeof(*s_d3_tones),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_d3_tile) s_d3_tones = (uint16_t (*)[256])(s_d3_tile + 4 * D3_TILE * D3_TILE);
    s_d3_timer = lv_timer_create(dice3d_phys_cb, 16, NULL);
    if (!s_d3_fb || !s_d3_bg || !s_d3_tile || !s_d3_timer) {
        dice3d_cleanup();
        lv_obj_t *msg = lv_label_create(parent);
        lv_obj_set_style_text_font(msg, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(msg, th->label, 0);
        lv_label_set_text(msg, "内存不足，请返回重试");
        lv_obj_center(msg);
        return;
    }
    dice3d_init_bg();

    s_d3_canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(s_d3_canvas, s_d3_fb, DICE_CANVAS_SZ, DICE_CANVAS_SZ, LV_IMG_CF_TRUE_COLOR);
    lv_obj_set_pos(s_d3_canvas, DICE_CANVAS_OX, DICE_CANVAS_OY);
    lv_obj_clear_flag(s_d3_canvas, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Full-screen touch capture supporting tap and directional flick */
    lv_obj_t *hit = lv_obj_create(parent);
    lv_obj_remove_style_all(hit);
    lv_obj_set_size(hit, 466, 466);
    lv_obj_set_pos(hit, 0, 0);
    lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hit, on_dice3d_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(hit, on_dice3d_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(hit, on_dice3d_touch, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(hit, on_dice3d_touch, LV_EVENT_RELEASED, NULL);

#if DICE3D_ENABLE_TUNER_PAGE
    /* 底部极简双页指示胶囊（● ○）：不干扰白瓷画面，点按或右边缘左滑即可进入第二页调参 */
    s_d3_p1_dots = lv_obj_create(parent);
    lv_obj_remove_style_all(s_d3_p1_dots);
    lv_obj_set_size(s_d3_p1_dots, 92, 34);
    lv_obj_set_pos(s_d3_p1_dots, 187, 424);
    lv_obj_add_flag(s_d3_p1_dots, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_d3_p1_dots, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_d3_p1_dots, on_d3_goto_p2_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *pill = lv_obj_create(s_d3_p1_dots);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, 44, 18);
    lv_obj_center(pill);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x232327), 0);
    lv_obj_set_style_bg_opa(pill, 72, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *d1 = lv_obj_create(pill);
    lv_obj_remove_style_all(d1);
    lv_obj_set_size(d1, 6, 6);
    lv_obj_align(d1, LV_ALIGN_CENTER, -7, 0);
    lv_obj_set_style_radius(d1, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d1, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(d1, LV_OPA_90, 0);
    lv_obj_clear_flag(d1, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *d2 = lv_obj_create(pill);
    lv_obj_remove_style_all(d2);
    lv_obj_set_size(d2, 6, 6);
    lv_obj_align(d2, LV_ALIGN_CENTER, 7, 0);
    lv_obj_set_style_radius(d2, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d2, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(d2, LV_OPA_40, 0);
    lv_obj_clear_flag(d2, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 构建第二页物理参数调校容器（初始隐藏，零渲染开销） */
    dice3d_build_p2(parent, th);
#endif

    // 初始姿态平放在地面上，镜头俯角与滚动过程中一致。
    s_d3_state = D3_IDLE;
    s_d3_prev_valid = false;
    s_d3_imu_init = false;
    s_d3_logged_still = false;
    s_d3_logged_motion = false;
    s_d3_px = 0.0f;
    s_d3_py = 0.0f;
    s_d3_pz = 0.0f;
    s_d3_vx = 0.0f;
    s_d3_vy = 0.0f;
    s_d3_vz = 0.0f;
    s_d3_wx = s_d3_wy = s_d3_wz = 0;
    s_d3_rb_pos = (d3_vec3_t){0.0f, 0.0f, 1.0f};
    s_d3_rb_vel = (d3_vec3_t){0.0f, 0.0f, 0.0f};
    s_d3_rb_ang = (d3_vec3_t){0.0f, 0.0f, 0.0f};
    s_d3_imu_acc = (d3_vec3_t){0.0f, 0.0f, 0.0f};
    s_d3_energy_t = 0.0f;
    s_d3_energy_peak = 0.0f;
    s_d3_imu_peak_g = 0.0f;
    s_d3_still_steps = 0;
    s_d3_shaking = s_d3_covered = s_d3_slide_frame = false;
    s_d3_flip_samples = 0;
    s_d3_touch.active = false;
    s_d3_last_us = esp_timer_get_time();
    s_d3_last_fx_ms = s_d3_last_haptic_ms = lv_tick_get() - 100;
    s_d3_face_idx = 0;
    s_d3_q = (d3_quat_t){0.9659258f, 0, 0, 0.2588190f};
    s_d3_gx_lp = s_d3_gy_lp = 0;
    dice3d_render(false);
}
