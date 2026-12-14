/*
 * wx_lunar.c — 农历换算（2026-11-17 用户要求：日期下面显示农历）
 *
 * 表由 Python 的 lunardate 库生成（2023-2050），并用**同一套解码逻辑**
 * 对 2024-01-01 ~ 2050-12-31 逐日比对，误差 0（生成脚本里 verify bad = 0）。
 * 多带 2023 一年，因为 1 月初在春节前，仍属于上一个农历年。
 *
 * 每年一个 uint32 编码：
 *   bit 0-8   春节在当年第几天（1 基）
 *   bit 9-12  闰月号（0 = 无闰月）
 *   bit 13    闰月是否 30 天
 *   bit 14-25 十二个月的大小（1 = 30 天，bit14 对应正月）
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "wx_lunar.h"

#define LUNAR_YEAR_FIRST 2023
#define LUNAR_YEAR_COUNT 28

static const uint32_t kLunarYear[LUNAR_YEAR_COUNT] = {
    0x02B68416, /* 2023: 春节 2023-01-22, 闰2 */
    0x01B48029, /* 2024: 春节 2024-02-10, 闰无 */
    0x01D94C1D, /* 2025: 春节 2025-01-29, 闰6 */
    0x01C94030, /* 2026: 春节 2026-02-17, 闰无 */
    0x0192C025, /* 2027: 春节 2027-02-06, 闰无 */
    0x0195CA1A, /* 2028: 春节 2028-01-26, 闰5 */
    0x032AC02C, /* 2029: 春节 2029-02-13, 闰无 */
    0x01568022, /* 2030: 春节 2030-02-03, 闰无 */
    0x015B8617, /* 2031: 春节 2031-01-23, 闰3 */
    0x02DA402A, /* 2032: 春节 2032-02-11, 闰无 */
    0x03D4961F, /* 2033: 春节 2033-01-31, 闰11 */
    0x02D48032, /* 2034: 春节 2034-02-19, 闰无 */
    0x02C94027, /* 2035: 春节 2035-02-08, 闰无 */
    0x0342EC1C, /* 2036: 春节 2036-01-28, 闰6 */
    0x0292C02E, /* 2037: 春节 2037-02-15, 闰无 */
    0x012AC023, /* 2038: 春节 2038-02-04, 闰无 */
    0x00AECA18, /* 2039: 春节 2039-01-24, 闰5 */
    0x016B402B, /* 2040: 春节 2040-02-12, 闰无 */
    0x02DA8020, /* 2041: 春节 2041-02-01, 闰无 */
    0x036A8416, /* 2042: 春节 2042-01-22, 闰2 */
    0x03648029, /* 2043: 春节 2043-02-10, 闰无 */
    0x03A94E1E, /* 2044: 春节 2044-01-30, 闰7 */
    0x03494030, /* 2045: 春节 2045-02-17, 闰无 */
    0x02954025, /* 2046: 春节 2046-02-06, 闰无 */
    0x02936A1A, /* 2047: 春节 2047-01-26, 闰5 */
    0x012D802D, /* 2048: 春节 2048-02-14, 闰无 */
    0x016D4021, /* 2049: 春节 2049-02-02, 闰无 */
    0x01B4A617, /* 2050: 春节 2050-01-23, 闰3 */
};

static int month_len(uint32_t v, int m, bool leap) {
    if (leap) {
        return ((v >> 13) & 1u) ? 30 : 29;
    }
    return ((v >> (14 + m - 1)) & 1u) ? 30 : 29;
}

static int year_len(uint32_t v) {
    int days = 0;
    for (int m = 1; m <= 12; m++) {
        days += month_len(v, m, false);
    }
    if (((v >> 9) & 0xFu) != 0) {
        days += month_len(v, 0, true);
    }
    return days;
}

bool wx_lunar_from_ts(int64_t now_ts, int* month, int* day, int* lunar_year, bool* leap) {
    time_t t = (time_t)now_ts;
    struct tm* ti = localtime(&t);
    if (ti == NULL) {
        return false;
    }

    const int y = ti->tm_year + 1900;
    const int doy = ti->tm_yday + 1; /* 1 基 */
    int idx = y - LUNAR_YEAR_FIRST;
    if (idx < 0 || idx >= LUNAR_YEAR_COUNT) {
        return false; /* 超出表范围就不显示，别乱算 */
    }

    const int cur_cny = (int)(kLunarYear[idx] & 0x1FFu);
    uint32_t v = kLunarYear[idx];
    int off;

    if (doy < cur_cny) {
        /* 还没到春节 → 属于上一个农历年 */
        if (idx == 0) {
            return false;
        }
        idx--;
        v = kLunarYear[idx];
        off = (year_len(v) - cur_cny + 1) + doy - 1;
    } else {
        off = doy - cur_cny;
    }

    const int leap_mon = (int)((v >> 9) & 0xFu);

    int m = 1;
    while (m <= 12) {
        int len = month_len(v, m, false);
        if (off < len) {
            if (month)
                *month = m;
            if (day)
                *day = off + 1;
            if (leap)
                *leap = false;
            if (lunar_year)
                *lunar_year = LUNAR_YEAR_FIRST + idx;
            return true;
        }
        off -= len;

        if (leap_mon == m) {
            len = month_len(v, 0, true);
            if (off < len) {
                if (month)
                    *month = m;
                if (day)
                    *day = off + 1;
                if (leap)
                    *leap = true;
                if (lunar_year)
                    *lunar_year = LUNAR_YEAR_FIRST + idx;
                return true;
            }
            off -= len;
        }
        m++;
    }
    return false;
}

static const char* const kMonthName[12] = {
    "正月", "二月", "三月", "四月", "五月",   "六月",
    "七月", "八月", "九月", "十月", "十一月", "十二月",
};

static const char* const kDayName[30] = {
    "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十",
};

bool wx_lunar_text(int64_t now_ts, char* buf, int cap) {
    if (buf == NULL || cap <= 0) {
        return false;
    }
    buf[0] = '\0';

    int m = 0, d = 0, ly = 0;
    bool leap = false;
    if (!wx_lunar_from_ts(now_ts, &m, &d, &ly, &leap)) {
        return false;
    }
    snprintf(buf, cap, "%s%s%s", leap ? "闰" : "", kMonthName[m - 1], kDayName[d - 1]);
    return true;
}
