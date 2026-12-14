#include "reminder.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstring>
#include <ctime>
#include <mutex>
#include <vector>

#include "application.h"
#include "cam_stream.h"
#include "chat_log.h" /* 2026-11-20：提醒这一轮也要进网页聊天记录（只收打字轮） */
#include "settings.h"

#define TAG "Reminder"

namespace remind {
namespace {

constexpr const char* kNvsNs = "remind";
constexpr const char* kNvsKey = "list";
/* 时间戳下限：2023-11-14。低于它说明 SNTP 还没对上，跳过本轮检查。
   本板 TZ 已由 SNTP 配置写入（ota.cc setenv），这里 localtime_r 拿到的是本地时间。 */
constexpr time_t kTimeSyncedFloor = 1700000000;

std::mutex g_mutex;
std::vector<Item> g_items;
bool g_loaded = false;
bool g_started = false;

/* 每条提醒"本次触发"的标记：tm_yday * 1440 + 当天分钟数。
   -1 = 还没触发过。跨天自动失效（yday 变了），所以不需要清理。 */
int g_fired_stamp[kMaxItems] = {-1, -1, -1, -1, -1, -1, -1, -1};

/* 文案清洗：把 NVS 里的分隔符 | 和换行换掉，并按 UTF-8 字符边界截断。
   Why：存储格式是 "HH|en|text" 一行一条，文案里再出现 | 就会串行。 */
std::string Sanitize(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char ch : in) {
        if (ch == '|' || static_cast<unsigned char>(ch) < 0x20) {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    if (out.size() > (size_t)kTextLen) {
        size_t end = kTextLen;
        while (end > 0 && (static_cast<unsigned char>(out[end]) & 0xC0) == 0x80) {
            --end;
        }
        out.resize(end);
    }
    return out;
}

/* NVS 格式（纯文本，方便出问题时用 nvs 工具看）：
   "07|30|1|该吃药了\n21|00|0|关灯\n"  （时|分|启用|文案） */
void LoadLocked() {
    g_items.clear();
    g_loaded = true;
    Settings s(kNvsNs, false);
    std::string raw = s.GetString(kNvsKey, "");
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string::npos) {
            end = raw.size();
        }
        std::string line = raw.substr(pos, end - pos);
        pos = end + 1;
        /* 三个分隔符 */
        size_t p1 = line.find('|');
        size_t p2 = (p1 == std::string::npos) ? std::string::npos : line.find('|', p1 + 1);
        size_t p3 = (p2 == std::string::npos) ? std::string::npos : line.find('|', p2 + 1);
        if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos) {
            continue;
        }
        Item it;
        it.hh = (uint8_t)atoi(line.substr(0, p1).c_str());
        it.mm = (uint8_t)atoi(line.substr(p1 + 1, p2 - p1 - 1).c_str());
        it.enabled = (uint8_t)(atoi(line.substr(p2 + 1, p3 - p2 - 1).c_str()) ? 1 : 0);
        std::string text = Sanitize(line.substr(p3 + 1));
        if (it.hh > 23 || it.mm > 59 || text.empty()) {
            continue;
        }
        strncpy(it.text, text.c_str(), kTextLen);
        it.text[kTextLen] = '\0';
        g_items.push_back(it);
        if ((int)g_items.size() >= kMaxItems) {
            break;
        }
    }
    ESP_LOGI(TAG, "已加载 %d 条定时提醒", (int)g_items.size());
}

void SaveLocked() {
    std::string raw;
    char line[96];
    for (const auto& it : g_items) {
        snprintf(line, sizeof(line), "%02u|%02u|%u|%s\n", it.hh, it.mm, it.enabled, it.text);
        raw += line;
    }
    Settings s(kNvsNs, true);
    if (raw.empty()) {
        s.EraseKey(kNvsKey);
    } else {
        s.SetString(kNvsKey, raw);
    }
    /* ⚠️ 必须 Commit：只 SetString 是标脏，重启会丢 */
    s.Commit();
}

