#include "websocket_protocol.h"
#include "application.h"
#include "board.h"
#include "settings.h"
#include "system_info.h"

#include <esp_log.h>
#include <freertos/task.h>   // 2026-11-17 修正 ssl_receive 任务优先级
#include <esp_timer.h>       // 2026-11-15 记录最后一包到达时刻（跨模块定责）
#include <esp_wifi.h>        // 2026-11-15 卡音定责：读 AP 信息取 rssi
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <chrono>            // 2026-11-07 下行流 gap 统计
#include "assets/lang_config.h"

#define TAG "WS"

/* 2026-11-15 跨模块诊断出口：最后一包下行音频到达的单调毫秒。
   audio_service.cc 的 AudioOutputTask 拿它给"输出断档"定责 ——
   断档时上游刚来过包 = 设备端 stall；上游也没包 = 上游断供。 */
uint32_t g_ws_last_audio_arrival_ms = 0;

WebsocketProtocol::WebsocketProtocol() { event_group_handle_ = xEventGroupCreate(); }

WebsocketProtocol::~WebsocketProtocol() { vEventGroupDelete(event_group_handle_); }

bool WebsocketProtocol::Start() {
    // Only connect to server when audio channel is needed
    return true;
}

bool WebsocketProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2*)serialized.data();
        bp2->version = htons(version_);
        bp2->type = 0;
        bp2->reserved = 0;
        bp2->timestamp = htonl(packet->timestamp);
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3*)serialized.data();
        bp3->type = 0;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else {
        return websocket_->Send(packet->payload.data(), packet->payload.size(), true);
    }
}

