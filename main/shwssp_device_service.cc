#include "shwssp_device_service.h"

//——————————————— SH远程唤醒部分：文件说明 ———————————————
// 本文件实现 SHWSSP 平台接入：报名 -> 注册 -> WSS 长连接 -> 上报 / 收命令。
// 支持两套接入协议，编译期二选一（menuconfig -> SHWSSP 平台接入）：
//   CONFIG_SHWSSP_PROTOCOL_OPEN     : 开源 / API 开放平台（uuid + api_key）
//   CONFIG_SHWSSP_PROTOCOL_OFFICIAL : 官方授权协议（uuid + ENROLL_TOKEN 签名 + 审批）
// 所有可调参数都在 menuconfig（sdkconfig）里，本文件不再单独放配置文件。
// 本工程中所有相关改动都用分割线标出，全局搜索 "SH远程唤醒" 即可定位。
//———————————————————————————————————————————————
#include "application.h"
//——————————————— SH远程唤醒部分：读取音量用于上报 ———————————————
#include "audio/audio_codec.h"
//———————————————————————————————————————————————
#include "board.h"
#include "ota.h"
#include "settings.h"
#include "system_info.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/md.h>
#include <sys/time.h>
#include <time.h>

#include <cctype>
#include <cstring>
#include <ctime>
#include <strings.h>  // [SH远程唤醒] strcasecmp：唤醒指令大小写不敏感

#define TAG "SHWSSP"

//——————————————— SH远程唤醒部分：配置映射（全部来自 menuconfig） ———————————————
// 所有可调参数都在 menuconfig -> "SHWSSP 平台接入" 里，本文件只做名字映射，
// 方便代码里用短名字，不再维护第二份配置文件。
#include <sdkconfig.h>

#if CONFIG_SHWSSP_PROTOCOL_OPEN
#define SHWSSP_USE_OPEN_PROTOCOL 1
#define SHWSSP_PROTOCOL_NAME "open"
#else
#define SHWSSP_USE_OPEN_PROTOCOL 0
#define SHWSSP_PROTOCOL_NAME "official"
#endif

#define SHWSSP_API_KEY CONFIG_SHWSSP_API_KEY
#define SHWSSP_CATEGORY CONFIG_SHWSSP_CATEGORY
#define SHWSSP_UUID_PREFIX CONFIG_SHWSSP_UUID_PREFIX
#define SHWSSP_UUID_SUFFIX_LEN CONFIG_SHWSSP_UUID_SUFFIX_LEN
#define SHWSSP_UUID_SALT CONFIG_SHWSSP_UUID_SALT
#define SHWSSP_WAKE_COMMAND CONFIG_SHWSSP_WAKE_COMMAND
#define SHWSSP_DEVICE_NAME CONFIG_SHWSSP_DEVICE_NAME
// 型号留空时回落到当前 SDK 的板型名（BOARD_TYPE），见 DeviceModel()
#define SHWSSP_DEVICE_MODEL DeviceModel()
#define SHWSSP_REPORT_INTERVAL_MS (CONFIG_SHWSSP_REPORT_INTERVAL_SEC * 1000)
// 唤醒时每步状态切换之间的轮询间隔（menuconfig 可调，默认 10ms）
#define SHWSSP_WAKE_STEP_DELAY_MS CONFIG_SHWSSP_WAKE_STEP_DELAY_MS

// 官方协议的平台级入网口令（与平台同批通用固件一致，固定写死）
#define SHWSSP_ENROLL_TOKEN ""

// 连接槽位：避开主协议（0/1），4G 板子上每个槽位对应一路 modem 连接
#define SHWSSP_HTTP_CONNECT_ID 2
#define SHWSSP_WS_CONNECT_ID 3

// 任务栈与优先级：优先级 1 与主任务同级、低于音频与激活流程，
// 保证"小智这边优先"，平台连接只在不忙时推进。
#define SHWSSP_TASK_STACK 10240
#define SHWSSP_TASK_PRIORITY 1
//———————————————————————————————————————————————

//——————————————— SH远程唤醒部分：设备型号 ———————————————
// menuconfig 里“设备型号”留空时，自动用当前 SDK 配置的板型名（BOARD_TYPE），
// 例如 atk-dnesp32s3-box —— 和官方小智连接服务器时上报的硬件型号保持一致。
static const char* DeviceModel() {
    return (CONFIG_SHWSSP_DEVICE_MODEL[0] != '\0') ? CONFIG_SHWSSP_DEVICE_MODEL : BOARD_TYPE;
}
//———————————————————————————————————————————————

//——————————————— SH远程唤醒部分：设备状态名 ———————————————
// 上报 / 回执里统一用可读字符串，平台侧不用猜数字含义。
static const char* DeviceStateName(DeviceState state) {
    switch (state) {
        case kDeviceStateStarting:
            return "starting";
        case kDeviceStateWifiConfiguring:
            return "wifi_configuring";
        case kDeviceStateIdle:
            return "idle";
        case kDeviceStateConnecting:
            return "connecting";
        case kDeviceStateListening:
            return "listening";
        case kDeviceStateSpeaking:
            return "speaking";
        case kDeviceStateUpgrading:
            return "upgrading";
        case kDeviceStateActivating:
            return "activating";
        case kDeviceStateAudioTesting:
            return "audio_testing";
        case kDeviceStateFatalError:
            return "fatal_error";
        default:
            return "unknown";
    }
}
//———————————————————————————————————————————————


// ── 设备版本与构建日期：直接读固件镜像里的 app 描述 ──────────────────
// esp_app_desc_t 由构建系统写入（version 来自根目录 CMakeLists.txt 的 PROJECT_VER，
// date/time 为编译时的 __DATE__/__TIME__），所以版本天然跟随小智版本、
// 构建日期天然是编译当天，不需要任何手工同步。
#define SHWSSP_DEVICE_VER FirmwareVersion()
#define SHWSSP_DEVICE_BUILD FirmwareBuildDate()

// 签名时间戳 / WS ts 都需要真实时间：2016-01-01 之后才认为 NTP 已同步
#define SHWSSP_MIN_VALID_UNIX_TIME 1451606400

// 固件版本：来自 app 描述（根目录 CMakeLists.txt 的 PROJECT_VER）
static std::string FirmwareVersion() {
    auto desc = esp_app_get_description();
    return (desc != nullptr && desc->version[0] != '\0') ? std::string(desc->version) : "unknown";
}

// 构建日期：app 描述里的编译日期（__DATE__ / __TIME__），每次编译自动更新
static std::string FirmwareBuildDate() {
    auto desc = esp_app_get_description();
    if (desc == nullptr || desc->date[0] == '\0') {
        return "unknown";
    }
    return std::string(desc->date) + " " + std::string(desc->time);
}

ShwsspDeviceService::~ShwsspDeviceService() {
    Stop();
}

void ShwsspDeviceService::Start() {
    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        if (running_) {
            ESP_LOGW(TAG, "SHWSSP 服务已在运行中");
            return;
        }
        running_ = true;
    }

    //——————————————— SH远程唤醒部分：启动横幅（黄色，便于串口一眼看到） ———————————————
    // 启动时就打印"走哪套协议、连哪个地址"，排查时不用猜固件是哪一版。
    ESP_LOGW(TAG, "========== 启动 SHWSSP: 协议=%s 地址=%s 路径=%s ==========",
             SHWSSP_PROTOCOL_NAME, CONFIG_SHWSSP_HTTP_BASE, CONFIG_SHWSSP_WS_PATH);
#if SHWSSP_USE_OPEN_PROTOCOL
    if (strlen(SHWSSP_API_KEY) == 0) {
        ESP_LOGE(TAG, "开源协议未配置 API Key（menuconfig -> SHWSSP_API_KEY），将无法报名");
    } else {
        // 只打长度，不把 Key 明文写进日志
        ESP_LOGW(TAG, "开源协议 API Key 已配置（长度 %u）",
                 static_cast<unsigned>(strlen(SHWSSP_API_KEY)));
    }
#endif
    //———————————————————————————————————————————————

    BaseType_t ret = xTaskCreate(
        [](void* arg) {
            auto self = static_cast<ShwsspDeviceService*>(arg);
            self->WorkerLoop();
            vTaskDelete(nullptr);
        },
        "shwssp", SHWSSP_TASK_STACK, this, SHWSSP_TASK_PRIORITY, &task_);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "创建 SHWSSP 任务失败");
        task_ = nullptr;
        running_ = false;
    }
}

