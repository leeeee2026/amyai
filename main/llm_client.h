#pragma once

#include <functional>
#include <string>

// 问大模型：返回模型输出的 JSON 字符串（失败返回空串）
std::string ask_llm(const std::string& user_text);

// 流式问大模型：边收边回调 reply 字段的增量文本。
// on_delta 收到的是 reply 字段里新增的那一段（已去 JSON 转义，可直接送 TTS）。
// 返回值仍然是完整 JSON（用来解析 intent/cmd），失败返回空串。
std::string ask_llm_stream(const std::string& user_text,
                           const std::function<void(const std::string&)>& on_delta);

// 清空多轮对话上下文
void llm_reset_history();

// 这句话是不是"需要新内容"的请求（笑话/故事/段子/再讲一个…）。
// 这类请求会新建连接（见 CONFIG_AMYAI_LLM_FRESH_NEW_CONN），
// 上层可以先播一句「让我想想」降低等待焦虑。
bool llm_wants_fresh_content(const std::string& text);

// 流式过程中已解析到的 intent（"control"/"chat"/...；还没解析到返回空串）。
// 上层据此决定：控制类指令的回复先不播，等主控确认后再播本地缓存的语音。
const char* llm_stream_intent();

// 流式过程中解析出的完整指令 JSON（带 cmd/参数，不含 reply）。
// reply 字段一出现它就可用了 —— 所以能在"第一段文字到达时"立刻下发指令。
const char* llm_stream_command();
