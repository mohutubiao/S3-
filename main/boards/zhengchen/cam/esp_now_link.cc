#include "esp_now_link.h"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>

#include <cstdio>
#include <cstring>
#include <mutex>

#include "application.h"   /* SendMcpMessage：把拦截原因告诉大模型 */

#define TAG "EspNowLink"

namespace {
/* 与从机 CAR_MAGIC 完全一致（写成 0x52414331 时内存里是 "1CAR"，
   从机注释写 "CAR1" 但值相同，不影响） */
constexpr uint32_t kCarMagic = 0x52414331u;
constexpr uint32_t kCfgMagic = 0x31474643u;   /* "CFG1"，与从机 CAR_CFG_MAGIC 一致 */
constexpr uint32_t kEvtMagic = 0x31545645u;   /* "EVT1"，与从机 CAR_EVT_MAGIC 一致 */
const uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

/* 与从机 car_evt_t 逐字节一致（16 字节，默认对齐） */
struct CarEventRaw {
    uint32_t magic;
    uint8_t  type;        /* 1 = 碰撞 2 = 跌落 */
    uint8_t  state;
    uint16_t mm;
    uint32_t up_ms;
    uint8_t  reserved[3];
    uint8_t  crc;         /* 前 15 字节异或 */
};
static_assert(sizeof(CarEventRaw) == 16, "CarEventRaw 必须与从机 car_evt_t 一致");

volatile int g_blk_type = 0;
volatile uint16_t g_blk_mm = 0;
volatile uint32_t g_blk_ms = 0;
volatile int g_blk_count = 0;

/* 2026-11-18 发送完成计数：esp_now_send 是异步的，连续两次调用会互相顶掉
   缓冲（实测同请求发「车包+头包」时从机一条头包都收不到）。
   WaitTxDone() 用这个计数等上一包真的发出去。 */
std::atomic<uint32_t> g_tx_done{0};

/* 2026-11-18 关键：主机 → 从机改用**单播**。
   原因：主机是连着 AP 的 STA，发广播帧要和 AP 的收发抢空口，25Hz 时
   实测 163 条只有 3~5 条到得了从机（丢 90%+），头包直接 0。
   单播在 ESP-NOW 层有 ACK + 重传，可靠性完全不是一个量级。
   从机 MAC 不用手配：从机每 200ms 广播遥测，主机从收包信息里自动学。 */
portMUX_TYPE g_peer_mux = portMUX_INITIALIZER_UNLOCKED;
bool g_peer_known = false;  // Protected by g_peer_mux, including the learned address.
uint8_t g_peer_mac[6] = {};
bool g_peer_added = false;  // Protected by g_mu; only the sending path registers peers.
uint8_t g_dest_mac[6] = {};

void LearnPeer(const esp_now_recv_info_t* info) {
    if (info == nullptr || info->src_addr == nullptr)
        return;
    portENTER_CRITICAL(&g_peer_mux);
    memcpy(g_peer_mac, info->src_addr, sizeof(g_peer_mac));
    g_peer_known = true;
    portEXIT_CRITICAL(&g_peer_mux);
}

/* 发送目标：学到从机 MAC 就用单播，没学到先广播（对频阶段照样能通）。
   ⚠️ 只允许在**持有 g_mu 的发送路径**里调用：这里会 esp_now_add_peer，
      在 WiFi 收包回调里调会死锁。 */
const uint8_t* DestLocked() {
    uint8_t learned_mac[6];
    portENTER_CRITICAL(&g_peer_mux);
    const bool known = g_peer_known;
    memcpy(learned_mac, g_peer_mac, sizeof(learned_mac));
    portEXIT_CRITICAL(&g_peer_mux);
    if (!known)
        return kBroadcast;
    if (g_peer_added && memcmp(g_dest_mac, learned_mac, sizeof(g_dest_mac)) != 0) {
        esp_now_del_peer(g_dest_mac);
        g_peer_added = false;
    }
    if (!g_peer_added) {
        esp_now_peer_info_t p = {};
        memcpy(p.peer_addr, learned_mac, sizeof(p.peer_addr));
        p.channel = 0;
        p.ifidx = WIFI_IF_STA;
        p.encrypt = false;
        const esp_err_t err = esp_now_add_peer(&p);
        if (err == ESP_OK || err == ESP_ERR_ESPNOW_EXIST) {
            memcpy(g_dest_mac, learned_mac, sizeof(g_dest_mac));
            g_peer_added = true;
            ESP_LOGI(TAG, "从机单播对端已就绪: %02x:%02x:%02x:%02x:%02x:%02x", g_dest_mac[0],
                     g_dest_mac[1], g_dest_mac[2], g_dest_mac[3], g_dest_mac[4], g_dest_mac[5]);
        } else {
            ESP_LOGW(TAG, "添加单播 peer 失败: %s（继续用广播）", esp_err_to_name(err));
            return kBroadcast;
        }
    }
    return g_dest_mac;
}

/* 遥测（5Hz）：主机显示实时距离 + 判断从机在线 */
volatile uint32_t g_tlm_ms = 0;
/* 2026-11-18：最后一次收到从机**任何**包（遥测或事件）的时刻。
   主页"从机已连接"用这个判，不再只看遥测 —— 遥测 5Hz 被 WiFi 忙挤掉几帧时
   会误报「从机未连接」，用户明明能开车。 */
volatile uint32_t g_any_rx_ms = 0;
volatile uint16_t g_tlm_mm = 0;
volatile int g_tlm_state = 0;
volatile uint8_t g_tlm_flags = 0;
volatile uint8_t g_tlm_fps = 0;
volatile uint16_t g_tlm_obs_mm = 0;   /* 从机实际生效阈值 */
volatile uint16_t g_tlm_fall_mm = 0;
uint8_t g_exp_seq = 0;

/* 心跳周期。从机扫描时每个信道停 400ms，13 个信道一轮 5.2 秒；
   200ms 一个包 => 无论从机停在哪一信道，400ms 窗口内至少撞到 2 个包，
   必然完成对频。之前「单发一次」的方案实测 92% 概率被错过（C3 一直快闪）。 */
constexpr int kHeartbeatMs = 200;
/* 单次 Send 的即时连发：让「说一句就走」的第一下也有较大概率命中 */
constexpr int kBurstCount = 3;
constexpr int kBurstGapMs = 8;

std::mutex g_mu;
std::atomic<bool> g_running{false};
uint8_t g_seq = 0;
uint8_t g_cfg_seq = 0;
esp_timer_handle_t g_hb_timer = nullptr;

/* 当前指令（心跳据此重发） */
int g_steer = 0;
int g_throttle = 0;
uint8_t g_src = 0;          /* 0 = 语音/系统，1 = 网页遥控（心跳必须沿用） */
bool g_hold = false;        /* true = 有速度指令，需要心跳维持 */
int64_t g_expire_us = 0;    /* 到期时刻；0 = 无时限（持续指令） */

int64_t NowUs() { return esp_timer_get_time(); }

bool SendRawLocked(int steer, int throttle, uint16_t ms, uint8_t src = 0) {
    CarCmd c = {};
    c.magic = kCarMagic;
    c.steer = static_cast<int8_t>(steer);
    c.throttle = static_cast<int8_t>(throttle);
    c.ms = ms;
    c.seq = g_seq++;
    c.src = src;

    /* CRC = 前 7 字节异或（与从机算法一致） */
    uint8_t crc = 0;
    for (int i = 0; i < 7; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&c)[i];
    }
    c.crc = crc;

