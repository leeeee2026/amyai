#include "audio_hub.h"

#include "diag.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

constexpr const char* kTag = "audio";

// 采样率：统一到 16000（2026-12-01）
//   ES8311 支持 8k~48k，44.1k 是历史包袱（老文档写"codec 只认 44.1k"是错的）。
//   用 16k 后：麦克风不再需要 44.1k→16k 重采样，逐样本的浮点运算全省掉；
//   TTS（24k）→16k 仍需一次重采样，但只在播放路径上。
constexpr int kHwRate = 16000;
constexpr int kChunkFrames = 256;     // 每次写 I2S 的帧数（16k 下 = 16ms）
// 诊断：TX 写入不完整/超时的次数（>0 说明 I2S 供给断了 → 声音断续）
uint32_t s_tx_bad = 0;

i2s_chan_handle_t s_tx = nullptr;
void (*s_pa_ctrl)(bool) = nullptr;
SemaphoreHandle_t s_lock = nullptr;

int s_volume = 50;                    // 总音量 0-100（-6dB：给麦克风留足回声余量，避免削顶破坏 AEC）
int s_music_volume = 100;             // 音乐专用音量（ducking 用，不影响 TTS/提示音）
// ★ 播报闪避（业界常用做法）：播报中一旦 VAD 听到人声，立刻把输出压低，
//   给 AEC 留出余量，用户的声音才不会被回声压掉。人声消失或播报结束自动恢复。
volatile int s_duck_pct = 100;        // 100 = 不降；30 = 降到 30%
float s_treble = 0.15f;               // 高频提升系数，只做轻微补偿，避免染色

// 响度增益：小喇叭音量有限，靠"增益 + tanh 压缩"提升听感响度（1.0 = 不增强）
constexpr float kLoudnessGain = 1.0f;   // 不额外加增益（会改变音色），音量靠 DAC 寄存器
volatile int s_preempt_prio = 1000;   // 大于此值的优先级会被打断（1000 = 不打断任何）
volatile bool s_busy = false;
volatile int s_current_prio = -1;

int s_stream_prio = -1;
int s_drain_ms = 100;                 // 播放结束后等 DMA 排空的时间（由 audio_hub_init 传入）
int16_t s_out[kChunkFrames * 2];      // 立体声：每帧 2 个 int16（左右各一份）
float s_prev_sample = 0.0f;           // 高频提升用的一阶差分状态

// ★ 流式重采样要跨块保持相位，否则每块开头都会重复一个采样点（听感：周期性咔哒）
//   float：S3 没有 double FPU
float s_res_pos = 0.0f;               // 相对当前输入块的位置（可为负，表示要接上一块末尾）
int16_t s_res_last = 0;               // 上一块最后一个输入样本

// ---------------------------------------------------------------- AEC 参考信号
// 送给喇叭的**最终波形**（已经过音量/高频/限幅处理）留一份到环形缓冲，
// 采样率抽取到 16kHz（AFE 的工作频率），供 AEC 做回声消除。
//   - 必须取"处理之后"的信号：AEC 要建模的是 DAC→喇叭→空气→麦克风 这条路径，
//     参考信号必须等于实际播放的数字波形
//   - 环形长度 0.5 秒，足够覆盖 I2S DMA + 声传播 + 麦克风采集的延迟
constexpr int kRefRate = 16000;
constexpr int kRefSize = kRefRate / 2;      // 0.5 秒
// ★ 指向 PSRAM（audio_hub_init 里分配）。原来是 int16_t s_ref[kRefSize]，
//   16KB 常驻内部 RAM——内部 RAM 要留给 AFE 和加密库，这种大缓冲必须放 PSRAM。
int16_t* s_ref = nullptr;
volatile uint32_t s_ref_w = 0;              // 累计写入样本数（单调递增，取模用）
float s_ref_phase = 0.0f;                   // 抽取相位（16k→16k 时步长 1）

void pa(bool on)
{
    if (s_pa_ctrl != nullptr) {
        s_pa_ctrl(on);
    }
}

