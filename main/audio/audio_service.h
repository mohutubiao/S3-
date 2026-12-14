#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <memory>
#include <atomic>
#include <deque>
#include <condition_variable>
#include <chrono>
#include <mutex>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_timer.h>
#include "psram_allocator.h"
#include <model_path.h>
#include "esp_audio_enc.h"
#include "esp_opus_enc.h"
#include "esp_opus_dec.h"
#include "esp_ae_rate_cvt.h"
#include "esp_audio_types.h"

#include "audio_codec.h"
#include "audio_debugger.h"
#include "audio_engine.h"
#include "protocol.h"
#include "ogg_demuxer.h"

/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Audio Engine] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use dedicated tasks for input, output, and Opus encoding/decoding.
 * 
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM packets.
 * 
 */

#define OPUS_FRAME_DURATION_MS 60
#define MAX_ENCODE_TASKS_IN_QUEUE 2
/* ⚠️ 2026-11-07 卡顿优化：2 帧 = 120ms 播放缓冲太浅 —— 音乐/对话都是云端
   实时 opus 流，网络一抖（>120ms）解码队列跟不上，I2S DMA（60ms）一饿
   就是爆音。提到 6 帧 = 360ms（加上 DMA 共约 420ms 抗抖动），代价是
   TTS 起播多等约 0.3 秒 —— 远比中途卡顿可接受。 */
/* 2026-11-17：6 帧 = 360ms 是硬上限，抖动缓冲目标提到 400/600 时**攒不到**
   —— 解码队列被这行卡住，蓄水等到超时也只够 360ms。跟着目标一起放宽到 10 帧
   （600ms；每帧 2.8KB，多占约 11KB PSRAM）。 */
#define MAX_PLAYBACK_TASKS_IN_QUEUE 10
/* 2026-11-17 吞字修复：40 包（2.4s）→ 100 包（6s）。
   实测证据（烧入 600ms 抖动缓冲那版）：
     服务端停顿 5059ms 后一次性补发，紧接着
     "解码队列满，丢弃下行包" 累计 81 包 ≈ 4.86 秒音频被直接丢掉，
     用户听到的就是"某几个字没了 / 跳过一段"。
   2.4s 的队列装不下 4.86s 的补发量，必须放大到 6s 才能全收下。
   代价：约 +15KB（opus 压缩包，每包约 250B；当前 free sram 约 51KB）。
   回滚：改回 2400。 */
#define MAX_DECODE_PACKETS_IN_QUEUE (6000 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define MAX_TIMESTAMPS_IN_QUEUE 3

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000

#define AS_EVENT_AUDIO_TESTING_RUNNING      (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING          (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING    (1 << 2)
#define AS_EVENT_AUDIO_INPUT_STOP_REQUEST   (1 << 4)

#define AS_OPUS_GET_FRAME_DRU_ENUM(duration_ms)                   \
    ((duration_ms) == 5 ? ESP_OPUS_ENC_FRAME_DURATION_5_MS :      \
     (duration_ms) == 10 ? ESP_OPUS_ENC_FRAME_DURATION_10_MS :    \
     (duration_ms) == 20 ? ESP_OPUS_ENC_FRAME_DURATION_20_MS :    \
     (duration_ms) == 40 ? ESP_OPUS_ENC_FRAME_DURATION_40_MS :    \
     (duration_ms) == 60 ? ESP_OPUS_ENC_FRAME_DURATION_60_MS :    \
     (duration_ms) == 80 ? ESP_OPUS_ENC_FRAME_DURATION_80_MS :    \
     (duration_ms) == 100 ? ESP_OPUS_ENC_FRAME_DURATION_100_MS :  \
     (duration_ms) == 120 ? ESP_OPUS_ENC_FRAME_DURATION_120_MS : -1)

#define AS_OPUS_ENC_CONFIG() {                                                                                    \
        .sample_rate        = ESP_AUDIO_SAMPLE_RATE_16K,                                                          \
        .channel            = ESP_AUDIO_MONO,                                                                     \
        .bits_per_sample    = ESP_AUDIO_BIT16,                                                                    \
        .bitrate            = ESP_OPUS_BITRATE_AUTO,                                                              \
        .frame_duration     = (esp_opus_enc_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(OPUS_FRAME_DURATION_MS),  \
        .application_mode   = ESP_OPUS_ENC_APPLICATION_AUDIO,                                                     \
        .complexity         = 0,                                                                                  \
        .enable_fec         = false,                                                                              \
        .enable_dtx         = true,                                                                               \
        .enable_vbr         = true,                                                                               \
    }

