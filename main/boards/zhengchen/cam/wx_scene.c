/*
 * wx_scene.c — 天气时钟场景引擎 v3（2026-11-17：改为四季插画底图 + 特效叠加）
 *
 * 为什么换方案：240x240 用矩形/圆程序化拼不出水彩层次，颜色修正后仍然"平"。
 * 现在按季节贴一张 240x240 RGB565 插画（春樱/夏麦田/秋枫/冬雪），
 * 再在上面叠动态元素：
 *   · 昼夜光调（sun 因子驱动：夜里压暗+偏蓝，日出日落叠暖橙）
 *   · 天气染色（阴/雨/雷压暗，雪/雾/沙尘染色）
 *   · 天气特效（雨幕+溅点 / 雷闪+分叉闪电 / 三层雪 / 雾带 / 沙尘流线）
 *   · 晴夜星空 + 流星 + 8 档月相（月亮叠在插画天空区）
 *   · 晴天光晕呼吸
 *   · 天气图标（画进帧缓冲）+ 底部信息条
 *
 * 底图存在 flash（.rodata，4 张共 460KB），scene_init 时解码到一张 PSRAM 底图缓冲；
 * 每帧只 memcpy 一次 + 叠加特效。光照/天气变化时才重建底图（避免每帧 5 万次混色）。
 * 文字层不在这里画，由 dafeiyu_display.cc 的 LVGL label 叠加。
 */
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <math.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "wx_gfx.h"
#include "wx_scene.h"
#include "wx_types.h"

/* ── 内置底图（main/CMakeLists.txt 里 target_add_binary_data 嵌入）── */
extern const uint8_t bg_spring_start[] asm("_binary_bg_spring_bin_start");
extern const uint8_t bg_summer_start[] asm("_binary_bg_summer_bin_start");
extern const uint8_t bg_autumn_start[] asm("_binary_bg_autumn_bin_start");
extern const uint8_t bg_winter_start[] asm("_binary_bg_winter_bin_start");

/* ── 版式常量（与 dafeiyu_display.cc 的文字坐标对应）── */
#define SOURCE_SKY_BOTTOM 104
#define SOURCE_GROUND_Y 168
#define SKY_BOTTOM output_y(SOURCE_SKY_BOTTOM) /* 月亮/星星活动区下边界 */
#define GROUND_Y output_y(SOURCE_GROUND_Y)     /* 地面起始（天气溅点用） */

static color_t* s_buf = NULL;  /* LVGL canvas 帧缓冲（显示层提供） */
static color_t* s_base = NULL; /* 调好光的底图（PSRAM） */
static int s_w = 0, s_h = 0;

/* 底图重建判据 */
static int s_base_season = -1;
static int s_base_sun_q = -1;
static int s_base_wx = -1;
static bool s_base_dark = false;

/* 调试覆盖（-1 = 不覆盖） */
static int s_dbg_season = -1;
static int s_dbg_wx = -1;
static int s_dbg_sun = -1;
static int s_dbg_moon = -1;

void scene_debug_set(int season, int wx, int sun_pct, int moon) {
    s_dbg_season = (season >= 0 && season <= 3) ? season : -1;
    s_dbg_wx = (wx >= 0 && wx <= 7) ? wx : -1;
    s_dbg_sun = (sun_pct >= 0 && sun_pct <= 100) ? sun_pct : -1;
    s_dbg_moon = (moon >= 0 && moon <= 7) ? moon : -1;
    ESP_LOGI("scene", "debug: season=%d wx=%d sun=%d moon=%d (-1=不覆盖)", s_dbg_season, s_dbg_wx,
             s_dbg_sun, s_dbg_moon);
}

/* 2026-11-17 读回当前覆盖值（/api/wxstate 用，网页上显示「覆盖中」）。
   传 NULL 的项不写。返回 true = 至少有 1 项在覆盖。 */
bool scene_debug_get(int* season, int* wx, int* sun_pct, int* moon) {
    if (season != NULL)
        *season = s_dbg_season;
    if (wx != NULL)
        *wx = s_dbg_wx;
    if (sun_pct != NULL)
        *sun_pct = s_dbg_sun;
    if (moon != NULL)
        *moon = s_dbg_moon;
    return (s_dbg_season >= 0 || s_dbg_wx >= 0 || s_dbg_sun >= 0 || s_dbg_moon >= 0);
}

/* 2026-11-17 与 scene_render_bg 同一判据（含调试覆盖）：
   true = 背景偏暗，文字要用浅色。 */
