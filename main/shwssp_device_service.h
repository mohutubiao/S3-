#ifndef SHWSSP_DEVICE_SERVICE_H
#define SHWSSP_DEVICE_SERVICE_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "network_interface.h"

// cJSON 用 typedef 定义（typedef struct cJSON cJSON），这里必须先 typedef 再声明指针，
// 直接写 class cJSON* 会和 typedef 冲突。
typedef struct cJSON cJSON;

// SHWSSP 平台设备接入服务
//
// 按《设备接入SHWSSP平台完整指南》的契约实现：
//   ① POST /api/device/enroll          用 ENROLL_TOKEN 签名报名（进待签发池）
//   ② GET  /api/device/enroll/status   每 5 秒轮询审批结果
//   ③ POST /api/device/enroll/claim    审批通过后领 device_secret，写 NVS
//   ④ POST /api/device/register        用 device_secret 签名，code=1003 时拿一次性 ws_ticket
//   ⑤ wss://<host>/xiaozhi/shwssp/device  Header: Authorization: Bearer <ws_ticket>
//   ⑥ 每 5 秒上报 report；收到 command 回 ack；收到 query 必须回执（平台用它判假死）
//
// 与巴法云唤醒服务的区别：平台下发的命令里，命令名等于配置的"唤醒指令"时，
// 把配置的唤醒词交给 Application::WakeWordInvoke()，触发与语音唤醒一致的 AI 对话流程。
//
// 使用方法（与 BemfaMqttService 相同）：
//   网络连接成功时 Start()，断开时 Stop()；内部用独立任务跑完整状态机，
//   不阻塞调用方（网络事件回调任务）。
class ShwsspDeviceService {
public:
    static ShwsspDeviceService& GetInstance() {
        static ShwsspDeviceService instance;
        return instance;
    }

    // 启动服务：创建独立任务执行"待机 -> 报名 -> 注册 -> 长连接"状态机
    void Start();

    // 停止服务：断开 HTTP/WS，回收任务
    void Stop();

    bool IsConnected() const { return connected_; }

    // 是否已拿到并保存 device_secret（即已签发入库）
    bool HasCredential() const;

    // 清空 NVS 里的 device_secret，下次启动重新走报名流程
    void ClearCredential();

private:
    ShwsspDeviceService() = default;
    ~ShwsspDeviceService();
    ShwsspDeviceService(const ShwsspDeviceService&) = delete;
    ShwsspDeviceService& operator=(const ShwsspDeviceService&) = delete;

    // 各种"等待间隔"，单位毫秒
    static constexpr int32_t kEnrollRetryIntervalMs = 10000;   // 报名失败后重试
    static constexpr int32_t kPollIntervalMs = 5000;           // 审批轮询（平台要求 >= 5 秒）
    static constexpr int32_t kRegisterRetryIntervalMs = 5000;  // 未绑定 / 注册失败重试
    static constexpr int32_t kReconnectDelayMs = 3000;         // WS 断开后重新注册再连
    static constexpr int32_t kIdleSliceMs = 200;               // WS 接收轮询切片
    // 报名成功后轮询审批时，平台连续返回多少次 500 就判定"该 UUID 记录坏了"并换 UUID
    static constexpr int kMaxEnrollServerErrors = 3;
    // 建立 TLS 连接所需的最低空闲堆：低于它就等一会儿再连，避免把系统拖到看门狗复位
    static constexpr size_t kMinFreeHeapForTls = 28 * 1024;

    /* 2026-11-20 未绑定退避：平台一直回 1002（等待绑定）时，不再每 5 秒
       做一次 TLS 注册，而是 15→30 秒逐步拉长；注册成功即归零。 */
    bool unbound_ = false;
    int32_t unbound_backoff_ms_ = 0;

