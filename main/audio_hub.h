#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/i2s_std.h"

// ---------------------------------------------------------------------------
// 音频输出中枢
//
// 喇叭只有一路（I2S TX），但声音有好几种来源：唤醒应答、TTS 播报、音乐。
// 这里统一排队，保证：
//   - 高优先级能打断低优先级（比如"已停止"的提示音能打断音乐）
//   - 播放期间自动打开功放，播完关闭（省电、消底噪）
//   - 统一做音量缩放和采样率转换（内部固定 16000Hz 单声道）
// ---------------------------------------------------------------------------

enum AudioPriority {
    AUDIO_PRIO_EMERGENCY = 0,   // 急停提示音，最高
    AUDIO_PRIO_PROMPT    = 1,   // 唤醒应答「在的」
    AUDIO_PRIO_TTS       = 2,   // 聊天/介绍播报
    AUDIO_PRIO_MUSIC     = 3,   // 音乐，最低
};

// 由 wake_word 在 I2S TX 建好后调用一次。
// pa_ctrl: 功放开关回调（wake_word 里的 pa_set），可为 nullptr。
// drain_ms: 播放写完后还要等多久才关功放。必须 ≥ I2S DMA 的缓冲深度，
//           否则最后一段音频还在 DMA 里没放出去，会被直接掐掉（听感：尾音变短）。
void audio_hub_init(i2s_chan_handle_t tx, void (*pa_ctrl)(bool), int drain_ms = 100);

// 音量 0-100
void audio_hub_set_volume(int percent);
int  audio_hub_get_volume();

// 音乐独立音量（0-100，默认 100）。
// 用于"放音乐时压低音乐、方便麦克风听清人说话"——不影响提示音和 TTS。
void audio_hub_set_music_volume(int percent);

// 播报闪避：VAD 听到人声时把输出降到 percent%（100 = 恢复）
void audio_hub_set_duck(int percent);

// 当前闪避百分比（诊断用：100 = 未闪避）
int audio_hub_duck_pct();

// 高频提升系数（0 = 关闭，0.2~0.4 常见）。板载小喇叭高频弱，提一点人声更清楚。
void audio_hub_set_treble(float k);

// 请求抢占：优先级高于 prio 的音频要开始播了，正在播的低优先级会被中断。
void audio_hub_request_preempt(int prio);

// 播放一段 PCM（任意采样率，单声道 16bit），阻塞到播完或被打断。
// 返回 true = 完整播完，false = 被打断/出错。
bool audio_hub_play_pcm(const int16_t* pcm, size_t count, int src_rate, int prio);

// 流式播放：适合 TTS 边下边放。begin -> 多次 write -> end。
bool audio_hub_stream_begin(int prio);
bool audio_hub_stream_write(const int16_t* pcm, size_t count, int src_rate);
void audio_hub_stream_end();

// 当前是否正在播放（任何优先级）
bool audio_hub_busy();

// ---------------------------------------------------------------- AEC 参考信号
// 取 n 个"实际送给喇叭的样本"（已完成音量/音效/限幅处理），采样率 16kHz。
// delay_samples：参考点要落后当前播放进度多少个样本（补偿 DMA + 声传播延迟）。
// out_active 返回当前是否真的在播放；没在播放时输出全 0。
int audio_hub_ref_pull(int16_t* out, int n, int delay_samples, bool* out_active);

// 参考信号累计写入的样本数（诊断：一直是 0 说明从没播过声音）
uint32_t audio_hub_ref_head();