struct AudioServiceCallbacks {
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(void)> on_audio_testing_queue_full;
    // Fired when the decode/playback queues and their in-flight work are drained.
    std::function<void(void)> on_playback_drained;
};


using PcmVector = std::vector<int16_t, PsramAllocator<int16_t>>;

enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
};

struct AudioTask {
    AudioTaskType type;
    PcmVector pcm;      // 2026-11-21：从内部 SRAM 改为 PSRAM（见 PsramAllocator 注释）
    uint32_t timestamp = 0;
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
    uint32_t encode_drop_count = 0;
};

class AudioService {
public:
    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    bool IsVoiceDetected() const { return voice_detected_; }
    bool IsIdle();
    bool IsPlaybackIdle();
    /* 2026-11-20 丢字修复：IsPlaybackIdle() 只是"此刻队列空"的瞬时快照，
       服务端分批推流（批间停 0.6~1.0s）时会在空档里误判"已播完"。
       这个版本额外要求"最近 quiet_ms 内没有新的下行音频包"才算真的播完。 */
    bool IsPlaybackSettled(int quiet_ms = 250);
    bool IsWakeWordRunning() const { return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING; }
    bool IsAudioProcessorRunning() const { return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING; }
    bool IsAfeWakeWord();

    void EnableWakeWordDetection(bool enable);
    void EnableVoiceProcessing(bool enable);

    /* 2026-11-07 上行静音门限开关：AI 说话（speaking）时置 true，
       编码层自动把 AEC 残余回声（低能量）滤成静音，防服务器 VAD 误打断。
       关闭时打印命中统计（滤掉了几帧回声 / 放行了几帧真人声）。 */
    void SetUplinkSuppress(bool suppress);

    uint32_t gate_suppressed_ = 0;   /* 被门限滤掉的帧数（回声） */
    uint32_t gate_passed_ = 0;       /* 门限放行的帧数（真人声/大声） */
    /* 2026-11-16 打断防误触：连续超过能量门限的帧数。
       要求连续 N 帧（N×60ms）都高于门限才真正放行 —— 一次回声尖峰、
       一声关门、一声咳嗽都只有 1 帧，凑不满 N 帧，不会打断 AI。
       真人开口通常持续 300ms 以上，3 帧（180ms）稳过。 */
    uint8_t gate_hot_frames_ = 0;
    /* 2026-11-19 诊断：一段 TTS 内上行 PCM 的 RMS 分布（每桶 500，最后一桶 3000+）。
       用来判断「回声」和「真人说话」能不能靠音量分开 —— 决定是调阈值还是上 AEC。 */
    uint32_t gate_hist_[7] = {};
    uint32_t gate_rms_max_ = 0;      /* 该窗口内出现的最大 RMS */
    /* 2026-11-19 第八轮：靠「AFE 的 VAD 判语音」放行，不再单纯依赖能量。
       AEC 生效后回声压到 300~600，人声也在同一区间，纯能量门限必然二选一：
       要么挡住人，要么放回声。VAD 是 AEC 之后的模型级判断，能分开这两者。
       这里只记录「由 VAD 单独放行」的帧数，便于判断 VAD 会不会被回声骗。 */
    uint32_t gate_vad_passed_ = 0;
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false);
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    void PlaySound(const std::string_view& sound);
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    void ResetDecoder();
    void SetModelsList(srmodel_list_t* models_list);