    /* 2026-11-20 用户要求：未绑定的注册只在开机后 1 分钟内尝试；
       窗口过了还是一次都没绑定成功，就直接停掉注册任务（重启后再试）。
       退避上限也压到 30 秒，保证这 1 分钟里能试 2~3 次。 */
    static constexpr int64_t kUnboundWindowMs = 60 * 1000;
    static constexpr int32_t kUnboundBackoffMaxMs = 30 * 1000;

    void WorkerLoop();          // 独立任务主体
    void RunEnrollFlow();       // 报名：官方协议走签名+审批，开源协议走 api_key 一次报名
    //——————————————— SH远程唤醒部分：开源协议入口 ———————————————
    // 开源 / API 开放平台报名（POST /api/device/enroll-with-key）：拿到 device_secret 即结束，
    // 没有审批轮询；之后与官方协议共用 RunRegisterAndWs()。
    void RunOpenEnrollFlow();
    //———————————————————————————————————————————————
    bool RunRegisterAndWs();    // 注册拿票据 + 建 WS + 上报/收命令，直到断开
    void ReportOnce();          // 上行遥测
    void HandleCommand(cJSON* root);  // 处理 type=command
    void Acknowledge(const std::string& msg_id, const std::string& command,
                     const std::string& result, const std::string& detail);
    // 取平台下发的唤醒文案（唤醒词不写死，由平台决定）
    static std::string WakeTextFromCommand(cJSON* data, const std::string& command);
    void WakeAi(const std::string& wake_word);

    // 平台地址与身份
    std::string Uuid();
    // 换一个 UUID（序号 +1 并持久化），用于绕开平台侧的坏记录
    void AdvanceUuidSequence();
    int32_t UuidSequence() const;

    // HTTP 请求：成功返回 true 并把响应体写入 response_body
    bool HttpPostJson(const std::string& path, const std::string& body,
                      std::string& response_body);
    bool HttpGetJson(const std::string& path, std::string& response_body,
                     int* out_status_code = nullptr);

    // 构造带签名的请求体；signing_key 为 ENROLL_TOKEN 或 device_secret。
    // include_device_info=true（报名 / 注册接口接受 name/model/hardware_revision/
    // version/build_date，平台靠它填后台设备信息）；
    // include_device_info=false 仅用于 /enroll/claim —— 该接口只接受
    // uuid+timestamp+nonce+signature，多传会被平台 422 extra_forbidden 拒收。
    std::string BuildSignedBody(const std::string& signing_key, bool include_device_info);

    // device_secret 读写（NVS 命名空间 "shwssp"）
    std::string LoadSecret() const;
    void SaveSecret(const std::string& secret);

    static std::string HmacSha256Hex(const std::string& key, const std::string& message);
    static std::string Sha256Hex(const std::string& input);
    //——————————————— SH远程唤醒部分：UUID 用 MD5 ———————————————
    static std::string Md5Hex(const std::string& input);  // UUID 后缀 = MD5(MAC) 末尾 N 位
    //———————————————————————————————————————————————
    static std::string RandomHex(size_t bytes);
    static std::string FullUrl(const std::string& path);
    // 等待空闲堆回到 TLS 可用水平（内部 SRAM 紧张时先让系统回收）
    void WaitForHeap(const char* what);
    static void SleepMs(int32_t ms);

    std::unique_ptr<WebSocket> ws_;
    std::mutex ws_mutex_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> running_{false};
    TaskHandle_t task_ = nullptr;

    std::string device_uuid_;
    std::string device_secret_;
    std::string ws_ticket_;

    int unauthorized_count_ = 0;
    // [SH远程唤醒] 等待绑定的提示横幅只打一次，之后只打短行，避免刷屏
    bool bind_hint_logged_ = false;
    // LoadSecret() 是 const，但读取时会发现"NVS 里的密钥属于旧 UUID"
    // 这一副作用，故标记为 mutable
    mutable bool credential_mismatch_ = false;
    uint32_t report_seq_ = 0;
    int64_t last_report_ms_ = 0;
};

#endif  // SHWSSP_DEVICE_SERVICE_H