void ShwsspDeviceService::Stop() {
    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        if (!running_ && task_ == nullptr) {
            return;
        }
        running_ = false;
    }

    // 断网时本函数由主任务（网络事件回调）调用，**不能长时间阻塞主任务**，
    // 否则界面/按键/唤醒都会卡住。这里只做最长 100ms 的礼貌等待给任务收尾，
    // 任务若正卡在 HTTP/TLS 里就让它自己超时退出（退出时会自行清理并置 task_）。
    for (int i = 0; i < 2 && task_ != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // 主动断开底层连接，促使卡在网络调用里的任务尽快返回
    std::unique_ptr<WebSocket> ws;
    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        ws = std::move(ws_);
        connected_ = false;
    }
    ws.reset();
    ESP_LOGW(TAG, "SHWSSP 服务已停止");
}

void ShwsspDeviceService::WorkerLoop() {
    //——————————————— SH远程唤醒部分：服务器证书校验开关 ———————————————
    // 打开时必须走 https/wss，证书由 ESP-IDF 内置根证书库（crt_bundle）校验；
    // 校验的是根证书，平台续签叶子证书不会导致设备连不上。
#if CONFIG_SHWSSP_TLS_VERIFY
    if (strncmp(CONFIG_SHWSSP_HTTP_BASE, "https://", 8) != 0) {
        ESP_LOGE(TAG, "已开启服务器证书校验，但平台地址不是 https：%s，拒绝连接",
                 CONFIG_SHWSSP_HTTP_BASE);
        running_ = false;
        return;
    }
    ESP_LOGW(TAG, "服务器证书校验：已启用（根证书，crt_bundle）");
#else
    ESP_LOGW(TAG, "服务器证书校验：已关闭（仅调试用，正式环境请打开）");
#endif
    //———————————————————————————————————————————————

    device_uuid_ = Uuid();
    bind_hint_logged_ = false;  // [SH远程唤醒] 换了 UUID 就重新提示一次
    // 身份横幅：用来一眼确认"烧进去的是哪一版固件、UUID 是哪一个"
    ESP_LOGW(TAG, "==== SHWSSP 启动: UUID=%s 固件=%s 构建=%s 盐=\"%s\" 序号=%ld ====",
             device_uuid_.c_str(), SHWSSP_DEVICE_VER.c_str(), SHWSSP_DEVICE_BUILD.c_str(),
             SHWSSP_UUID_SALT, static_cast<long>(UuidSequence()));
    // 先读一次密钥（顺带处理"密钥属于旧 UUID"的情况），再报告状态
    device_secret_ = LoadSecret();
    if (credential_mismatch_) {
        credential_mismatch_ = false;
        ClearCredential();
    }
    ESP_LOGI(TAG, "NVS 密钥状态: %s", device_secret_.empty() ? "未入库(将走报名流程)" : "已入库(有密钥)");

    // 注册失败的重试截止时间（毫秒时间戳），0 表示不等
    int64_t next_attempt_at_ms = 0;
    /* 2026-11-20 用户要求：未绑定的注册只在开机后 1 分钟内尝试。
       绑定之后这个服务的注册部分本来就"用不到"；一直没绑定说明用户不用
       远程唤醒，再每几分钟做一次 TLS 只是白烧内存（本板 largest 只剩 5KB）。 */
    const int64_t svc_start_ms = esp_timer_get_time() / 1000;

    while (running_) {
        const int64_t now_ms = esp_timer_get_time() / 1000;

        /* 2026-11-20 用户要求：对话期间不做平台注册 —— 每次注册都是一次完整
           TLS 握手（实测 ~750ms CPU + 几十 KB 堆峰值），而本板对话中
           free SRAM 只剩 14KB 左右，正是最容易把音频/连接拖崩的时刻。
           平台注册只在待机（idle）时有意义：它就是为了"远程唤醒"。
           已经连上 WS 时不走这里（RunRegisterAndWs 内部阻塞），所以只影响重连。 */
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            SleepMs(kIdleSliceMs);
            continue;
        }

        /* 开机窗口已过、且一次都没绑定成功 → 直接退出整个注册任务，
           重启前不再做任何 TLS（省下的都是对话时要用的内存）。 */
        if (unbound_ && now_ms - svc_start_ms > kUnboundWindowMs) {
            ESP_LOGW(TAG, "开机 %d 秒内未绑定，停止平台注册（重启后才会再试）",
                     (int)(kUnboundWindowMs / 1000));
            running_ = false;
            break;
        }

        if (next_attempt_at_ms != 0) {
            if (now_ms < next_attempt_at_ms) {
                // 退避等待期间（例如系统时间还没同步）不要空转重试
                SleepMs(kIdleSliceMs);
                continue;
            }
            next_attempt_at_ms = 0;
        }

        device_secret_ = LoadSecret();
        if (credential_mismatch_) {
            // UUID 变了（如统一大写）导致旧密钥失效：立刻作废重新报名，不空转等 1001 连败
            credential_mismatch_ = false;
            ClearCredential();
            unauthorized_count_ = 0;
            continue;
        }
        if (!device_secret_.empty()) {
            // 已有密钥：注册 + 长连接
            RunRegisterAndWs();
#if !CONFIG_SHWSSP_AUTO_RECONNECT
            //——————————————— SH远程唤醒部分：断线自动重连开关 ———————————————
            // 未勾选“断线自动重连”时，一次连接结束就停止服务，等网络恢复或重启。
            if (running_) {
                ESP_LOGW(TAG, "断线自动重连已关闭，停止平台服务");
                running_ = false;
            }
            //———————————————————————————————————————————————
#endif
            if (unauthorized_count_ >= 5) {
                // 连续认证失败：判定旧密钥失效，清密钥回报名（自动降级自愈）
                ESP_LOGE(TAG, "注册连续认证失败 %d 次，清除密钥并重新报名", unauthorized_count_);
                ClearCredential();
                device_secret_.clear();
                unauthorized_count_ = 0;
                continue;
            }
            if (unauthorized_count_ > 0) {
                ESP_LOGE(TAG, "认证失败 %d/5 次，连续 5 次将自动清除密钥并重新报名",
                         unauthorized_count_);
            }
        } else {
            RunEnrollFlow();
        }

        /* 2026-11-20：未绑定（code=1002）时指数退避 15→30→60→120 秒。
           原来固定 5 秒一次，等于每 5 秒做一次完整 TLS 握手（每次 ~750ms），
           而本板只剩十几 KB SRAM，日志里那串 `SSL receive failed -76`
           就是握手期失败的痕迹。注册成功（1003）后退避归零、恢复 5 秒。 */
        int32_t delay_ms = kRegisterRetryIntervalMs;
        if (unbound_) {
            if (unbound_backoff_ms_ <= 0) {
                unbound_backoff_ms_ = 15000;
            } else if (unbound_backoff_ms_ < kUnboundBackoffMaxMs) {
                unbound_backoff_ms_ *= 2;
                if (unbound_backoff_ms_ > kUnboundBackoffMaxMs) {
                    unbound_backoff_ms_ = kUnboundBackoffMaxMs;
                }
            }
            delay_ms = unbound_backoff_ms_;
            ESP_LOGW(TAG, "未绑定：%d 秒后再试注册（已退避，避免反复 TLS 握手）",
                     (int)(delay_ms / 1000));
        } else {
            unbound_backoff_ms_ = 0;
        }
        next_attempt_at_ms = esp_timer_get_time() / 1000 + delay_ms;
    }

    std::unique_ptr<WebSocket> ws;
    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        ws = std::move(ws_);
        connected_ = false;
        task_ = nullptr;
    }
    ws.reset();
    ESP_LOGI(TAG, "SHWSSP 工作任务退出");
}

