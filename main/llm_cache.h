#pragma once

#include <cstddef>
#include <string>

// ---------------------------------------------------------------------------
// LLM 回复缓存（PSRAM，内存缓存，重启即清空）
//
// 目的：家用场景重复问法很多（"加大力度""换个模式"），同样的 ASR 文本
//       没必要每次都去问大模型（省 1~2 秒 + 省调用费）。
//
// 匹配：**精确匹配**（先做规范化：去空白、去中英文标点）。
// 存储：PSRAM 里固定 200 条，满了按 (命中次数, 最近使用时间) 淘汰。
// 过期：命中次数 < 3 且 7 天没用过 → 清掉（只在高频项占满时才扫）。
// ---------------------------------------------------------------------------

// 文本规范化：去掉空白和中英文标点，用于缓存匹配
std::string llm_cache_normalize(const std::string& text);

// 查缓存：命中返回 true，json 填入当初的模型返回（完整 JSON）
bool llm_cache_get(const std::string& text, std::string* json);

// 写缓存（调用方先判断这条是否值得缓存）
void llm_cache_put(const std::string& text, const std::string& json);

// 打一条统计日志（命中率、当前条数）
void llm_cache_log_stats();