// 线性插值重采样到 kHwRate（现在 = 16000）
// ★ 全部用 float：ESP32-S3 没有硬件 double FPU，double 是软件模拟，
//   44100 样本/秒 × 十几次运算会白吃 10% 以上 CPU（实测卡顿的主因之一）。
void write_resampled(const int16_t* pcm, size_t count, int src_rate, float* phase, bool* aborted)
{
    if (count == 0) {
        return;
    }
    const float step = (src_rate > 0) ? static_cast<float>(src_rate) / kHwRate : 1.0f;
    int vol = (s_current_prio == AUDIO_PRIO_MUSIC) ? (s_volume * s_music_volume / 100) : s_volume;
    vol = vol * s_duck_pct / 100;      // 播报闪避（无闪避时 s_duck_pct=100，等价不动）
    const bool streaming = (s_stream_prio >= 0);

    // 流式播放时用跨块连续的相位；一次性播放每次从头开始
    float pos = streaming ? s_res_pos : 0.0f;
    int filled = 0;

    while (pos < static_cast<float>(count - 1)) {
        if (*aborted) {
            return;
        }
        // pos 可能为负（跨块插值要借用上一块最后一个样本）
        const int i0 = static_cast<int>(std::floorf(pos));
        const float frac = pos - static_cast<float>(i0);
        const int16_t a = (i0 < 0) ? (streaming ? s_res_last : pcm[0]) : pcm[i0];
        const int16_t b = (i0 + 1 < 0) ? (streaming ? s_res_last : pcm[0])
                                       : ((i0 + 1 >= static_cast<int>(count)) ? pcm[count - 1]
                                                                              : pcm[i0 + 1]);
        float v;
        if (step > 1.01f) {
            // ★ 降采样（如 TTS 的 24kHz → 硬件 16kHz）：不能直接线性插值，
            //   8kHz 以上的成分会折返成杂音（设备上听着发刺、发闷）。
            //   这里对 [pos, pos+step) 这一段的源样本取平均——等效一个简单的
            //   box 低通，代价是每个输出样本多算 1~2 次加法。
            int s0 = i0;
            int s1 = static_cast<int>(pos + step);
            if (s0 < 0) {
                s0 = 0;
            }
            if (s1 >= static_cast<int>(count)) {
                s1 = static_cast<int>(count) - 1;
            }
            float sum = 0.0f;
            int n = 0;
            for (int i = s0; i <= s1; ++i) {
                sum += static_cast<float>(pcm[i]);
                ++n;
            }
            v = (n > 0) ? (sum / static_cast<float>(n)) : static_cast<float>(a);
        } else {
            v = static_cast<float>(a) + static_cast<float>(b - a) * frac;
        }

        // 高频提升（一阶差分）：小喇叭低频重、高频弱，提一下辅音会清楚很多
        if (s_treble > 0.001f) {
            const float boosted = v + s_treble * (v - s_prev_sample);
            s_prev_sample = v;
            v = boosted;
        }

        v = v * static_cast<float>(vol) / 100.0f;

        // ★ 响度提升：先加固定增益，再用 tanh 软压缩把峰值压回满量程
        v *= kLoudnessGain;
        constexpr float kKnee = 32000.0f;   // 只削真正的过载峰，不做压缩
        const float abs_v = (v < 0.0f) ? -v : v;
        if (abs_v > kKnee) {
            constexpr float room = 32767.0f - kKnee;
            const float over = abs_v - kKnee;
            const float out = kKnee + room * tanhf(over / room);
            v = (v < 0.0f) ? -out : out;
        }
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;

        // ★ I2S 是立体声，必须左右声道各写一份（单声道数据要复制到两个 slot）
        s_out[filled * 2]     = static_cast<int16_t>(v);
        s_out[filled * 2 + 1] = static_cast<int16_t>(v);

        // ★ AEC 参考：把"实际送给喇叭的样本"抽取到 16k 存入环形缓冲
        //   现在 I2S 本身就是 16k，抽取步长为 1（每个样本都存）
        s_ref_phase += static_cast<float>(kRefRate) / static_cast<float>(kHwRate);
        if (s_ref_phase >= 1.0f) {
            s_ref_phase -= 1.0f;
            if (s_ref != nullptr) {
                s_ref[s_ref_w % kRefSize] = static_cast<int16_t>(v);
            }
            s_ref_w = s_ref_w + 1;      // volatile 不能用 ++（C++20 已弃用）
        }
        ++filled;

        if (filled >= kChunkFrames) {
            size_t written = 0;
            const esp_err_t r = i2s_channel_write(s_tx, s_out, filled * 2 * sizeof(int16_t),
                                                  &written, pdMS_TO_TICKS(500));
            // 诊断：写不完整/超时 = TX DMA 断供（声音断续的直接证据）
            if (r != ESP_OK || written != filled * 2 * sizeof(int16_t)) {
                s_tx_bad = s_tx_bad + 1;
            }
            filled = 0;

            if (s_current_prio > s_preempt_prio) {
                *aborted = true;
                ESP_LOGW(kTag, "播放被打断（优先级 %d > %d）", s_current_prio, s_preempt_prio);
                return;
            }
        }
        pos += step;
    }

    if (filled > 0) {
        size_t written = 0;
        const esp_err_t r = i2s_channel_write(s_tx, s_out, filled * 2 * sizeof(int16_t),
                                              &written, pdMS_TO_TICKS(500));
        if (r != ESP_OK || written != filled * 2 * sizeof(int16_t)) {
            s_tx_bad = s_tx_bad + 1;
        }
    }

    if (streaming) {
        s_res_pos = pos - static_cast<float>(count);   // 相对下一块的起始偏移
        s_res_last = pcm[count - 1];
    }
}

}  // namespace

