#pragma once

#include <cstdint>

/* 2026-11-11 小车模式 ESP-NOW 主机端（S3 发，C3 从机收）
 *
 * 与从机 C:\Users\mohut\xiaoche-c3-slave\src\main.cpp 的 car_cmd_t
 * 必须逐字节一致。
 *
 * ⚠️ 两端都**不要**加 __attribute__((packed))**：
 *    从机是默认对齐（10 字节数据补齐到 12），S3 端若 packed 成 10 字节，
 *    对端 `len != sizeof(car_cmd_t)` 会直接丢包，表现就是「C3 一直对频不上」，
 *    而且两边都不报错，极难查。
 */
struct CarCmd {
    uint32_t magic;      /* 0x52414331，防串包 */
    int8_t   steer;      /* -100..100，>0 右转 */
    int8_t   throttle;   /* -100..100，>0 前进 */
    uint16_t ms;         /* 自动停时长 ms（0 = 一直跑到下一条） */
    uint8_t  seq;        /* 包序号 */
    uint8_t  crc;        /* 前 7 字节异或 */
    /* 2026-11-18 来源：0 = 语音/系统动作，1 = 网页遥控。
       网页遥控时从机会把舵机停住（双舵机+双电机同吃电流会把车拉成一顿一顿的）。
       放在 crc 之后，不影响校验，结构体仍是 12 字节。 */
    uint8_t src;
};

static_assert(sizeof(CarCmd) == 12,
              "CarCmd 布局必须与 C3 从机 car_cmd_t 一致（默认对齐 = 12 字节）");

/* ── 2026-11-18 车 + 头合并包（网页双摇杆专用）──
   ⚠️ 为什么要合并：ESP-NOW 连着发两个包时第二个会被覆盖/挤掉。
   实测同一条 HTTP 请求里先发头包再发车包，从机一个头包都收不到
   （主机发 163 条，从机收到 0 条）；单发 10Hz 时能收到 60%。
   合并成一条 16 字节后，一次请求只发一包 —— 物理上不存在"第二个包"。
   从机收到后自己拆成「车指令 + 头角度」两条内部消息，复用原有逻辑。
   ⚠️ 与从机 car_cmdh_t 逐字节一致。 */
#define CAR_CMDH_MAGIC 0x31484d43u /* "CMH1" */
struct CarCmdHead {
    uint32_t magic;
    int8_t steer;
    int8_t throttle;
    uint16_t ms;
    uint8_t seq;
    uint8_t crc;       /* 前 7 字节异或（与 CarCmd 同规则） */
    uint8_t src;       /* 0 = 系统，1 = 网页遥控，2 = 线性混控的同步动作 */
    uint8_t speed_pct; /* 头部舵机速度 30~100，0 = 沿用上次 */
    uint8_t nod_deg;   /* 0~180 */
    uint8_t shake_deg; /* 0~180 */
    uint8_t head_seq;  /* 头角度序号（从机可用来判新旧） */
    uint8_t reserved;
};
static_assert(sizeof(CarCmdHead) == 16, "CarCmdHead 必须与从机 car_cmdh_t 一致（16 字节）");

/* ── 2026-11-12 距离保护配置（主机 → 从机）──
   GY-530（VL53L0X）接在从机上（SCL=GPIO0 / SDA=GPIO10），阈值在主机设，
   通过这个包下发；从机存 NVS，重启后自己恢复。
   ⚠️ 与 car_cmd_t 都是 12 字节，从机靠 magic 分流，两者必须逐字节一致：
      C:\Users\mohut\xiaoche-c3-slave\src\main.cpp 的 car_cfg_t */
struct CarCfg {
    uint32_t magic;        /* 0x31474643 = "CFG1" */
    uint16_t obstacle_mm;  /* ≤ 此距离 = 障碍（碰撞） */
    uint16_t fall_mm;      /* ≥ 此距离 = 悬空（跌落） */
    uint8_t  flags;        /* bit0 = 距离保护开关 */
    uint8_t  seq;
    uint8_t  crc;          /* 前 10 字节异或 */
    uint8_t  reserved;
};

static_assert(sizeof(CarCfg) == 12,
              "CarCfg 布局必须与 C3 从机 car_cfg_t 一致（默认对齐 = 12 字节）");