// ── ① 报名 → ② 轮询审批 → ③ 领钥 ─────────────────────────────────────
void ShwsspDeviceService::RunEnrollFlow() {
    //——————————————— SH远程唤醒部分：按协议分流报名 ———————————————
    // 开源协议（默认）：一次 enroll-with-key 直接拿 device_secret，没有审批轮询；
    // 官方协议：ENROLL_TOKEN 签名报名 -> 轮询审批 -> claim 领钥。
    if (SHWSSP_USE_OPEN_PROTOCOL) {
        RunOpenEnrollFlow();
        return;
    }
    //———————————————————————————————————————————————
    ESP_LOGW(TAG, "[报名] 官方协议：开始报名，UUID=%s", device_uuid_.c_str());

    std::string body = BuildSignedBody(SHWSSP_ENROLL_TOKEN, true);
    if (body.empty()) {
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    std::string response;
    if (!HttpPostJson("/api/device/enroll", body, response)) {
        ESP_LOGW(TAG, "[报名] 失败，%d 秒后重试", kEnrollRetryIntervalMs / 1000);
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    cJSON* root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        ESP_LOGE(TAG, "[报名] 响应不是合法 JSON: %s", response.c_str());
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }
    cJSON* message = cJSON_GetObjectItem(root, "message");
    ESP_LOGW(TAG, "[报名] %s", cJSON_IsString(message) ? message->valuestring : "已提交");
    cJSON_Delete(root);

    // 轮询审批状态，直到 approved / rejected
    int server_error_count = 0;
    while (running_) {
        SleepMs(kPollIntervalMs);

        std::string status_response;
        int status_code = 0;
        if (!HttpGetJson("/api/device/enroll/status?uuid=" + device_uuid_, status_response,
                         &status_code)) {
            if (status_code == 500) {
                // 平台侧该 UUID 的记录坏了：enroll 返回 200 但 status 稳定 500。
                // 连续几次确认后换一个 UUID 重来（平台删设备时未同步清 enrollment 导致）。
                server_error_count++;
                ESP_LOGW(TAG, "[审批] 平台返回 500（坏记录）%d/%d 次", server_error_count,
                         kMaxEnrollServerErrors);
                if (server_error_count >= kMaxEnrollServerErrors) {
                    AdvanceUuidSequence();
                    device_uuid_ = Uuid();
                    bind_hint_logged_ = false;  // [SH远程唤醒] 新 UUID 需要重新提示绑定
                    ESP_LOGW(TAG, "[审批] 换用新 UUID 重新报名: %s", device_uuid_.c_str());
                    return;  // 回到 WorkerLoop 重新走报名流程
                }
            } else {
                ESP_LOGW(TAG, "[审批] 查询失败，继续轮询");
            }
            continue;
        }
        server_error_count = 0;

        cJSON* st = cJSON_Parse(status_response.c_str());
        if (st == nullptr) {
            continue;
        }
        cJSON* status = cJSON_GetObjectItem(st, "status");
        std::string status_str = cJSON_IsString(status) ? status->valuestring : "";
        cJSON_Delete(st);

        if (status_str == "approved") {
            ESP_LOGW(TAG, "[审批] 已批准，开始领钥");
            break;
        }
        if (status_str == "rejected") {
            ESP_LOGE(TAG, "[审批] 被平台驳回，停止轮询");
            SleepMs(kEnrollRetryIntervalMs);
            return;
        }
        ESP_LOGI(TAG, "[审批] 当前状态: %s，继续等待",
                 status_str.empty() ? "unknown" : status_str.c_str());
    }

    if (!running_) {
        return;
    }

    // 领钥（仍用 ENROLL_TOKEN 签名）
    // 领钥：只发 4 个字段（多传字段平台会 422 extra_forbidden）
    body = BuildSignedBody(SHWSSP_ENROLL_TOKEN, false);
    if (body.empty() || !HttpPostJson("/api/device/enroll/claim", body, response)) {
        ESP_LOGE(TAG, "[领钥] 失败，稍后重试");
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        ESP_LOGE(TAG, "[领钥] 响应不是合法 JSON");
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }
    cJSON* secret = cJSON_GetObjectItem(root, "device_secret");
    if (!cJSON_IsString(secret) || strlen(secret->valuestring) == 0) {
        cJSON* claim_msg = cJSON_GetObjectItem(root, "message");
        ESP_LOGE(TAG, "[领钥] 未拿到 device_secret: %s",
                 cJSON_IsString(claim_msg) ? claim_msg->valuestring : response.c_str());
        cJSON_Delete(root);
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }
    SaveSecret(secret->valuestring);
    device_secret_ = secret->valuestring;
    cJSON_Delete(root);
    ESP_LOGW(TAG, "[领钥] 成功，密钥已写入 NVS（命名空间 shwssp）");
}

//——————————————— SH远程唤醒部分：开源协议报名 ———————————————
// 开源 / API 开放平台（《开源设备接入_API开放平台完整指南_通用版.md》第 2 节）：
//   POST /api/device/enroll-with-key
//   {"uuid": "...", "api_key": "sh-...", "name": ..., "model": ..., "category": ...}
// 返回 data.device_secret 就是本机专属密钥，直接写 NVS；没有"等审批"这一步。
// 之后的 /api/device/register 与 WSS 长连接和官方协议完全一致，所以复用后面的代码。
void ShwsspDeviceService::RunOpenEnrollFlow() {
    ESP_LOGW(TAG, "[报名] 开源协议：UUID=%s 分类=%s", device_uuid_.c_str(), SHWSSP_CATEGORY);

    if (strlen(SHWSSP_API_KEY) == 0) {
        ESP_LOGE(TAG, "[报名] 未配置 API Key，请到 menuconfig -> SHWSSP 平台接入里填写 API Key");
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "uuid", device_uuid_.c_str());
    cJSON_AddStringToObject(root, "api_key", SHWSSP_API_KEY);
    cJSON_AddStringToObject(root, "name", SHWSSP_DEVICE_NAME);
    cJSON_AddStringToObject(root, "model", SHWSSP_DEVICE_MODEL);
    cJSON_AddStringToObject(root, "category", SHWSSP_CATEGORY);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string body = json_str != nullptr ? json_str : "";
    cJSON_free(json_str);
    cJSON_Delete(root);
    if (body.empty()) {
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    std::string response;
    if (!HttpPostJson("/api/device/enroll-with-key", body, response)) {
        // 常见原因：403 Key 无效 / 409 uuid 已被别的设备占用 / 422 uuid 格式不对
        ESP_LOGW(TAG, "[报名] 开源协议报名失败，%d 秒后重试（409=UUID 被占用，可改后缀位数）",
                 kEnrollRetryIntervalMs / 1000);
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        ESP_LOGE(TAG, "[报名] 响应不是合法 JSON: %s", response.c_str());
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* secret = data ? cJSON_GetObjectItem(data, "device_secret") : nullptr;
    if (!cJSON_IsString(secret)) {
        // 兼容个别实现把 device_secret 放在顶层的返回
        secret = cJSON_GetObjectItem(root, "device_secret");
    }
    cJSON* code_item = cJSON_GetObjectItem(root, "code");
    cJSON* message = cJSON_GetObjectItem(root, "message");

    if (!cJSON_IsString(secret) || strlen(secret->valuestring) == 0) {
        ESP_LOGE(TAG, "[报名] 未拿到 device_secret: code=%d message=%s",
                 cJSON_IsNumber(code_item) ? code_item->valueint : 0,
                 cJSON_IsString(message) ? message->valuestring : response.c_str());
        cJSON_Delete(root);
        SleepMs(kEnrollRetryIntervalMs);
        return;
    }

    SaveSecret(secret->valuestring);
    device_secret_ = secret->valuestring;
    cJSON_Delete(root);
    ESP_LOGW(TAG, "[报名] 开源协议报名成功，device_secret 已写入 NVS（命名空间 shwssp）");
}
//———————————————————————————————————————————————

// ── ④ 注册拿票据 + ⑤ WSS 长连接 + ⑥ 上报/收命令 ───────────────────────
bool ShwsspDeviceService::RunRegisterAndWs() {
    // 注册：本接口接受设备描述字段（参考固件 pollRegister 就是这么发的），
    // 平台用它们填充后台的「设备信息（名称/型号/版本）」，必须带上。
    // 注意与领钥接口相反：/enroll/claim 只接受 4 个字段，多传会 422。
    std::string body = BuildSignedBody(device_secret_, true);
    if (body.empty()) {
        return false;
    }

    std::string response;
    if (!HttpPostJson("/api/device/register", body, response)) {
        ESP_LOGW(TAG, "[注册] 请求失败，稍后重试");
        return false;
    }

    cJSON* root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        ESP_LOGE(TAG, "[注册] 响应不是合法 JSON: %s", response.c_str());
        return false;
    }

    cJSON* code_item = cJSON_GetObjectItem(root, "code");
    int code = cJSON_IsNumber(code_item) ? code_item->valueint : 0;
    cJSON* message = cJSON_GetObjectItem(root, "message");
    const char* message_str = cJSON_IsString(message) ? message->valuestring : "";

    if (code != 1003) {
        // 1001 未认证/密钥失效；1002 已入库待绑定；其他为异常
        //——————————————— SH远程唤醒部分：错误用红色日志 ———————————————
        // 1001/其他异常是真错误 -> ESP_LOGE（红色）；1002 只是“等绑定”，仍用黄色。
        if (code != 1002) {
            ESP_LOGE(TAG, "[注册] 失败 code=%d, message=%s", code, message_str);
        } else {
            ESP_LOGW(TAG, "[注册] code=%d, message=%s", code, message_str);
        }
        //———————————————————————————————————————————————
        cJSON_Delete(root);
        if (code == 1001) {
            unauthorized_count_++;
        } else if (code == 1002) {
            unauthorized_count_ = 0;
            /* 2026-11-20：未绑定标记 —— 主循环据此退避（5s → 15s → 30s → 60s → 120s），
               不再每 5 秒做一次 TLS 握手（实测每次 750ms + 几十 KB 堆峰值）。 */
            unbound_ = true;
            //——————————————— SH远程唤醒部分：等待绑定时把 UUID 打出来 ———————————————
            // 平台“添加设备”要输入的就是这个 UUID；只打一次大横幅，之后每次重试用短行，
            // 避免 5 秒一条把串口刷满。
            if (!bind_hint_logged_) {
                bind_hint_logged_ = true;
                ESP_LOGW(TAG, "================= 等待绑定 =================");
                ESP_LOGW(TAG, "设备已认证，但平台账号还没有绑定这台设备");
                ESP_LOGW(TAG, "请到平台「我的智能设备 -> 添加设备」输入 UUID:");
                ESP_LOGW(TAG, "            %s", device_uuid_.c_str());
                ESP_LOGW(TAG, "绑定后会自动继续注册并建立长连接，无需重启设备");
                ESP_LOGW(TAG, "============================================");
            } else {
                ESP_LOGW(TAG, "[注册] 等待平台绑定，UUID: %s", device_uuid_.c_str());
            }
            //———————————————————————————————————————————————
        }
        return false;
    }

    unauthorized_count_ = 0;
    unbound_ = false;          /* 注册通过（1003）：退避归零 */

    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* ticket = data ? cJSON_GetObjectItem(data, "ws_ticket") : nullptr;
    cJSON* ws_url = data ? cJSON_GetObjectItem(data, "ws_url") : nullptr;
    if (!cJSON_IsString(ticket) || strlen(ticket->valuestring) == 0) {
        ESP_LOGE(TAG, "[注册] 响应缺少 ws_ticket");
        cJSON_Delete(root);
        return false;
    }
    ws_ticket_ = ticket->valuestring;
    std::string ws_path = cJSON_IsString(ws_url) ? ws_url->valuestring : CONFIG_SHWSSP_WS_PATH;
    cJSON_Delete(root);

    if (ws_path.empty() || ws_path[0] != '/') {
        ws_path = CONFIG_SHWSSP_WS_PATH;
    }
    std::string ws_uri = std::string(CONFIG_SHWSSP_HTTP_BASE) + ws_path;
    // https -> wss（指南固定用 wss）
    if (ws_uri.rfind("https://", 0) == 0) {
        ws_uri = "wss://" + ws_uri.substr(8);
    } else if (ws_uri.rfind("http://", 0) == 0) {
        ws_uri = "ws://" + ws_uri.substr(7);
    }

    ESP_LOGW(TAG, "[连接] 注册成功，正在建立长连接 %s", ws_uri.c_str());

    auto ws = Board::GetInstance().GetNetwork()->CreateWebSocket(SHWSSP_WS_CONNECT_ID);
    if (ws == nullptr) {
        ESP_LOGE(TAG, "[连接] 创建 WebSocket 失败");
        return false;
    }

    // 接收缓冲按"够用就好"分配：平台下发的 JSON 帧只有几百字节，
    // 这里每多 1KB 都会挤压 TLS 握手所需的内部 SRAM（实测空闲仅 ~43KB）。
    ws->SetReceiveBufferSize(2048);
    ws->SetHeader("Authorization", ("Bearer " + ws_ticket_).c_str());
    ws->OnData([this](const char* data, size_t len, bool binary) {
        if (binary) {
            return;
        }
        std::string payload(data, len);
        cJSON* frame = cJSON_Parse(payload.c_str());
        if (frame == nullptr) {
            // 平台不发欢迎帧，正常只有 JSON。收到无法解析的内容不做断连处理。
            ESP_LOGW(TAG, "[下行] 收到非 JSON 帧，已忽略");
            return;
        }
        cJSON* type = cJSON_GetObjectItem(frame, "type");
        if (cJSON_IsString(type)) {
            if (strcmp(type->valuestring, "command") == 0) {
                HandleCommand(frame);
            } else if (strcmp(type->valuestring, "ping") == 0) {
                // 指南 7.5：平台可能下发应用层 ping，设备回一条 report 证明活着
                ESP_LOGI(TAG, "[下行] 收到平台 ping，回一帧 report");
                ReportOnce();
            } else if (strcmp(type->valuestring, "close") == 0) {
                // 平台要求关闭：置断开标志，由接收循环统一收尾（不要在这里 delete 两次）
                ESP_LOGW(TAG, "[下行] 平台要求关闭连接");
                connected_ = false;
            } else if (strcmp(type->valuestring, "error") == 0) {
                // 指南 7.5：平台报错（如票据无效）→ 清票据回轮询重新注册
                cJSON* message = cJSON_GetObjectItem(frame, "message");
                ESP_LOGW(TAG, "[下行] 平台返回错误: %s",
                         cJSON_IsString(message) ? message->valuestring : "(无描述)");
                connected_ = false;
            }
        }
        cJSON_Delete(frame);
    });
    ws->OnDisconnected([this]() {
        ESP_LOGW(TAG, "[连接] 与平台断开");
        connected_ = false;
    });

    // TLS 握手要占 30~50KB 内部 SRAM。若此刻堆已经很低，先腾出空间再连，
    // 否则会分配失败甚至把系统拖到看门狗复位（实测 free sram 43KB 时踩过）。
    for (int attempt = 0; attempt < 5; attempt++) {
        const size_t free_heap = esp_get_free_heap_size();
        if (free_heap >= kMinFreeHeapForTls) {
            break;
        }
        ESP_LOGW(TAG, "[连接] 空闲堆仅 %u 字节，低于 %u，等待 1 秒再建连",
                 static_cast<unsigned>(free_heap), static_cast<unsigned>(kMinFreeHeapForTls));
        // 先把可能的残留连接收掉，释放 TLS/TCP 缓冲
        {
            std::lock_guard<std::mutex> lock(ws_mutex_);
            ws_.reset();
            connected_ = false;
        }
        SleepMs(1000);
    }

    // 本工程（2.4.2）的 WebSocket 是旧接口：Connect() 返回 bool，OnError 回调参数是 int。
    ws->OnError([this](int error) {
        ESP_LOGE(TAG, "[连接] 底层错误: %d", error);
        connected_ = false;
    });
    if (!ws->Connect(ws_uri.c_str())) {
        ESP_LOGE(TAG, "[连接] 握手失败（票据一次性，稍后重新注册）");
        ws.reset();
        SleepMs(kReconnectDelayMs);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        ws_ = std::move(ws);
        connected_ = true;
    }
    ESP_LOGW(TAG, "[连接] 已连接平台（平台不会发欢迎帧，属正常）");

    // 立即上报一帧，既满足应用层心跳也让平台尽快看到设备
    ReportOnce();
    last_report_ms_ = esp_timer_get_time() / 1000;
    int64_t last_ping_ms = last_report_ms_;

    // 接收循环：短切片轮询，保证 5 秒内必有一条上行
    while (running_) {
        // 短切片轮询：保证接收及时，同时每 5 秒必有一条上行
        vTaskDelay(pdMS_TO_TICKS(50));

        bool is_connected = false;
        {
            std::lock_guard<std::mutex> lock(ws_mutex_);
            is_connected = (ws_ != nullptr) && ws_->IsConnected();
        }
        if (!is_connected) {
            ESP_LOGW(TAG, "[连接] 连接已断开，准备重新注册");
            break;
        }

        int64_t now_ms = esp_timer_get_time() / 1000;

        // ③ 设备自身保活：3 秒一个 WS Ping（平台靠它判链路假死）
        if (now_ms - last_ping_ms >= 3000) {
            last_ping_ms = now_ms;
            std::lock_guard<std::mutex> lock(ws_mutex_);
            if (ws_ != nullptr) {
                ws_->Ping();
            }
        }

        // 每 5 秒一帧遥测：同时满足平台 20 秒应用层心跳与上行保活
        if (now_ms - last_report_ms_ >= SHWSSP_REPORT_INTERVAL_MS) {
            ReportOnce();
            last_report_ms_ = now_ms;
        }
    }

    {
        std::lock_guard<std::mutex> lock(ws_mutex_);
        ws_.reset();
        connected_ = false;
    }
    SleepMs(kReconnectDelayMs);
    return false;
}

// ── 上行遥测 ──────────────────────────────────────────────────────────
void ShwsspDeviceService::ReportOnce() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "report");

    // 平台按 UTC 校验 ts（±5 分钟），所以统一用 GetUtcTime()，不要用本地时间的 time()
    const time_t utc_now = Ota::GetUtcTime();

    // msg_id 里刻意不塞秒级时间戳：平台只要求"1 小时内唯一"，而 <ts>-<自增序号>
    // 反而容易和上一次连接的同序号撞车（平台判为 replayed message → close 1008）。
    // 这里改用设备运行时长(ms)，天然单调递增、绝不复用。
    //
    // ⚠️ 本工程开了 CONFIG_NEWLIB_NANO_FORMAT=y，newlib-nano 的 printf 不支持
    //    %lld/%llu（会把 "ll" 当字面量打印出来）。所以这里必须用 32 位的 %lu，
    //    运行时长(ms)塞进 uint32 也够用（约 49 天回绕，平台只要求 1 小时内唯一）。
    char msg_id[64];
    snprintf(msg_id, sizeof(msg_id), "esp-%lu-%lu",
             static_cast<unsigned long>(esp_timer_get_time() / 1000),
             static_cast<unsigned long>(++report_seq_));
    cJSON_AddStringToObject(root, "msg_id", msg_id);
    cJSON_AddStringToObject(root, "device_id", device_uuid_.c_str());
    cJSON_AddNumberToObject(root, "ts", static_cast<double>(utc_now) * 1000.0);

    cJSON* data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "power", "on");
    // 唤醒词由平台下发，设备不写死；这里只声明"用哪个指令触发"和固件版本
    cJSON_AddStringToObject(data, "wake_command", SHWSSP_WAKE_COMMAND);
    cJSON_AddStringToObject(data, "firmware_version", SHWSSP_DEVICE_VER.c_str());
    cJSON_AddStringToObject(data, "build_date", SHWSSP_DEVICE_BUILD.c_str());
    //——————————————— SH远程唤醒部分：补充平台展示用的设备信息 ———————————————
    // 对应平台“设备信息”面板：设备型号 / 硬件版本 / MAC / 分类。
    // 硬件版本直接用当前板型名（BOARD_TYPE），设备型号取自 menuconfig（留空则回落板型名）。
    cJSON_AddStringToObject(data, "model", SHWSSP_DEVICE_MODEL);
    cJSON_AddStringToObject(data, "hardware_revision", BOARD_NAME);
    cJSON_AddStringToObject(data, "category", SHWSSP_CATEGORY);
    cJSON_AddStringToObject(data, "mac", SystemInfo::GetMacAddress().c_str());
    //———————————————————————————————————————————————
    //——————————————— SH远程唤醒部分：上报更完整的状态 ———————————————
    // 原来只报一个 power=on，平台侧看不出设备在不在说话、音量、电量。
    // 这里补齐：运行状态 / 协议 / 运行时长 / 音量 / 电池 / 屏幕，查询(query)时也复用同一份。
    const DeviceState device_state = Application::GetInstance().GetDeviceState();
    cJSON_AddStringToObject(data, "state", DeviceStateName(device_state));
    cJSON_AddStringToObject(data, "protocol", SHWSSP_PROTOCOL_NAME);
    cJSON_AddNumberToObject(data, "uptime_ms",
                            static_cast<double>(esp_timer_get_time() / 1000));
    cJSON_AddNumberToObject(data, "volume",
                            Board::GetInstance().GetAudioCodec() != nullptr
                                ? Board::GetInstance().GetAudioCodec()->output_volume()
                                : 0);
    int battery_level = 0;
    bool battery_charging = false;
    bool battery_discharging = false;
    if (Board::GetInstance().GetBatteryLevel(battery_level, battery_charging, battery_discharging)) {
        cJSON_AddNumberToObject(data, "battery", battery_level);
        cJSON_AddBoolToObject(data, "charging", battery_charging);
    }
    //———————————————————————————————————————————————
    cJSON_AddNumberToObject(data, "mem_total",
                            static_cast<double>(heap_caps_get_total_size(MALLOC_CAP_8BIT)));
    cJSON_AddNumberToObject(data, "mem_free", static_cast<double>(esp_get_free_heap_size()));

    // 网络信息复用板级 JSON：WiFi 板提供 ssid/rssi/ip，4G 板可能没有这些字段
    std::string board_json = Board::GetInstance().GetBoardJson();
    cJSON* board_root = cJSON_Parse(board_json.c_str());
    if (board_root != nullptr) {
        cJSON* ssid = cJSON_GetObjectItem(board_root, "ssid");
        if (cJSON_IsString(ssid)) {
            cJSON_AddStringToObject(data, "wifi_ssid", ssid->valuestring);
        }
        cJSON* rssi = cJSON_GetObjectItem(board_root, "rssi");
        if (cJSON_IsNumber(rssi)) {
            cJSON_AddNumberToObject(data, "wifi_rssi", rssi->valueint);
        }
        cJSON* ip = cJSON_GetObjectItem(board_root, "ip");
        if (cJSON_IsString(ip)) {
            cJSON_AddStringToObject(data, "ip", ip->valuestring);
        }
        cJSON_Delete(board_root);
    }

    // 补一个稳定的设备标识，方便平台侧核对
    {
        const std::string uuid = Board::GetInstance().GetUuid();
        cJSON_AddStringToObject(data, "client_id", uuid.c_str());
    }

    //——————————————— SH远程唤醒部分：完整设备状态 ———————————————
    // 直接复用 Board::GetDeviceStatusJson()（就是 MCP 工具 self.get_device_status 的数据源），
    // 里面按板子能力带：audio_speaker.volume、screen.brightness/theme、battery.level/charging、
    // network.type/ssid/signal、chip.temperature 等。板子支持多少就上报多少，
    // 不支持的字段自然不会出现，避免写死一套只有部分设备有的字段。
    {
        std::string status_json = Board::GetInstance().GetDeviceStatusJson();
        cJSON* status_root = cJSON_Parse(status_json.c_str());
        if (status_root != nullptr) {
            cJSON_AddItemToObject(data, "status", status_root);
        }
    }
    //———————————————————————————————————————————————

    cJSON_AddItemToObject(root, "data", data);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string payload = json_str != nullptr ? json_str : "";
    cJSON_free(json_str);
    cJSON_Delete(root);

    if (payload.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(ws_mutex_);
    if (ws_ == nullptr || !ws_->IsConnected()) {
        ESP_LOGW(TAG, "[上报] 连接不可用，跳过本次上报");
        return;
    }
    if (ws_->Send(payload)) {
        // 平台要求上报间隔 < 20 秒，这里打一条便于确认保活链路真的在发
        ESP_LOGI(TAG, "[上报] msg_id=%s bytes=%u", msg_id,
                 static_cast<unsigned>(payload.size()));
    } else {
        ESP_LOGW(TAG, "[上报] 发送失败");
    }
}