bool WebsocketProtocol::SendText(const std::string& text) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (!websocket_->Send(text)) {
        ESP_LOGE(TAG, "Failed to send text: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }

    return true;
}

bool WebsocketProtocol::IsAudioChannelOpened() const {
    return websocket_ != nullptr && websocket_->IsConnected() && !error_occurred_ && !IsTimeout();
}

void WebsocketProtocol::CloseAudioChannel(bool send_goodbye) {
    (void)send_goodbye;  // Websocket doesn't need to send goodbye message
    websocket_.reset();
}

bool WebsocketProtocol::OpenAudioChannel() {
    Settings settings("websocket", false);
    std::string url = settings.GetString("url");
    std::string token = settings.GetString("token");
    /* ⚠️ 2026-11-07 强制协议 v1（终极对照实验）：A/B 对照铁证 ——
       同网络同一首放歌，C3 板（老固件，协议 v1）完全流畅零断声；
       S3（服务器 OTA 下发 v2/v3 新二进制协议）实测 ws audio stats
       每 ~2 秒一个到达 gap（pkts=1600 gaps=58），听感 1-2 秒没声，
       且播放管线 starve 0%（洞在收到的数据里，设备无责）。
       结论：服务器对新协议设备的音频出流有洞。降回 v1 与 C3 走
       同一条服务路径。若服务器行为确认如此，v1 就是本板的最优解。 */
    /* ✅ 2026-11-20 A/B 复测后改为 **V2**（推翻 2026-11-07 的"强制 V1"结论）。
       同一块 1.54tft 板、同一套三轮长回答（40 秒长回复）实测：
         V1: gap>90ms 共 21 次，gmax 1809ms / 796 / 681，local 空洞 1 次
         V2: gap>90ms 共  7 次，gmax 362ms，local 空洞 0 次
       用户真机体感："这个版本好一点了"。
       ⚠️ 服务端出流状态是会变的，2026-11-07 那次 V2 反而更差（gaps=58/1600）；
       若以后又出现整句静音 1~2 秒的老症状，先来这里改回 1 做复测，别急着重构音频链。
       ⚠️ 副作用：mcp 声明只对 v2+ 上报（见本文件 GetHelloMessage），
       所以 V2 下服务端会下发 MCP 工具、设备端 MCP 控制器会开始工作。 */
    int version = 2;   // 服务器下发值：settings.GetInt("version")
    version_ = version;

    error_occurred_ = false;

    auto network = Board::GetInstance().GetNetwork();
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create websocket");
        return false;
    }

    if (!token.empty()) {
        // If token not has a space, add "Bearer " prefix
        if (token.find(" ") == std::string::npos) {
            token = "Bearer " + token;
        }
        websocket_->SetHeader("Authorization", token.c_str());
    }
    websocket_->SetHeader("Protocol-Version", std::to_string(version_).c_str());
    websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());

    // OnData runs synchronously in the transport's receive task. These timestamps
    // measure application delivery, not TCP packet arrival or server send time.
    struct ReceiveDiagnostics {
        int64_t last_audio_us = 0;
        int64_t last_exit_us = 0;
        int64_t last_slow_log_us = 0;
        int64_t last_gap_log_us = 0;
        uint32_t gaps_since_log = 0;
        uint32_t last_cost_us = 0;
        bool last_binary = false;
        uint32_t json_calls = 0;
        int64_t json_cost_us = 0;
        int64_t binary_max_us = 0;
        int64_t json_max_us = 0;
    };
    websocket_->OnData([this, rx = ReceiveDiagnostics{}](const char* data, size_t len,
                                                         bool binary) mutable {
        const int64_t entry_us = esp_timer_get_time();
        if (binary) {
            const int64_t gap_us = entry_us - rx.last_audio_us;
            if (rx.last_audio_us != 0 && gap_us > 150000 && gap_us <= 2000000) {
                ++rx.gaps_since_log;
                if (entry_us - rx.last_gap_log_us >= 1000000) {
                    ESP_LOGW(TAG,
                             "RX gap: count=%lu audio=%lums since_last_cb_exit=%lums "
                             "prev=%s/%luus json=%lu/%luus",
                             (unsigned long)rx.gaps_since_log, (unsigned long)(gap_us / 1000),
                             (unsigned long)((entry_us - rx.last_exit_us) / 1000),
                             rx.last_binary ? "audio" : "json", (unsigned long)rx.last_cost_us,
                             (unsigned long)rx.json_calls, (unsigned long)rx.json_cost_us);
                    rx.gaps_since_log = 0;
                    rx.last_gap_log_us = entry_us;
                }
            }
            rx.last_audio_us = entry_us;
            rx.json_calls = 0;
            rx.json_cost_us = 0;
            // Delivery gaps include transport delays and time spent in earlier callbacks.
            // A gap alone cannot identify a server, network, or device-side cause.
            /* 2026-11-15 卡音追查：只有 gaps 计数不够 —— 200ms 的 gap 和 1500ms
               的 gap 听感天差地别（前者是抖一下，后者是"整句没声"）。加 gapmax
               记录本窗口内最大到达间隔，并每窗口清零，直接看出断多久。
               rssi 一起打：<-70dBm 时先怀疑网络，别去改设备代码。 */
            static uint32_t ws_pkts = 0, ws_gaps = 0, ws_bytes = 0, ws_gapmax = 0, ws_silent = 0;
            static auto ws_last_arrival = std::chrono::steady_clock::now();
            auto arrival = std::chrono::steady_clock::now();
            if (ws_pkts > 0) {
                auto gap_ms =
                    (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(arrival - ws_last_arrival).count();
                if (gap_ms > 2000) {
                    /* >2s 基本是对话静默（说完等回答），不是出流洞，别污染 gapmax */
                    ws_silent++;
                } else {
                    if (gap_ms > 150) {
                        ws_gaps++;
                    }
                    if (gap_ms > ws_gapmax) {
                        ws_gapmax = gap_ms;
                    }
                }
                // Count subsequent deliveries until the first packet at/after 100ms.
                // This excludes the recovery packet and includes the boundary packet;
                // bursts can originate at the server, network, or local receive task.
                static uint32_t burst_last_gap = 0, burst_n = 0;
                static bool burst_track = false;
                static std::chrono::steady_clock::time_point burst_start;
                if (gap_ms > 500) {
                    burst_last_gap = gap_ms;
                    burst_n = 0;
                    burst_start = arrival;
                    burst_track = true;
                } else if (burst_track) {
                    burst_n++;
                }
                if (burst_track &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(arrival - burst_start).count() >= 100) {
                    ESP_LOGW(TAG, "ws 音频交付间隔 %ums，恢复后 %lums 观测到 %u 个后续包",
                             (unsigned)burst_last_gap,
                             (unsigned long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                 arrival - burst_start)
                                 .count(),
                             (unsigned)burst_n);
                    burst_track = false;
                }
            }
            ws_last_arrival = arrival;
            g_ws_last_audio_arrival_ms = (uint32_t)(esp_timer_get_time() / 1000);
            ws_pkts++;
            ws_bytes += len;
            if (ws_pkts % 100 == 0) {
                wifi_ap_record_t ap{};
                int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? (int)ap.rssi : 0;
                ESP_LOGI(TAG,
                         "ws audio stats: pkts=%u gaps=%u gapmax=%ums silent=%u bytes=%u rssi=%d "
                         "cb_audio_max=%luus cb_json_max=%luus rx_prio=%u",
                         ws_pkts, ws_gaps, (unsigned)ws_gapmax, (unsigned)ws_silent,
                         (unsigned)ws_bytes, rssi, (unsigned long)rx.binary_max_us,
                         (unsigned long)rx.json_max_us, (unsigned)uxTaskPriorityGet(nullptr));
                ws_gapmax = 0;
                ws_silent = 0;
                rx.binary_max_us = 0;
                rx.json_max_us = 0;
            }
            if (on_incoming_audio_ != nullptr) {
                if (version_ == 2) {
                    BinaryProtocol2* bp2 = (BinaryProtocol2*)data;
                    bp2->version = ntohs(bp2->version);
                    bp2->type = ntohs(bp2->type);
                    bp2->timestamp = ntohl(bp2->timestamp);
                    bp2->payload_size = ntohl(bp2->payload_size);
                    auto payload = (uint8_t*)bp2->payload;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(
                        AudioStreamPacket{.sample_rate = server_sample_rate_,
                                          .frame_duration = server_frame_duration_,
                                          .timestamp = bp2->timestamp,
                                          .payload = {payload, payload + bp2->payload_size}}));
                } else if (version_ == 3) {
                    BinaryProtocol3* bp3 = (BinaryProtocol3*)data;
                    bp3->type = bp3->type;
                    bp3->payload_size = ntohs(bp3->payload_size);
                    auto payload = (uint8_t*)bp3->payload;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(
                        AudioStreamPacket{.sample_rate = server_sample_rate_,
                                          .frame_duration = server_frame_duration_,
                                          .timestamp = 0,
                                          .payload = {payload, payload + bp3->payload_size}}));
                } else {
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(
                        AudioStreamPacket{.sample_rate = server_sample_rate_,
                                          .frame_duration = server_frame_duration_,
                                          .timestamp = 0,
                                          .payload = {(uint8_t*)data, (uint8_t*)data + len}}));
                }
            }
        } else {
            // Parse JSON data
            auto root = cJSON_ParseWithLength(data, len);
            auto type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(type)) {
                if (strcmp(type->valuestring, "hello") == 0) {
                    ParseServerHello(root);
                } else {
                    if (on_incoming_json_ != nullptr) {
                        on_incoming_json_(root);
                    }
                }
            } else {
                ESP_LOGE(TAG, "Missing message type, data: %s", std::string(data, len).c_str());
            }
            cJSON_Delete(root);
        }
        last_incoming_time_ = std::chrono::steady_clock::now();
        const int64_t cost_us = esp_timer_get_time() - entry_us;
        if (binary) {
            rx.binary_max_us = std::max(rx.binary_max_us, cost_us);
        } else {
            ++rx.json_calls;
            rx.json_cost_us += cost_us;
            rx.json_max_us = std::max(rx.json_max_us, cost_us);
        }
        if (cost_us > 50000 && entry_us - rx.last_slow_log_us >= 1000000) {
            rx.last_slow_log_us = entry_us;
            ESP_LOGW(TAG, "RX slow callback: kind=%s len=%u cost=%luus", binary ? "audio" : "json",
                     (unsigned)len, (unsigned long)cost_us);
        }
        rx.last_binary = binary;
        rx.last_cost_us = (uint32_t)(esp_timer_get_time() - entry_us);
        rx.last_exit_us = esp_timer_get_time();
    });

    websocket_->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Websocket disconnected");
        if (on_audio_channel_closed_ != nullptr) {
            on_audio_channel_closed_();
        }
    });

    ESP_LOGI(TAG, "Connecting to websocket server: %s with version: %d", url.c_str(), version_);
    if (!websocket_->Connect(url.c_str())) {
        ESP_LOGE(TAG, "Failed to connect to websocket server, code=%d", websocket_->GetLastError());
        SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        return false;
    }

    /* ── 2026-11-17 卡顿根因修复 ─────────────────────────────────────────
       78/esp-ml307 的 SSL 接收任务在 esp_ssl.cc:62 固定创建为 prio=1：
           xTaskCreate(..., "ssl_receive", 4096, this, 1, ...)
       播放时 audio_output(7)/audio_input(8)/opus_codec(5) 全都压得住它，
       于是 ssl_receive 读 socket 变慢 → TCP 接收窗口(5760)被填满 →
       服务器停发 → 等它终于被调度时一次读出一大批。
       实测日志正是这个形态：
         · 播放侧 local=0（设备喂数没问题）
         · 断流 629/1041/1677ms 后 100ms 内收到 10~16 包（数据憋在核里）
         · quiet 26~33 帧/128（喇叭露出静音）
       这里在建立连接后把它抬到 6：高于 opus_codec(5)，低于 audio_output(7)，
       保证收包及时又不抢 I2S 喂数。不改 vendored 组件，按任务名修正，
       每次重连都会重新设（Connect 里会重建该任务）。 */
    {
        TaskHandle_t rx = xTaskGetHandle("ssl_receive");
        if (rx != nullptr) {
            /* 2026-11-17 第二轮：prio=6 实测仍出现 ws 断流 921ms 后 100ms
               涌入 17 包（播放侧 gmax=802ms），说明收包任务还是被压住。
               本工程用的是 AMP 内核（无 vTaskCoreAffinitySet，那是 SMP 才有的），
               运行时改不了绑核，只能提优先级：9 高于 audio_input(8)、
               audio_output(7)、opus_codec(5)，仅低于 WiFi 驱动(23)。
               ssl_receive 平时阻塞在 TLS read，只有数据到达才短暂醒来，
               实际 CPU 占用是微秒~毫秒级，不会饿到音频采集。 */
            vTaskPrioritySet(rx, 9);
            ESP_LOGI(TAG, "ssl_receive 优先级 1 → 9（防下行缓冲积压）");
        } else {
            ESP_LOGW(TAG, "未找到 ssl_receive 任务，收包优先级未调整");
        }
    }

    // Send hello message to describe the client
    auto message = GetHelloMessage();
    if (!SendText(message)) {
        return false;
    }

    // Wait for server hello
    EventBits_t bits =
        xEventGroupWaitBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT, pdTRUE,
                            pdFALSE, pdMS_TO_TICKS(10000));
    if (!(bits & WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT)) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }

    return true;
}

std::string WebsocketProtocol::GetHelloMessage() {
    // keys: message type, version, audio_params (format, sample_rate, channels)
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", version_);
    cJSON* features = cJSON_CreateObject();
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#endif
    /* 2026-11-07：v1 对齐 C3 老固件 —— 曾把 mcp 声明限制在 v2+，
       避免服务器按新特性路径出流。
       2026-11-11 修正：v1 下不上报 mcp → 服务端不发 MCP initialize，
       整条工具链（self.led.set / self.camera.take_photo）全部失效，
       日志里连「未下发 vision 能力」都不出现，AI 只能凭空编造。
       features 只是 JSON 能力协商，音频帧格式仍由 version 决定（v1 不变），
       故改为无条件上报。若音频回到每 2 秒断声，把 mcp 声明夹回 v2+ 即可。 */
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
    AddTextFontCapabilities(root);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void WebsocketProtocol::ParseServerHello(const cJSON* root) {
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (transport == nullptr || strcmp(transport->valuestring, "websocket") != 0) {
        ESP_LOGE(TAG, "Unsupported transport: %s", transport->valuestring);
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    xEventGroupSetBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT);
}