bool scene_dark_text(void) {
    time_t now = time(NULL);
    weather_data_t d;
    weather_get(&d);
    float sun = weather_sun_factor((int64_t)now);
    if (s_dbg_sun >= 0)
        sun = (float)s_dbg_sun / 100.0f;
    if (s_dbg_wx >= 0)
        d.category = (wx_category_t)s_dbg_wx;
    return (sun < 0.5f) || d.category == WX_RAIN || d.category == WX_THUNDER;
}

static inline float clamp01f(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

/* 输出坐标映射到固定 240x240 资产；底图与山脊必须用同一采样位置。
   仅在 scene_init 校验尺寸且绑定缓冲后调用，输出范围内的采样不会越界。 */
static inline int source_x(int x) { return x * SCENE_WIDTH / s_w; }
static inline int source_y(int y) { return y * SCENE_HEIGHT / s_h; }

/* 场景位置按输出高度映射，半径、图标内部偏移等像素尺寸保持不变。 */
static inline int output_y(int y) { return y * s_h / SCENE_HEIGHT; }

static const uint8_t* bg_for_season(season_t s) {
    switch (s) {
        case SEASON_SPRING:
            return bg_spring_start;
        case SEASON_SUMMER:
            return bg_summer_start;
        case SEASON_AUTUMN:
            return bg_autumn_start;
        case SEASON_WINTER:
            return bg_winter_start;
        default:
            return bg_spring_start;
    }
}

/* ── 2026-11-17 山脊线（天空下边界）表 ───────────────────────────────
   用户要求夜色调「随着山体画」，不能一刀切在某个 y 上，否则山体和天空之间
   会出现一条明显的断层。这里每季存 30 个采样点（每 8 列一个，值 = 该列山脊 y），
   运行时线性插值成 240 列。
   表是离线从底图检测出来的：3x3 平滑去雪花 → 找每列第一个纵向强梯度（=山脊/树顶）
   → 中值 31 + 均值 11 平滑 → 下限 46（避免个别列被雪花/枝叶拉到太高）。
   边界取的是「原图天空的边缘」：树冠挡住天空的地方，边界就沿树冠轮廓走，
   所以羽化下去只会把树冠/山脊压暗一点，不会横向切出一条直线。
   配合「逐列羽化到山脊」的淡出方式，即使某列有几个像素误差也看不出来。 */
static const uint8_t kSkyline[4][30] = {
    /* spring */ {46, 46, 46, 46, 46, 46, 46, 46, 46, 46, 46, 46, 56, 64, 64,
                  64, 64, 66, 72, 76, 80, 84, 85, 85, 84, 82, 79, 78, 78, 77},
    /* summer */ {46, 46, 46, 46, 46, 46, 46, 46, 46, 51, 51, 48, 46, 46, 46,
                  46, 46, 59, 79, 81, 80, 79, 76, 75, 74, 74, 74, 74, 71, 50},
    /* autumn */ {46, 46, 46, 46, 46, 46, 46, 46, 46, 46, 46, 53, 71, 73, 75,
                  75, 73, 71, 63, 51, 46, 46, 46, 46, 46, 46, 46, 46, 46, 46},
    /* winter */ {60, 59, 60, 60, 62, 65, 68, 71, 73, 76, 80, 84, 85, 85, 84,
                  84, 86, 90, 90, 87, 77, 80, 84, 78, 81, 82, 65, 81, 71, 59},
};

static uint8_t s_skyline[240] = {0}; /* 当前季节插值后的逐列山脊 y */
static int s_skyline_season = -1;

/* 30 点线性插值成 240 列（每季切换时重建一次），再做 25 列横向均值模糊。
   模糊是必须的：表里某一段突然变深（树顶/云边）会让暗区下沿出现「竖着的暗块」，
   模糊后暗区边界变成连续曲线，看起来就是顺着山脊走。 */
static void build_skyline(int season) {
    if (season < 0 || season > 3)
        season = 0;
    const uint8_t* t = kSkyline[season];
    int tmp[240];
    for (int x = 0; x < 240; x++) {
        const int idx = x / 8; /* 0..29 */
        const int frac = x % 8;
        const int a = t[idx];
        const int b = (idx < 29) ? t[idx + 1] : a;
        tmp[x] = a + (b - a) * frac / 8;
    }
    const int hw = 12; /* 窗口 25 列 */
    for (int x = 0; x < 240; x++) {
        int s = 0;
        for (int k = -hw; k <= hw; k++) {
            int xx = x + k;
            if (xx < 0)
                xx = 0;
            if (xx > 239)
                xx = 239;
            s += tmp[xx];
        }
        s_skyline[x] = (uint8_t)(s / (hw * 2 + 1));
    }
    s_skyline_season = season;
}

/* 昼夜 / 天气 / 文字衬底一次性烘进底图
   —— 每帧都算 5.7 万次混色太贵，只在参数变化时重建。 */
static void rebuild_base(season_t season, float sun, float warmf, bool morning, wx_category_t wx,
                         bool dark_text) {
    if (s_base == NULL)
        return;

    const uint16_t* src = (const uint16_t*)bg_for_season(season);
    /* 2026-11-17「重绘天空」第 5 版（用户：天空整个盖住，羽化拉大、多压点山体）：
       山脊以上（y <= sky_y）**满强度 100%** 盖掉原图天空，
       山脊以下再花 SKY_OVER=64px 线性淡出 —— 羽化整段都落在山体上，
       所以既看不到原始天空的亮底，也不会在山和天之间出现跳变。
       白天 sun=1 时 nightf=0，整段跳过。 */
    const float nightf = 1.0f - sun;
    /* 山脊以下继续压暗的深度（=羽化长度），按季节分开：
       春/冬 96 用户已确认；夏/秋 的树冠和远山更高更密，需要压得更深（150）。 */
    static const int kSkyOver[4] = {96, 240, 240, 96}; /* 春 夏 秋 冬 */
    const int SKY_OVER = kSkyOver[(int)season & 3];
    const color_t warm = morning ? gfx_hex(0xFF9E63) : gfx_hex(0xFF7043);
    const color_t sky_top = gfx_hex(0x03050E); /* 天顶：近黑偏蓝 */
    const color_t sky_hor = gfx_hex(0x152744); /* 地平线：深蓝 */
    const int warm_a = (int)(warmf * 72.0f);   /* 晨昏暖色 */

    /* 天气染色 */
    color_t wx_col = 0;
    int wx_a = 0;
    switch (wx) {
        case WX_CLOUDY:
            wx_col = gfx_hex(0x9FB0BD);
            wx_a = 34;
            break;
        case WX_RAIN:
            wx_col = gfx_hex(0x4E5C6A);
            wx_a = 66;
            break;
        case WX_THUNDER:
            wx_col = gfx_hex(0x39424F);
            wx_a = 84;
            break;
        case WX_SNOW:
            wx_col = gfx_hex(0xE8F0F5);
            wx_a = 30;
            break;
        case WX_FOG:
            wx_col = gfx_hex(0xE2E9EE);
            wx_a = 62;
            break;
        case WX_DUST:
            wx_col = gfx_hex(0xC9A268);
            wx_a = 58;
            break;
        default:
            break;
    }

    /* 文字衬底：深色字压白、浅色字压黑，保证 48 号时间在插画上不糊 */
    const color_t veil = dark_text ? gfx_hex(0x05080E) : gfx_hex(0xFFFFFF);
    const int veil_a = dark_text ? 18 : 14;

    if (s_skyline_season != (int)season) {
        build_skyline((int)season);
    }

    for (int x = 0; x < s_w; x++) {
        const int sx = source_x(x);
        const int sky_y = s_skyline[sx];  /* 该源列山脊；以上是天空 */
        const int end = sky_y + SKY_OVER; /* 羽化终点：山体内部 */
        for (int y = 0; y < s_h; y++) {
            const int idx = y * s_w + x;
            const int sy = source_y(y);
            color_t c = src[sy * SCENE_WIDTH + sx];
            if (nightf > 0.001f && sy < end) {
                /* 山脊以上 100% 盖掉原天空；山脊以下按源图高度线性淡出 */
                int a;
                if (sy <= sky_y) {
                    a = (int)(nightf * 255.0f);
                } else {
                    a = (int)(nightf * 255.0f * (end - sy) / SKY_OVER);
                }
                if (a > 0) {
                    /* 天空色按高度渐变：天顶近黑 → 山脊处深蓝（压进山体的部分用同一色） */
                    int t = (sky_y > 1) ? (sy * 255 / sky_y) : 255;
                    if (t > 255)
                        t = 255;
                    const color_t nc = gfx_mix(sky_top, sky_hor, t);
                    c = gfx_mix(c, nc, a);
                }
            }
            if (warm_a > 0)
                c = gfx_mix(c, warm, warm_a);
            if (wx_a > 0)
                c = gfx_mix(c, wx_col, wx_a);
            if (veil_a > 0)
                c = gfx_mix(c, veil, veil_a);
            s_base[idx] = c;
        }
    }

    s_base_season = (int)season;
    s_base_sun_q = (int)(sun * 16.0f + 0.5f);
    s_base_wx = (int)wx;
    s_base_dark = dark_text;
}

/* ---------- 太阳（A：本体沿弧线，日出日落压到地平线）---------- */
static void arc_sun(float p, int* x, int* y) {
    *x = 22 + (int)(p * (s_w - 44));
    *y = output_y(96 - (int)(sinf(p * 3.14159265f) * 70.0f));
}

static void draw_sun(int x, int y, float vis, uint32_t tick) {
    if (vis <= 0.02f)
        return;

    /* 视效阈值保持在源图坐标，竖屏拉高不会额外压暗或染红太阳。 */
    const int sy = source_y(y);
    /* 贴地时被山挡掉一截，同时也减轻"太阳浮在山前"的穿帮 */
    if (sy > 80)
        vis *= 0.65f;

    /* 轻微呼吸，保留原来晴天光晕的"活"感 */
    vis *= 0.92f + 0.08f * (0.5f + 0.5f * sinf(tick / 1000.0f * 0.7f));

    /* 日盘要"实"、光晕要"淡"：光晕太强会在插画天空上糊成一团白雾 */
    color_t halo = gfx_hex(0xFFEF9F);
    color_t core = gfx_hex(0xFFDF6E);
    if (sy > 78) {
        /* 贴近地平线时偏橙红，像朝阳/夕阳 */
        core = gfx_mix(core, gfx_hex(0xFF8F32), (sy - 78) * 255 / 20);
        halo = gfx_mix(halo, gfx_hex(0xFFA85A), (sy - 78) * 255 / 24);
    }

    gfx_radial_glow(x, y, 42, halo, (int)(30.0f * vis));
    gfx_radial_glow(x, y, 26, halo, (int)(54.0f * vis));
    gfx_radial_glow(x, y, 15, gfx_hex(0xFFF6D0), (int)(86.0f * vis));
    gfx_fill_circle(x, y, 7 + (int)(3.0f * vis), core);
}

/* ---------- 云影（B：多云/阴的柔和暗带横向扫过）---------- */
static void soft_band(int x, int y, int w, int h, color_t c, int a) {
    for (int s = 0; s < 5; s++) {
        const int inset = s * 3;
        if (w - inset * 2 <= 0 || h - inset * 2 <= 0)
            break;
        gfx_fill_rect_alpha(x + inset, y + inset, w - inset * 2, h - inset * 2, c,
                            (s == 0) ? a : (a * 3) / 5);
    }
}

static void cloud_shadows(uint32_t tick, float sun) {
    if (sun < 0.35f)
        return; /* 夜里不画 */
    const float t = tick / 1000.0f;
    for (int i = 0; i < 2; i++) {
        const int w = 120 + i * 44;
        const int x = (i * 150 + (int)(t * (6.0f + i * 3.0f))) % (s_w + w) - w;
        const int y = output_y(58 + i * 24);
        soft_band(x, y, w, 24, gfx_hex(0x16202C), 6);
    }
}

/* ---------- 天气特效（叠在底图上）---------- */
static void fx_rain(uint32_t tick, bool heavy) {
    const float t = tick / 1000.0f;
    const color_t near_c = gfx_hex(0xE4F0F8);
    const color_t far_c = gfx_hex(0xA9C0D2);
    const int n = heavy ? 88 : 56;

    for (int i = 0; i < n; i++) {
        const int x = (i * 41 + (int)(t * 240.0f)) % s_w;
        const int y = output_y((i * 67 + (int)(t * 520.0f)) % (SOURCE_GROUND_Y + 8));
        gfx_line(x, y, x - 2, y + 6 + (i % 4) * 3, (i & 1) ? near_c : far_c);
    }
    for (int i = 0; i < 16; i++) {
        const int x = (i * 37 + (int)(t * 80.0f)) % s_w;
        const int y = output_y(SOURCE_GROUND_Y - 1 + ((int)(t * 40.0f) + i * 13) % 10);
        gfx_pixel(x, y, gfx_mix(far_c, gfx_hex(0xFFFFFF), 120));
    }
}

static void fx_thunder(uint32_t tick) {
    const uint32_t cyc = tick % 5200;
    if (cyc >= 80)
        return;
    gfx_fill_rect_alpha(0, 0, s_w, GROUND_Y, gfx_hex(0xFFFFFF), (cyc < 26) ? 120 : 72);

    const int bx = 56 + (int)((tick / 5200) % 3) * 62;
    const color_t bolt = gfx_hex(0xFFF6C8);
    gfx_line(bx, output_y(22), bx - 6, output_y(50), bolt);
    gfx_line(bx - 6, output_y(50), bx + 2, output_y(54), bolt);
    gfx_line(bx + 2, output_y(54), bx - 8, output_y(82), bolt);
    gfx_line(bx - 8, output_y(82), bx - 2, output_y(88), gfx_hex(0xFFFFE5));
}

static void fx_snow(uint32_t tick) {
    const float t = tick / 1000.0f;
    for (int i = 0; i < 52; i++) {
        const int tier = i % 3;
        const int speed = (tier == 0) ? 14 : ((tier == 1) ? 24 : 36);
        const int x = (i * 47 + (int)(8.0f * sinf(t * 0.7f + i))) % s_w;
        const int y = output_y((i * 29 + (int)(t * speed + i * 7)) % SOURCE_GROUND_Y);
        gfx_fill_circle(x, y, (tier == 0) ? 2 : 1, gfx_hex(0xFFFFFF));
    }
}

static void fx_fog(uint32_t tick) {
    const float t = tick / 1000.0f;
    for (int k = 0; k < 5; k++) {
        const int by = output_y(124 + k * 14);
        const int w = 190 + k * 10;
        const int bx = (k * 60 + (int)(t * (10.0f + k * 4.0f))) % (s_w + w) - w;
        gfx_fill_rect_alpha(bx, by, w, 9, gfx_hex(0xEBF0F3), 40);
    }
}

static void fx_dust(uint32_t tick) {
    const float t = tick / 1000.0f;
    gfx_fill_rect_alpha(0, 0, s_w, GROUND_Y, gfx_hex(0xC9A268), 52);
    for (int i = 0; i < 44; i++) {
        const int x = (i * 31 + (int)(t * 120.0f)) % s_w;
        const int y = output_y((i * 47) % SOURCE_GROUND_Y);
        gfx_pixel(x, y, gfx_hex(0xA98550));
        if ((i & 3) == 0)
            gfx_pixel(x + 1, y, gfx_hex(0xC4A268));
    }
}

/* 2026-11-17 天体必须留在天空里：钳到所在列山脊上方 16px。
   用户反馈太阳/月亮跑到山体前面去了（弧线是按固定 y 算的，不管山有多高）。 */
static int sky_clamp_y(int x, int y) {
    if (s_skyline_season < 0 || x < 0 || x >= s_w)
        return y;
    const int lim = output_y(s_skyline[source_x(x)]) - 16;
    return (y < lim) ? y : lim;
}

/* ---------- 星空 / 月相（夜）---------- */
static void draw_stars(uint32_t tick, float vis) {
    if (vis <= 0.04f)
        return;
    const float t = tick / 1000.0f;
    for (int i = 0; i < 12; i++) {
        const int sx = (i * 79 + 23) % s_w;
        const int sy = output_y((i * 37 + 7) % SOURCE_SKY_BOTTOM);
        const int tw = (int)((200.0f + 55.0f * sinf(t * 0.9f + i * 1.7f)) * vis);
        if (tw <= 6)
            continue;
        const color_t c = gfx_mix(0, gfx_hex(0xFFFFFF), tw > 255 ? 255 : tw);
        gfx_pixel(sx, sy, c);
        gfx_pixel(sx + 1, sy, c);
        gfx_pixel(sx, sy + 1, c);
    }
    for (int i = 0; i < 40; i++) {
        const int sx = (i * 53 + 11) % s_w;
        const int sy = output_y((i * 29 + 3) % SOURCE_SKY_BOTTOM);
        const int tw = (int)((90.0f + 110.0f * sinf(t * 1.7f + i * 2.3f)) * vis);
        if (tw <= 5)
            continue;
        gfx_pixel(sx, sy, gfx_mix(0, gfx_hex(0xE8F0FF), tw > 255 ? 255 : tw));
    }
}

static void draw_shooting_star(uint32_t tick, float vis) {
    if (vis <= 0.15f)
        return;
    const uint32_t cyc = tick % 7000;
    if (cyc > 520)
        return;
    const float p = cyc / 520.0f;
    const int x = (30 + (int)(p * 130)) * s_w / SCENE_WIDTH;
    const int y = output_y(14 + (int)(p * 34));
    for (int i = 0; i < 14; i++) {
        const int a = (int)(220.0f * (1.0f - i / 14.0f) * vis);
        gfx_pixel(x - i * 2, y - i, gfx_mix(0, gfx_hex(0xFFFFFF), a));
    }
}

/* 亮面判定：在月盘内、且不在「暗盘」内。o=0 表示整盘都亮（满月）。 */
static bool moon_lit(int dx, int dy, int r, int o, int dir) {
    if (dx * dx + dy * dy > r * r)
        return false;
    if (o > 0) {
        const int ddx = dx + dir * o; /* 暗盘中心在 -dir*o */
        if (ddx * ddx + dy * dy <= r * r)
            return false;
    }
    return true;
}

static void draw_moon(int x, int y, int phase, float vis) {
    if (vis <= 0.02f)
        return;
    if (phase == MOON_NEW)
        return; /* 新月：不可见 */
    const int r = 10;
    const int k = (int)(vis * 255.0f);
    const color_t lit = gfx_mix(0, gfx_hex(0xFBF8E6), k);
    const color_t maria = gfx_mix(0, gfx_hex(0xC9C7B4), k);

    int o = 0, dir = 1;
    switch (phase) {
        case MOON_WAX_CRESCENT:
            o = 4;
            dir = 1;
            break;
        case MOON_FIRST_Q:
            o = 10;
            dir = 1;
            break;
        case MOON_WAX_GIBBOUS:
            o = 16;
            dir = 1;
            break;
        case MOON_WAN_GIBBOUS:
            o = 16;
            dir = -1;
            break;
        case MOON_LAST_Q:
            o = 10;
            dir = -1;
            break;
        case MOON_WAN_CRESCENT:
            o = 4;
            dir = -1;
            break;
        default:
            o = 0;
            break; /* 满月 */
    }

    /* 辉光在月盘后面（先画） */
    gfx_radial_glow(x, y, 20, gfx_mix(0, gfx_hex(0xF5F8FF), k), (int)(70.0f * vis));

    /* 2026-11-17 用户要求：不要用遮挡盘盖，直接按形状画亮面像素。
       落在暗盘范围的像素直接跳过 —— 背景像素一个都不动，
       所以轮廓就是真实的月牙/半月，不会出现「一个圆形深盘」。 */
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (!moon_lit(dx, dy, r, o, dir))
                continue;
            gfx_pixel(x + dx, y + dy, lit);
        }
    }
    /* 月海（环形山）：只落在亮面上，否则暗面会留灰点 */
    static const int cr[3][3] = {{-3, -3, 3}, {4, 2, 2}, {-1, 5, 2}};
    for (int i = 0; i < 3; i++) {
        const int ccx = cr[i][0], ccy = cr[i][1], crr = cr[i][2];
        for (int dy = -crr; dy <= crr; dy++) {
            for (int dx = -crr; dx <= crr; dx++) {
                if (dx * dx + dy * dy > crr * crr)
                    continue;
                if (!moon_lit(ccx + dx, ccy + dy, r, o, dir))
                    continue;
                gfx_pixel(x + ccx + dx, y + ccy + dy, maria);
            }
        }
    }
}

