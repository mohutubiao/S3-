/*
 * wx_scene.h — 三层场景合成引擎（移植自原型 scene.h）
 * 背景画在 RGB565 帧缓冲里，文字由 LVGL label 层叠加。
 *
 * 2026-11-16 移植改动：加 extern "C"。场景引擎是 C 文件，但被 .cc（显示层）
 *    调用；不加包裹会按 C++ 名字修饰去找符号，链接期直接报 undefined。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "wx_gfx.h"
#include "wx_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 底图资产及默认画布尺寸固定为 240x240；输出仅支持
   240x240、320x240、240x320 紧密 RGB565 画布。
   底图按输出宽高采样铺满，山脊/昼夜渐变沿用源图坐标；动态元素位置按
   y*h/240 映射，天体/粒子半径及图标内部像素尺寸保持不变，h=240 视觉不变。
   显示层文字须按输出宽度居中并自行布局；天气图标原点为
   (w/2-34, 140*h/240)，底部衬底从 186*h/240 渐入。 */
#define SCENE_WIDTH 240
#define SCENE_HEIGHT 240

/* 初始化场景引擎（绑定帧缓冲，同尺寸幂等，尺寸变化重建底图缓存）。
   (w,h) 仅允许 (240,240)、(320,240)、(240,320)；buf 至少容纳 w*h 个 color_t。
   无效参数会解绑并释放缓存；分配失败则每帧采样原图，不额外分配。
   调用方须持有 LVGL 锁，并与 scene_deinit/scene_render_bg 串行调用。 */
void scene_init(color_t* buf, int w, int h);

/* 解绑帧缓冲并释放引擎底图缓存（幂等），保留调试覆盖，不释放调用者的 canvas。
   调用方须持有 LVGL 锁，并与 scene_init/scene_render_bg 串行调用。 */
void scene_deinit(void);

/* 渲染一帧背景（不含文字），tick_ms 用于粒子动画 */
void scene_render_bg(uint32_t tick_ms);

/* 供文字层组装信息 */
typedef struct {
    char time_hm[8];     // "19:30"
    char date[24];       // "11月16日 周一"
    char temp[12];       // "15°"
    char feels[16];      // "体感13°"
    char desc[24];       // "晴"
    char range[24];      // "9° ~ 20°"
    char aqi[16];        // "AQI 优"
    const char* season;  // 春/夏/秋/冬
    bool dark_text;      // 文字用深色还是浅色（依背景明暗+昼夜）
} scene_text_t;

void scene_build_text(scene_text_t* out);

/* 2026-11-17 调试接口：强制覆盖 季节/天气/日照/月相，用来预览所有状态。
   参数传 -1 表示该项不覆盖；scene_debug_set(-1,-1,-1,-1) = 全部恢复真实数据。
   只影响背景渲染，不影响顶部文字（文字仍显示真实天气）。 */
void scene_debug_set(int season, int wx, int sun_pct, int moon);

/* 2026-11-17 读回覆盖值（/api/wxstate 用，-1 = 该维度未覆盖）。
   传 NULL 的项不写；返回 true 表示至少有一项在覆盖。 */
bool scene_debug_get(int* season, int* wx, int* sun_pct, int* moon);

/* 2026-11-17 背景该用浅色字(true) 还是深色字(false)。
   判据与 scene_render_bg 完全一致，并**包含调试覆盖** ——
   否则预览里强制「白天」时文字配色仍按真实时间走，白字压在亮底上看不清。 */
bool scene_dark_text(void);

#ifdef __cplusplus
}
#endif