    esp_err_t err = esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&c), sizeof(c));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_send 失败: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

void HeartbeatCb(void*) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_running) return;

    const int64_t now = NowUs();
    const bool active = g_hold && (g_expire_us == 0 || g_expire_us > now);
    if (active) {
        uint16_t remain_ms = 0;   /* 0 = 一直跑到下一条（持续指令） */
        if (g_expire_us > 0) {
            int64_t r = (g_expire_us - now) / 1000;
            if (r < 1) r = 1;
            remain_ms = static_cast<uint16_t>(r);
        }
        SendRawLocked(g_steer, g_throttle, remain_ms, g_src);
    } else {
        if (g_hold) {
            ESP_LOGI(TAG, "指令到期，发停止包");
        }
        g_steer = 0;
        g_throttle = 0;
        g_hold = false;
        g_expire_us = 0;
        SendRawLocked(0, 0, 0, g_src); /* 空闲心跳：帮从机对频，同时保证车是停的 */
    }
}

/* 从机 → 主机：拦截事件（2026-11-12）
   ⚠️ 运行在 WiFi 任务上下文，这里只做轻量保存 + SendMcpMessage（内部会 Schedule
   到主任务），绝不能直接碰 UI/电机。 */
/* 发送完成回调（跑在 WiFi 任务）：只 +1，不碰任何 UI/锁 */
void OnEspNowSent(const esp_now_send_info_t* info, esp_now_send_status_t status) {
    (void)info;
    (void)status;
    ++g_tx_done;
}

void OnEspNowRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    if (data == nullptr)
        return;

    // Only validated telemetry/events may refresh connectivity or change the destination.
    /* ── 遥测（5Hz）：只更新状态，不打扰任何任务 ── */
    if (len == static_cast<int>(sizeof(CarTelemetry))) {
        CarTelemetry t;
        memcpy(&t, data, sizeof(t));
        if (t.magic != CAR_TLM_MAGIC) return;

        /* ⚠️ 只算 crc 字段之前（索引 0~9）。之前写 11 把 crc 自身也异或
           进去，接收端得 0，所有遥测被丢 → 「动作正常但显示从机未连接」。 */
        uint8_t crc = 0;
        for (int i = 0; i < 10; ++i) {
            crc ^= reinterpret_cast<const uint8_t*>(&t)[i];
        }
        if (crc != t.crc) {
            /* 限流日志：区分「包没到」和「CRC 对不上」 */
            static uint32_t bad = 0;
            if ((++bad % 50) == 1) {
                ESP_LOGW(TAG, "遥测 CRC 错: 收到 %02x 算出 %02x（累计 %u 个）",
                         t.crc, crc, static_cast<unsigned>(bad));
            }
            return;
        }

        LearnPeer(info);
        g_any_rx_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        g_tlm_ms = g_any_rx_ms;
        g_tlm_mm = t.mm;
        g_tlm_state = t.state;
        g_tlm_flags = t.flags;
        g_tlm_fps = t.fps;
        g_tlm_obs_mm = t.obstacle_mm;
        g_tlm_fall_mm = t.fall_mm;
        return;
    }

    if (len != static_cast<int>(sizeof(CarEventRaw))) return;

    CarEventRaw e;
    memcpy(&e, data, sizeof(e));
    if (e.magic != kEvtMagic) return;

    uint8_t crc = 0;
    for (int i = 0; i < 15; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&e)[i];
    }
    if (crc != e.crc || (e.type != 1 && e.type != 2))
        return;

    LearnPeer(info);
    g_any_rx_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);

    g_blk_type = e.type;
    g_blk_mm = e.mm;
    g_blk_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    g_blk_count = g_blk_count + 1;

    const char* what = (e.type == 2) ? "前方悬空（防跌落）" : "前方有障碍（防碰撞）";
    ESP_LOGW(TAG, "从机拦截: %s %umm", what, static_cast<unsigned>(e.mm));

    /* 让大模型知道是什么拦的：主动发一条 MCP notification。
       服务端不支持 notification 时会忽略，不影响本地；
       MCP 工具 self.car.distance 的 get 也会返回同一条，双保险。 */
    char payload[320];
    snprintf(payload, sizeof(payload),
             "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\","
             "\"params\":{\"level\":\"warning\",\"logger\":\"car_guard\","
             "\"data\":\"%s，距离 %u 厘米，已自动停车，前进被拒绝\"}}",
             what, static_cast<unsigned>(e.mm / 10));
    Application::GetInstance().SendMcpMessage(payload);
}
}  // namespace

EspNowLink& EspNowLink::Get() {
    static EspNowLink inst;
    return inst;
}

bool EspNowLink::Running() const { return g_running; }

/* 等上一包真正发出去。⚠️ 不要在这里拿 g_mu：调用点都在 Send/SendHead 返回之后，
   再拿锁会和心跳定时器抢锁，反而把 httpd 拖住。 */
