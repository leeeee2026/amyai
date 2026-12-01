#pragma once

#include <string>

// ---------------------------------------------------------------------------
// 阿里云百炼（DashScope）语音合成
//
// 流式合成：POST 请求后服务端边合成边推音频，我们边收边播。
//
// 预取（无缝衔接）的关键是 last_segment 参数：
//   - 中间段传 false：音频推进播放管道后立刻返回，调用方马上去合成下一段，
//     上一段的音频还在播，下一段的音频接上去 —— 听感连续
//   - 最后一段传 true：等管道播完、关流、关功放
//
// 模型 qwen3-tts-flash，单次最多 600 字符，超长会自动分段。
// ---------------------------------------------------------------------------

// 初始化（目前只是打日志，鉴权走 Kconfig）
void tts_init();

// 把一段文字念出来。
//   last_segment = true  -> 阻塞到播完（整段话的最后一句用）
//   last_segment = false -> 推进播放管道就返回（预取模式，中间句用）
// 返回 false 表示这一段的合成失败。
bool tts_speak(const std::string& text, bool last_segment = true);

// 只合成、不播放：把 text 合成成 PCM 放进内部缓冲，供上层缓存或延后播放。
// 用途：控制类指令回执——先合成好，等主控确认后再播（播报时机正确、无 TTS 延迟）。
// 返回的 pcm 指向内部缓冲，下次调用会被覆盖，调用方需自行拷贝。
bool tts_render(const std::string& text, const int16_t** out_pcm, size_t* out_samples, int* out_rate);

// 边播边录：正常播报的同时把 PCM 抄一份，供上层存进指令音频缓存。
// 用法：tts_capture_begin() → 正常 tts_speak() → 播完后 tts_capture_end()
void tts_capture_begin();
bool tts_capture_end(const int16_t** out_pcm, size_t* out_samples, int* out_rate);

// 把管道里剩余的音频播完并关闭音频流。
// 连续用 tts_speak(..., false) 预取之后，必须调用一次本函数收尾。
void tts_flush();

// 打断：请求立刻停止播报并中止正在进行的合成
void tts_request_cancel();

// 彻底中止：清管道 + 关闭音频流 + 恢复录音。
// 打断/停止时应该用这个——只用 tts_request_cancel 会留下未关闭的音频流，
// audio_hub 会一直认为"还在播"，后续播放叠在一起就是"语音乱了"。
void tts_abort_now();

// 是否处于"被打断"状态（流水线据此放弃后续句子）
bool tts_is_cancelled();

// 清除打断状态（新一轮对话开始时调用）
void tts_clear_cancel();

// 判断 ASR 结果是否是"设备自己的回声"（与最近播报内容高度相似）
bool tts_is_self_echo(const char* asr_text);

// 最近一次失败原因（给上层打日志用）
const char* tts_last_error();
