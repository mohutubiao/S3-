#include "ws2812_led.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "orb_audio.h"   // orb_peek_audio_global：律动效果从这取实时电平

#define TAG "Ws2812Led"

static Ws2812Led* s_instance = nullptr;
void SetWs2812Instance(Ws2812Led* led) { s_instance = led; }
Ws2812Led* Ws2812Instance() { return s_instance; }

namespace {

struct NamedColor {
    const char* name;
    uint8_t r, g, b;
};
/* 英文名给大模型用（它更倾向回英文），中文名给语音留余地 */
const NamedColor kColors[] = {
    {"red",    255,   0,   0}, {"green",   0, 255,   0}, {"blue",    0,  80, 255},
    {"white",  255, 255, 255}, {"yellow", 255, 200,   0}, {"purple", 128,   0, 255},
    {"pink",   255,  80, 190}, {"orange", 255, 120,   0}, {"cyan",    0, 220, 255},
    {"gold",   255, 190,  60},
    {"红",     255,   0,   0}, {"绿",       0, 255,   0}, {"蓝",      0,  80, 255},
    {"白",     255, 255, 255}, {"黄",     255, 200,   0}, {"紫",    128,   0, 255},
    {"粉",     255,  80, 190}, {"橙",     255, 120,   0},
};

bool ParseColor(std::string c, uint8_t* r, uint8_t* g, uint8_t* b) {
    if (c.empty()) {
        return false;
    }
    /* 统一小写再比较（模型可能回 "Red"） */
    for (auto& ch : c) {
        ch = (char)tolower((unsigned char)ch);
    }
    for (const auto& nc : kColors) {
        if (c == nc.name) {
            *r = nc.r; *g = nc.g; *b = nc.b;
            return true;
        }
    }
    if (c[0] == '#') {
        c = c.substr(1);
    }
    if (c.size() == 6 && strspn(c.c_str(), "0123456789abcdef") == 6) {
        unsigned v = 0;
        sscanf(c.c_str(), "%x", &v);
        *r = (uint8_t)(v >> 16);
        *g = (uint8_t)(v >> 8);
        *b = (uint8_t)v;
        return true;
    }
    return false;
}

/** HSV(h: 0-359, s/v: 0-1) -> RGB，彩虹效果用 */
void HsvToRgb(int h, float s, float v, uint8_t* r, uint8_t* g, uint8_t* b) {
    float f = (h % 60) / 60.0f;
    float p = v * (1 - s);
    float q = v * (1 - f * s);
    float t = v * (1 - (1 - f) * s);
    float rf = 0, gf = 0, bf = 0;
    switch ((h / 60) % 6) {
        case 0: rf = v; gf = t; bf = p; break;
        case 1: rf = q; gf = v; bf = p; break;
        case 2: rf = p; gf = v; bf = t; break;
        case 3: rf = p; gf = q; bf = v; break;
        case 4: rf = t; gf = p; bf = v; break;
        case 5: rf = v; gf = p; bf = q; break;
    }
    *r = (uint8_t)(rf * 255);
    *g = (uint8_t)(gf * 255);
    *b = (uint8_t)(bf * 255);
}

}  // namespace

Ws2812Led::Ws2812Led(gpio_num_t gpio, int count) : count_(count), gpio_(gpio) {
    /* 配置抄自 main/led/circular_strip.cc —— 同一颗 WS2812，
       GRB 分量序 + 10MHz RMT，这套参数是验证过能点亮的。 */
    led_strip_config_t cfg = {};
    cfg.strip_gpio_num = gpio;
    cfg.max_leds = count_;
    cfg.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    cfg.led_model = LED_MODEL_WS2812;

    led_strip_rmt_config_t rmt = {};
    rmt.resolution_hz = 10 * 1000 * 1000;

    output_error_ = led_strip_new_rmt_device(&cfg, &rmt, &strip_);
    if (output_error_ != ESP_OK) {
        ESP_LOGE(TAG, "WS2812 初始化失败 (gpio=%d): %s", (int)gpio, esp_err_to_name(output_error_));
        strip_ = nullptr;
        return;
    }
    output_error_ = led_strip_clear(strip_);
    ESP_LOGI(TAG, "WS2812: gpio=%d, %d 颗, 初始清灯=%s", (int)gpio, count_,
             esp_err_to_name(output_error_));
    gpio_dump_io_configuration(stdout, 1ULL << gpio_);
}

Ws2812Led::~Ws2812Led() {
    if (task_ != nullptr) {
        vTaskDelete(task_);
        task_ = nullptr;
    }
    orb_audio_set_consumer_enabled(ORB_AUDIO_CONSUMER_LED, 0);
    if (strip_ != nullptr) {
        led_strip_del(strip_);
    }
}