/* ── 2026-11-12 遥测（从机 → 主机，5Hz）──
   与从机 car_tlm_t 逐字节一致（20 字节）。 */
#define CAR_TLM_MAGIC 0x314D4C54u   /* "TLM1" */
#define TLM_FLAG_ENABLED  0x01
#define TLM_FLAG_SENSOR   0x02
#define TLM_FLAG_EXPLORE  0x04
struct CarTelemetry {
    uint32_t magic;
    uint16_t mm;          /* 当前距离；8191 = 无有效目标 */
    uint8_t state;
    uint8_t flags;
    uint8_t fps;
    uint8_t seq;
    uint8_t crc;          /* crc 之前 10 字节异或（不含 crc 自身） */
    uint8_t reserved;
    uint32_t up_ms;
    uint16_t obstacle_mm;   /* 从机实际生效阈值（可能被地面基线夹紧改过） */
    uint16_t fall_mm;
};
static_assert(sizeof(CarTelemetry) == 20,
              "CarTelemetry 必须与从机 car_tlm_t 一致（20 字节）");

/* ── 2026-11-12 探索模式命令（主机 → 从机）── */
#define CAR_EXP_MAGIC 0x31505845u   /* "EXP1" */
struct CarExplore {
    uint32_t magic;
    uint8_t action;      /* 0 = 停止 1 = 开始 */
    uint8_t speed_pct;
    uint16_t duration_s;
    uint8_t seq;
    uint8_t crc;         /* 前 6 字节异或 */
    uint8_t reserved[6];
};
static_assert(sizeof(CarExplore) == 16,
              "CarExplore 必须与从机 car_exp_t 一致（16 字节）");

/* ── 2026-11-12 全局速度（主机 → 从机，网页滑块）──
   与从机 car_spd_t 逐字节一致（12 字节，与 CarCmd/CarCfg 同长，靠 magic 分流）。
   从机在 Motor2WD::Drive() 入口统一缩放 steer/throttle，遥控和探索共用。 */
#define CAR_SPD_MAGIC 0x31504453u   /* "SDP1" */
struct CarSpeed {
    uint32_t magic;
    uint8_t  pct;        /* 20~100 */
    uint8_t  crc;        /* 前 5 字节异或（magic + pct） */
    uint8_t  reserved[6];
};
static_assert(sizeof(CarSpeed) == 12,
              "CarSpeed 必须与从机 car_spd_t 一致（12 字节）");

/* ── 2026-11-18 头部双舵机动作（主机 → 从机）──
   与从机 car_head_t 逐字节一致。动作由从机本地插值执行（点头/摇头的中间
   角度不在链路上传），所以链路抖动不会让舵机抖。
   从机接线：点头 = GPIO6，摇头 = GPIO7（LEDC_TIMER_0 / 50Hz）。
   ⚠️ 布局是 **16 字节**（4 + 5 + 6 = 15，默认对齐补到 16），
      别照 CarCmd/CarSpeed 以为是 12 —— 长度不符从机会直接丢包。 */
#define CAR_HEAD_MAGIC 0x31444148u /* "HAD1" */
struct CarHead {
    uint32_t magic;
    uint8_t action;    /* 0=无 1=点头 2=摇头 3=回中 4=绝对角度 5=随机装饰 6=放松 */
    uint8_t repeat;    /* 1~5，0 视作 1 */
    uint8_t speed_pct; /* 30~100；0 = 沿用从机上一次的速度 */
    uint8_t seq;
    uint8_t crc;       /* 前 8 字节异或 */
    uint8_t nod_deg;   /* action=4 时点头绝对角度（0 视作 90） */
    uint8_t shake_deg; /* action=4 时摇头绝对角度（0 视作 90） */
    uint8_t reserved[4];
};
static_assert(sizeof(CarHead) == 16, "CarHead 必须与从机 car_head_t 一致（16 字节）");

/* 2026-11-12：从机上报的最近一次「拦截事件」。
   用来自查/告诉大模型「是什么拦住了车」。从机进入危险状态时发一次，
   不是每帧都发，所以这里只保存最后一次。 */
