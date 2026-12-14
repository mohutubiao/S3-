#pragma once
#include <driver/gpio.h>
#include <driver/temperature_sensor.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <vector>
#include "application.h"

class PowerManager {
private:
    // 定时器句柄
    esp_timer_handle_t timer_handle_;
    std::function<void(bool)> on_charging_status_changed_;
    std::function<void(bool)> on_low_battery_status_changed_;
    std::function<void(float)> on_temperature_changed_; 

    gpio_num_t charging_pin_ = GPIO_NUM_NC;
    std::vector<uint16_t> adc_values_;
    uint32_t battery_level_ = 0;
    bool is_charging_ = false;
    bool is_low_battery_ = false;
    float current_temperature_ = 0.0f;
    int ticks_ = 0;
    const int kBatteryAdcInterval = 60;
    const int kBatteryAdcDataCount = 3;
    const int kLowBatteryLevel = 20;
    const int kTemperatureReadInterval = 10; // 每 10 秒读取一次温度

    adc_oneshot_unit_handle_t adc_handle_;
    temperature_sensor_handle_t temp_sensor_ = NULL;  

    void CheckBatteryStatus() {
        // Get charging status
        bool new_charging_status = gpio_get_level(charging_pin_) == 1;
        if (new_charging_status != is_charging_) {
            is_charging_ = new_charging_status;
            if (on_charging_status_changed_) {
                on_charging_status_changed_(is_charging_);
            }
            ReadBatteryAdcData();
            return;
        }

        // 如果电池电量数据不足，则读取电池电量数据
        if (adc_values_.size() < kBatteryAdcDataCount) {
            ReadBatteryAdcData();
            return;
        }

        // 如果电池电量数据充足，则每 kBatteryAdcInterval 个 tick 读取一次电池电量数据
        ticks_++;
        if (ticks_ % kBatteryAdcInterval == 0) {
            ReadBatteryAdcData();
        }

        // 新增：周期性读取温度
        if (ticks_ % kTemperatureReadInterval == 0) {
            ReadTemperature();
        }
    }

    void ReadBatteryAdcData() {
        // 读取 ADC 值
        int adc_value;
        ESP_ERROR_CHECK(adc_oneshot_read(adc_handle_, ADC_CHANNEL_9, &adc_value));
       
        
        // 将 ADC 值添加到队列中
        adc_values_.push_back(adc_value);
        if (adc_values_.size() > kBatteryAdcDataCount) {
            adc_values_.erase(adc_values_.begin());
        }
        uint32_t average_adc = 0;
        for (auto value : adc_values_) {
            average_adc += (value + 80);
        }
        average_adc /= adc_values_.size();

        // 定时采样与开机自检复用同一张电量换算表。
        battery_level_ = RawToPercent(average_adc);
        // 检查是否达到低电量阈值
        if (adc_values_.size() >= kBatteryAdcDataCount) {
            bool new_low_battery_status = battery_level_ <= kLowBatteryLevel;
            if (new_low_battery_status != is_low_battery_) {
                is_low_battery_ = new_low_battery_status;
                if (on_low_battery_status_changed_) {
                    on_low_battery_status_changed_(is_low_battery_);
                }
            }
        }

        ESP_LOGI("PowerManager", "ADC value: %d average: %ld level: %ld", adc_value, average_adc, battery_level_);
    }

    void ReadTemperature() {
        float temperature = 0.0f;
        ESP_ERROR_CHECK(temperature_sensor_get_celsius(temp_sensor_, &temperature));
        
        if (abs(temperature - current_temperature_) >= 3.5f) {  // 温度变化超过3.5°C才触发回调
            current_temperature_ = temperature;
            if (on_temperature_changed_) {
                on_temperature_changed_(current_temperature_);
            }
            ESP_LOGI("PowerManager", "Temperature updated: %.1f°C", current_temperature_);
        }      
    }


public:
    /* ── 2026-11-19 开机低电保护用的三个接口（移植 1.54tft-dafeiyu）──
       为什么不能直接用 GetBatteryLevel()：那是 1Hz 定时器喂出来的，
       构造完要 3 秒才有第一个数；而低电保护必须在屏幕背光/功放/WiFi
       启动之前就做完判断，等不起。 */