bool EspNowLink::WaitTxDone(int ms) {
    if (!g_running)
        return false;
    const uint32_t start = g_tx_done;
    const int64_t t0 = esp_timer_get_time();
    while (g_tx_done == start) {
        if ((esp_timer_get_time() - t0) / 1000 >= ms)
            return false;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return true;
}

bool EspNowLink::StartLocked() {
    if (g_running) return true;

    /* ⚠️ 2026-11-12：不再容忍 ESP_ERR_ESPNOW_INTERNAL。
       WiFi 没起来时 esp_now_init 常返回 INTERNAL，旧代码当成成功继续走，
       结果 g_running=true 但实际没通 —— 表现为「永远显示从机未连接」而且
       再也不会重试。现在一律返回 false，交给上调用的 2 秒重试。 */
    esp_err_t err = esp_now_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init 失败: %s（WiFi 还没起来？）", esp_err_to_name(err));
        return false;
    }

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, kBroadcast, sizeof(kBroadcast));
    peer.channel = 0;              /* 0 = 跟随当前 WiFi 信道 */
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    err = esp_now_add_peer(&peer);
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "esp_now_add_peer 失败: %s", esp_err_to_name(err));
        esp_now_deinit();
        return false;
    }

    /* 接收拦截事件。每次启动都注册一次 —— esp_now_deinit() 会把回调一起清掉，
       用 static 标记跳过第二次会导致「Stop 再 Start 后收不到上报」。 */
    esp_now_register_recv_cb(OnEspNowRecv);
    esp_now_register_send_cb(OnEspNowSent);

    /* ⚠️ 2026-11-18：主机也必须关 WiFi 省电。
       默认 WIFI_PS_MIN_MODEM 时射频周期休眠，发送要等唤醒窗口 ——
       实测主机 10Hz 发 46 包、从机只收到 4/s（丢 90%），头包 25Hz 时全丢。
       小车模式本来就用电池，但「发得出去」是第一位。 */
    {
        const esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
        if (ps_err != ESP_OK) {
            ESP_LOGW(TAG, "关 WiFi 省电失败: %s", esp_err_to_name(ps_err));
        }
    }

    g_running = true;
    g_peer_added = false;  // Deinitialization removes all unicast peers.
    g_src = 0;
    g_hold = false;
    g_expire_us = 0;

    if (g_hb_timer == nullptr) {
        const esp_timer_create_args_t args = {
            .callback = &HeartbeatCb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "espnow_hb",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &g_hb_timer) != ESP_OK) {
            ESP_LOGW(TAG, "心跳定时器创建失败，退化为单发模式");
            g_hb_timer = nullptr;
        }
    }
    if (g_hb_timer != nullptr) {
        esp_timer_stop(g_hb_timer);
        esp_timer_start_periodic(g_hb_timer, kHeartbeatMs * 1000ULL);
    }

    uint8_t ch = 0;
    wifi_second_chan_t sec = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&ch, &sec);
    ESP_LOGI(TAG, "ESP-NOW 就绪，广播信道=%u，心跳 %dms", ch, kHeartbeatMs);
    return true;
}

bool EspNowLink::Start() {
    std::lock_guard<std::mutex> lk(g_mu);
    return StartLocked();
}

void EspNowLink::Stop() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_running) return;
    if (g_hb_timer != nullptr) {
        esp_timer_stop(g_hb_timer);
    }
    esp_now_del_peer(kBroadcast);
    esp_now_deinit();
    g_running = false;
    g_steer = 0;
    g_throttle = 0;
    g_src = 0;
    g_hold = false;
    g_expire_us = 0;
    ESP_LOGW(TAG, "ESP-NOW 已停止");
}

bool EspNowLink::Send(int steer, int throttle, uint16_t ms, uint8_t src) {
    if (steer > 100) steer = 100;
    if (steer < -100) steer = -100;
    if (throttle > 100) throttle = 100;
    if (throttle < -100) throttle = -100;

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked()) return false;

    g_steer = steer;
    g_throttle = throttle;
    g_src = src;
    g_hold = (steer != 0 || throttle != 0);
    /* ms>0：到点自动停（心跳到点转 stop）；ms=0 且带速度：持续，
       由下一次 Send/stop 结束 —— 与原语义一致 */
    g_expire_us = (g_hold && ms > 0) ? (NowUs() + static_cast<int64_t>(ms) * 1000) : 0;

    /* 2026-11-18 关键修复「遥控一顿一顿」：
       网页摇杆是 25Hz 连续发的，再 3 连发 + 每发之间 delay(8ms) 就等于
       75 包/秒，而且这 16ms 是在 httpd 单任务里抱着 g_mu 阻塞的 ——
       心跳定时器也跟着抢不到锁，空口一堵，从机 500ms 自动停就触发，
       车就走一停一停。网页指令只发 1 次（本来就是连续流，丢了下一帧就补上）。
       语音动作是一次性的，仍然 3 连发防丢。 */
    const int burst = (src == 1) ? 1 : kBurstCount;
    bool sent = false;
    for (int i = 0; i < burst; ++i) {
        sent = SendRawLocked(steer, throttle, ms, src) || sent;
        if (i + 1 < burst) {
            vTaskDelay(pdMS_TO_TICKS(kBurstGapMs));
        }
    }
    if (!sent) {
        // Do not let a later heartbeat start a command reported as failed.
        g_steer = g_throttle = 0;
        g_src = 0;
        g_hold = false;
        g_expire_us = 0;
    }
    return sent;
}