// ── 下行命令：query 回执 + 唤醒指令触发 AI ────────────────────────────
void ShwsspDeviceService::HandleCommand(cJSON* root) {
    cJSON* msg_id_item = cJSON_GetObjectItem(root, "msg_id");
    std::string msg_id = cJSON_IsString(msg_id_item) ? msg_id_item->valuestring : "";

    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* command_item = data ? cJSON_GetObjectItem(data, "command") : nullptr;
    std::string command = cJSON_IsString(command_item) ? command_item->valuestring : "";

    if (msg_id.empty() || command.empty()) {
        ESP_LOGW(TAG, "[命令] 缺少 msg_id 或 command，已忽略");
        return;
    }

    ESP_LOGW(TAG, "[命令] 收到指令: %s (msg_id=%s)", command.c_str(), msg_id.c_str());

    // 先回执再触发 AI：平台 5 秒内收不到 ack 会判设备假死，
    // 而唤醒会让设备进入对话状态，不能把回执拖到后面。
    //——————————————— SH远程唤醒部分：query 查询回执 + 补一帧完整状态 ———————————————
    // 原来只回 "device online"。现在：回执里带当前设备状态，并立刻补一帧 report，
    // 平台点"查询"就能马上看到 说话中/聆听中/待命、音量、电量等，而不用等下一个 5 秒周期。
    if (strcasecmp(command.c_str(), "query") == 0) {
        const char* state = DeviceStateName(Application::GetInstance().GetDeviceState());
        Acknowledge(msg_id, command, "ok", state);
        ReportOnce();
        return;
    }
    //———————————————————————————————————————————————

    // [SH远程唤醒] 唤醒指令改成大小写不敏感：平台下发 wake / Wake / WAKE 都能唤醒
    if (strcasecmp(command.c_str(), SHWSSP_WAKE_COMMAND) == 0) {
        Acknowledge(msg_id, command, "ok", "wake triggered");
        WakeAi(WakeTextFromCommand(data, command));
        return;
    }

    // 不认识的命令：回执 ignored，便于平台侧看到结果
    ESP_LOGI(TAG, "[命令] 未知指令 %s，回执 ignored", command.c_str());
    Acknowledge(msg_id, command, "ignored", "unsupported command");
}

