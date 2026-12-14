/**
 * 2026-11-11 小车动作调度（移植 qebabe-xiaoche-c3 的 self.car.act / PlaySequence 语义）
 *
 * 背景：C3 从机固件只收单步 {steer, throttle, ms}，多步动作必须在主机（本板）拆段下发
 *       —— 见 C:\Users\mohut\xiaoche-c3-slave\src\main.cpp 头部注释：
 *       "删减：动作序列 …（序列调度放在主机端拆步下发，从机只收单步指令，保持简单）"。
 *
 * ⚠️ 为什么必须有独立任务：MCP 工具回调跑在 Application 主循环里，
 *    在里面 vTaskDelay 等 "跳舞 5 秒" 会把音频采集/唤醒词/屏幕全冻住
 *    （xiaoche-c3 的 compact_wifi_board.cc 踩过这个坑）。
 */
#pragma once

#include <cstdint>

namespace car_action {

constexpr int kHeadSpeedPct = 30;
/* action=15 的歪头幅度约 15°，单独提速但仍不超过普通动作上限。 */
constexpr int kTiltHeadSpeedPct = 50;

/** 跑一个预设动作（名字见 car_action.cc 的 kPresets 表）。
    duration_ms > 0 时覆盖默认时长（"跳舞 5 秒" 靠这个）。
    立即返回，动作在后台任务里执行。
    返回 false = 动作名无效或后台任务不可用。 */
bool Run(const char* name, int duration_ms);

/** 跑自定义序列：steps = "steer,throttle,ms;steer,throttle,ms;..."
    steer/throttle -100..100，ms 100..5000，最多 64 段。立即返回。
    linear=true 跳过从机转向曲线，结束时停车并释放同步控制。 */
bool RunSequence(const char* steps, bool linear = false);

/** 装饰动作（照 xiaoche-c3 的 QueueMotorAction 那套）：
 *  kind = "wake"(唤醒点头平衡) / "speak_start"(开始说话前冲) /
 *         "speak_end"(说完回撤) / 情绪名(happy/sad/angry/surprised/thinking/confused)
 *  ⚠️ 只在不忙时执行，绝不打断用户正在跑的移动/动作序列（对应 C3 的忙窗口）。
 *     也带节流，避免服务端连发 emotion 时车抖个不停。 */
void Decor(const char* kind);

/** 2026-11-20 用户要求：随机头部小动作从「从机自己动」搬到主机。
 *  开这个开关后，只要最近 1.5 秒内下发过行车指令（也就是车在动），
 *  主机会每 4~9 秒发一个「小幅头姿」（绝对角度，action=4）给从机。
 *  只在 car_mode 下打开；主题模式保持关闭。
 *  ⚠️ 从机那边同样的小动作已改成只在「纯聊天不动车」时跑，两边不会重叠。 */
void SetFidgetEnabled(bool on);

/** 原子取消动作/手动接管后启停探索；启动期间屏蔽装饰与随机头部动作。
    action 非零启动，0 停止；duration_s 默认 120 秒，最长 3600 秒。 */
bool Explore(int action, int speed_pct, int duration_s);

/** 网页接管：原子取消当前/排队动作并下发 src=1 指令；探索期间零速度另发探索停止包。
    非零运动在 ms 内阻止装饰/随机头部动作；ms=0 持续到下次手动指令、用户动作或 Stop。
    零速度立即释放接管窗口；显式 Run/RunSequence 可以替换手动指令。 */
bool SendManual(int steer, int throttle, uint16_t ms);

/** 同上，同时下发头部角度（保留显式 0 度输入）。 */
bool SendManualCmdHead(int steer, int throttle, uint16_t ms, int nod_deg, int shake_deg,
                       int speed_pct);

/** 立即停：取消当前序列 + 发停止包。 */
void Stop();

/** 是否有动作正在跑（用于避免两段动作互相踩）。 */
bool Busy();

}  // namespace car_action
