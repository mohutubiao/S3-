#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 农历换算（2023-2050，表由 lunardate 生成并逐日校验，误差 0）。
   month: 1..12；leap=true 表示闰月；lunar_year 是农历年（≠ 公历年）。
   超出表范围或时间未同步时返回 false，调用方保持原显示。 */
bool wx_lunar_from_ts(int64_t now_ts, int* month, int* day, int* lunar_year, bool* leap);

/* 生成「十月初九」/「闰六月初一」这样的短串；失败时写入空串并返回 false。 */
bool wx_lunar_text(int64_t now_ts, char* buf, int cap);

#ifdef __cplusplus
}
#endif