private:
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
    std::unique_ptr<AudioEngine> audio_engine_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    void* opus_encoder_ = nullptr;
    void* opus_decoder_ = nullptr;
    std::mutex decoder_mutex_;
    std::mutex input_resampler_mutex_;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    esp_ae_rate_cvt_handle_t output_resampler_ = nullptr;
    /* 2026-11-19 软件 AEC 参考：播放是 24k，AFE 只吃 16k，
       这里单独一条 24k→16k 通道，别去动 output_resampler_。 */
    esp_ae_rate_cvt_handle_t aec_ref_resampler_ = nullptr;
    std::mutex aec_ref_mutex_;
    
    // Encoder/Decoder state
    int encoder_sample_rate_ = 16000;
    int encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int encoder_frame_size_ = 0;
    int encoder_outbuf_size_ = 0;
    int decoder_sample_rate_ = 0;
    int decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int decoder_frame_size_ = 0;
    DebugStatistics debug_statistics_;
    int64_t last_encode_drop_log_time_ = 0;
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_decode_queue_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_send_queue_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_testing_queue_;
    std::deque<std::unique_ptr<AudioTask>> audio_encode_queue_;
    std::deque<std::unique_ptr<AudioTask>> audio_playback_queue_;
    bool decode_in_flight_ = false;
    bool output_in_flight_ = false;
    bool playback_drained_notified_ = true;
    uint32_t playback_generation_ = 0;

    /* ── 2026-11-15 自适应抖动缓冲 ──
       服务端按分片推流（一批 0.5~0.8s，批间隔 0.6~1.0s），固定 0.42s 缓冲
       兜不住。每轮开口前先攒 jitter_target_ms_：断流一次 +200ms（上限 800），
       整轮没断 -100ms（下限 200），平时靠 200ms 保持低延迟。 */
    /* 2026-11-17 第二轮实测结论（重要）：
       上游音频是**按 1x 实数率**来的（16.7 包/秒），服务端只是每隔 1.6 秒
       停 150~500ms。缓冲只有在「服务端提前发」时才有意义；它不提前发，
       把下限从 200 抬到 400 只会增加每轮开口延迟，一个洞也补不上
       —— 用户实测「还是卡、而且段落延迟更长」。
       所以延迟优先：下限压到 120ms（2 帧），上限 400ms，
       只在真的断过（>90ms 洞）时才小幅加码。 */
    /* 2026-11-17 第四轮：600ms 上限已实测并把 gmax 从 1255ms 压到 546~796ms，
       但治不了服务端 1.5s 级的长停顿，且每轮开口多等 200ms —— 用户判定
       "只是把卡顿挪成延迟"，按用户要求**退回 400ms**。
       结论留档：继续在缓冲上加码没有意义，方向应转到 WiFi/PSRAM 侧。 */
    /* 2026-11-20 用户定案：**延迟清零，不要用延迟换连续**。
       上下文：缓冲一路从 120 → 400 →（试过 600）→ 800 往上加，每次都只是
       把"断一下"换成"每句多等几百毫秒"，用户明确否掉这个代价，要求对齐
       原厂固件（上游根本没有抖动缓冲，解码完就喂 I2S）。
       所以下限和上限全部压到 0：jitter_target_ms_ 恒 0，
       · 断流时 `jitter_target_ms_ < kJitterMaxMs` 不成立 → 不再加码；
       · 每轮 ResetDecoder 的回落判断也不成立 → 不会漂移；
       · 蓄水阶段 need = max(1, 0/帧长) = 1 帧，队列里有帧就开播。
       结果就是上游行为：最小延迟，网络空洞时如实断音（不再拖长开口）。 */
    static constexpr int kJitterMinMs = 0;
    static constexpr int kJitterMaxMs = 0;
    int jitter_target_ms_ = kJitterMinMs;
    bool jitter_priming_ = false;      // true = 本轮还没开口，正在蓄水
    bool jitter_turn_had_gap_ = false; // 本轮是否发生过断流（用于自适应调整）
    // For server AEC
    std::deque<uint32_t> timestamp_queue_;

    bool audio_engine_initialized_ = false;
    bool voice_detected_ = false;
#if CONFIG_USE_DEVICE_AEC
    bool device_aec_enabled_ = true;
#else
    bool device_aec_enabled_ = false;
#endif
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> audio_input_need_warmup_{false};
    std::atomic<bool> uplink_suppress_{false};   /* AI 说话时上行回声滤除开关 */

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;
    /* 2026-11-20：最近一次收到下行音频包的时刻（IsPlaybackSettled 用） */
    std::chrono::steady_clock::time_point last_downlink_time_{};

    void AudioInputTask();
    void AudioOutputTask();
    void OpusCodecTask();
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    bool InitializeAudioEngine();
    void SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    bool IsPlaybackDrainedLocked() const;
    bool MarkPlaybackDrainedLocked();
};

#endif