bool Ws2812Led::ShowScaled_(uint8_t r, uint8_t g, uint8_t b, float factor) {
    if (strip_ == nullptr) {
        return false;
    }
    /* 亮度用平方（gamma≈2）：人眼对低亮度变化更敏感，
       线性缩放在 10% 以下几乎看不出差别。 */
    int lvl = (int)(level_ * factor);
    if (lvl > 100)
        lvl = 100;
    if (lvl < 0)
        lvl = 0;
    auto scale = [lvl](uint8_t c) -> uint32_t {
        uint32_t v = (uint32_t)c * lvl / 100;
        return (v * v) / 255;
    };
    esp_err_t err = ESP_OK;
    for (int i = 0; i < count_; i++) {
        err = led_strip_set_pixel(strip_, i, scale(r), scale(g), scale(b));
        if (err != ESP_OK) {
            break;
        }
    }
    if (err == ESP_OK) {
        err = led_strip_refresh(strip_);
    }
    if (err != ESP_OK && err != output_error_) {
        ESP_LOGE(TAG, "GPIO%d 彩灯输出失败: %s", (int)gpio_, esp_err_to_name(err));
    }
    output_error_ = err;
    return err == ESP_OK;
}

/* 2026-11-20 懒创建效果任务：Set() 与 SetDanceMode() 共用。
   Why：原来只有 Set() 建任务；用户只勾了"彩灯律动"（/api/config?dance=1
   或开机恢复 NVS）而没 Set 过灯时 task_ 恒为 nullptr，EffectTask_ 不跑，
   灯停在初始化后的全黑 —— 表现为"律动开关打开了但灯根本不亮"。 */
void Ws2812Led::EnsureTask_() {
    if (task_ != nullptr || strip_ == nullptr || strcmp(effect_, "on") == 0 ||
        strcmp(effect_, "off") == 0) {
        return;
    }
    if (xTaskCreate(EffectTask_, "ws2812_fx", 3072, this, 3, &task_) != pdPASS) {
        ESP_LOGE(TAG, "效果任务创建失败");
        task_ = nullptr;
    }
}

bool Ws2812Led::Set(const std::string& color, int level, const std::string& effect) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (strip_ == nullptr) {
        ESP_LOGE(TAG, "彩灯驱动未初始化: %s", esp_err_to_name(output_error_));
        return false;
    }
    /* 1. 颜色：空串 = 保持当前色（网页可以只调亮度） */
    if (!color.empty()) {
        uint8_t r, g, b;
        if (!ParseColor(color, &r, &g, &b)) {
            ESP_LOGW(TAG, "不认识的颜色: %s", color.c_str());
            return false;
        }
        r_ = r; g_ = g; b_ = b;
    }

    /* 2. 亮度 */
    if (level >= 0 && level <= 100) {
        level_ = level;
    }

    /* 3. 效果（中英文都认） */
    std::string e = effect;
    for (auto& ch : e) {
        ch = (char)tolower((unsigned char)ch);
    }
    if (e == "开") e = "on";
    else if (e == "关" || e == "close") e = "off";
    else if (e == "呼吸") e = "breathe";
    else if (e == "闪烁") e = "blink";
    else if (e == "彩虹") e = "rainbow";
    else if (e == "律动" || e == "音乐") e = "music";
    if (e != "on" && e != "off" && e != "breathe" && e != "blink" &&
        e != "rainbow" && e != "music") {
        ESP_LOGW(TAG, "不认识的效果: %s", effect.c_str());
        return false;
    }
    strncpy(effect_, e.c_str(), sizeof(effect_) - 1);
    effect_[sizeof(effect_) - 1] = '\0';
    if (e == "off") {
        // 明确关灯同时结束律动，后续退出律动不能恢复关灯前的效果。
        dance_mode_ = false;
        strcpy(dance_prev_effect_, "off");
    }

    /* 动态效果才懒创建任务；静态效果在锁内立即输出一次。 */
    EnsureTask_();
    orb_audio_set_consumer_enabled(ORB_AUDIO_CONSUMER_LED, task_ != nullptr && strip_ != nullptr &&
                                                               count_ > 0 &&
                                                               strcmp(effect_, "music") == 0);
    bool output_ok = true;
    if (strcmp(effect_, "on") == 0) {
        output_ok = ShowScaled_(r_, g_, b_, 1.0f);
    } else if (strcmp(effect_, "off") == 0) {
        output_ok = ShowScaled_(0, 0, 0, 0);
    }
    if (task_ != nullptr) {
        xTaskNotifyGive(task_);
    }
    ESP_LOGI(TAG, "彩灯请求: GPIO%d #%02X%02X%02X 亮度%d 效果%s, 最近输出=%s", (int)gpio_, r_, g_,
             b_, level_, effect_, esp_err_to_name(output_error_));
    gpio_dump_io_configuration(stdout, 1ULL << gpio_);
    return output_ok;
}

std::string Ws2812Led::GetStateJson() {
    std::lock_guard<std::mutex> lock(mutex_);
    char buf[192];
    snprintf(buf, sizeof(buf),
             "{\"color\":\"#%02X%02X%02X\",\"brightness\":%d,\"effect\":\"%s\","
             "\"gpio\":%d,\"output_error\":\"%s\"}",
             r_, g_, b_, level_, effect_, (int)gpio_, esp_err_to_name(output_error_));
    return std::string(buf);
}