struct BlockInfo {
    int type;          /* 1 = 碰撞（障碍） 2 = 跌落（悬空） 0 = 没发生过 */
    uint16_t mm;       /* 触发时的距离读数 */
    uint32_t age_ms;   /* 距现在多少毫秒 */
    int count;         /* 本次开机累计拦截次数 */
};

/* 从机实时状态（5Hz 遥测）：当前距离 + 保护状态 + 在线判断 */
struct LinkStatus {
    bool online;        /* 3 秒内收到过遥测 */
    uint32_t age_ms;    /* 距最后一条遥测多久 */
    uint16_t mm;        /* 当前距离，8191/0 = 无有效目标 */
    int state;          /* DistanceGuard::State */
    uint8_t flags;      /* TLM_FLAG_* */
    uint8_t fps;        /* 传感器帧率 */
    uint16_t obstacle_mm;   /* 从机实际生效的碰撞阈值 */
    uint16_t fall_mm;       /* 从机实际生效的跌落阈值 */
};

class EspNowLink {
public:
    static EspNowLink& Get();

    /* 幂等；WiFi 未初始化时返回 false（调用方可稍后重试） */
    bool Start();
    void Stop();
    bool Running() const;

    /* steer/throttle 超界自动限幅；ms=0 表示持续。
       src：0 = 语音/系统（从机会配合摆头），1 = 网页遥控，2 = 同步动作的线性混控。 */
    bool Send(int steer, int throttle, uint16_t ms, uint8_t src = 0);

    /* 2026-11-12：把距离保护阈值下发到从机（立即生效 + 从机存 NVS）。
       obstacle_mm ≤ 此距离判碰撞；fall_mm ≥ 此距离判跌落。
       内部自动夹紧（fall ≥ obstacle+50），返回 false = ESP-NOW 没起来。 */
    bool SendConfig(int obstacle_mm, int fall_mm, bool enabled);

    /* 取最近一次拦截事件；返回 false = 本次开机还没拦过（或从机没上报）。
       ⚠️ 从机是广播上报、不重发，丢一条就少一条，不是关键路径。 */
    bool LastBlock(BlockInfo* out) const;

    /* 从机是否在线 + 当前距离。online=false 时其余字段无意义。 */
    bool Status(LinkStatus* out) const;

    /* 探索模式：action 1=开始 0=停止；speed_pct 20~100；duration_s 0=默认 120
       ⚠️ 不需要停心跳：从机在探索中会忽略 0/0 心跳（见从机 main.cpp） */
    bool SendExplore(int action, int speed_pct, int duration_s);

    /* 2026-11-12 全局速度：网页滑块变化时下发，从机统一缩放遥控和探索的速度。
       返回 false = ESP-NOW 没起来。 */
    bool SendSpeed(int pct);

    /* 2026-11-18 头部动作：action 1 = 点头 2 = 摇头 3 = 回中（0 = 无效）。
       repeat 1~5（0 视作 1）；speed_pct 30~50，action=4 允许最高 80（0 沿用从机上次速度）。
       返回 false = ESP-NOW 未就绪或提交发送失败；成功提交不等于从机已执行。 */
    /* action 4 = 直接给绝对角度（网页摇杆用），此时 nod/shake 生效（0~180） */
    bool SendHead(int action, int repeat, int speed_pct, int nod_deg = 0, int shake_deg = 0);

    /* 2026-11-18：等上一包真正发完（最多 ms 毫秒），返回 false = 超时。
       ⚠️ esp_now_send 是**异步**的：连着调两次时，后一个会把前一个还没
       发出去的缓冲顶掉 —— 实测「车包+头包」同请求时从机一条头包都收不到。
       所以在两次发送之间必须调这个函数。 */
    bool WaitTxDone(int ms = 25);

    /* 车 + 头一条包发完，供网页双摇杆和同步动作使用。
       src=2 时从机跳过转向 expo，等量油门/转向只驱动一边轮子。
       返回 false = ESP-NOW 没起来 / 发送失败。 */
    bool SendCmdHead(int steer, int throttle, uint16_t ms, int nod_deg, int shake_deg,
                     int speed_pct, uint8_t src = 1);

private:
    EspNowLink() = default;
    bool StartLocked();
};