// 取"平台下发的唤醒文案"。唤醒词不写死，完全由平台决定，与巴法云那种
// "收到的消息内容就是唤醒词"一致。按下面顺序找，都没有就用命令名兜底
// （因为唤醒本身就是平台下发的指令，命令名本身就能当一句话）。
std::string ShwsspDeviceService::WakeTextFromCommand(cJSON* data, const std::string& command) {
    if (data != nullptr) {
        cJSON* params = cJSON_GetObjectItem(data, "params");
        if (cJSON_IsObject(params)) {
            // 依次尝试：text / wake_word / wake_text / content
            const char* param_keys[] = {"text", "wake_word", "wake_text", "content"};
            for (const char* key : param_keys) {
                cJSON* item = cJSON_GetObjectItem(params, key);
                if (cJSON_IsString(item) && item->valuestring[0] != '\0') {
                    return item->valuestring;
                }
            }
        }
        // 也接受放在 data 顶层的 text
        cJSON* data_text = cJSON_GetObjectItem(data, "text");
        if (cJSON_IsString(data_text) && data_text->valuestring[0] != '\0') {
            return data_text->valuestring;
        }
    }
    return command;
}

void ShwsspDeviceService::Acknowledge(const std::string& msg_id, const std::string& command,
                                      const std::string& result, const std::string& detail) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "ack");
    cJSON_AddStringToObject(root, "msg_id", msg_id.c_str());
    cJSON_AddStringToObject(root, "device_id", device_uuid_.c_str());
    cJSON_AddNumberToObject(root, "ts",
                            static_cast<double>(Ota::GetUtcTime()) * 1000.0);  // UTC 毫秒
    cJSON* data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "command", command.c_str());
    cJSON_AddStringToObject(data, "result", result.c_str());
    cJSON_AddStringToObject(data, "detail", detail.c_str());
    cJSON_AddItemToObject(root, "data", data);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string payload = json_str != nullptr ? json_str : "";
    cJSON_free(json_str);
    cJSON_Delete(root);

    if (payload.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(ws_mutex_);
    if (ws_ == nullptr || !ws_->IsConnected()) {
        return;
    }
    if (ws_->Send(payload)) {
        ESP_LOGI(TAG, "[回执] %s -> %s", msg_id.c_str(), result.c_str());
    } else {
        ESP_LOGW(TAG, "[回执] 发送失败: %s", msg_id.c_str());
    }
}

