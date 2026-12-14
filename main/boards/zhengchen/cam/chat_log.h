#ifndef DAFEIYU_CHAT_LOG_H
#define DAFEIYU_CHAT_LOG_H

#include <string>

/* ── 2026-11-20 网页「打字聊天」的对话记录 ─────────────────────────────
   只做一件小事：把 Display::SetChatMessage() 收到的 user / assistant 文本
   留一份在内存里，给 /api/chat 轮询显示。
   · 环形 10 条，纯 RAM，重启就清（刻意不写 NVS：聊天记录没必要占寿命）
   · assistant 的连续分句（服务端一句一条 sentence_start）在 3 秒内会合并成一条，
     否则一个回答会被拆成七八行
   · 加锁：写入方是协议任务，读取方是 HTTP 任务
   ⚠️ 别在这里做任何 UI/网络操作，它跑在协议任务上。 */
namespace chatlog {

constexpr int kMaxItems = 10;  // 最多留几条
constexpr int kTextLen = 220;  // 单条上限（UTF-8 字节，中文约 70 字）

/** 2026-11-20 用户要求：记录里只显示「打字聊天」，语音对话不入记录。
    文字链路（网页打字 / 定时提醒）发话前先调这个，把"即将发出的这句话"登记成
    本轮的认领凭证；服务器 stt 回传同一句就算认领成功，之后 AI 的回复才记录。
    纯语音的那一轮（user 文本对不上）会被判定为非打字轮，整轮丢弃。 */
void BeginTypedTurn(const char* text);

/** role 传 "user" / "assistant"，其它角色（system 等）直接忽略 */
void Add(const char* role, const char* content);
void Clear();

/** [{"r":"u","t":"..."},{"r":"a","t":"..."}]，最多 max_items 条（新的在后） */
std::string ToJson(int max_items = 8);

}  // namespace chatlog

#endif  // DAFEIYU_CHAT_LOG_H