/* 到点触发：设备空闲才真正唤醒；忙就每 5 秒重试，最多 60 秒。 */
void Fire(const Item& it) {
    auto& app = Application::GetInstance();
    const std::string prompt = std::string("定时提醒：") + it.text;
    ESP_LOGW(TAG, "到点提醒 %02u:%02u \"%s\"", it.hh, it.mm, it.text);
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (!dafeiyu::CamStreamRunning() && app.GetDeviceState() == kDeviceStateIdle) {
            /* ⚠️ 2026-11-20 必须是 SendTextToAi，不能用 WakeWordInvoke：
               CONFIG_SEND_WAKE_WORD_DATA 是关的，WakeWordInvoke 只开麦、不把
               文本发给服务器 → 到点只会"叮"一声然后自己回待命，AI 一声不吭。
               SendTextToAi 会把文案塞进 listen/detect 的 text 字段，
               服务器当成"用户说的这句话"走 LLM + TTS，AI 才会真的开口提醒。 */
            chatlog::BeginTypedTurn(prompt.c_str()); /* 提醒也算"文字对话"，进记录 */
            app.SendTextToAi(prompt);
            /* 确认真的被接住（刚关通道立刻开会失败，表现是还停在 idle） */
            for (int k = 0; k < 10; ++k) {
                vTaskDelay(pdMS_TO_TICKS(100));
                if (app.GetDeviceState() != kDeviceStateIdle) {
                    ESP_LOGW(TAG, "提醒已唤醒（当前状态=%d）", (int)app.GetDeviceState());
                    return;
                }
            }
            ESP_LOGW(TAG, "提醒唤醒没被接住，重试");
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    ESP_LOGW(TAG, "提醒跳过：设备忙超过 60 秒");
}

void Task(void*) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const time_t now = time(nullptr);
        if (now < kTimeSyncedFloor) {
            continue; /* NTP 还没同步 */
        }
        struct tm tmv = {};
        localtime_r(&now, &tmv);
        if (tmv.tm_sec > 1) {
            continue; /* 每分钟只在头两秒判一次，避免忙时同一分钟反复进来 */
        }
        const int stamp = tmv.tm_yday * 1440 + tmv.tm_hour * 60 + tmv.tm_min;

        /* 拷一份出来再判断：Fire 会阻塞几十秒，不能持锁 */
        std::vector<std::pair<int, Item>> due;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_loaded) {
                LoadLocked();
            }
            for (int i = 0; i < (int)g_items.size(); ++i) {
                const Item& it = g_items[i];
                if (!it.enabled || it.hh != tmv.tm_hour || it.mm != tmv.tm_min) {
                    continue;
                }
                if (g_fired_stamp[i] == stamp) {
                    continue;
                }
                g_fired_stamp[i] = stamp;
                due.emplace_back(i, it);
            }
        }
        for (const auto& d : due) {
            Fire(d.second);
        }
    }
}

}  // namespace

void Start() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_started) {
        return;
    }
    g_started = true;
    if (!g_loaded) {
        LoadLocked();
    }
    if (xTaskCreate(Task, "reminder", 4096, nullptr, 2, nullptr) != pdPASS) {
        g_started = false;
        ESP_LOGE(TAG, "任务创建失败");
    } else {
        ESP_LOGI(TAG, "定时提醒已启动（最多 %d 条，每天重复）", kMaxItems);
    }
}

int Count() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    return (int)g_items.size();
}

bool Get(int index, Item& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    if (index < 0 || index >= (int)g_items.size()) {
        return false;
    }
    out = g_items[index];
    return true;
}

bool Add(int hh, int mm, const std::string& text) {
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        return false;
    }
    const std::string clean = Sanitize(text);
    if (clean.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    if ((int)g_items.size() >= kMaxItems) {
        return false;
    }
    Item it;
    it.hh = (uint8_t)hh;
    it.mm = (uint8_t)mm;
    it.enabled = 1;
    strncpy(it.text, clean.c_str(), kTextLen);
    it.text[kTextLen] = '\0';
    g_items.push_back(it);
    g_fired_stamp[g_items.size() - 1] = -1;
    SaveLocked();
    ESP_LOGI(TAG, "新增提醒 %02d:%02d \"%s\"（共 %d 条）", hh, mm, it.text, (int)g_items.size());
    return true;
}

bool Remove(int index) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    if (index < 0 || index >= (int)g_items.size()) {
        return false;
    }
    g_items.erase(g_items.begin() + index);
    for (int i = 0; i < kMaxItems; ++i) {
        g_fired_stamp[i] = -1;
    }
    SaveLocked();
    return true;
}

bool SetEnabled(int index, bool on) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    if (index < 0 || index >= (int)g_items.size()) {
        return false;
    }
    g_items[index].enabled = on ? 1 : 0;
    g_fired_stamp[index] = -1;
    SaveLocked();
    return true;
}

std::string ToJson() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        LoadLocked();
    }
    std::string out = "[";
    char buf[160];
    for (int i = 0; i < (int)g_items.size(); ++i) {
        const Item& it = g_items[i];
        /* 文案已清洗掉 | 和换行，这里只需转义引号/反斜杠 */
        std::string t;
        for (const char* p = it.text; *p != '\0'; ++p) {
            if (*p == '"' || *p == '\\') {
                t.push_back('\\');
            }
            t.push_back(*p);
        }
        snprintf(buf, sizeof(buf), "%s{\"i\":%d,\"time\":\"%02u:%02u\",\"en\":%u,\"text\":\"",
                 (i ? "," : ""), i, it.hh, it.mm, it.enabled);
        out += buf;
        out += t;
        out += "\"}";
    }
    out += "]";
    return out;
}

}  // namespace remind