/* ---------- 天气图标（24x24，画进帧缓冲）----------
   插画底图细节多，图标带一圈极淡的暗边，保证在草地/雪地上都能看清。 */
static void draw_weather_icon(int x0, int y0, wx_category_t c, bool dark) {
    const color_t ink = gfx_hex(dark ? 0xF4F8FC : 0x1C2A38);
    const color_t drop = gfx_hex(dark ? 0xC2D0DC : 0x4A5B6A);
    const int cx = x0 + 12, cy = y0 + 11;

    /* 2026-11-17 用户反馈「霾左边的图标后面有方形浅灰透明背景」：
       原来这里铺了一层 26% 黑的 30x28 底衬，在白天空/雪地上看起来就是个
       方块。底衬删掉，靠 ink 深浅色本身保证对比度。 */

    if (c == WX_CLEAR) {
        for (int i = 0; i < 8; i++) {
            const float a = i * 3.14159265f / 4.0f;
            gfx_line(cx + (int)(cosf(a) * 7.0f), cy + (int)(sinf(a) * 7.0f),
                     cx + (int)(cosf(a) * 10.0f), cy + (int)(sinf(a) * 10.0f), ink);
        }
        gfx_fill_circle(cx, cy, 5, gfx_hex(dark ? 0xF4F7FB : 0xFFC93C));
        return;
    }

    const color_t cl = (c == WX_CLOUDY) ? gfx_hex(0xFFFFFF) : gfx_hex(0xE2EAF0);
    gfx_fill_circle(x0 + 7, y0 + 12, 5, cl);
    gfx_fill_circle(x0 + 13, y0 + 10, 7, cl);
    gfx_fill_circle(x0 + 20, y0 + 13, 5, cl);
    gfx_fill_rect(x0 + 3, y0 + 12, 18, 4, cl);

    switch (c) {
        case WX_RAIN:
            for (int i = -1; i <= 1; i++)
                gfx_line(cx + i * 5 - 1, y0 + 19, cx + i * 5 - 3, y0 + 24, drop);
            break;
        case WX_THUNDER: {
            const color_t bolt = gfx_hex(0xFFD166);
            gfx_line(cx + 1, y0 + 18, cx - 2, y0 + 22, bolt);
            gfx_line(cx - 2, y0 + 22, cx + 1, y0 + 22, bolt);
            gfx_line(cx + 1, y0 + 22, cx - 1, y0 + 24, bolt);
            break;
        }
        case WX_SNOW:
            for (int i = -1; i <= 1; i++)
                gfx_fill_circle(cx + i * 5, y0 + 22, 1, gfx_hex(0xEAF2F7));
            break;
        case WX_FOG:
            for (int i = 0; i < 3; i++)
                gfx_line(x0 + 4, y0 + 19 + i * 2, x0 + 22, y0 + 19 + i * 2, drop);
            break;
        case WX_DUST:
            for (int i = 0; i < 6; i++)
                gfx_pixel(x0 + 4 + i * 3, y0 + 21 + (i % 2), gfx_hex(0x96733C));
            break;
        default:
            break;
    }
}