// 保活任务：这块板子是全双工 I2S（TX 做 master，RX 做 slave），
// **BCLK/LRCLK 只在 TX 有数据时才会输出**。TX 一停，麦克风/codec 就没了时钟，
// 采到的全是 0 —— 表现就是"麦克风断流"。
// 所以空闲时必须持续喂静音，让时钟连轴转（阻塞写，由驱动按采样率自然限速）。
static void keepalive_task(void*)
{
    static int16_t sil[256 * 2] = {};   // 256 帧立体声静音（16k 下约 16ms）
    static int quiet_rounds = 0;
    // 诊断：统计保活写入次数，用来判断 I2S TX 时钟是否真的在跑
    // （TX 不跑 -> 麦克风没时钟 -> 采到的全是 0）
    uint32_t ok_cnt = 0;
    uint32_t fail_cnt = 0;
    uint32_t last_log_ms = 0;
    while (true) {
        if (!s_busy && s_tx != nullptr) {
            if (xSemaphoreTake(s_lock, 0) == pdTRUE) {
                if (!s_busy && s_tx != nullptr) {
                    size_t written = 0;
                    // 用 200ms 超时阻塞写：DMA 满了就等，形成和采样率一致的稳定节奏
                    const esp_err_t r = i2s_channel_write(s_tx, sil, sizeof(sil), &written,
                                                          pdMS_TO_TICKS(200));
                    if (r != ESP_OK) {
                        ++fail_cnt;
                        if (++quiet_rounds <= 2) {
                            ESP_LOGW(kTag, "保活写入失败: %s", esp_err_to_name(r));
                        }
                    } else {
                        quiet_rounds = 0;
                        ++ok_cnt;
                    }
                }
                xSemaphoreGive(s_lock);
            }
            const uint32_t now_ms = static_cast<uint32_t>(esp_log_timestamp());
            if (last_log_ms == 0) {
                last_log_ms = now_ms;
            } else if (now_ms - last_log_ms >= 5000) {
                last_log_ms = now_ms;
                AMYAI_DIAGI(kTag, "[TX保活] 成功 %u 次 / 失败 %u 次 / 播放写不完整 %u 次"
                                 "（失败或写不完整 >0 = I2S 供给断了，声音会断续）",
                            static_cast<unsigned>(ok_cnt), static_cast<unsigned>(fail_cnt),
                            static_cast<unsigned>(s_tx_bad));
            }
            vTaskDelay(1);   // 让出 CPU，下一轮继续喂
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

void audio_hub_init(i2s_chan_handle_t tx, void (*pa_ctrl)(bool), int drain_ms)
{
    s_tx = tx;
    s_pa_ctrl = pa_ctrl;
    s_drain_ms = (drain_ms > 0) ? drain_ms : 100;

    // AEC 参考环形缓冲放 PSRAM（16KB，别占内部 RAM）
    if (s_ref == nullptr) {
        s_ref = static_cast<int16_t*>(heap_caps_malloc(kRefSize * sizeof(int16_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_ref == nullptr) {
            s_ref = static_cast<int16_t*>(malloc(kRefSize * sizeof(int16_t)));
        }
        if (s_ref == nullptr) {
            ESP_LOGE(kTag, "AEC 参考缓冲分配失败（AEC 将不可用）");
        } else {
            ESP_LOGI(kTag, "AEC 参考缓冲：%d 字节（PSRAM）", kRefSize * 2);
        }
    }
    if (s_lock == nullptr) {
        s_lock = xSemaphoreCreateMutex();
    }
    ESP_LOGI(kTag, "AudioHub 就绪（音量 %d%%）", s_volume);

    // 启动 TX 保活（防止 I2S 主时钟因 TX 空转而停摆）
    static bool started = false;
    if (!started) {
        started = true;
        // 绑 core0：和播放任务同核，core1 留给采集+AFE
        xTaskCreatePinnedToCore(keepalive_task, "audio_keep", 2560, nullptr, 3, nullptr, 0);
    }
}

// 播报闪避：percent=30 表示播报音量降到 30%（100 = 恢复）
void audio_hub_set_duck(int percent)
{
    if (percent < 10) percent = 10;
    if (percent > 100) percent = 100;
    if (percent == s_duck_pct) {
        return;                     // 状态没变：不重复处理，也不刷日志
    }
    s_duck_pct = percent;
    AMYAI_DIAGVW(kTag, "播报闪避 → %d%%%s", percent,
             (percent >= 100) ? "（恢复）" : "（播报中检测到人声）");
}

// 当前闪避百分比（诊断用：100 = 未闪避）
int audio_hub_duck_pct()
{
    return s_duck_pct;
}

void audio_hub_set_music_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_music_volume = percent;
    ESP_LOGI(kTag, "音乐音量设为 %d%%（总音量 %d%%）", s_music_volume, s_volume);
}

void audio_hub_set_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_volume = percent;
    ESP_LOGI(kTag, "音量设为 %d%%", s_volume);
}

int audio_hub_get_volume()
{
    return s_volume;
}

void audio_hub_set_treble(float k)
{
    if (k < 0.0f) k = 0.0f;
    if (k > 1.0f) k = 1.0f;
    s_treble = k;
    ESP_LOGI(kTag, "高频提升设为 %.2f", s_treble);
}

void audio_hub_request_preempt(int prio)
{
    s_preempt_prio = prio;
}

bool audio_hub_busy()
{
    return s_busy;
}

bool audio_hub_play_pcm(const int16_t* pcm, size_t count, int src_rate, int prio)
{
    if (s_tx == nullptr || pcm == nullptr || count == 0) {
        return false;
    }
    // ★ 先请求抢占：正在播的低优先级流（音乐）会在下一个分片检测到并主动退出，
    //   否则只能干等锁 3 秒——唤醒应答「在的」就是这么丢的。
    s_preempt_prio = prio;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(3000)) != pdTRUE) {
        s_preempt_prio = 1000;
        ESP_LOGW(kTag, "等音频锁超时");
        return false;
    }

    s_busy = true;
    s_current_prio = prio;
    s_preempt_prio = 1000;

    pa(true);
    vTaskDelay(pdMS_TO_TICKS(50));   // 功放稳定

    bool aborted = false;
    float phase = 0.0f;
    s_prev_sample = 0.0f;
    s_res_pos = 0.0;
    s_res_last = 0;
    write_resampled(pcm, count, src_rate, &phase, &aborted);

    if (!aborted) {
        // 尾部补静音，避免咔哒声
        std::memset(s_out, 0, sizeof(s_out));
        size_t written = 0;
        i2s_channel_write(s_tx, s_out, sizeof(s_out), &written, pdMS_TO_TICKS(500));
        // ★ 必须等 DMA 里剩下的音频真正放完再关功放，否则尾音被掐掉
        vTaskDelay(pdMS_TO_TICKS(s_drain_ms));
    }

    pa(false);
    s_busy = false;
    s_current_prio = -1;
    s_preempt_prio = 1000;
    xSemaphoreGive(s_lock);
    return !aborted;
}

bool audio_hub_stream_begin(int prio)
{
    if (s_tx == nullptr) {
        return false;
    }
    // 同样先请求抢占，让低优先级流（音乐）让出，TTS 不用干等 3 秒
    s_preempt_prio = prio;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(3000)) != pdTRUE) {
        s_preempt_prio = 1000;
        return false;
    }
    s_busy = true;
    s_stream_prio = prio;
    s_current_prio = prio;
    s_preempt_prio = 1000;   // 抢到了，恢复默认（不再打断别人）
    s_prev_sample = 0.0f;
    s_res_pos = 0.0;
    s_res_last = 0;
    pa(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    return true;
}