/* 2026-11-05 律动开关：开 = 记住当前效果并切到 music；关 = 恢复。
   幂等：重复开/关不会把 prev 覆盖成 music 自身。 */
void Ws2812Led::SetDanceMode(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (on == dance_mode_) {
        return;
    }
    if (on) {
        strncpy(dance_prev_effect_, effect_, sizeof(dance_prev_effect_) - 1);
        dance_prev_effect_[sizeof(dance_prev_effect_) - 1] = '\0';
        strncpy(effect_, "music", sizeof(effect_) - 1);
        effect_[sizeof(effect_) - 1] = '\0';
        /* 任务在下面统一按最终效果启动，支持从未设置过灯时直接开律动。 */
    } else {
        strncpy(effect_, dance_prev_effect_, sizeof(effect_) - 1);
        effect_[sizeof(effect_) - 1] = '\0';
        /* 恢复静态效果立刻刷一次，别等任务 tick */
        if (strcmp(effect_, "on") == 0) {
            ShowScaled_(r_, g_, b_, 1.0f);
        } else if (strcmp(effect_, "off") == 0) {
            ShowScaled_(0, 0, 0, 0);
        }
    }
    dance_mode_ = on;
    EnsureTask_();
    orb_audio_set_consumer_enabled(ORB_AUDIO_CONSUMER_LED, task_ != nullptr && strip_ != nullptr &&
                                                               count_ > 0 &&
                                                               strcmp(effect_, "music") == 0);
    if (task_ != nullptr) {
        xTaskNotifyGive(task_);
    }
    ESP_LOGI(TAG, "律动模式 -> %d (恢复效果 %s)", on ? 1 : 0, dance_prev_effect_);
}

void Ws2812Led::EffectTask_(void* arg) {
    auto* self = static_cast<Ws2812Led*>(arg);
    const int64_t t0 = esp_timer_get_time();
    while (true) {
        const int64_t now = esp_timer_get_time() - t0;   // us
        bool animated;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            const char* e = self->effect_;
            animated = strcmp(e, "on") != 0 && strcmp(e, "off") != 0;
            /* 静态效果已由设置者在同一把锁内输出，不重复刷新 RMT。 */
            if (strcmp(e, "breathe") == 0) {
                /* 2.8 秒一个呼吸周期，最低留 8% 别全黑（全黑像关了） */
                float f = 0.08f + 0.92f * (0.5f - 0.5f * cosf(now * 2.0f * (float)M_PI / 2800000.0f));
                self->ShowScaled_(self->r_, self->g_, self->b_, f);
            } else if (strcmp(e, "blink") == 0) {
                float f = ((now / 500000) % 2 == 0) ? 1.0f : 0.0f;
                self->ShowScaled_(self->r_, self->g_, self->b_, f);
            } else if (strcmp(e, "rainbow") == 0) {
                uint8_t r, g, b;
                HsvToRgb((int)(now / 17000) % 360, 1.0f, 1.0f, &r, &g, &b);
                self->ShowScaled_(r, g, b, 1.0f);
            } else if (strcmp(e, "music") == 0) {
                /* 2026-11-05 律动：亮度随总音量、色相随主频（低频偏暖、高频偏冷）。
                   orb_peek 是非消耗读（take 的 seq 全局单份，会被频谱条抢走）。 */
                static float s_lvl = 0.0f;
                static float s_band[4] = {0, 0, 0, 0};
                static int64_t s_last_feed_us = 0;
                float lvl = 0.0f;
                float band[4] = {0, 0, 0, 0};
                if (orb_peek_audio_global(&lvl, &band[0])) {
                    s_lvl = lvl;
                    for (int i = 0; i < 4; i++) s_band[i] = band[i];
                    s_last_feed_us = now;
                } else if (now - s_last_feed_us > 300000) {
                    /* 300ms 没有新音频数据（没人说话/没放歌）：慢慢熄灭 */
                    s_lvl *= 0.82f;
                    for (int i = 0; i < 4; i++) s_band[i] *= 0.82f;
                }
                /* 亮度：12% 底亮 + 音量曲线（平方让跳动更明显） */
                float factor = 0.12f + 0.88f * s_lvl * s_lvl;
                /* 色相：低频能量占比越大越偏暖（40=橙），高频占比大越偏冷（240=蓝） */
                float bass = s_band[0] + s_band[1];
                float treb = s_band[2] + s_band[3];
                float warm = (bass + treb > 0.01f) ? bass / (bass + treb) : 0.5f;
                int hue = 40 + (int)((1.0f - warm) * 200.0f);
                hue = (hue + (int)((now / 90000) % 40)) % 360;   // 缓慢转色相，别死板
                uint8_t r, g, b;
                HsvToRgb(hue, 0.9f, 1.0f, &r, &g, &b);
                self->ShowScaled_(r, g, b, factor);
            }
        }
        if (animated) {
            vTaskDelay(pdMS_TO_TICKS(30));
        } else {
            /* 通知保留到 take，避免设置与等待之间丢失唤醒。 */
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
}
