#ifndef _AUDIO_CODEC_H
#define _AUDIO_CODEC_H

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <driver/i2s_std.h>
#include <esp_idf_version.h>

#include <atomic>
#include <cstdint>
#include <vector>
#include <string>
#include <functional>

#include "board.h"

/* 2026-11-17 卡顿修复（单点改动）：6 → 12。
   24kHz 下 6×240 = 1440 帧 = 60ms，正好等于服务端一帧的时长，硬件余量为 0。
   audio_output 任务只要被抢占/等锁超过 60ms，DMA 就空，喇叭立刻断一下
   （对应 AUDIO out 日志里的 local 计数）。加到 12×240 = 120ms，
   可吸收 60~120ms 的调度抖动；代价是稳态播放延迟 +60ms、内部 RAM 约 +17KB
   （TX 立体声与 RX TDM 4ch 的 DMA 深度各翻倍）。
   回滚：把 12 改回 6 即可。 */
#define AUDIO_CODEC_DMA_DESC_NUM 12
#define AUDIO_CODEC_DMA_FRAME_NUM 240

// ESP-IDF 6 removed i2s_port_t and changed i2s_chan_config_t::id to an integer.
// Keep numeric I2S controller IDs usable on targets where IDF 5 does not expose
// every value through the target-specific i2s_port_t enum (for example ESP32-C3).
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define XIAOZHI_I2S_PORT(port) (port)
#else
#define XIAOZHI_I2S_PORT(port) static_cast<i2s_port_t>(port)
#endif

class AudioCodec {
public:
    AudioCodec();
    virtual ~AudioCodec();
    
    virtual void SetOutputVolume(int volume);
    /* ── 2026-11-20 临时播放增益（0.0~1.0）────────────────────────────────
       用途：语音打断开启时，AI 说话（speaking）期间把喇叭幅度压下来，
             让回声掉到上行门限以下，服务器就不会把它当"用户插话"。
       ⚠️ 与 SetOutputVolume 的区别：这个**不写 NVS、不改用户音量**，
          只在播放缓冲里乘一个系数；恢复时置 1.0 即可，用户看到的音量值不变。
       ⚠️ 目前只有 NoAudioCodec::Write 真正应用（本板 I2S 直连）；
          走 codec 芯片的板子音量在芯片里，这里不生效也不影响它们。 */
    void SetOutputScale(float scale) { output_scale_.store(scale); }
    float output_scale() const { return output_scale_.load(); }
    virtual void SetInputGain(float gain);
    virtual void EnableInput(bool enable);
    virtual void EnableOutput(bool enable);

    /* 2026-11-21：改成裸指针 + 长度。播放 PCM 已在 PSRAM（PcmVector），
       原来必须拷进一块内部 RAM 的 std::vector 才能调进来，白占 2.9KB 内部 SRAM。
       全部 codec 都没有重写这个函数（只有基类实现），所以改签名是安全的。 */
    virtual void OutputData(const int16_t* data, size_t size);
    // Bind remote playback to the service generation so reset can cancel an in-flight call.
    virtual void OutputData(const int16_t* data, size_t size, uint32_t generation) {
        OutputData(data, size);
    }
    // These lifecycle queries must not perform I/O or block the caller.
    virtual void FlushOutput(uint32_t generation) {}
    virtual bool IsOutputIdle() const { return true; }
    virtual bool InputData(std::vector<int16_t>& data);
    virtual void Start();

    inline bool duplex() const { return duplex_; }
    inline bool input_reference() const { return input_reference_; }
    inline int input_sample_rate() const { return input_sample_rate_; }
    inline int output_sample_rate() const { return output_sample_rate_; }
    inline int input_channels() const { return input_channels_; }
    inline int output_channels() const { return output_channels_; }
    inline int output_volume() const { return output_volume_; }
    inline float input_gain() const { return input_gain_; }
    inline bool input_enabled() const { return input_enabled_; }
    inline bool output_enabled() const { return output_enabled_; }

protected:
    i2s_chan_handle_t tx_handle_ = nullptr;
    i2s_chan_handle_t rx_handle_ = nullptr;

    bool duplex_ = false;
    bool input_reference_ = false;
    bool input_enabled_ = false;
    bool output_enabled_ = false;
    int input_sample_rate_ = 0;
    int output_sample_rate_ = 0;
    int input_channels_ = 1;
    int output_channels_ = 1;
    int output_volume_ = 70;
    float input_gain_ = 0.0;
    /* 2026-11-20 说话期间的临时衰减系数（1.0 = 不衰减），见 SetOutputScale */
    std::atomic<float> output_scale_{1.0f};

    virtual int Read(int16_t* dest, int samples) = 0;
    virtual int Write(const int16_t* data, int samples) = 0;
};

#endif // _AUDIO_CODEC_H
