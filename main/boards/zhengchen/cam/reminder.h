#ifndef DAFEIYU_REMINDER_H
#define DAFEIYU_REMINDER_H

#include <cstdint>
#include <string>

/* ── 2026-11-20 定时提醒（设备本地，不依赖服务器/云端）────────────────────
   用户定案：「网页上设个定时，到点让设备跟 AI 说一句话做提醒」
     · 每天重复，最多 8 条，存 NVS 掉电不丢
     · 到点走 Application::SendTextToAi(文案) —— 和网页「打字聊天」同一条文字链路，
       服务器把它当成"用户说的这句话"，AI 会真的开口提醒（走到 TTS 播出来）
     · 设备正在说话/聆听时不抢占：每 5 秒重试，最多等 60 秒，等不到就跳过

     ⚠️ 不能用 Application::WakeWordInvoke：CONFIG_SEND_WAKE_WORD_DATA 关着，
       它只开麦、不把文案发给服务器，结果就是"叮"一声、AI 不说话。
     ⚠️ 也别改成直接调私有状态机：SendTextToAi 内部会 Schedule 到主任务，
       从本模块的任务里调用是安全的。 */
namespace remind {

constexpr int kMaxItems = 8;  // 上限（网页文案也按这个提示）
constexpr int kTextLen = 60;  // 单条文案上限（UTF-8 字节，中文约 20 字）

struct Item {
    uint8_t hh = 0;       // 时 0~23
    uint8_t mm = 0;       // 分 0~59
    uint8_t enabled = 1;  // 0 = 暂时关掉
    char text[kTextLen + 1] = {0};
};

/** 起 1Hz 检查任务（重复调用安全，内部只创建一次） */
void Start();

int Count();
/** index 从 0 开始，按 NVS 里的顺序 */
bool Get(int index, Item& out);
/** 最多 8 条；满了返回 false。text 会被清洗（去掉 | 和换行）并截断到 60 字节 */
bool Add(int hh, int mm, const std::string& text);
bool Remove(int index);
bool SetEnabled(int index, bool on);

/** 给 /api/timer 用的 JSON 数组：[{"i":0,"time":"07:30","en":1,"text":"..."}] */
std::string ToJson();

}  // namespace remind

#endif  // DAFEIYU_REMINDER_H