bool audio_hub_stream_write(const int16_t* pcm, size_t count, int src_rate)
{
    if (!s_busy || s_stream_prio < 0 || pcm == nullptr || count == 0) {
        return false;
    }
    // ★ 流式播放也要响应抢占！
    //   TTS 走的是这条路径，之前这里完全没有检查，
    //   所以"打断"只清了软件队列，I2S 这边照旧出声 —— 表现就是"说了停也不停"。
    if (s_stream_prio > s_preempt_prio) {
        ESP_LOGW(kTag, "流式播放被打断（优先级 %d > %d）", s_stream_prio, s_preempt_prio);
        return false;
    }
    bool aborted = false;
    float phase = 0.0f;
    write_resampled(pcm, count, src_rate, &phase, &aborted);
    return !aborted;
}

void audio_hub_stream_end()
{
    if (s_stream_prio < 0) {
        return;
    }
    std::memset(s_out, 0, sizeof(s_out));
    size_t written = 0;
    i2s_channel_write(s_tx, s_out, sizeof(s_out), &written, pdMS_TO_TICKS(500));
    // ★ 同样要等 DMA 排空，否则 TTS 每句的尾音都会被切
    vTaskDelay(pdMS_TO_TICKS(s_drain_ms));
    pa(false);
    s_busy = false;
    s_stream_prio = -1;
    s_current_prio = -1;
    s_preempt_prio = 1000;
    xSemaphoreGive(s_lock);
}
// ---------------------------------------------------------------- AEC 参考信号接口
// 取 n 个参考样本，时间上落后当前播放点 delay_samples 个（16k）。
// 麦克风听到的声音比我们写 I2S 晚 "DMA + 声传播" 这么久，所以参考要往回退。
// 没在播放时直接给静音：否则会一直返回上次播放的尾巴，AEC 反而会"消掉"人声。
int audio_hub_ref_pull(int16_t* out, int n, int delay_samples, bool* active)
{
    if (out == nullptr || n <= 0) {
        return 0;
    }
    const bool playing = s_busy;
    if (active != nullptr) {
        *active = playing;
    }
    if (!playing || delay_samples < 0) {
        std::memset(out, 0, static_cast<size_t>(n) * sizeof(int16_t));
        return n;
    }
    if (s_ref == nullptr) {
        std::memset(out, 0, static_cast<size_t>(n) * sizeof(int16_t));
        return n;
    }
    const uint32_t head = s_ref_w;
    const int64_t start = static_cast<int64_t>(head) - delay_samples - n;
    for (int i = 0; i < n; ++i) {
        const int64_t idx = start + i;
        if (idx < 0) {
            out[i] = 0;                                  // 还没开始播
        } else if (static_cast<uint32_t>(idx) + kRefSize < head) {
            out[i] = 0;                                  // 太旧，已被覆盖
        } else {
            out[i] = s_ref[static_cast<uint32_t>(idx) % kRefSize];
        }
    }
    return n;
}

// 参考信号缓冲的写入进度（诊断用：为 0 说明从没播过声音）
uint32_t audio_hub_ref_head()
{
    return s_ref_w;
}