/* ---------- 对外：初始化与渲染 ---------- */
void scene_init(color_t* buf, int w, int h) {
    const bool supported =
        ((w == SCENE_WIDTH || w == 320) && h == SCENE_HEIGHT) || (w == SCENE_WIDTH && h == 320);
    if (buf == NULL || !supported) {
        scene_deinit();
        ESP_LOGW("scene", "canvas must be 240x240, 320x240 or 240x320 RGB565, got %dx%d", w, h);
        return;
    }
    if (w != s_w || h != s_h)
        scene_deinit();
    s_buf = buf;
    s_w = w;
    s_h = h;
    gfx_set_buffer(buf, w, h);

    /* 底图缓冲按输出尺寸放 PSRAM；失败就退化成每帧采样原图，不再分配。 */
    if (s_base == NULL) {
        s_base = (color_t*)heap_caps_malloc((size_t)s_w * s_h * sizeof(color_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_base == NULL) {
            ESP_LOGW("scene", "底图缓冲分配失败，退化为无调色直贴");
        } else {
            s_base_season = -1; /* 强制首帧重建 */
        }
    }
}

void scene_deinit(void) {
    s_buf = NULL;
    s_w = 0;
    s_h = 0;
    gfx_set_buffer(NULL, 0, 0);

    heap_caps_free(s_base);
    s_base = NULL;
    s_base_season = -1;
    s_base_sun_q = -1;
    s_base_wx = -1;
    s_base_dark = false;
    s_skyline_season = -1;
}

void scene_render_bg(uint32_t tick_ms) {
    if (s_buf == NULL)
        return;

    time_t now = time(NULL);
    weather_data_t d;
    weather_get(&d);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    const int64_t now_ts = (int64_t)now;

    season_t season = weather_season_ts(now_ts);
    float sun = weather_sun_factor(now_ts);

    /* 调试覆盖（/api/wxdebug）：只改背景用的量，顶部文字仍是真实数据 */
    if (s_dbg_season >= 0)
        season = (season_t)s_dbg_season;
    if (s_dbg_sun >= 0)
        sun = (float)s_dbg_sun / 100.0f;
    if (s_dbg_wx >= 0)
        d.category = (wx_category_t)s_dbg_wx;
    if (s_dbg_moon >= 0)
        d.moon = s_dbg_moon;

    const bool morning = (d.sunrise > 0 && d.sunset > d.sunrise)
                             ? (now_ts < (d.sunrise + d.sunset) / 2)
                             : (tm_now.tm_hour < 12);
    const float warmf = 1.0f - fabsf(sun * 2.0f - 1.0f);

    /* 山脊线必须先就位：下面太阳/月亮要按它钳位 */
    if (s_skyline_season != (int)season) {
        build_skyline((int)season);
    }

    /* 文字用深色还是浅色：和 season_colors 时代同一判据 */
    const bool dark_text = (sun < 0.5f) || d.category == WX_RAIN || d.category == WX_THUNDER;

    /* 底图：参数变了才重建（季节/日照/天气/文字色） */
    const int sun_q = (int)(sun * 16.0f + 0.5f);
    if (s_base != NULL && (s_base_season != (int)season || s_base_sun_q != sun_q ||
                           s_base_wx != (int)d.category || s_base_dark != dark_text)) {
        rebuild_base(season, sun, warmf, morning, d.category, dark_text);
    }

    if (s_base != NULL) {
        memcpy(s_buf, s_base, (size_t)s_w * s_h * sizeof(color_t));
    } else {
        /* 兜底：按输出宽高采样原图，源行步长始终是 240，不做调色。 */
        const color_t* raw = (const color_t*)bg_for_season(season);
        for (int y = 0; y < s_h; y++) {
            const int sy = source_y(y);
            for (int x = 0; x < s_w; x++)
                s_buf[y * s_w + x] = raw[sy * SCENE_WIDTH + source_x(x)];
        }
    }

    /* 动态层 */
    const float star_v = clamp01f(1.0f - sun * 2.0f);

    /* B：多云/阴有柔和云影扫过（压在山坡与地面上，不碰天空） */
    if (d.category == WX_CLOUDY) {
        cloud_shadows(tick_ms, sun);
    }

    /* A：太阳本体沿弧线；多云时被云挡，亮度打对折 */
    if (d.category == WX_CLEAR || d.category == WX_CLOUDY) {
        float sun_v = clamp01f((sun - 0.25f) / 0.45f);
        if (d.category == WX_CLOUDY)
            sun_v *= 0.55f;
        if (sun_v > 0.02f) {
            int sx, sy;
            arc_sun(weather_sun_progress(now_ts), &sx, &sy);
            sy = sky_clamp_y(sx, sy);
            draw_sun(sx, sy, sun_v, tick_ms);
        }
    }

    if (star_v > 0.02f) {
        draw_stars(tick_ms, star_v);
        /* 月相：按真实时刻在天空区走一条浅弧（18:00 → 次日 06:00） */
        const int hour = tm_now.tm_hour;
        const float p = clamp01f((hour >= 18) ? (hour - 18) / 12.0f : (hour + 6) / 12.0f);
        int mx = 34 + (int)(p * (s_w - 72));
        int my = output_y(66 - (int)(sinf(p * 3.14159265f) * 34.0f));
        /* 2026-11-17：月亮同样不能压在山体上，钳到该列山脊上方 */
        my = sky_clamp_y(mx, my);
        draw_moon(mx, my, d.moon, star_v);
    }
    draw_shooting_star(tick_ms, star_v);

    switch (d.category) {
        case WX_RAIN:
            fx_rain(tick_ms, false);
            break;
        case WX_THUNDER:
            fx_rain(tick_ms, true);
            fx_thunder(tick_ms);
            break;
        case WX_SNOW:
            fx_snow(tick_ms);
            break;
        case WX_FOG:
            fx_fog(tick_ms);
            break;
        case WX_DUST:
            fx_dust(tick_ms);
            break;
        default:
            break;
    }

    draw_weather_icon(s_w / 2 - 34, output_y(140), d.category, dark_text);

    /* 底部信息衬底：原来从 y=186 一刀切，正好横穿「体感」文字的下半截，
       看着像一条灰带。改成纵向渐入（顶部 alpha≈0 → 底部 110/120），没有硬边。 */
    const color_t veil = dark_text ? gfx_hex(0x0A121E) : gfx_hex(0xFFFFFF);
    const int veil_max = dark_text ? 110 : 120;
    const int veil_y = output_y(186);
    const int veil_h = s_h - veil_y;
    for (int y = veil_y; y < s_h; y++) {
        const int a = (y - veil_y) * veil_max / (veil_h > 0 ? veil_h : 1);
        gfx_fill_rect_alpha(0, y, s_w, 1, veil, a);
    }
}

/* ---------- 文字层数据组装 ---------- */
void scene_build_text(scene_text_t* out) {
    if (!out)
        return;
    time_t now = time(NULL);
    struct tm* tm = localtime(&now);
    weather_data_t d;
    weather_get(&d);
    season_t season = weather_season_ts((int64_t)now);

    snprintf(out->time_hm, sizeof(out->time_hm), "%02d:%02d", tm->tm_hour, tm->tm_min);
    const char* wk[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    snprintf(out->date, sizeof(out->date), "%d月%d日 %s", tm->tm_mon + 1, tm->tm_mday,
             wk[tm->tm_wday]);
    snprintf(out->temp, sizeof(out->temp), "%d°", (int)d.temp);
    snprintf(out->feels, sizeof(out->feels), "体感%d°", (int)d.feels_like);
    snprintf(out->desc, sizeof(out->desc), "%s", d.text[0] ? d.text : "--");
    snprintf(out->range, sizeof(out->range), "%d° ~ %d°", (int)d.temp_min, (int)d.temp_max);
    snprintf(out->aqi, sizeof(out->aqi), "AQI %.8s", d.aqi_category[0] ? d.aqi_category : "--");
    const char* sn[] = {"春", "夏", "秋", "冬"};
    out->season = sn[season];
    out->dark_text = (weather_sun_factor((int64_t)now) < 0.5f) || d.category == WX_RAIN ||
                     d.category == WX_THUNDER;
}
