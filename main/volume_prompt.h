#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// 音量播报本地素材（拼接法，不依赖网络 / TTS）
//
// 素材是 22 段 16kHz 16bit PCM（百炼 qwen3-tts / Cherry，和在线音色一致）：
//   0 当前音量是百分之 / 1 音量已调到百分之
//   2..11 零..九 / 12 十 / 13..20 二十..九十 / 21 一百
//
// 存在 "storage" 数据分区（2MB）的 A/B 两个 1MB 槽位（偏移 0 / 0x100000）：
//   槽内文件头 28 字节（v2）：
//     magic("VOLP") fmt(=2) rate count asset_version total_bytes crc32
//   索引 count×8 字节：{offset_bytes, samples}
//   各段 PCM（16bit LE）；crc32 覆盖「索引 + PCM」
// 旧格式 v1（16 字节头、无版本/CRC）仍可读取，版本按 0 算。
//
// OTA：新素材先写非活动槽，写完后 sha256 校验，重启后开机选「版本最新且 CRC 通过」的槽。
// 素材都不可用时 play 返回 false，调用方回退云端 TTS。
// ---------------------------------------------------------------------------

// 初始化：扫描两个槽位、校验、mmap 活动槽 + 分配拼接缓冲。
// 可在开机（内部 RAM 栈）时调用；失败只打日志，不影响其他功能。
bool volume_prompt_init();

// 当前活动槽（0/1，-1=没有可用素材）与活动素材版本（旧格式 v1 为 0）
int volume_prompt_active_slot();
uint32_t volume_prompt_asset_version();

// 本地拼接播放音量播报。
//   volume：0-100
//   for_set：true = 「音量已调到百分之X。」；false = 「当前音量是百分之X。」
// 返回 false 表示素材不可用（需要回退 tts_speak）。
bool volume_prompt_play(int volume, bool for_set);