void ShwsspDeviceService::WakeAi(const std::string& wake_word) {
    //——————————————— SH远程唤醒部分：任意状态下都能真正唤醒 ———————————————
    // 原生 Application::WakeWordInvoke() 是"看状态办事"的：
    //   待命中      -> 真正开始一轮对话
    //   播报中      -> 只打断，回到聆听
    //   聆听中      -> 只关闭音频通道，回到待命
    // 所以平台连续下发唤醒指令时会出现"第一次打断、第二次才唤醒"的来回跳。
    // 平台语义是"一条指令就必须唤醒"，这里自己闭环：
    //   播报中 -> 打断 -> 聆听中 -> 关通道 -> 待命 -> 真正唤醒
    // 每一步都重新读状态，中间状态一结束就推进下一步；轮询间隔由 menuconfig 控制
    // （默认 100ms，太快会出现“只回到待命、唤醒词没发出去”）。
    // 整体最多 6 秒仍没唤醒成功才放弃。
    auto& app = Application::GetInstance();
    const int64_t deadline_ms = esp_timer_get_time() / 1000 + 6000;
    for (int attempt = 0; attempt < 200 && running_ && esp_timer_get_time() / 1000 < deadline_ms;
         attempt++) {
        const DeviceState state = app.GetDeviceState();
        // 2.4.2 没有 kDeviceStateNotifying（2.5.2 才加的），这里只认待命。
        if (state == kDeviceStateIdle) {
            ESP_LOGW(TAG, "[唤醒] 当前=%s，发起 AI 对话，唤醒文案=\"%s\"",
                     DeviceStateName(state), wake_word.c_str());
            // WakeWordInvoke 内部会 Schedule 到主任务，线程安全，可直接调用。
            // 文案为空也安全：只是不带上下文文本，同样能触发一轮 AI 对话。
            app.WakeWordInvoke(wake_word);
            //——————————————— SH远程唤醒部分：确认唤醒真的被接住 ———————————————
            // 刚关完音频通道时，立刻 OpenAudioChannel 可能失败并退回待命，
            // 表现就是“只回到待命、新唤醒词没发出去”。这里最多等 1 秒确认状态
            // 已经离开待命；没接住就继续外层循环重试，而不是直接放弃。
            for (int check = 0; check < 20 && running_; check++) {
                vTaskDelay(pdMS_TO_TICKS(50));
                const DeviceState after = app.GetDeviceState();
                if (after != kDeviceStateIdle) {
                    ESP_LOGW(TAG, "[唤醒] 唤醒成功（当前=%s）", DeviceStateName(after));
                    return;
                }
            }
            ESP_LOGW(TAG, "[唤醒] 唤醒没有被接住，重新尝试");
            continue;
            //———————————————————————————————————————————————
        }
        // 只在“播报中 / 聆听中”才触发打断或关通道；其他中间态等它自己过去。
        if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
            if (attempt == 0) {
                ESP_LOGW(TAG, "[唤醒] 当前=%s，先结束当前流程再重新唤醒", DeviceStateName(state));
            }
            // 播报中->打断；聆听中->关通道回到待命
            app.WakeWordInvoke(wake_word);
        }
        // 让主任务有机会处理上面 Schedule 的状态切换，然后立刻复查
        // 间隔由 menuconfig 的“唤醒状态切换轮询间隔”控制，默认 100ms
        vTaskDelay(pdMS_TO_TICKS(SHWSSP_WAKE_STEP_DELAY_MS));
    }
    ESP_LOGE(TAG, "[唤醒] 多次尝试后仍未回到待命，本次唤醒放弃（唤醒文案=\"%s\"）",
             wake_word.c_str());
    //———————————————————————————————————————————————
}

// ── HTTP ─────────────────────────────────────────────────────────────
bool ShwsspDeviceService::HttpPostJson(const std::string& path, const std::string& body,
                                       std::string& response_body) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "网络不可用");
        return false;
    }
    WaitForHeap("POST");

    auto http = network->CreateHttp(SHWSSP_HTTP_CONNECT_ID);
    if (http == nullptr) {
        return false;
    }
    http->SetTimeout(10000);
    http->SetKeepAlive(false);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/json");
    http->SetContent(std::string(body));

    // 本工程（2.4.2）的 Http 是旧接口：Open() 返回 bool，GetStatusCode() 返回 int。
    if (!http->Open("POST", FullUrl(path))) {
        ESP_LOGE(TAG, "POST %s 连接失败（err=%d）", path.c_str(), http->GetLastError());
        http->Close();
        return false;
    }

    const int status_code = http->GetStatusCode();
    response_body = http->ReadAll();
    http->Close();

    if (status_code != 200) {
        ESP_LOGE(TAG, "POST %s 返回 HTTP %d: %s", path.c_str(), status_code, response_body.c_str());
        return false;
    }
    return true;
}

