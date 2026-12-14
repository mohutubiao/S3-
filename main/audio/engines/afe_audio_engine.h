#ifndef AFE_AUDIO_ENGINE_H
#define AFE_AUDIO_ENGINE_H

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_afe_sr_models.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include "audio_engine.h"
#include "wake_words/wake_word_audio_cache.h"

class CustomWakeWord;

class AfeAudioEngine : public AudioEngine {
public:
    AfeAudioEngine();
    ~AfeAudioEngine() override;

    bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) override;
    void Feed(std::vector<int16_t>&& data) override;

    void EnableWakeWordDetection(bool enable) override;
    void EnableVoiceProcessing(bool enable) override;
    void EnableDeviceAec(bool enable) override;
    void PushPlaybackReference(const int16_t* pcm, size_t samples) override;

    bool HasWakeWord() const override;
    bool IsWakeWordDetectionEnabled() const override;
    bool IsVoiceProcessingEnabled() const override;
    bool IsAfeWakeWord() const override { return HasWakeWord(); }
    size_t GetFeedSize() const override;

    void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) override;
    void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) override;
    void OnVadStateChange(std::function<void(bool speaking)> callback) override;

    void EncodeWakeWordData() override;
    bool GetWakeWordOpus(std::vector<uint8_t>& opus) override;
    const std::string& GetLastDetectedWakeWord() const override { return last_detected_wake_word_; }

private:
    enum class WakeDetector {
        kNone,
        kWakeNet,
        kMultiNet,
    };

    static constexpr EventBits_t kWakeWordEnabled = 1 << 0;
    static constexpr EventBits_t kVoiceProcessingEnabled = 1 << 1;
    static constexpr EventBits_t kAfeActive = 1 << 2;

    AudioCodec* codec_ = nullptr;
    srmodel_list_t* models_ = nullptr;
    bool owns_models_ = false;
    const esp_afe_sr_iface_t* afe_iface_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    EventGroupHandle_t event_group_ = nullptr;
    TaskHandle_t processing_task_ = nullptr;
    int frame_samples_ = 0;
    bool is_speaking_ = false;
    std::atomic<bool> device_aec_enabled_{false};
    /* 2026-11-21：AFE 实例里到底有没有建 AEC。
       aec_init=false 时 afe_iface_->enable_aec() 不能调（AEC 对象不存在），
       所以 ApplyAfeControls 要靠这个标志跳过。 */
    bool aec_built_ = false;
    // Deferred AFE buffer reset, performed by ProcessingTask (see UpdateActiveState)
    std::atomic<bool> reset_pending_{false};
    // Deferred WakeNet/AEC toggles, applied by ProcessingTask (see ApplyAfeControls)
    std::atomic<bool> afe_control_dirty_{false};
    // Deferred output_buffer_ clear, performed by the output-producing task
    std::atomic<bool> output_reset_pending_{false};
    // Incremented whenever an active AFE session is invalidated. ProcessingTask
    // uses it to reject a fetch result produced before a disable/re-enable cycle.
    std::atomic<uint32_t> control_generation_{0};
    WakeDetector wake_detector_ = WakeDetector::kNone;

    std::unique_ptr<CustomWakeWord> custom_wake_word_;
    std::vector<std::string> wake_words_;
    std::string last_detected_wake_word_;
    std::vector<int16_t> input_buffer_;
    std::vector<int16_t> output_buffer_;
    std::mutex input_buffer_mutex_;

    /* ── 2026-11-19 软件参考通道（软件 AEC）──
       本板单麦无回采脚，把播放 PCM 降采样到 16k 后当 R 通道喂进 AFE，
       input_format 由 "M" 变成 "MR"。
       ref_fifo_ 里始终保留 ref_delay_samples_ 个样本的延迟：播放 PCM 进
       FIFO 时 I2S DMA 里还有约 60ms 没播出去，提前喂给 AEC 会对不齐。 */
    bool sw_aec_ = false;
    std::vector<int16_t> ref_fifo_;
    size_t ref_delay_samples_ = 0;
    uint32_t ref_underruns_ = 0;
    std::mutex ref_mutex_;
    /* AFE 每次重新激活都要把参考 FIFO 重置回「预填延迟」状态：
       不活跃期间没人消费参考，播放却在继续，FIFO 会攒下几秒前的旧声音，
       参考一错位，AEC 就会拿错的声音去减，反而把用户的声音消掉。 */
    std::atomic<bool> ref_priming_pending_{false};
    /* AEC 此刻是否真的在处理（ApplyAfeControls 里设置）。
       只有它为 true 时参考断供才值得统计/打印 —— 待机只跑唤醒词时 AEC 是
       关的，FIFO 当然空，那是正常状态，不该刷日志。 */
    std::atomic<bool> aec_running_{false};
    /* 2026-11-19 断供日志降噪：最近一次播放参考入队的时刻（esp_timer 微秒）。
       会话在 listening 状态待着但根本没人说话/放音时，参考 FIFO 必然空，
       那是正常状态 —— 以前每 5 秒刷一条"断供 N 秒"，把真故障淹掉了。
       现在只有「300ms 内还有参考在流入」（= 功放确实在放音）才统计断供。 */
    std::atomic<int64_t> last_ref_push_us_{0};
    std::atomic<bool> ref_ever_pushed_{false};
    /* AFE 本轮激活的起始时刻，用来在"激活 3 秒还没见过任何参考"时
       打一条一次性告警（真故障：AudioService 那侧没调进来）。 */
    std::atomic<int64_t> ref_active_since_us_{0};
    std::atomic<bool> ref_never_pushed_warned_{false};

    std::function<void(const std::string&)> wake_word_detected_callback_;
    std::function<void(std::vector<int16_t>&&)> output_callback_;
    std::function<void(bool)> vad_state_change_callback_;

    TaskHandle_t wake_word_encode_task_ = nullptr;
    StaticTask_t* wake_word_encode_task_buffer_ = nullptr;
    StackType_t* wake_word_encode_task_stack_ = nullptr;
    WakeWordAudioCache wake_word_audio_cache_;
    std::deque<std::vector<uint8_t>> wake_word_opus_;
    std::mutex wake_word_mutex_;
    std::condition_variable wake_word_cv_;

    void ProcessingTask();
    void UpdateActiveState();
    void UpdateAecState();
    void ApplyAfeControls();
    void ApplyPendingReset();
    void OutputRawAudio(const std::vector<int16_t>& data);
    void HandleWakeWordResult(const afe_fetch_result_t* result);
    void HandleVoiceResult(const afe_fetch_result_t* result);
};

#endif
