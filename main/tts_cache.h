#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// 控制类回执的 PCM 缓存（PSRAM，重启清空）
//
// 场景：大模型对控制指令的回复是固定的（"好的，按脖子""已为您调轻一点"），
//       这类回执要"等主控确认后再播"，且重复率高。
//       第一次合成后缓存起来，之后直接播 PCM：0 延迟、不再调 TTS。
//
// 命中率天然很高（家用场景反复调力度/部位），缓存按最近使用淘汰。
// ---------------------------------------------------------------------------

// 查缓存：命中返回 true，pcm 指向内部缓冲（只读，直到下次 put/淘汰）
bool tts_cache_get(const std::string& text, const int16_t** pcm, size_t* samples, int* rate);

// 写缓存：内部会拷贝一份
void tts_cache_put(const std::string& text, const int16_t* pcm, size_t samples, int rate);

// 打一条统计日志
void tts_cache_log_stats();