bool EspNowLink::SendConfig(int obstacle_mm, int fall_mm, bool enabled) {
    /* 夹紧规则与从机 DistanceGuard::SetThresholds 保持一致，
       避免「主机显示 30、从机实际 40」这种对不上的情况。 */
    if (obstacle_mm < 30) obstacle_mm = 30;
    if (obstacle_mm > 2000) obstacle_mm = 2000;
    if (fall_mm < obstacle_mm + 50) fall_mm = obstacle_mm + 50;
    if (fall_mm > 8000) fall_mm = 8000;

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked()) return false;

    CarCfg c = {};
    c.magic = kCfgMagic;
    c.obstacle_mm = static_cast<uint16_t>(obstacle_mm);
    c.fall_mm = static_cast<uint16_t>(fall_mm);
    c.flags = enabled ? 0x01 : 0x00;
    c.seq = g_cfg_seq++;

    uint8_t crc = 0;
    for (int i = 0; i < 10; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&c)[i];
    }
    c.crc = crc;

    /* 从机在扫描信道时每 400ms 才停在某个信道一次，单发容易错过；
       运动指令用了 3 连发，这里照做。 */
    for (int i = 0; i < kBurstCount; ++i) {
        esp_err_t err = esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&c), sizeof(c));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "配置下发失败: %s", esp_err_to_name(err));
            return false;
        }
        if (i + 1 < kBurstCount) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    ESP_LOGI(TAG, "距离保护配置已下发: 障碍<=%dmm 跌落>=%dmm enabled=%d",
             obstacle_mm, fall_mm, (int)enabled);
    return true;
}

bool EspNowLink::LastBlock(BlockInfo* out) const {
    if (out == nullptr) return false;
    const int type = g_blk_type;
    if (type == 0) return false;

    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    out->type = type;
    out->mm = g_blk_mm;
    out->age_ms = static_cast<uint32_t>(now - g_blk_ms);
    out->count = g_blk_count;
    return true;
}

bool EspNowLink::Status(LinkStatus* out) const {
    if (out == nullptr) return false;
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    const uint32_t last = g_any_rx_ms; /* 从机任何包（遥测或事件），见变量注释 */

    out->age_ms = (last != 0) ? static_cast<uint32_t>(now - last) : 0xFFFFFFFFu;
    out->mm = g_tlm_mm;
    out->state = g_tlm_state;
    out->flags = g_tlm_flags;
    out->fps = g_tlm_fps;
    out->obstacle_mm = g_tlm_obs_mm;
    out->fall_mm = g_tlm_fall_mm;
    /* 2026-11-18：判据从「5 秒内有遥测」改成「6 秒内收到从机任何包」。
       用户实测「车能开、网页却说从机未连接」—— 就是遥测帧被挤掉几帧导致的误报。 */
    out->online = (last != 0) && (out->age_ms < 6000);
    return out->online;
}