bool ShwsspDeviceService::HttpGetJson(const std::string& path, std::string& response_body,
                                      int* out_status_code) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "网络不可用");
        return false;
    }
    WaitForHeap("GET");

    auto http = network->CreateHttp(SHWSSP_HTTP_CONNECT_ID);
    if (http == nullptr) {
        return false;
    }
    http->SetTimeout(10000);
    http->SetKeepAlive(false);
    http->SetHeader("Accept", "application/json");

    // [SH远程唤醒] 同 POST：本工程是旧接口（bool / int）
    if (!http->Open("GET", FullUrl(path))) {
        ESP_LOGE(TAG, "GET %s 连接失败（err=%d）", path.c_str(), http->GetLastError());
        http->Close();
        return false;
    }

    const int status_code = http->GetStatusCode();
    response_body = http->ReadAll();
    http->Close();
    if (out_status_code != nullptr) {
        *out_status_code = status_code;
    }

    if (status_code != 200) {
        ESP_LOGE(TAG, "GET %s 返回 HTTP %d: %s", path.c_str(), status_code, response_body.c_str());
        return false;
    }
    return true;
}

std::string ShwsspDeviceService::FullUrl(const std::string& path) {
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
        return path;
    }
    return std::string(CONFIG_SHWSSP_HTTP_BASE) + path;
}

// HTTPS 请求同样要建 TLS，堆不够时先给系统一点时间回收，别硬上
void ShwsspDeviceService::WaitForHeap(const char* what) {
    static int64_t last_warn_ms = 0;
    for (int attempt = 0; attempt < 8 && running_; attempt++) {
        const size_t free_heap = esp_get_free_heap_size();
        if (free_heap >= kMinFreeHeapForTls) {
            return;
        }
        const int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms - last_warn_ms > 5000) {
            last_warn_ms = now_ms;
            ESP_LOGW(TAG, "%s: 空闲堆仅 %u 字节（低于 %u），等待回收后再请求",
                     what, static_cast<unsigned>(free_heap),
                     static_cast<unsigned>(kMinFreeHeapForTls));
        }
        SleepMs(500);
    }
}

// ── 签名与身份 ────────────────────────────────────────────────────────
// 领钥 / 注册接口**只接受** uuid+timestamp+nonce+signature 这 4 个字段，
// 多传 name/model/version 会被平台按 extra_forbidden 直接 422 拒收
// （实测：POST /api/device/enroll/claim 返回 422 extra_forbidden）。
std::string ShwsspDeviceService::BuildSignedBody(const std::string& signing_key,
                                                 bool include_device_info) {
    // 时间戳必须是真实 Unix 秒（UTC），与服务器相差 ≤ 120 秒，否则平台直接拒。
    //
    // 注意：本固件没有 NTP，时间来自 OTA/激活时服务器下发的 server_time，
    // 而 ota.cc 会把 timezone_offset 加进去，所以**系统时钟可能跑的是本地时间**
    // （东八区就快 8 小时）。平台按 UTC 校验，这里必须用 Ota::GetUtcTime()
    // 把时区差减回来，否则会出现"签名完全正确但仍报 401 入网标识无效"。
    //——————————————— SH远程唤醒部分：时间是否可信的判断 ———————————————
    // 2.5.2 的 Application 不再提供 HasServerTime()，这里直接看系统时间是否合理：
    // OTA 激活成功时会把服务器时间写进系统时钟，早于 2016-01-01 说明还没同步。
    const time_t now = Ota::GetUtcTime();
    if (now < SHWSSP_MIN_VALID_UNIX_TIME) {
        static int warn_count = 0;
        if (warn_count++ < 5) {
            ESP_LOGW(TAG, "系统时间尚未同步(utc=%lu)，暂不发送请求", static_cast<unsigned long>(now));
        }
        return "";
    }
    //———————————————————————————————————————————————

    const std::string timestamp = std::to_string(static_cast<long long>(now));
    const std::string nonce = RandomHex(16);  // 32 位 hex

    // 待签名串：v1\n{uuid}\n{timestamp}\n{nonce}
    const std::string message =
        "v1\n" + device_uuid_ + "\n" + timestamp + "\n" + nonce;
    const std::string signature = HmacSha256Hex(signing_key, message);
    if (signature.empty()) {
        ESP_LOGE(TAG, "HMAC-SHA256 计算失败");
        return "";
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "uuid", device_uuid_.c_str());
    cJSON_AddNumberToObject(root, "timestamp", static_cast<double>(now));
    cJSON_AddStringToObject(root, "nonce", nonce.c_str());
    cJSON_AddStringToObject(root, "signature", signature.c_str());
    if (include_device_info) {
        // 只有报名接口接受这些描述字段
        cJSON_AddStringToObject(root, "name", SHWSSP_DEVICE_NAME);
        cJSON_AddStringToObject(root, "model", SHWSSP_DEVICE_MODEL);
        cJSON_AddStringToObject(root, "hardware_revision", BOARD_NAME);
        cJSON_AddStringToObject(root, "version", SHWSSP_DEVICE_VER.c_str());
        cJSON_AddStringToObject(root, "build_date", SHWSSP_DEVICE_BUILD.c_str());
        //——————————————— SH远程唤醒部分：开源协议上报设备分类 ———————————————
        // 平台先看 category 再按 UUID 前缀兜底决定控制台卡片样式，开源协议带上它更稳。
        cJSON_AddStringToObject(root, "category", SHWSSP_CATEGORY);
        //———————————————————————————————————————————————
    }

    // 诊断用：签名对不上时（平台回 401「入网标识无效」）靠这几行定位。
    // 不含口令，只有 uuid / 时间戳 / nonce / 签名，可安全贴出来核对。
    // utc 是实际参与签名的值；local 是设备系统时钟（可能含时区偏移），差值即时区。
    ESP_LOGI(TAG, "[签名] uuid=[%s] utc_ts=%s local_ts=%lu tz_off=%dmin", device_uuid_.c_str(),
             timestamp.c_str(), static_cast<unsigned long>(time(nullptr)),
             Ota::GetTimezoneOffsetMinutes());
    ESP_LOGI(TAG, "[签名] nonce=%s", nonce.c_str());
    ESP_LOGI(TAG, "[签名] sign=[%s] (len=%u)", signature.c_str(),
             static_cast<unsigned>(signature.size()));

    char* json_str = cJSON_PrintUnformatted(root);
    std::string body = json_str != nullptr ? json_str : "";
    cJSON_free(json_str);
    cJSON_Delete(root);
    return body;
}

std::string ShwsspDeviceService::Uuid() {
    std::string mac = SystemInfo::GetMacAddress();
    if (mac.empty()) {
        mac = Board::GetInstance().GetUuid();
    }
    // 用 MAC 的 SHA-256 前 6 位派生稳定后缀（同机每次上电一致，平台无需重复审批）。
    //
    // 两处可变因素，都是为绕开"平台侧该 UUID 留下了坏记录"而设：
    //   1) Kconfig SHWSSP_UUID_SALT：手工指定的盐，默认空
    //   2) NVS uuid_seq：撞到平台 500 时自动 +1（见 AdvanceUuidSequence）
    // 二者都为空/0 时，派生出的是与最初实现完全一致的 UUID。
    std::string seed = mac;
    const int32_t seq = UuidSequence();
    if (strlen(SHWSSP_UUID_SALT) > 0) {
        seed += SHWSSP_UUID_SALT;
    }
    if (seq > 0) {
        seed += "#" + std::to_string(seq);
    }
    if (seq > 0 || strlen(SHWSSP_UUID_SALT) > 0) {
        ESP_LOGW(TAG, "UUID 派生带盐(salt=\"%s\", seq=%ld)", SHWSSP_UUID_SALT,
                 static_cast<long>(seq));
    }
    //——————————————— SH远程唤醒部分：UUID = 前缀 + MAC 的 MD5 末尾 N 位 ———————————————
    // 规则（与用户约定 / 开放平台文档一致）：
    //   UUID = 前缀（默认 XZAI-） + MD5(MAC [+盐] [+序号]) 的末尾 N 位，全部大写
    //   例：N=4 -> XZAI-9KE6；N=6 -> XZAI-0A9KE6
    // 同一台设备每次上电结果一致；改 N 或改前缀都会变成"平台里的另一台新设备"。
    //
    // 两处可变因素，都是为绕开"平台侧该 UUID 留下了坏记录"而设：
    //   1) CONFIG_SHWSSP_UUID_SALT：手工指定的盐，默认空
    //   2) NVS uuid_seq：撞到平台 500 时自动 +1（见 AdvanceUuidSequence）
    std::string digest = Md5Hex(seed);
    if (digest.empty()) {
        // MD5 被裁剪时退回 SHA-256，保证 UUID 依然能稳定派生
        ESP_LOGW(TAG, "MD5 不可用，UUID 后缀改用 SHA-256 派生");
        digest = Sha256Hex(seed);
    }
    for (char& ch : digest) {
        ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    }

    // 后缀位数限定在文档允许的 4~12 位，并从末尾取（MAC 的 MD5 "后 X 位"）
    int suffix_len = SHWSSP_UUID_SUFFIX_LEN;
    if (suffix_len < 4) {
        suffix_len = 4;
    } else if (suffix_len > 12) {
        suffix_len = 12;
    }
    if (static_cast<int>(digest.size()) > suffix_len) {
        digest = digest.substr(digest.size() - static_cast<size_t>(suffix_len));
    }

    // 前缀兜底加 '-'：允许用户只填 "XZAI"，最终仍是 "XZAI-XXXX"
    std::string prefix = SHWSSP_UUID_PREFIX;
    if (!prefix.empty() && prefix.back() != '-') {
        prefix.push_back('-');
    }
    std::string uuid = prefix + digest;
    // ⚠️ UUID 必须全大写：平台前端会把 UUID 统一转成大写来匹配设备，
    // 设备若上报小写（如 XZ-297eb6）就会和前端存的大写（XZ-297EB6）对不上，
    // 表现为"后台有待绑定设备，但绑定时报设备未上报/不在线"。
    for (char& ch : uuid) {
        ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    }
    ESP_LOGW(TAG, "设备 UUID: %s（前缀 %s + MAC %s 的 MD5 末 %d 位，全大写）", uuid.c_str(),
             prefix.c_str(), mac.c_str(), suffix_len);
    //———————————————————————————————————————————————
    return uuid;
}

