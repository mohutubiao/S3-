#include "chat_log.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <cstring>
#include <mutex>

#define TAG "ChatLog"

namespace chatlog {
namespace {

struct Entry {
    char role = 0;      // 'u' = 用户，'a' = AI
    int64_t ts_ms = 0;  // 用于把连续分句合并成一条
    char text[kTextLen + 1] = {0};
};

std::mutex g_mutex;
Entry g_ring[kMaxItems];
int g_count = 0;  // 已写入条数（可能 > kMaxItems）

/* 2026-11-20 用户要求：聊天记录只显示「打字聊天」，语音对话一律不进记录。
   g_expect = 刚由文字链路发出去的那句话（等服务器 stt 回传同一条来认领）；
   g_typed_turn = 当前这一轮是文字发起的，只有它为 true 时才记录 AI 的回复。
   任何一句"不是那句话"的 user 文本 = 用户在说话 → 立刻把这一轮判成语音，
   后续 AI 回复也不记。 */
std::string g_expect;
bool g_typed_turn = false;

/* 比较两句是不是同一句：去首尾空白 + 忽略结尾标点，允许一方包含另一方
   （服务端 ASR 偶尔会补一个句号或吞掉空格）。 */
bool SameText(const std::string& a, const std::string& b) {
    auto norm = [](const std::string& s) {
        size_t i = 0, j = s.size();
        while (i < j && (s[i] == ' ' || s[i] == '\t'))
            ++i;
        while (j > i && (s[j - 1] == ' ' || s[j - 1] == '\t' || s[j - 1] == '\n'))
            --j;
        std::string o = s.substr(i, j - i);
        while (!o.empty() &&
               (o.back() == '.' || o.back() == '!' || o.back() == '?' || o.back() == ',')) {
            o.pop_back();
        }
        /* 中文句末标点占 3 字节 */
        static const char* kCn[] = {"。", "！", "？", "，", "…"};
        for (const char* p : kCn) {
            size_t n = strlen(p);
            while (o.size() >= n && o.compare(o.size() - n, n, p) == 0) {
                o.resize(o.size() - n);
            }
        }
        return o;
    };
    const std::string x = norm(a), y = norm(b);
    if (x.empty() || y.empty())
        return false;
    if (x == y)
        return true;
    if (x.size() >= 6 && y.find(x) != std::string::npos)
        return true;
    if (y.size() >= 6 && x.find(y) != std::string::npos)
        return true;
    return false;
}

int IndexOf(int serial) {  // serial 从 1 开始，映射到环形槽
    return (serial - 1) % kMaxItems;
}

Entry* Latest() {
    if (g_count == 0) {
        return nullptr;
    }
    return &g_ring[IndexOf(g_count)];
}

/* 按 UTF-8 边界截断到 kTextLen 字节 */
void TrimTo(std::string& s, size_t limit) {
    if (s.size() <= limit)
        return;
    size_t end = limit;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) {
        --end;
    }
    s.resize(end);
}

}  // namespace

void Add(const char* role, const char* content) {
    if (role == nullptr || content == nullptr || content[0] == '\0') {
        return;
    }
    char r = 0;
    if (strcmp(role, "user") == 0) {
        r = 'u';
    } else if (strcmp(role, "assistant") == 0) {
        r = 'a';
    } else {
        return; /* system / 其它不进聊天记录 */
    }

    std::string text(content);
    TrimTo(text, kTextLen);

    std::lock_guard<std::mutex> lock(g_mutex);
    const int64_t now_ms = esp_timer_get_time() / 1000;
    Entry* last = Latest();

    /* ── 2026-11-20 只收「打字聊天」的对话，语音对话一律不记 ── */
    if (r == 'u') {
        if (!g_expect.empty() && SameText(text, g_expect)) {
            g_expect.clear(); /* 认领：这句确实是文字链路发的 */
            if (last != nullptr && last->role == 'u' && SameText(last->text, text)) {
                last->ts_ms = now_ms; /* 网页端先记过一次，去重 */
                return;
            }
        } else if (!g_expect.empty()) {
            g_expect.clear(); /* 等的不是这句 = 用户在说话 */
            g_typed_turn = false;
            return;
        } else if (g_typed_turn && last != nullptr && last->role == 'u' &&
                   (now_ms - last->ts_ms) < 5000 && SameText(last->text, text)) {
            last->ts_ms = now_ms; /* 服务端把刚发出去的那句 stt 回传 */
            return;
        } else {
            g_typed_turn = false; /* 纯语音这一轮 */
            return;
        }
    } else if (!g_typed_turn) {
        return; /* 语音那轮的 AI 回复也不记 */
    }

    /* AI 的分句合并：同角色 + 3 秒内 + 还没满 → 接在后面 */
    if (last != nullptr && last->role == r && (now_ms - last->ts_ms) < 3000 &&
        strlen(last->text) + text.size() + 1 <= (size_t)kTextLen) {
        strncat(last->text, " ", kTextLen - strlen(last->text));
        strncat(last->text, text.c_str(), kTextLen - strlen(last->text));
        last->ts_ms = now_ms;
        return;
    }

    Entry& e = g_ring[IndexOf(g_count + 1)];
    e.role = r;
    e.ts_ms = now_ms;
    strncpy(e.text, text.c_str(), kTextLen);
    e.text[kTextLen] = '\0';
    g_count++;
    if (g_count == 1) {
        ESP_LOGI(TAG, "开始记录对话（最多 %d 条）", kMaxItems);
    }
}

void BeginTypedTurn(const char* text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_expect = (text != nullptr) ? text : "";
    g_typed_turn = true;
}

void Clear() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_count = 0;
    memset(g_ring, 0, sizeof(g_ring));
    g_expect.clear();
    g_typed_turn = false;
}

std::string ToJson(int max_items) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (max_items <= 0 || max_items > kMaxItems) {
        max_items = kMaxItems;
    }
    const int total = (g_count < max_items) ? g_count : max_items;
    std::string out = "[";
    for (int i = 0; i < total; ++i) {
        const int serial = g_count - total + i + 1;
        const Entry& e = g_ring[IndexOf(serial)];
        /* 转义引号/反斜杠/换行 */
        std::string t;
        for (const char* p = e.text; *p != '\0'; ++p) {
            if (*p == '"' || *p == '\\') {
                t.push_back('\\');
            }
            const auto ch = static_cast<unsigned char>(*p);
            if (ch < 0x20) {
                static const char kHex[] = "0123456789abcdef";
                t += "\\u00";
                t.push_back(kHex[ch >> 4]);
                t.push_back(kHex[ch & 15]);
            } else {
                t.push_back(*p);
            }
        }
        out += (i ? "," : "");
        out += "{\"r\":\"";
        out += (e.role == 'u' ? "u" : "a");
        out += "\",\"t\":\"";
        out += t;
        out += "\"}";
    }
    out += "]";
    return out;
}

}  // namespace chatlog