bool EspNowLink::SendExplore(int action, int speed_pct, int duration_s) {
    if (speed_pct < 20) speed_pct = 20;
    if (speed_pct > 100) speed_pct = 100;
    if (duration_s <= 0) duration_s = 120;
    if (duration_s > 3600) duration_s = 3600;

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked()) return false;

    // Exploration owns the motors; old movement heartbeats must not take them back.
    g_steer = g_throttle = 0;
    g_src = 0;
    g_hold = false;
    g_expire_us = 0;

    CarExplore e = {};
    e.magic = CAR_EXP_MAGIC;
    e.action = static_cast<uint8_t>(action != 0 ? 1 : 0);
    e.speed_pct = static_cast<uint8_t>(speed_pct);
    e.duration_s = static_cast<uint16_t>(duration_s);
    e.seq = g_exp_seq++;

    uint8_t crc = 0;
    for (int i = 0; i < 6; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&e)[i];
    }
    e.crc = crc;

    /* 探索命令多发两轮：从机可能正好在扫描信道 */
    for (int i = 0; i < 4; ++i) {
        esp_err_t err = esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&e), sizeof(e));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "探索命令发送失败: %s", esp_err_to_name(err));
            return false;
        }
        if (i + 1 < 4) vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGI(TAG, "探索命令: %s speed=%d%% duration=%ds",
             action ? "开始" : "停止", speed_pct, duration_s);
    return true;
}

bool EspNowLink::SendSpeed(int pct) {
    if (pct < 20) pct = 20;
    if (pct > 100) pct = 100;

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked()) return false;

    CarSpeed s = {};
    s.magic = CAR_SPD_MAGIC;
    s.pct = static_cast<uint8_t>(pct);

    uint8_t crc = 0;
    for (int i = 0; i < 5; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&s)[i];
    }
    s.crc = crc;

    /* 4 连发：从机可能在扫信道，单发容易错过（同运动指令的做法） */
    for (int i = 0; i < 4; ++i) {
        esp_err_t err = esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&s), sizeof(s));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "全局速度下发失败: %s", esp_err_to_name(err));
            return false;
        }
        if (i + 1 < 4) vTaskDelay(pdMS_TO_TICKS(15));
    }
    ESP_LOGI(TAG, "全局速度: %d%%", pct);
    return true;
}

/* 2026-11-18 头部动作（点头/摇头/回中）→ C3 从机的双舵机。
   动作在从机本地插值，这里只发一条"做什么、几次、多快"。 */
bool EspNowLink::SendHead(int action, int repeat, int speed_pct, int nod_deg, int shake_deg) {
    /* 2026-11-18 扩到 17：17 =「设定默认姿态」（待机低头 / 唤醒回中），
       从机收到后把它当作停车归位姿态，不再被驾驶呼应顶回 90。 */
    if (action < 1 || action > 17)
        return false;
    if (repeat < 1)
        repeat = 1;
    if (repeat > 5)
        repeat = 5;
    if (speed_pct <= 0)
        speed_pct = 0; /* 0 = 从机沿用上次速度 */
    else {
        if (speed_pct < 30)
            speed_pct = 30;
        // Absolute poses allow the explicitly requested fast lie-down motion.
        const int max_speed = (action == 4) ? 80 : 50;
        if (speed_pct > max_speed)
            speed_pct = max_speed;
    }
    if (nod_deg < 0)
        nod_deg = 0;
    if (nod_deg > 180)
        nod_deg = 180;
    if (shake_deg < 0)
        shake_deg = 0;
    if (shake_deg > 180)
        shake_deg = 180;

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked())
        return false;

    static uint8_t s_head_seq = 0;
    CarHead h = {};
    h.magic = CAR_HEAD_MAGIC;
    h.action = static_cast<uint8_t>(action);
    h.repeat = static_cast<uint8_t>(repeat);
    h.speed_pct = static_cast<uint8_t>(speed_pct);
    h.seq = s_head_seq++;
    h.nod_deg = static_cast<uint8_t>(nod_deg);
    h.shake_deg = static_cast<uint8_t>(shake_deg);

    uint8_t crc = 0;
    for (int i = 0; i < 8; ++i) {
        crc ^= reinterpret_cast<const uint8_t*>(&h)[i];
    }
    h.crc = crc;

    /* 动作包 4 连发（从机可能在扫信道）；但是摇杆角度包（action=4）25Hz 连续发，
       不能每条都 4 连发 + 15ms 间隔，否则 HTTP 线程会被拖住。
       ⚠️ 2026-11-18 晚：摇杆包不能只发一次就完事 —— 它经常紧跟在车包后面，
          ESP-NOW 发送缓冲不够时会直接返回 ESP_ERR_ESPNOW_NO_MEM 被丢掉，
          舵机就停在旧角度（用户看到「边开边摆头，头几乎不动」）。
          所以失败要重试（2ms 间隔，最多 3 次），成功一次就够。 */
    const int burst = (action == 4) ? 1 : 4;
    for (int i = 0; i < burst; ++i) {
        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < (action == 4 ? 3 : 1); ++attempt) {
            err = esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&h), sizeof(h));
            if (err == ESP_OK)
                break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "头部%s下发失败: %s", action == 4 ? "角度" : "动作",
                     esp_err_to_name(err));
            return false;
        }
        if (i + 1 < burst)
            vTaskDelay(pdMS_TO_TICKS(15));
    }
    static const char* kName[] = {"无",       "点头",      "摇头",      "回中",      "角度",
                                  "随机装饰", "放松",      "向左看",    "向右看",    "抬头",
                                  "低头",     "抬头+左看", "抬头+右看", "低头+左看", "低头+右看",
                                  "歪头",     "张望",      "默认姿态"};
    static_assert(sizeof(kName) / sizeof(kName[0]) == 18, "kName 必须覆盖 action 1..17");
    if (action == 4) {
        ESP_LOGD(TAG, "头部角度: nod=%d shake=%d speed=%d%%", nod_deg, shake_deg, speed_pct);
    } else {
        ESP_LOGI(TAG, "头部动作: %s x%d speed=%d%%", kName[action], repeat, speed_pct);
    }
    return true;
}