// UUID 序号：0 是默认派生（与最初实现一致）。只有撞到平台侧坏记录时才递增，
// 递增后写入 NVS，保证之后每次上电都用同一个新 UUID（不会来回横跳）。
int32_t ShwsspDeviceService::UuidSequence() const {
    Settings settings("shwssp", false);
    return settings.GetInt("uuid_seq", 0);
}

void ShwsspDeviceService::AdvanceUuidSequence() {
    const int32_t next = UuidSequence() + 1;
    Settings settings("shwssp", true);
    settings.SetInt("uuid_seq", next);
    ESP_LOGW(TAG, "平台侧 UUID 记录异常，把 UUID 序号递增到 %ld 并持久化，换一个新 UUID",
             static_cast<long>(next));
    // UUID 变了，旧密钥必然失效，顺手清掉
    ClearCredential();
}

std::string ShwsspDeviceService::HmacSha256Hex(const std::string& key, const std::string& message) {
    unsigned char output[32];
    // 本工程是 ESP-IDF 5.5.4 / Mbed TLS 3.x：mbedtls_md_hmac() 是公开接口，
    // 直接用，不依赖 PSA（PSA 在 5.x 上的编译开关与 6.x 不同，少一层依赖少一个坑）。
    const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md_info == nullptr) {
        ESP_LOGE(TAG, "找不到 SHA-256 摘要信息，无法计算 HMAC");
        return "";
    }
    int ret = mbedtls_md_hmac(md_info,
                              reinterpret_cast<const unsigned char*>(key.data()), key.size(),
                              reinterpret_cast<const unsigned char*>(message.data()), message.size(),
                              output);
    if (ret != 0) {
        ESP_LOGE(TAG, "mbedtls_md_hmac 失败: %d", ret);
        return "";
    }

    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (unsigned char byte : output) {
        hex.push_back(kHex[byte >> 4]);
        hex.push_back(kHex[byte & 0x0F]);
    }
    return hex;
}

std::string ShwsspDeviceService::Sha256Hex(const std::string& input) {
    unsigned char output[32];
    // ESP-IDF v6.x 使用 Mbed TLS 4.x：mbedtls/sha256.h 与 mbedtls_sha256_* 已移除，
    // 密码学原语统一走 PSA。通用的 mbedtls_md 摘要在 5.x / 6.x 上都可用，
    // 且 6.x 下由 PSA 驱动转发到硬件 SHA 加速，行为等价于原来的一次性 SHA-256。
    const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md_info == nullptr) {
        ESP_LOGE(TAG, "找不到 SHA-256 摘要信息");
        return "";
    }
    int ret = mbedtls_md(md_info, reinterpret_cast<const unsigned char*>(input.data()),
                         input.size(), output);
    if (ret != 0) {
        ESP_LOGE(TAG, "mbedtls_md(SHA-256) 返回 %d", ret);
        return "";
    }

    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (unsigned char byte : output) {
        hex.push_back(kHex[byte >> 4]);
        hex.push_back(kHex[byte & 0x0F]);
    }
    return hex;
}

//——————————————— SH远程唤醒部分：MD5 摘要 ———————————————
// UUID 后缀按约定用 "MAC 的 MD5"，这里用 Mbed TLS 通用摘要接口算 MD5。
// ESP-IDF 默认打开 CONFIG_MBEDTLS_MD5_C；若被裁掉，Uuid() 会自动退回 SHA-256。
std::string ShwsspDeviceService::Md5Hex(const std::string& input) {
    unsigned char output[16];
    const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
    if (md_info == nullptr) {
        return "";
    }
    int ret = mbedtls_md(md_info, reinterpret_cast<const unsigned char*>(input.data()),
                         input.size(), output);
    if (ret != 0) {
        ESP_LOGE(TAG, "mbedtls_md(MD5) 返回 %d", ret);
        return "";
    }

    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(32);
    for (unsigned char byte : output) {
        hex.push_back(kHex[byte >> 4]);
        hex.push_back(kHex[byte & 0x0F]);
    }
    return hex;
}
//———————————————————————————————————————————————

std::string ShwsspDeviceService::RandomHex(size_t bytes) {
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; i++) {
        const uint8_t value = static_cast<uint8_t>(esp_random() & 0xFF);
        hex.push_back(kHex[value >> 4]);
        hex.push_back(kHex[value & 0x0F]);
    }
    return hex;
}

// ── 密钥持久化 ────────────────────────────────────────────────────────
// 密钥与"它属于哪个 UUID"一起存：UUID 变了（改前缀 / 改派生规则 / 换大写），
// 旧密钥立刻作废并触发重新报名，不必等 1001 连败 N 次。
static const char* kKeySecret = "device_secret";
static const char* kKeySecretUuid = "secret_uuid";

std::string ShwsspDeviceService::LoadSecret() const {
    Settings settings("shwssp", false);
    const std::string stored_uuid = settings.GetString(kKeySecretUuid);
    const std::string secret = settings.GetString(kKeySecret);

    if (!stored_uuid.empty() && stored_uuid != device_uuid_) {
        // 记录的是别的 UUID 的密钥，标记作废，避免拿旧密钥去注册新 UUID（平台回 1001）
        ESP_LOGW(TAG, "NVS 里的密钥属于旧 UUID %s，当前是 %s，将作废并重新报名",
                 stored_uuid.c_str(), device_uuid_.c_str());
        credential_mismatch_ = true;
        return "";
    }
    return secret;
}

void ShwsspDeviceService::SaveSecret(const std::string& secret) {
    Settings settings("shwssp", true);
    settings.SetString(kKeySecret, secret);
    settings.SetString(kKeySecretUuid, device_uuid_);
}

bool ShwsspDeviceService::HasCredential() const {
    return !LoadSecret().empty();
}

void ShwsspDeviceService::ClearCredential() {
    // 注意：Settings::EraseKey 不会置 dirty_，~Settings 因此不会 nvs_commit，
    // 擦除会被静默丢弃。这里改写成空串（SetString 会置 dirty_ 并提交）达到同样效果。
    Settings settings("shwssp", true);
    settings.SetString(kKeySecret, "");
    settings.SetString(kKeySecretUuid, "");
    device_secret_.clear();
    ESP_LOGW(TAG, "已清除设备密钥，下次启动重新报名");
}

// ── 工具 ─────────────────────────────────────────────────────────────
void ShwsspDeviceService::SleepMs(int32_t ms) {
    const int32_t slice = 100;
    for (int32_t waited = 0; waited < ms; waited += slice) {
        if (!GetInstance().running_) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(slice));
    }
}
