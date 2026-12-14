/**
 * 2026-11-11 小车动作调度实现。语义对照 xiaoche-c3（C3MINI）那套：
 *   self.car.act 的 21 个预设 + PlaySequence 的多步序列 + 情绪联动的车体小动作。
 *   从机只吃单步 {steer,throttle,ms}，所以节奏全部在这里拆段。
 */
#include "car_action.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "dafeiyu_display.h"
#include "esp_now_link.h"

#define TAG "CarAction"

namespace {

constexpr int kMaxSteps = 64;
constexpr int kTaskStack = 4096;

struct Step {
    int8_t steer;
    int8_t throttle;
    uint16_t ms;
    /* 2026-11-18 晚：可选的头部姿态（0 = 不带头部，沿用从机当前姿态）。
       用绝对角度码（action=4）下发，从机本地缓动；
       预设动作表用 {steer, throttle, ms} 聚合初始化，这两个字段自动为 0。 */
    uint8_t nod_deg = 0;
    uint8_t shake_deg = 0;
    uint8_t src = 0;  // 2 = synchronized wheel/head steps, with linear steering on C3.
};

struct Job {
    uint32_t generation;
    uint8_t count;
    Step steps[kMaxSteps];
};

QueueHandle_t g_q = nullptr;
TaskHandle_t g_task = nullptr;
std::mutex g_control_mu;
std::atomic<uint32_t> g_generation{0};
std::atomic<bool> g_busy{false};
// Protected by g_control_mu: -1 = continuous manual motion, 0 = no manual lease.
int64_t g_manual_until_ms = 0;
int64_t g_explore_until_ms = 0;  // Protected by g_control_mu.

bool ExploreActiveLocked() {
    if (g_explore_until_ms > esp_timer_get_time() / 1000)
        return true;
    LinkStatus status;
    return EspNowLink::Get().Status(&status) && (status.flags & TLM_FLAG_EXPLORE) != 0;
}

bool StopExploreLocked() {
    if (!ExploreActiveLocked())
        return true;
    const bool sent = EspNowLink::Get().SendExplore(0, 100, 120);
    if (sent)
        g_explore_until_ms = 0;
    return sent;
}

bool ManualActiveLocked() {
    return g_manual_until_ms < 0 || g_manual_until_ms > esp_timer_get_time() / 1000;
}

void PrepareManualLocked(int steer, int throttle, uint16_t ms) {
    ++g_generation;
    if (g_q != nullptr)
        xQueueReset(g_q);
    g_busy = false;
    g_manual_until_ms =
        (steer != 0 || throttle != 0) ? (ms != 0 ? esp_timer_get_time() / 1000 + ms : -1) : 0;
}

/* ── 2026-11-20 头部小动作搬到主机（用户要求）──
   主机自己知道"车在动"（它刚发过非零指令），所以由它每 4~9 秒发一个小幅头姿；
   从机那边同样的小动作已被限制成"只在纯聊天不动车时跑"，避免两边打架。 */
std::atomic<bool> g_fidget{false};
volatile int64_t g_last_drive_ms = 0;
TaskHandle_t g_fidget_task = nullptr;
constexpr int kFidgetStack = 2560;

/* ── 预设动作表（幅度/时长照 C3MINI 的口径，混控交给从机 Motor2WD）──
   注意 steer>0 = 右转，throttle>0 = 前进（与 car_cmd_t 一致）。 */
const Step kForward[]   = {{0, 70, 1500}};
const Step kBackward[]  = {{0, -60, 1500}};
const Step kTurnLeft[]  = {{-45, 45, 600}};
const Step kTurnRight[] = {{45, 45, 600}};
const Step kSpinLeft[]  = {{-100, 0, 1500}};   /* 原地左转 / 掉头 */
const Step kSpinRight[] = {{100, 0, 1500}};
const Step kQuickFwd[]  = {{0, 70, 300}};
const Step kQuickBwd[]  = {{0, -60, 300}};
const Step kStop[]      = {{0, 0, 0}};
// src=2 跳过从机转向曲线；等量油门/转向使另一轮目标为零。
const Step kLeftWheelForward[] = {{35, 35, 1500, 0, 0, 2}};
const Step kLeftWheelBackward[] = {{-35, -35, 1500, 0, 0, 2}};
const Step kRightWheelForward[] = {{-35, 35, 1500, 0, 0, 2}};
const Step kRightWheelBackward[] = {{35, -35, 1500, 0, 0, 2}};
const Step kWiggle[]    = {{-70, 35, 200}, {70, 35, 200}, {-70, 35, 200}, {70, 35, 200}};

/* ── 装饰动作库（2026-11-14 扩充）──
   ⚠️ 三条铁律，都是为了「每次回到原位」（用户明确要求）：
     ① 优先纯转向（throttle=0）：转向不产生位移，天然回位；而且从机 Drive()
        里 drive_net_ = v_l+v_r = 0，不会被距离保护拦 —— 前后动就有这个风险：
        前进段被 BlocksForward() 拒掉、后退段照跑，结果只后退不回位。
     ② 要前后动的必须「正负同值、同 ms」，抵消干净（原来 speak_start 只前进
        250ms、speak_end 只后退 220ms，一长一短，几十次之后车就一路往前漂）。
     ③ 绝不写单边动作（只有第二段、没有回程段）。
   幅度/时长照 C3MINI 口径；steer>0 = 右转，throttle>0 = 前进。 */
/* ⚠️ 2026-11-20 用户要求「轮子幅度大一点」：纯转向类（throttle=0）放大约 35%，
   前后类放大约 20%（前后量大容易被距离保护拦成"只退不回"，保守些）。
   注意从机 Drive() 还会再乘一次网页全局速度滑块，滑块 30% 时这些值都会缩小。 */
const Step dWake[] = {{0, 55, 150}, {0, -55, 150}};                               /* 点头 */
const Step dSpeakStart[] = {{0, 62, 200}, {0, -62, 200}};                         /* 前冲再收回来 */
const Step dSpeakEnd[] = {{0, -45, 160}, {0, 45, 160}};                           /* 收一下再回 */
const Step dHappy[] = {{-75, 0, 120}, {75, 0, 120}, {-75, 0, 120}, {75, 0, 120}}; /* 开心左右摇 */
const Step dLoving[] = {{0, 42, 140}, {0, -42, 140}, {0, 42, 140}, {0, -42, 140}}; /* 蹭两下 */
const Step dSad[] = {{0, -40, 200}, {0, 40, 260}}; /* 缩一下，慢慢回 */
const Step dShock[] = {{-95, 0, 100}, {95, 0, 100}, {0, -65, 90}, {0, 65, 140}}; /* 甩头 + 后缩回 */
const Step dAngry[] = {{-95, 0, 90}, {95, 0, 90}, {-95, 0, 90}, {95, 0, 90}};    /* 快速抖 */
const Step dThink[] = {{-55, 0, 200}, {55, 0, 200}};                             /* 歪头 */
const Step dConfused[] = {{-80, 0, 130}, {80, 0, 130}, {-80, 0, 130}, {80, 0, 130}}; /* 左右看 */
const Step dNod[] = {{0, 48, 120}, {0, -48, 120}, {0, 48, 120}, {0, -48, 120}};      /* 连点两下 */
const Step dShy[] = {{-45, 0, 220}, {45, 0, 220}}; /* 害羞扭一下 */
const Step dLookAround[] = {
    {-90, 0, 260}, {90, 0, 260}, {-90, 0, 260}, {90, 0, 260}}; /* 环顾四周 */

struct DecorPreset {
    const char* name;
    const Step* steps;
    uint8_t count;
};

/* 段数用编译期算，别手数——加一段忘了改数字就会崩 */
#define DECOR_N(a) ((uint8_t)(sizeof(a) / sizeof((a)[0])))

const DecorPreset kDecors[] = {
    {"wake",        dWake,       DECOR_N(dWake)},
    {"speak_start", dSpeakStart, DECOR_N(dSpeakStart)},
    {"speak_end",   dSpeakEnd,   DECOR_N(dSpeakEnd)},
    {"happy",       dHappy,      DECOR_N(dHappy)},
    {"loving",      dLoving,     DECOR_N(dLoving)},
    {"wake_up",     dNod,        DECOR_N(dNod)},
    {"sad",         dSad,        DECOR_N(dSad)},
    {"angry",       dAngry,      DECOR_N(dAngry)},
    {"surprised",   dShock,      DECOR_N(dShock)},
    {"thinking",    dThink,      DECOR_N(dThink)},
    {"confused",    dConfused,   DECOR_N(dConfused)},
    {"shy",         dShy,        DECOR_N(dShy)},
    {"nod",         dNod,        DECOR_N(dNod)},
    {"look_around", dLookAround, DECOR_N(dLookAround)},
};

/* 节流：服务端一句话里可能连发几个 emotion，太频繁车会一直抖 */
constexpr int64_t kDecorIntervalMs = 800;
int64_t g_last_decor_ms = 0;  // Protected by g_control_mu.

/* 情绪小动作：照 HandleMotorActionForEmotion —— 车"点头/缩一下"配合表情 */
const Step kHappy[]     = {{0, 55, 180}};
const Step kSad[]       = {{0, -45, 180}};
const Step kAngry[]     = {{0, -80, 100}, {0, 80, 150}};   /* 后撤→前冲 */
const Step kExcited[]   = {{0, 60, 120}, {0, 0, 120}, {0, 60, 120}};
const Step kConfused[]  = {{-60, 35, 180}, {60, 35, 180}}; /* 左右摆头 */

struct Preset {
    const char* name;
    const Step* steps;
    uint8_t count;
};

const Preset kPresets[] = {
    {"forward", kForward, 1},
    {"backward", kBackward, 1},
    {"turn_left", kTurnLeft, 1},
    {"left", kTurnLeft, 1},
    {"turn_right", kTurnRight, 1},
    {"right", kTurnRight, 1},
    {"spin_left", kSpinLeft, 1},
    {"spin_right", kSpinRight, 1},
    {"spin_around", kSpinLeft, 1}, /* 掉头：给足时长才转得成圈 */
    {"quick_forward", kQuickFwd, 1},
    {"quick_backward", kQuickBwd, 1},
    {"left_wheel_forward", kLeftWheelForward, 1},
    {"left_wheel_backward", kLeftWheelBackward, 1},
    {"right_wheel_forward", kRightWheelForward, 1},
    {"right_wheel_backward", kRightWheelBackward, 1},
    {"wiggle", kWiggle, 4},
    {"stop", kStop, 1},
    {"wake_up", kHappy, 1},
    {"happy", kHappy, 1},
    {"loving", kHappy, 1},
    {"excited", kExcited, 3},
    {"sad", kSad, 1},
    {"angry", kAngry, 2},
    {"surprised", kAngry, 2},
    {"confused", kConfused, 2},
    {"thinking", kStop, 1}, /* 只换表情，车不动 */
    {"listening", kStop, 1},
    {"speaking", kStop, 1},
};

/* ── 装饰动作：让眼睛/表情跟着动作走（设备端自己做，不依赖大模型）── */
void ApplyDeco(const char* name, uint32_t total_ms) {
    auto* d = DafeiyuDisplay::Instance();
    if (d == nullptr || name == nullptr) return;
    uint32_t hold = total_ms + 500;
    if (hold < 800) hold = 800;
    if (hold > 8000) hold = 8000;
    d->CarDriveAction(name, hold);
}

bool SendStep(const Step& step) {
    if (step.nod_deg != 0 || step.shake_deg != 0) {
        return EspNowLink::Get().SendCmdHead(
            step.steer, step.throttle, step.ms, step.nod_deg ? step.nod_deg : 90,
            step.shake_deg ? step.shake_deg : 90, car_action::kHeadSpeedPct, step.src);
    }
    return EspNowLink::Get().Send(step.steer, step.throttle, step.ms, step.src);
}

void Worker(void*) {
    for (;;) {
        Job job;
        if (xQueueReceive(g_q, &job, portMAX_DELAY) != pdTRUE)
            continue;

        for (int i = 0; i < job.count; ++i) {
            int64_t deadline_us = 0;
            {
                // Serialize check/send with Stop so a cancelled job cannot restart the wheels.
                std::lock_guard<std::mutex> lock(g_control_mu);
                if (job.generation != g_generation.load())
                    break;
                deadline_us = esp_timer_get_time() + static_cast<int64_t>(job.steps[i].ms) * 1000;
                if (!SendStep(job.steps[i])) {
                    ESP_LOGW(TAG, "动作发送失败，停止当前序列");
                    EspNowLink::Get().Send(0, 0, 0);
                    break;
                }
                if (job.steps[i].steer != 0 || job.steps[i].throttle != 0) {
                    g_last_drive_ms = esp_timer_get_time() / 1000;
                }
            }

            // Include send time in the step duration; check cancellation at most every 20 ms.
            while (job.generation == g_generation.load()) {
                const int64_t remaining_us = deadline_us - esp_timer_get_time();
                if (remaining_us <= 0)
                    break;
                const int wait_ms = remaining_us > 20000 ? 20 : (remaining_us + 999) / 1000;
                const TickType_t ticks = (wait_ms + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS;
                vTaskDelay(ticks);
            }
        }

        std::lock_guard<std::mutex> lock(g_control_mu);
        if (job.generation == g_generation.load()) {
            // 线性动作结束时停车并释放 src=2，取消后的旧任务不能覆盖新指令。
            if (job.steps[job.count - 1].src == 2 && !EspNowLink::Get().Send(0, 0, 0, 0)) {
                ESP_LOGW(TAG, "线性动作结束停车包发送失败");
            }
            g_busy = false;
        }
    }
}

/* 头部小动作（主机侧）：车在动的期间每 4~9 秒发一个小幅绝对头姿。
   幅度和从机本地那套 kRand* 一致（nod 78~110 / shake 62~118），
   所以"从主机发"和"从机自己动"手感相同；车停 1.5 秒后自动不再发。 */
void FidgetLoop(void*) {
    int64_t next_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        std::lock_guard<std::mutex> lock(g_control_mu);
        if (!g_fidget || g_busy || ManualActiveLocked() || ExploreActiveLocked()) {
            next_ms = 0;
            continue;
        }
        const int64_t now = esp_timer_get_time() / 1000;
        if (g_last_drive_ms == 0 || now - g_last_drive_ms > 1500) {
            next_ms = 0; /* 车停了：下次动起来重新等 4~9 秒 */
            continue;
        }
        if (next_ms == 0) {
            next_ms = now + 4000 + (int64_t)(esp_random() % 5000);
            continue;
        }
        if (now < next_ms) {
            continue;
        }
        next_ms = now + 4000 + (int64_t)(esp_random() % 5000);
        static const uint8_t kPoses[6][2] = {{78, 72},  {78, 108}, {100, 78},
                                             {110, 90}, {90, 118}, {90, 62}};
        const uint8_t* p = kPoses[esp_random() % 6];
        EspNowLink::Get().SendHead(4, 1, car_action::kHeadSpeedPct, p[0], p[1]);
    }
}

void EnsureTask() {
    if (g_q == nullptr) {
        g_q = xQueueCreate(1, sizeof(Job));   /* 深度 1 + xQueueOverwrite = 最新指令覆盖旧的 */
    }
    if (g_task == nullptr && g_q != nullptr) {
        if (xTaskCreate(Worker, "car_action", kTaskStack, nullptr, 3, &g_task) != pdPASS) {
            ESP_LOGE(TAG, "动作任务创建失败，拒绝执行序列");
            g_task = nullptr;
        }
    }
    if (g_fidget && g_fidget_task == nullptr) {
        if (xTaskCreate(FidgetLoop, "car_fidget", kFidgetStack, nullptr, 2, &g_fidget_task) !=
            pdPASS) {
            g_fidget_task = nullptr;
            ESP_LOGE(TAG, "头部小动作任务创建失败");
        }
    }
}

uint32_t TotalMs(const Job& job) {
    uint32_t t = 0;
    for (int i = 0; i < job.count; ++i) t += job.steps[i].ms;
    return t;
}

/** 按第一段猜一个装饰动作名，序列也能有像样的表情 */
const char* DecoFromStep(const Step& s) {
    if (s.steer > 60 && s.throttle > -20 && s.throttle < 20) return "spin_right";
    if (s.steer < -60 && s.throttle > -20 && s.throttle < 20) return "spin_left";
    if (s.throttle > 20) return "forward";
    if (s.throttle < -20) return "backward";
    if (s.steer > 20) return "right";
    if (s.steer < -20) return "left";
    return "stop";
}

bool Submit(Job& job, const char* deco, bool only_if_idle = false) {
    {
        std::lock_guard<std::mutex> lock(g_control_mu);
        const int64_t now = esp_timer_get_time() / 1000;
        if (only_if_idle && (g_busy || ManualActiveLocked() || ExploreActiveLocked() ||
                             (g_last_decor_ms != 0 && now - g_last_decor_ms < kDecorIntervalMs)))
            return false;
        EnsureTask();
        if (g_q == nullptr || g_task == nullptr)
            return false;
        if (!only_if_idle && !StopExploreLocked())
            return false;
        job.generation = ++g_generation;
        g_manual_until_ms = 0;
        g_busy = true;
        xQueueOverwrite(g_q, &job);
        if (only_if_idle)
            g_last_decor_ms = now;
    }
    ApplyDeco(deco, TotalMs(job));
    ESP_LOGI(TAG, "动作 %s：%d 段 / %u ms", deco != nullptr ? deco : "(装饰)", (int)job.count,
             (unsigned)TotalMs(job));
    return true;
}

/** 舞蹈：前 300 / 原地左 250 / 原地右 250 / 后 300 = 一轮 1100ms，按需循环拼段 */
bool BuildDance(Job& job, int duration_ms) {
    static const int kSteer[4] = {0, -100, 100, 0};
    static const int kThr[4]   = {70, 0, 0, -60};
    static const int kMs[4]    = {300, 250, 250, 300};
    /* 2026-11-18 晚（用户要求「跳舞时把舵机动作也加上」）：
       头部跟着节奏走，幅度控制在 ±36°（约 0.3 秒走完，跟得上 250~300ms 的节拍）：
         前进 → 抬头看前方（78）
         左转 → 头往左甩（shake 126）
         右转 → 头往右甩（shake 54）
         后退 → 低头（112）
       角度约定：nod>90 低头、shake>90 往左。 */
    static const int kNod[4] = {78, 90, 90, 112};
    static const int kShake[4] = {90, 126, 54, 90};

    uint32_t target = (duration_ms <= 0) ? 1100u : (uint32_t)duration_ms;
    if (target > 15000u) target = 15000u;

    uint32_t acc = 0;
    int idx = 0;
    while (acc < target && job.count < kMaxSteps) {
        uint32_t remain = target - acc;
        uint32_t ms = (uint32_t)kMs[idx & 3];
        if (ms > remain) ms = remain;
        if (ms < 100) break;   /* 尾巴不够一段就不抖了 */
        job.steps[job.count].steer = (int8_t)kSteer[idx & 3];
        job.steps[job.count].throttle = (int8_t)kThr[idx & 3];
        job.steps[job.count].ms = (uint16_t)ms;
        job.steps[job.count].nod_deg = (uint8_t)kNod[idx & 3];
        job.steps[job.count].shake_deg = (uint8_t)kShake[idx & 3];
        job.count++;
        acc += ms;
        ++idx;
    }
    return job.count > 0;
}

void BuildZombie(Job& job, int duration_ms) {
    // 每轮各转 0.5 秒；完整左右周期 1 秒，默认总时长仍为 6 秒。
    int cycles = duration_ms <= 0 ? 6 : duration_ms / 1000;
    if (cycles < 1)
        cycles = 1;
    if (cycles > 10)
        cycles = 10;
    for (int i = 0; i < cycles; ++i) {
        job.steps[job.count++] = {35, 35, 500, 120, 126, 2};  // Left wheel, look left.
        job.steps[job.count++] = {-35, 35, 500, 120, 54, 2};  // Right wheel, look right.
    }
    // Release synchronized control after stopping so normal state poses can resume.
    job.steps[job.count++] = {0, 0, 0, 120, 90, 0};
}

int ClampPct(int v) {
    if (v > 100) return 100;
    if (v < -100) return -100;
    return v;
}

}  // namespace