/* 2026-11-18 车 + 头合并成一条包（网页双摇杆专用）。
   为什么要合并：ESP-NOW 连着两次 esp_now_send，第二个包会把第一个还没发出去的
   缓冲顶掉。实测同请求「头包 + 车包」时从机 163 条里收到 0 条头包；
   单发 10Hz 能到 60%。合并后一次请求只发一包，从机自己拆成车指令 + 舵机角度。 */
bool EspNowLink::SendCmdHead(int steer, int throttle, uint16_t ms, int nod_deg, int shake_deg,
                             int speed_pct, uint8_t src) {
    if (steer > 100)
        steer = 100;
    if (steer < -100)
        steer = -100;
    if (throttle > 100)
        throttle = 100;
    if (throttle < -100)
        throttle = -100;
    if (nod_deg < 0)
        nod_deg = 0;
    if (nod_deg > 180)
        nod_deg = 180;
    if (shake_deg < 0)
        shake_deg = 0;
    if (shake_deg > 180)
        shake_deg = 180;
    if (speed_pct != 0) {
        if (speed_pct < 30)
            speed_pct = 30;
        if (speed_pct > 50)
            speed_pct = 50; /* 2026-11-18 定案：舵机速度上限 50% */
    }

    std::lock_guard<std::mutex> lk(g_mu);
    if (!StartLocked())
        return false;

    /* 心跳状态照样要更新：网页断流后靠 200ms 心跳重发车指令，
       否则从机 500ms 收不到就自动停。 */
    g_steer = steer;
    g_throttle = throttle;
    g_src = src;
    g_hold = (steer != 0 || throttle != 0);
    g_expire_us = (g_hold && ms > 0) ? (NowUs() + static_cast<int64_t>(ms) * 1000) : 0;

    static uint8_t s_cmdh_head_seq = 0;
    CarCmdHead c = {};
    c.magic = CAR_CMDH_MAGIC;
    c.steer = static_cast<int8_t>(steer);
    c.throttle = static_cast<int8_t>(throttle);
    c.ms = ms;
    c.seq = g_seq++;
    c.src = src;
    c.speed_pct = static_cast<uint8_t>(speed_pct);
    c.nod_deg = static_cast<uint8_t>(nod_deg);
    c.shake_deg = static_cast<uint8_t>(shake_deg);
    c.head_seq = s_cmdh_head_seq++;

    uint8_t crc = 0;
    for (int i = 0; i < 7; ++i)
        crc ^= reinterpret_cast<const uint8_t*>(&c)[i];
    c.crc = crc;

    const esp_err_t err =
        esp_now_send(DestLocked(), reinterpret_cast<const uint8_t*>(&c), sizeof(c));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "车+头合并包发送失败: %s", esp_err_to_name(err));
        g_steer = g_throttle = 0;
        g_src = 0;
        g_hold = false;
        g_expire_us = 0;
        return false;
    }
    return true;
}