    /** 平均 ADC → 0~100。定时采样与开机自检共用，改表只改这一处。 */
    static uint32_t RawToPercent(uint32_t average_adc) {
        const struct {
            uint16_t adc;
            uint8_t level;
        } levels[] = {
            {2030, 0},
            {2134, 20},
            {2252, 40},
            {2370, 60},
            {2488, 80},
            {2606, 100}
        };
        if (average_adc < levels[0].adc) {
            return 0;
        }
        if (average_adc >= levels[5].adc) {
            return 100;
        }
        for (int i = 0; i < 5; i++) {
            if (average_adc >= levels[i].adc && average_adc < levels[i+1].adc) {
                float ratio = static_cast<float>(average_adc - levels[i].adc) /
                              (levels[i+1].adc - levels[i].adc);
                return levels[i].level + ratio * (levels[i+1].level - levels[i].level);
            }
        }
        return 0;
    }

    /** 同步采 samples 次取均值（与定时器同口径：每样本 +80 偏置）。
        返回 0 = ADC 没起来 / 全部采样失败；调用方要判 0，别当成"电量 0%"。 */
    uint32_t ReadRawAverageSync(int samples = 5, int gap_ms = 20) {
        if (adc_handle_ == nullptr) {
            return 0;
        }
        uint32_t sum = 0;
        int ok = 0;
        for (int i = 0; i < samples; ++i) {
            int v = 0;
            if (adc_oneshot_read(adc_handle_, ADC_CHANNEL_9, &v) == ESP_OK) {
                sum += static_cast<uint32_t>(v + 80);
                ++ok;
            }
            if (gap_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(gap_ms));
            }
        }
        return ok > 0 ? (sum / static_cast<uint32_t>(ok)) : 0;
    }

    /** 充电脚原始电平（高 = 正在充电）。不看 battery_level_、也不等 1Hz 采样：
        开机自检必须立刻知道有没有插着充电器。 */
    bool ReadChargingPin() const {
        return charging_pin_ != GPIO_NUM_NC && gpio_get_level(charging_pin_) == 1;
    }

    PowerManager(gpio_num_t pin) : charging_pin_(pin) {
        
        // 初始化充电引脚
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_INPUT;
        io_conf.pin_bit_mask = (1ULL << charging_pin_);
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE; 
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;     
        gpio_config(&io_conf);

        // 创建电池电量检查定时器
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                PowerManager* self = static_cast<PowerManager*>(arg);
                self->CheckBatteryStatus();
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "battery_check_timer",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer_handle_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(timer_handle_, 1000000));

        // 初始化 ADC
        adc_oneshot_unit_init_cfg_t init_config = {
            .unit_id = ADC_UNIT_1,
            .ulp_mode = ADC_ULP_MODE_DISABLE,
        };
        ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc_handle_));
        
        adc_oneshot_chan_cfg_t chan_config = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_12,
        };
        ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle_, ADC_CHANNEL_9, &chan_config));

        // 初始化温度传感器
        temperature_sensor_config_t temp_config = {
            .range_min = 10,
            .range_max = 80,
            .clk_src = TEMPERATURE_SENSOR_CLK_SRC_DEFAULT
        };
        ESP_ERROR_CHECK(temperature_sensor_install(&temp_config, &temp_sensor_));
        ESP_ERROR_CHECK(temperature_sensor_enable(temp_sensor_));
        ESP_LOGI("PowerManager", "Temperature sensor initialized (new driver)");
    }

    ~PowerManager() {
        if (timer_handle_) {
            esp_timer_stop(timer_handle_);
            esp_timer_delete(timer_handle_);
        }
        if (adc_handle_) {
            adc_oneshot_del_unit(adc_handle_);
        }
        
        if (temp_sensor_) {
            temperature_sensor_disable(temp_sensor_);
            temperature_sensor_uninstall(temp_sensor_);
        }
  
    }

    bool IsCharging() {
        // 如果电量已经满了，则不再显示充电中
        if (battery_level_ == 100) {
            return false;
        }
        return is_charging_;
    }

    bool IsDischarging() {
        // 没有区分充电和放电，所以直接返回相反状态
        return !is_charging_;
    }

    // 获取电池电量
    uint8_t GetBatteryLevel() {
        // 返回电池电量
        return battery_level_;
    }

    float GetTemperature() const { return current_temperature_; }  // 获取当前温度

    void OnTemperatureChanged(std::function<void(float)> callback) { 
        on_temperature_changed_ = callback; 
    }

    void OnLowBatteryStatusChanged(std::function<void(bool)> callback) {
        on_low_battery_status_changed_ = callback;
    }

    void OnChargingStatusChanged(std::function<void(bool)> callback) {
        on_charging_status_changed_ = callback;
    }
};
