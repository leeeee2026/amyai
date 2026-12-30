#include "echo_ref_adc.h"

#include <cstring>

#include "audio_hub.h"
#include "diag.h"
#include "esp_adc/adc_continuous.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char* kTag = "echoref";

// 环形缓冲：2^14 个样本 ≈ 1.02 秒 @16kHz，放 PSRAM。
// ★ 取 2 的幂，热路径用 & kRingMask 代替 %（每秒 1.6 万次，省掉除法）。
constexpr int kRingSamples = 1 << 14;
constexpr uint32_t kRingMask = static_cast<uint32_t>(kRingSamples - 1);

adc_continuous_handle_t s_adc = nullptr;
int16_t* s_ring = nullptr;
volatile uint32_t s_head = 0;        // 已写入的样本总数（单调递增）
TaskHandle_t s_task = nullptr;
volatile bool s_running = false;
int s_rate = 16000;
adc_channel_t s_channel = ADC_CHANNEL_8;
adc_unit_t s_unit = ADC_UNIT_1;

// 直流去除 + 增益：ADC 12bit 原始值 0..4095，减去慢速均值后按增益放大到 16bit 量级
// （参考信号只用于 AEC 自适应滤波，绝对幅度差一点由滤波器系数吸收）
// ★ 之前 ×64 会把回采信号削顶（日志 峰值=32768）→ AEC 参考是方的、消不干净。
//   中点偏置改好后（DC≈1924）按实测取 ×16 留余量。
constexpr int kGainShift = 4;        // (raw-dc) << 4 ≈ ×16

