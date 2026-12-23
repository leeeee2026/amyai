#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// 硬件回声回采（IO9 / ADC1_CH8）：
//   板上把功放输出（喇叭前）经分压、隔直、RC 滤波送到 ESP32 的 IO9，
//   网络名 Mcu_ADC。这里用 ADC 连续采样模式把它采成 16kHz 的 PCM，
//   作为 esp-sr AFE 的 AEC 参考信号。
//
//   相比之前的软件回采（audio_hub 里送 I2S 的 DAC 数字信号），
//   硬件回采包含功放/喇叭的非线性失真，更接近麦克风真正听到的回声。
// ---------------------------------------------------------------------------

// 启动 ADC 连续采样（io_num 必须能作为 ADC 输入，当前板是 GPIO9）。
bool echo_ref_adc_start(int io_num, int sample_rate_hz);

// 取出 n 个参考样本（16bit PCM，已做直流去除与增益补偿）。
//   delay_samples：参考信号往回退多少样本（对齐麦克风听到的时刻）
//   active：当前是否在播放（给上层做"参考有效"诊断）
// 返回实际写入的样本数（<= n）。
int echo_ref_adc_pull(int16_t* out, int n, int delay_samples, bool* active);

// 停止并释放 ADC。
void echo_ref_adc_stop();