namespace car_action {

bool Run(const char* name, int duration_ms) {
    if (name == nullptr || name[0] == '\0') return false;

    Job job = {};

    if (strcmp(name, "dance") == 0) {
        if (!BuildDance(job, duration_ms)) return false;
        return Submit(job, "dance");
    }

    if (strcmp(name, "zombie") == 0) {
        BuildZombie(job, duration_ms);
        return Submit(job, "zombie");
    }

    const Preset* found = nullptr;
    for (size_t i = 0; i < sizeof(kPresets) / sizeof(kPresets[0]); ++i) {
        if (strcmp(kPresets[i].name, name) == 0) {
            found = &kPresets[i];
            break;
        }
    }
    if (found == nullptr) {
        ESP_LOGW(TAG, "不认识的预设动作: %s", name);
        return false;
    }

    job.count = found->count;
    for (int i = 0; i < found->count; ++i) {
        job.steps[i] = found->steps[i];
    }
    /* 时长覆盖：单段动作才允许改（"后退 2 秒"），多段动作保持原节奏 */
    if (duration_ms > 0 && job.count == 1 && strcmp(name, "stop") != 0) {
        int ms = duration_ms;
        if (ms < 100) ms = 100;
        if (ms > 10000) ms = 10000;
        job.steps[0].ms = (uint16_t)ms;
    }
    return Submit(job, name);
}

bool RunSequence(const char* steps, bool linear) {
    if (steps == nullptr || steps[0] == '\0') return false;

    Job job = {};
    const char* p = steps;
    while (*p != '\0' && job.count < kMaxSteps) {
        int s = 0, t = 0, ms = 0, n = 0;
        if (sscanf(p, "%d,%d,%d%n", &s, &t, &ms, &n) != 3) return false;
        if (ms < 50 || ms > 5000) return false;
        job.steps[job.count].steer = (int8_t)ClampPct(s);
        job.steps[job.count].throttle = (int8_t)ClampPct(t);
        job.steps[job.count].ms = (uint16_t)ms;
        job.steps[job.count].src = linear ? 2 : 0;
        job.count++;
        p += n;
        while (*p == ' ') ++p;
        if (*p == ';') { ++p; continue; }
        break;
    }
    if (job.count == 0) return false;

    return Submit(job, DecoFromStep(job.steps[0]));
}

void Decor(const char* kind) {
    if (kind == nullptr || kind[0] == '\0') return;

    /* ⚠️ 2026-11-12：探索期间绝不发装饰动作。
       装饰动作都是非零 steer/throttle（speak_start = 前进 60 持续 250ms），
       从机把「收到非零指令」当成用户手动接管 → 立刻退出探索 → 停车。
       实测链路：碰撞上报给大模型 → AI 开口播报「被拦截」→ speak_start
       → 探索被踢掉。这就是用户看到的「一拦截就停」，不是距离保护停的车。 */
    {
        LinkStatus st;
        if (EspNowLink::Get().Status(&st) && (st.flags & TLM_FLAG_EXPLORE) != 0) {
            ESP_LOGD(TAG, "装饰动作 %s 跳过：从机正在探索", kind);
            return;
        }
    }

    /* 忙窗口（对应 C3 的 MarkMotorBusyForApp）：用户动作/序列在跑时一律跳过，
       否则装饰动作会插队把"跳舞 5 秒"顶掉，看起来就是动作一跳一跳。 */
    if (g_busy) {
        ESP_LOGD(TAG, "装饰动作 %s 跳过：用户动作在跑", kind);
        return;
    }

    const DecorPreset* found = nullptr;
    for (size_t i = 0; i < sizeof(kDecors) / sizeof(kDecors[0]); ++i) {
        if (strcmp(kDecors[i].name, kind) == 0) {
            found = &kDecors[i];
            break;
        }
    }
    if (found == nullptr) return;

    Job job = {};
    job.count = found->count;
    for (int i = 0; i < found->count; ++i) job.steps[i] = found->steps[i];

    if (!Submit(job, nullptr, true))
        return;
    ESP_LOGI(TAG, "装饰动作 %s：%u ms", kind, (unsigned)TotalMs(job));
}

bool Explore(int action, int speed_pct, int duration_s) {
    std::lock_guard<std::mutex> lock(g_control_mu);
    PrepareManualLocked(0, 0, 0);
    g_last_drive_ms = 0;
    if (duration_s <= 0)
        duration_s = 120;
    if (duration_s > 3600)
        duration_s = 3600;
    // A failed burst may still have delivered its first packet; retain the bounded guard.
    if (action != 0)
        g_explore_until_ms = esp_timer_get_time() / 1000 + static_cast<int64_t>(duration_s) * 1000;
    const bool sent = EspNowLink::Get().SendExplore(action, speed_pct, duration_s);
    if (action == 0 && sent)
        g_explore_until_ms = 0;
    return sent;
}

bool SendManual(int steer, int throttle, uint16_t ms) {
    std::lock_guard<std::mutex> lock(g_control_mu);
    PrepareManualLocked(steer, throttle, ms);
    const bool moving = steer != 0 || throttle != 0;
    const bool explore_stopped = moving || StopExploreLocked();
    g_last_drive_ms = moving ? esp_timer_get_time() / 1000 : 0;
    const bool sent = EspNowLink::Get().Send(steer, throttle, ms, 1);
    if (moving && sent)
        g_explore_until_ms = 0;
    if (!sent)
        g_manual_until_ms = 0;
    return explore_stopped && sent;
}

bool SendManualCmdHead(int steer, int throttle, uint16_t ms, int nod_deg, int shake_deg,
                       int speed_pct) {
    std::lock_guard<std::mutex> lock(g_control_mu);
    PrepareManualLocked(steer, throttle, ms);
    const bool moving = steer != 0 || throttle != 0;
    const bool explore_stopped = moving || StopExploreLocked();
    g_last_drive_ms = moving ? esp_timer_get_time() / 1000 : 0;
    const bool sent =
        EspNowLink::Get().SendCmdHead(steer, throttle, ms, nod_deg, shake_deg, speed_pct, 1);
    if (moving && sent)
        g_explore_until_ms = 0;
    if (!sent)
        g_manual_until_ms = 0;
    return explore_stopped && sent;
}

void Stop() {
    {
        std::lock_guard<std::mutex> lock(g_control_mu);
        PrepareManualLocked(0, 0, 0);
        g_last_drive_ms = 0;
        if (!StopExploreLocked())
            ESP_LOGW(TAG, "探索停止包发送失败");
        EspNowLink::Get().Send(0, 0, 0);
    }
    if (auto* d = DafeiyuDisplay::Instance()) {
        d->CarDriveAction("stop", 800);
    }
}

bool Busy() { return g_busy; }

void SetFidgetEnabled(bool on) {
    g_fidget = on;
    if (on) {
        std::lock_guard<std::mutex> lock(g_control_mu);
        EnsureTask();
    }
    ESP_LOGI(TAG, "头部小动作（主机侧）：%s", on ? "开" : "关");
}

}  // namespace car_action