// 采样任务：把 ADC 连续采样结果做直流去除/增益，写入环形缓冲。
void adc_task(void*)
{
    // 每个采样占 4 字节（adc_digi_output_data_t）
    uint8_t buf[1024];
    int32_t dc_q8 = 2048 << 8;       // 直流估计（Q8 定点，初值 2048）
    int pk = 0;
    int raw_min = 4095;
    int raw_max = 0;
    uint32_t clipped = 0;
    uint32_t n_since_log = 0;
    int fail_ms = 0;
    bool bias_warned = false;
    while (s_running) {
        uint32_t out_len = 0;
        const esp_err_t err = adc_continuous_read(s_adc, buf, sizeof(buf), &out_len, 100);
        if (err != ESP_OK || out_len == 0) {
            // 连续 2 秒读不到数据 → 诊断告警（正常构建不打日志）
            fail_ms += 100;
            if (fail_ms >= 2000) {
                AMYAI_DIAGW(kTag, "ADC 回采断流 %d ms（err=%s）", fail_ms, esp_err_to_name(err));
                fail_ms = 0;
            }
            continue;
        }
        fail_ms = 0;
        for (uint32_t i = 0; i + sizeof(adc_digi_output_data_t) <= out_len;
             i += sizeof(adc_digi_output_data_t)) {
            const auto* p = reinterpret_cast<const adc_digi_output_data_t*>(buf + i);
            if (p->type2.channel != s_channel || p->type2.unit != s_unit) {
                continue;   // 多通道时只取自己的通道；本板只有一个 pattern
            }
            const int32_t raw = static_cast<int32_t>(p->type2.data);   // 0..4095
            if (raw < raw_min) raw_min = raw;
            if (raw > raw_max) raw_max = raw;
            // 慢速均值跟踪直流（时间常数约 0.25s @16k）
            dc_q8 += ((raw << 8) - dc_q8) >> 10;
            const int32_t d = raw - (dc_q8 >> 8);
            int32_t v = d << kGainShift;
            if (v > 32767) {
                v = 32767;
                ++clipped;
            } else if (v < -32768) {
                v = -32768;
                ++clipped;
            }
            const uint32_t head = __atomic_load_n(&s_head, __ATOMIC_RELAXED);
            s_ring[head & kRingMask] = static_cast<int16_t>(v);
            __atomic_store_n(&s_head, head + 1, __ATOMIC_RELEASE);

            const int av = (v < 0) ? -v : v;
            if (av > pk) pk = av;
            if (++n_since_log >= static_cast<uint32_t>(s_rate) * 5) {
                const int dc = static_cast<int>(dc_q8 >> 8);
                AMYAI_DIAGI(kTag, "ADC 回采电平：峰值=%d DC=%d 原始范围=%d..%d 削顶=%u（5 秒）",
                            pk, dc, raw_min, raw_max, static_cast<unsigned>(clipped));
                if (!bias_warned && (dc < 200 || dc > 3800)) {
                    // 旧板/未加偏置的板子会停在 0 或满量程附近 → 半波/削顶
                    AMYAI_DIAGW(kTag, "ADC 回采直流=%d 不在中点（应≈2048）："
                                     "缺中点偏置，AEC 效果会明显变差", dc);
                    bias_warned = true;
                }
                pk = 0;
                raw_min = 4095;
                raw_max = 0;
                clipped = 0;
                n_since_log = 0;
            }
        }
    }
    s_task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

bool echo_ref_adc_start(int io_num, int sample_rate_hz)
{
    if (s_adc != nullptr) {
        return true;                     // 已启动
    }
    adc_unit_t unit = ADC_UNIT_1;
    adc_channel_t channel = ADC_CHANNEL_8;
    if (adc_continuous_io_to_channel(io_num, &unit, &channel) != ESP_OK) {
        ESP_LOGE(kTag, "IO%d 不能作为 ADC 输入", io_num);
        return false;
    }
    if (unit != ADC_UNIT_1) {
        // Wi-Fi 和 ADC2 抢 RF：AEC 参考必须走 ADC1
        ESP_LOGE(kTag, "IO%d 是 ADC2，与 Wi-Fi 冲突，回采不可用", io_num);
        return false;
    }
    s_unit = unit;
    s_channel = channel;
    s_rate = (sample_rate_hz > 0) ? sample_rate_hz : 16000;

    if (s_ring == nullptr) {
        s_ring = static_cast<int16_t*>(
            heap_caps_malloc(kRingSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_ring == nullptr) {
            ESP_LOGE(kTag, "参考信号环形缓冲分配失败");
            return false;
        }
        std::memset(s_ring, 0, kRingSamples * sizeof(int16_t));
    }

    adc_continuous_handle_cfg_t hcfg = {};
    hcfg.max_store_buf_size = 4096;
    hcfg.conv_frame_size = 512;          // 128 个采样（4 字节/采样）
    if (adc_continuous_new_handle(&hcfg, &s_adc) != ESP_OK) {
        ESP_LOGE(kTag, "ADC 句柄创建失败");
        s_adc = nullptr;
        return false;
    }

    adc_digi_pattern_config_t pattern = {};
    pattern.atten = ADC_ATTEN_DB_12;
    pattern.channel = static_cast<uint8_t>(s_channel);
    pattern.unit = static_cast<uint8_t>(s_unit);
    pattern.bit_width = ADC_BITWIDTH_12;

    adc_continuous_config_t cfg = {};
    cfg.pattern_num = 1;
    cfg.adc_pattern = &pattern;
    cfg.sample_freq_hz = s_rate;
    cfg.conv_mode = ADC_CONV_SINGLE_UNIT_1;   // 上面已限定 ADC1
    cfg.format = ADC_DIGI_OUTPUT_FORMAT_TYPE2;

    if (adc_continuous_config(s_adc, &cfg) != ESP_OK) {
        ESP_LOGE(kTag, "ADC 配置失败");
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
        return false;
    }
    if (adc_continuous_start(s_adc) != ESP_OK) {
        ESP_LOGE(kTag, "ADC 启动失败");
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
        return false;
    }
    s_head = 0;
    s_running = true;
    // 绑 core0、低优先级：不打扰绑在 core1 的唤醒/识别实时任务
    if (xTaskCreatePinnedToCore(adc_task, "echoref", 3072, nullptr, 4, &s_task, 0) != pdPASS) {
        ESP_LOGE(kTag, "ADC 采样任务创建失败");
        s_running = false;
        adc_continuous_stop(s_adc);
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
        return false;
    }
    ESP_LOGI(kTag, "硬件回采已启动：IO%d / ADC1 CH%d @%d Hz（环形 %d 样本，增益 ×%d）",
             io_num, static_cast<int>(s_channel), s_rate, kRingSamples, 1 << kGainShift);
    return true;
}

int echo_ref_adc_pull(int16_t* out, int n, int delay_samples, bool* active)
{
    if (out == nullptr || n <= 0) {
        return 0;
    }
    const bool playing = audio_hub_busy();
    if (active != nullptr) {
        *active = playing;
    }
    if (s_ring == nullptr || !s_running || !playing) {
        // 没在播放时参考信号置 0（和软件回采一致，AEC 不会把 ADC 底噪当回声）
        std::memset(out, 0, static_cast<size_t>(n) * sizeof(int16_t));
        return n;
    }
    const int64_t head = static_cast<int64_t>(__atomic_load_n(&s_head, __ATOMIC_RELAXED));
    const int64_t start = head - delay_samples - n;
    const int64_t oldest = head - kRingSamples;
    unsigned miss = 0;
    for (int i = 0; i < n; ++i) {
        const int64_t idx = start + i;
        if (idx < 0 || idx < oldest) {
            out[i] = 0;                  // 还没采到 / 太旧被覆盖
            ++miss;
        } else {
            out[i] = s_ring[static_cast<uint32_t>(idx) & kRingMask];
        }
    }
    if (miss > 0) {
        // 延迟补偿配太大或 ADC 断流时才会出现；限速告警，正常运行零输出
        static uint32_t s_last_warn_tick = 0;
        const uint32_t now = xTaskGetTickCount();
        if (now - s_last_warn_tick > pdMS_TO_TICKS(5000)) {
            s_last_warn_tick = now;
            AMYAI_DIAGW(kTag, "回采参考越界：%u/%d 个样本置 0（delay=%d ms）",
                        miss, n, delay_samples * 1000 / (s_rate > 0 ? s_rate : 16000));
        }
    }
    return n;
}

void echo_ref_adc_stop()
{
    if (s_adc == nullptr) {
        return;
    }
    s_running = false;
    for (int i = 0; i < 50 && s_task != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    adc_continuous_stop(s_adc);
    adc_continuous_deinit(s_adc);
    s_adc = nullptr;
    ESP_LOGI(kTag, "硬件回采已停止");
}
