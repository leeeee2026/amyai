// 大模型客户端：HTTPS POST 到智谱 GLM（OpenAI 兼容接口）
//
// 连接复用：TLS 握手很贵（约 1.5–2 秒），所以 client 句柄常驻、开启 keep-alive，
// 只有第一次请求付握手成本，之后每次请求只花几十到几百毫秒。
//
// 内存提示：TLS 会话 + 证书包大约需要 40~60KB 堆，握手期间峰值更高。

#include "llm_client.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "llm_cache.h"
#include "tts_client.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_random.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "sdkconfig.h"

namespace {

constexpr const char* kTag = "llm";

// 智谱 OpenAI 兼容接口；换成百炼时把这两个常量改掉即可
constexpr const char* kUrl   = "https://open.bigmodel.cn/api/paas/v4/chat/completions";
constexpr const char* kModel = "glm-4-flash";

// ★ 强网优先：正常首字 0.5~2 秒。这个值是"socket 多久没数据就判死"，
//   20 秒太久（碰到旧 keep-alive 连接会让用户干等）；10 秒足够覆盖慢速生成。
constexpr int kTimeoutMs = 3000;

// 对话上下文：保留最近几轮，让模型知道"再讲一个"是在接上一句
constexpr int kMaxHistory = 3;
std::string s_hist_user[kMaxHistory];
std::string s_hist_reply[kMaxHistory];
int s_hist_count = 0;

// keep-alive 参数（单位：秒）
constexpr int kKeepAliveIdle     = 60;
constexpr int kKeepAliveInterval = 30;
constexpr int kKeepAliveCount    = 3;

const char* kSystemPrompt = R"PROMPT(你是按摩椅语音助手。只输出一行 JSON，不要解释、不要 Markdown。
字段顺序固定：intent 第一个，reply 最后一个（系统边收边播，reply 在后不影响播报）。
reply 里不要出现英文单引号或双引号，需要引号时用中文「」。

【意图】
控制按摩椅 -> {"intent":"control","cmd":...,"reply":"确认语"}（多动作用 "actions":[...]）
闲聊问答 -> {"intent":"chat","reply":"..."}（不超过25字，口语，不反问）
讲笑话/讲故事/介绍 -> {"intent":"chat","reply":"..."}（不超过80字，讲完就停，不要展开）
问你能做什么 -> {"intent":"intro","reply":"..."}（不超过60字）
用户明确要音乐/歌/曲时才用（没提音乐的一律 chat/unknown） -> {"intent":"music","action":"play|stop|next","query":"...","query_py":"...","reply":""}（music 的 reply 必须为空字符串，直接执行不播报）
  ★ query_py 是 query 的拼音：小写、不带声调、音节空格分隔（如 query="雨声" -> query_py="yu sheng"）。
    用户说的是哪种声音，就给出那个词的拼音；拿不准时按同音给拼音，设备会按拼音模糊匹配。
不懂/无关 -> {"intent":"unknown","reply":"..."}
用户让退出/退下/没事了/不用了 -> {"intent":"sleep","reply":""}（回复由系统固定播报，reply 必须为空）

【控制指令】
start/stop/pause/resume（这四个起停指令的 reply 必须是空字符串 ""，直接执行不播报）
set_zone zones:["neck","shoulder","back","waist","hip","leg","foot","arm","full"]
set_intensity level:1-5        adjust_intensity delta:-2..2（可带 zones）
set_speed level:1-5            adjust_speed delta:-2..2
set_mode mode:knead|tap|press|knead_tap|shiatsu|stretch
set_heat/set_zero_gravity/set_foot_roller on:true|false
set_airbag level:0-5
set_recline angle:100-170      adjust_recline delta:-30..30
set_leg_rest angle:0-90        adjust_leg_rest delta:-30..30
set_time minutes:5-60
set_program program:sleep|relax|neck|back|waist|leg|foot|full|office|sport|stretch|heat|zero_g|knead|tap|shiatsu|morning|night|elder|female|male|quick|deep|gentle
query_status（状态查询输出 {"intent":"control","cmd":"query_status"}）
set_volume / adjust_volume / query_volume（音量：intent 必须写 control，指令名写在 cmd）：
  {"intent":"control","cmd":"set_volume","level":50,"reply":"音量调到50"}
  {"intent":"control","cmd":"adjust_volume","delta":10,"reply":"音量调大了一点"}
  {"intent":"control","cmd":"query_volume","reply":""}
  ★ 不要把 adjust_volume / set_volume / query_volume 写成 intent 字段（会解析失败）。
  ★ 音量由设备自己执行（不下发主控）：用户说「音量调到50/最大/最小」用 set_volume；
    「音量大一点/小一点」用 adjust_volume；「现在音量多少」用 query_volume。

【规则】
- "一点/再/太…了"用 adjust_*；"调到N档/最高/最低"用 set_*
- 没提部位不输出 zones
- "疼/太重"用 adjust_intensity delta:-1 或 -2
- 有上下文时，"再讲一个/换一个"要给不同内容
- reply 只复述动作，不承诺效果
- "放倒/降下/躺平"用 adjust_recline 负 delta；"升起/抬起"用正 delta
- "放松一下/放松模式/来点放松的"用 set_program program:relax

【示例】
"脖子好酸" -> {"intent":"control","cmd":"set_zone","zones":["neck"],"reply":"好的，按脖子"}
"重一点" -> {"intent":"control","cmd":"adjust_intensity","delta":1,"reply":"调重了一点"}
"太疼了" -> {"intent":"control","cmd":"adjust_intensity","delta":-2,"reply":"已经调轻了"}
"腿抬高一点" -> {"intent":"control","cmd":"adjust_leg_rest","delta":10,"reply":"腿托抬高一点"}
"腿按重一点" -> {"intent":"control","cmd":"adjust_intensity","delta":1,"zones":["leg"],"reply":"腿的力度调重了"}
"靠背放倒一点" -> {"intent":"control","cmd":"adjust_recline","delta":-10,"reply":"靠背放低了"}
"放松一下" -> {"intent":"control","cmd":"set_program","program":"relax","reply":"给你来个放松模式"}
"来个零重力" -> {"intent":"control","cmd":"set_zero_gravity","on":true,"reply":"零重力开启"}
"音量调到50" -> {"intent":"control","cmd":"set_volume","level":50,"reply":"音量调到50"}
"音量最大" -> {"intent":"control","cmd":"set_volume","level":100,"reply":"音量调到最大"}
"大点声" -> {"intent":"control","cmd":"adjust_volume","delta":10,"reply":"音量调大了一点"}
"调大一点" -> {"intent":"control","cmd":"adjust_volume","delta":10,"reply":"音量调大了一点"}
"调小一点" -> {"intent":"control","cmd":"adjust_volume","delta":-10,"reply":"音量调小了一点"}
"现在音量多少" -> {"intent":"control","cmd":"query_volume","reply":""}
"你好" -> {"intent":"chat","reply":"你好呀，我在呢。"}
"今天天气怎么样" -> {"intent":"chat","reply":"我现在还查不到实时天气。"}
"你能干什么" -> {"intent":"intro","reply":"我能帮你按按摩、调力度、开热敷。"}
"来点雨声" -> {"intent":"music","action":"play","query":"雨声","reply":""}
"帮我订机票" -> {"intent":"unknown","reply":"这个我还做不了。"}
)PROMPT";

// 常驻状态：响应缓冲和复用的连接句柄
std::string g_response;
esp_http_client_handle_t g_client = nullptr;
SemaphoreHandle_t g_lock = nullptr;   // 防止多任务同时调用大模型

// 收集响应正文

// ---------------------------------------------------------------- 流式（SSE）
// 逐块解析智谱的 SSE 响应：data: {"choices":[{"delta":{"content":"..."}}]}
// 从累积内容里边解析 "reply" 字段边回调，TTS 就能边生成边播。

struct StreamCtx {
    std::string sse_buf;        // SSE 行缓冲
    std::string content;        // 累积的 delta.content（即模型输出的 JSON 文本）
    size_t reply_begin = 0;     // "reply":" 之后的位置
    size_t emitted = 0;         // 已经回调出去的字符数
    bool reply_started = false;
    bool intent_known = false;  // 已经在流里看到 intent 字段
    char intent[24] = {0};
    bool cmd_ready = false;     // 已经解析出完整指令（intent+cmd+参数）
    char cmd[320] = {0};
    bool done = false;
    const std::function<void(const std::string&)>* cb = nullptr;
};

// 流式过程中最新解析到的 intent（未知时为空串）。
// 用途：控制类指令的回执要"等主控确认后再播"，所以必须在播报前就知道这是 control。
char s_stream_intent[24] = {0};
char s_stream_cmd[320] = {0};

// 看到 "reply":" 就说明它前面的 intent/cmd/参数已经收全了（提示词要求 reply 放最后）。
// 把它前面的内容补个 } 解析出来，得到一条完整指令：{"intent":"control","cmd":"...","delta":-1}
void scan_command(StreamCtx* ctx)
{
    if (ctx->cmd_ready) {
        return;
    }
    const size_t p = ctx->content.find("\"reply\":\"");
    if (p == std::string::npos) {
        return;
    }
    std::string prefix = ctx->content.substr(0, p);
    while (!prefix.empty() &&
           (prefix.back() == ' ' || prefix.back() == ',' || prefix.back() == '\n' ||
            prefix.back() == '\t' || prefix.back() == '\r')) {
        prefix.pop_back();
    }
    if (prefix.size() < 2 || prefix.front() != '{') {
        return;
    }
    prefix += "}";
    cJSON* root = cJSON_Parse(prefix.c_str());
    if (root == nullptr) {
        return;
    }
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s == nullptr) {
        return;
    }
    snprintf(ctx->cmd, sizeof(ctx->cmd), "%s", s);
    snprintf(s_stream_cmd, sizeof(s_stream_cmd), "%s", s);
    cJSON_free(s);
    ctx->cmd_ready = true;
}

void scan_intent(StreamCtx* ctx)
{
    if (ctx->intent_known) {
        return;
    }
    const std::string key = "\"intent\":\"";
    const size_t p = ctx->content.find(key);
    if (p == std::string::npos) {
        return;
    }
    const size_t b = p + key.size();
    const size_t e = ctx->content.find('"', b);
    if (e == std::string::npos) {
        return;                     // 还没收全，等下一个 chunk
    }
    const size_t n = std::min<size_t>(e - b, sizeof(ctx->intent) - 1);
    std::memcpy(ctx->intent, ctx->content.data() + b, n);
    ctx->intent[n] = '\0';
    ctx->intent_known = true;
    std::snprintf(s_stream_intent, sizeof(s_stream_intent), "%s", ctx->intent);
}

// 当前正在进行的流式请求上下文（复用连接时 user_data 固定为 nullptr，靠它传递）
StreamCtx* s_cur_stream = nullptr;

void emit_reply_delta(StreamCtx* ctx)
{
    if (!ctx->reply_started) {
        const std::string key = "\"reply\":\"";
        const size_t p = ctx->content.find(key);
        if (p == std::string::npos) {
            return;
        }
        ctx->reply_started = true;
        ctx->reply_begin = p + key.size();
        ctx->emitted = 0;
    }

    std::string decoded;
    size_t i = ctx->reply_begin;
    while (i < ctx->content.size()) {
        const char c = ctx->content[i];
        if (c == '\\' && i + 1 < ctx->content.size()) {
            const char n = ctx->content[i + 1];
            switch (n) {
            case '"':  decoded += '"';  break;
            case '\\': decoded += '\\'; break;
            case 'n':  decoded += '\n'; break;
            case 't':  decoded += '\t'; break;
            case 'r':  decoded += '\r'; break;
            case 'u':  i += 6; continue;      // \uXXXX 极少见，跳过
            default:   decoded += n;    break;
            }
            i += 2;
            continue;
        }
        if (c == '"') {
            break;                             // reply 结束
        }
        decoded += c;
        ++i;
    }

    if (decoded.size() > ctx->emitted) {
        const std::string delta = decoded.substr(ctx->emitted);
        ctx->emitted = decoded.size();
        if (ctx->cb != nullptr && *ctx->cb) {
            (*ctx->cb)(delta);
        }
    }
}

esp_err_t stream_event(esp_http_client_event_t* evt)
{
    // 被打断：立刻中止大模型流式输出，省得它还在后台一直吐字
    if (tts_is_cancelled()) {
        return ESP_FAIL;
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    auto* ctx = static_cast<StreamCtx*>(evt->user_data);
    if (ctx == nullptr) {
        ctx = s_cur_stream;   // 流式连接复用：user_data 固定为 nullptr
    }
    if (ctx == nullptr || evt->data == nullptr || evt->data_len <= 0) {
        return ESP_OK;
    }
    ctx->sse_buf.append(static_cast<const char*>(evt->data),
                        static_cast<size_t>(evt->data_len));

    size_t nl = 0;
    while ((nl = ctx->sse_buf.find('\n')) != std::string::npos) {
        std::string line = ctx->sse_buf.substr(0, nl);
        ctx->sse_buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("data: ", 0) != 0) {
            continue;
        }
        const std::string payload = line.substr(6);
        if (payload == "[DONE]") {
            ctx->done = true;
            continue;
        }
        cJSON* root = cJSON_Parse(payload.c_str());
        if (root == nullptr) {
            continue;
        }
        cJSON* ch = cJSON_GetObjectItem(root, "choices");
        cJSON* f  = cJSON_GetArrayItem(ch, 0);
        cJSON* d  = cJSON_GetObjectItem(f, "delta");
        cJSON* c  = cJSON_GetObjectItem(d, "content");
        if (cJSON_IsString(c) && c->valuestring != nullptr) {
            ctx->content += c->valuestring;
            scan_intent(ctx);
            scan_command(ctx);
            emit_reply_delta(ctx);
        }
        cJSON_Delete(root);
    }
    return ESP_OK;
}

// 流式请求专用连接（和普通请求分开，事件回调不一样）
esp_http_client_handle_t s_stream_client = nullptr;

esp_http_client_handle_t ensure_stream_client(const std::string& auth)
{
    if (s_stream_client != nullptr) {
        esp_http_client_set_header(s_stream_client, "Authorization", auth.c_str());
        return s_stream_client;
    }
    esp_http_client_config_t cfg = {};
    cfg.url               = kUrl;
    cfg.method            = HTTP_METHOD_POST;
    cfg.event_handler     = stream_event;
    cfg.user_data         = nullptr;      // 每次请求通过全局 s_stream_ctx 指定
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms        = kTimeoutMs;
    cfg.buffer_size       = 1024;         // SSE 小块流式，缓冲小一点更及时
    cfg.keep_alive_enable   = true;
    cfg.keep_alive_idle     = kKeepAliveIdle;
    cfg.keep_alive_interval = kKeepAliveInterval;
    cfg.keep_alive_count    = kKeepAliveCount;

    s_stream_client = esp_http_client_init(&cfg);
    if (s_stream_client == nullptr) {
        return nullptr;
    }
    esp_http_client_set_header(s_stream_client, "Content-Type", "application/json");
    esp_http_client_set_header(s_stream_client, "Accept", "text/event-stream");
    esp_http_client_set_header(s_stream_client, "Authorization", auth.c_str());
    return s_stream_client;
}

void drop_stream_client()
{
    if (s_stream_client != nullptr) {
        esp_http_client_cleanup(s_stream_client);
        s_stream_client = nullptr;
    }
}

// 这次请求要不要"每次都不一样"。
// 笑话/故事/段子这类需要新内容；控制指令则希望稳定（同一句话给同一个 JSON）。
bool wants_fresh_content(const std::string& text)
{
    static const char* const kFreshWords[] = {
        "笑话", "故事", "段子", "讲个", "讲一个", "说个",
        "再来一个", "换一个", "换个", "还有吗",
    };
    for (const char* w : kFreshWords) {
        if (text.find(w) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 这条回复值不值得缓存。
// 不缓存：笑话/故事（要每次不同）、音乐（依赖曲库）、状态查询（依赖实时状态）、
//         退出（涉及状态切换）、reply 为空的、**不是合法 JSON 的**。
bool cacheable_reply(const std::string& user_text, const std::string& json)
{
    if (json.empty() || json.size() > 600) {
        return false;
    }
    if (wants_fresh_content(user_text)) {
        return false;
    }
    if (json.find("\"intent\":\"music\"") != std::string::npos ||
        json.find("\"intent\":\"sleep\"") != std::string::npos ||
        json.find("query_status") != std::string::npos) {
        return false;
    }
    // ★ 必须能解析出 reply 才缓存：模型偶尔会把结果包在 ```json 围栏里，
    //   或者被 max_tokens 截断成半截 JSON。这种存进去，下次命中就播错东西。
    cJSON* r = cJSON_Parse(json.c_str());
    if (r == nullptr) {
        ESP_LOGW(kTag, "回复不是合法 JSON，不缓存");
        return false;
    }
    cJSON* rep = cJSON_GetObjectItem(r, "reply");
    const bool has_reply = cJSON_IsString(rep) && rep->valuestring != nullptr &&
                           rep->valuestring[0] != '\0';
    cJSON_Delete(r);
    return has_reply;
}

// 模型偶尔会把整个回复套进 Markdown 代码围栏（```json ... ```），
// 直接解析会失败（日志里的"模型返回不是合法 JSON"就是这么来的）。
void strip_code_fence(std::string& s)
{
    // 去掉首尾空白
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\n' || s[b] == '\r' || s[b] == '\t')) {
        ++b;
    }
    if (b > 0) {
        s.erase(0, b);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t')) {
        s.pop_back();
    }
    // 开头的 ``` 或 ```json
    if (s.rfind("```", 0) == 0) {
        const size_t nl = s.find('\n');
        s.erase(0, (nl == std::string::npos) ? s.size() : nl + 1);
    }
    // 结尾的 ```
    const size_t tail = s.rfind("```");
    if (tail != std::string::npos && tail + 3 >= s.size() - 3) {
        s.erase(tail);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r')) {
        s.pop_back();
    }
}

// 把最近一轮对话写进历史（和 ask_llm 的行为保持一致）
void push_history(const std::string& user_text, const std::string& reply)
{
    if (reply.empty()) {
        return;
    }
    if (s_hist_count >= kMaxHistory) {
        for (int i = 1; i < kMaxHistory; ++i) {
            s_hist_user[i - 1] = s_hist_user[i];
            s_hist_reply[i - 1] = s_hist_reply[i];
        }
        --s_hist_count;
    }
    s_hist_user[s_hist_count] = user_text;
    s_hist_reply[s_hist_count] = reply;
    ++s_hist_count;
}

esp_err_t on_http_event(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr) {
        auto* out = static_cast<std::string*>(evt->user_data);
        if (evt->data != nullptr && evt->data_len > 0) {
            out->append(static_cast<const char*>(evt->data),
                        static_cast<size_t>(evt->data_len));
        }
    }
    return ESP_OK;
}

// 首次调用时创建，之后一直复用（这是 keep-alive 生效的前提）
esp_http_client_handle_t ensure_client(const std::string& auth)
{
    if (g_client != nullptr) {
        return g_client;
    }

    esp_http_client_config_t cfg = {};
    cfg.url               = kUrl;
    cfg.method            = HTTP_METHOD_POST;
    cfg.event_handler     = on_http_event;
    cfg.user_data         = &g_response;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;  // 用内置证书包校验 HTTPS
    cfg.timeout_ms        = kTimeoutMs;
    cfg.buffer_size       = 2048;

    // 关键：打开连接复用，避免每次请求都重新握手
    cfg.keep_alive_enable   = true;
    cfg.keep_alive_idle     = kKeepAliveIdle;
    cfg.keep_alive_interval = kKeepAliveInterval;
    cfg.keep_alive_count    = kKeepAliveCount;

    g_client = esp_http_client_init(&cfg);
    if (g_client == nullptr) {
        return nullptr;
    }

    ESP_LOGI(kTag, "建立新的 HTTPS 连接（首次需要 TLS 握手，较慢）");

    esp_http_client_set_header(g_client, "Content-Type", "application/json");
    esp_http_client_set_header(g_client, "Authorization", auth.c_str());
    return g_client;
}

void drop_client()
{
    if (g_client != nullptr) {
        esp_http_client_cleanup(g_client);
        g_client = nullptr;
    }
}

// 从 OpenAI 风格的响应里取出 choices[0].message.content
std::string extract_content(const std::string& resp)
{
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) {
        ESP_LOGE(kTag, "响应不是合法 JSON");
        return {};
    }

    std::string text;
    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    cJSON* first   = cJSON_GetArrayItem(choices, 0);
    cJSON* message = cJSON_GetObjectItem(first, "message");
    cJSON* content = cJSON_GetObjectItem(message, "content");
    if (cJSON_IsString(content)) {
        text = content->valuestring;
    }

    // 出错时把服务端返回的 message 打出来，方便排查
    if (text.empty()) {
        cJSON* error = cJSON_GetObjectItem(root, "error");
        if (error != nullptr) {
            char* err_str = cJSON_PrintUnformatted(error);
            ESP_LOGE(kTag, "服务端报错: %s", err_str ? err_str : "(null)");
            cJSON_free(err_str);
        }
    }

    cJSON_Delete(root);
    return text;
}

}  // namespace

std::string ask_llm(const std::string& user_text)
{
    if (g_lock == nullptr) {
        g_lock = xSemaphoreCreateMutex();
    }
    if (g_lock != nullptr) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
    }
    struct Unlock {
        SemaphoreHandle_t s;
        ~Unlock() { if (s != nullptr) xSemaphoreGive(s); }
    } unlock{g_lock};

    const char* api_key = CONFIG_AMYAI_LLM_API_KEY;
    if (api_key == nullptr || api_key[0] == '\0') {
        ESP_LOGE(kTag, "没有配置 API Key，请 idf.py menuconfig -> Amyai 配置 -> 大模型 API Key");
        return {};
    }

    // ---- 组装请求体 ----
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "model", kModel);

    cJSON* messages = cJSON_AddArrayToObject(root, "messages");

    cJSON* sys_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_msg, "role", "system");
    const std::string sys_prompt = kSystemPrompt;
    cJSON_AddStringToObject(sys_msg, "content", sys_prompt.c_str());
    cJSON_AddItemToArray(messages, sys_msg);

    // ★ 带上最近几轮对话，模型才知道"再讲一个"是在上一句基础上说的
    for (int i = 0; i < s_hist_count; ++i) {
        cJSON* h = cJSON_CreateObject();
        cJSON_AddStringToObject(h, "role", "user");
        cJSON_AddStringToObject(h, "content", s_hist_user[i].c_str());
        cJSON_AddItemToArray(messages, h);

        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "role", "assistant");
        cJSON_AddStringToObject(a, "content", s_hist_reply[i].c_str());
        cJSON_AddItemToArray(messages, a);
    }

    cJSON* user_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(user_msg, "role", "user");
    cJSON_AddStringToObject(user_msg, "content", user_text.c_str());
    cJSON_AddItemToArray(messages, user_msg);

    // ★ 温度不覆写，用服务端默认值。
    //   随机性由 seed 控制：笑话/故事这类需要新内容的请求带随机 seed，
    //   否则 GLM 引擎默认 seed=0 → 同一个问题永远给同一个答案（实测现象）。
    //   控制指令不带 seed，保持确定性（同一句话给同一个 JSON）。
    uint32_t seed_val = 0;
    if (wants_fresh_content(user_text)) {
        seed_val = esp_random() & 0x7FFFFFFF;
        cJSON_AddNumberToObject(root, "seed", static_cast<double>(seed_val));
    }
    cJSON_AddNumberToObject(root, "max_tokens", 160);   // 限长：160 token ≈ 100 汉字；更小会把 JSON 截断

    // ★ 诊断：实际发出的关键参数（seed 变没变 / 带了几条历史 / 用户原话）
    ESP_LOGI(kTag, "[LLM请求] seed=%u 历史=%d 条 用户=\"%s\" 流式=0",
             static_cast<unsigned>(seed_val), s_hist_count, user_text.c_str());

    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        ESP_LOGE(kTag, "组装请求失败");
        return {};
    }

    const std::string auth = std::string("Bearer ") + api_key;

    // ★ 需要新内容的请求：断旧连接、建新连接（原因见 ask_llm_stream 里的说明）
#if CONFIG_AMYAI_LLM_FRESH_NEW_CONN
    if (wants_fresh_content(user_text)) {
        drop_client();
    }
#endif

    // ---- 发请求（失败时重建连接再试一次）----
    esp_err_t err    = ESP_FAIL;
    int       status = 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        esp_http_client_handle_t client = ensure_client(auth);
        if (client == nullptr) {
            ESP_LOGE(kTag, "创建 HTTP 客户端失败");
            free(body);
            return {};
        }

        g_response.clear();
        esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));

        err    = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);

        // 连接可能已被服务端关闭（keep-alive 超时），重建后再试
        if (err == ESP_OK && status == 200) {
            break;
        }
        if (attempt == 0) {
            ESP_LOGW(kTag, "请求异常(err=%s, status=%d)，重建连接重试一次",
                     esp_err_to_name(err), status);
            drop_client();
        }
    }

    free(body);

    if (err != ESP_OK) {
        ESP_LOGE(kTag, "请求失败: %s", esp_err_to_name(err));
        return {};
    }
    if (status != 200) {
        ESP_LOGE(kTag, "HTTP 状态码 %d，响应前 300 字节: %.300s", status, g_response.c_str());
        return {};
    }

    std::string reply = extract_content(g_response);
    strip_code_fence(reply);          // 剥掉模型偶发的 ```json 围栏

    // ★ 记录本轮对话，供下一句参考（只保留最近 3 轮）
    if (!reply.empty()) {
        if (s_hist_count >= kMaxHistory) {
            for (int i = 1; i < kMaxHistory; ++i) {
                s_hist_user[i - 1] = s_hist_user[i];
                s_hist_reply[i - 1] = s_hist_reply[i];
            }
            --s_hist_count;
        }
        s_hist_user[s_hist_count] = user_text;
        s_hist_reply[s_hist_count] = reply;
        ++s_hist_count;
    }

    return reply;
}


// 流式问同一个问题：边收 reply 增量边回调，返回完整 JSON
std::string ask_llm_stream(const std::string& user_text,
                           const std::function<void(const std::string&)>& on_delta)
{
    if (g_lock == nullptr) {
        g_lock = xSemaphoreCreateMutex();
    }
    if (g_lock != nullptr) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
    }
    struct Unlock {
        SemaphoreHandle_t s;
        ~Unlock() { if (s != nullptr) xSemaphoreGive(s); }
    } unlock{g_lock};

    const char* api_key = CONFIG_AMYAI_LLM_API_KEY;
    if (api_key == nullptr || api_key[0] == '\0') {
        ESP_LOGE(kTag, "没有配置 API Key");
        return {};
    }

    s_stream_intent[0] = '\0';   // 新一轮请求：清掉上一轮的 intent 和指令
    s_stream_cmd[0] = '\0';

    // ★ 先查缓存：同样的问法直接返回上次的结果，不请求大模型（省 1~2 秒 + 调用费）。
    //   匹配是精确匹配（规范化：去空白/标点），由 llm_cache 负责。
    {
        std::string cached;
        if (llm_cache_get(user_text, &cached)) {
            cJSON* r = cJSON_Parse(cached.c_str());
            if (r != nullptr) {
                cJSON* rep = cJSON_GetObjectItem(r, "reply");
                if (cJSON_IsString(rep) && rep->valuestring != nullptr && rep->valuestring[0] != '\0') {
                    on_delta(rep->valuestring);   // 一次性喂给播报流水线（内部会切句）
                }
                cJSON_Delete(r);
            }
            return cached;
        }
    }

    // ---- 组装请求体（和 ask_llm 一样，只多一个 stream:true）----
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "model", kModel);
    cJSON* messages = cJSON_AddArrayToObject(root, "messages");

    cJSON* sys_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_msg, "role", "system");
    const std::string sys_prompt = kSystemPrompt;
    cJSON_AddStringToObject(sys_msg, "content", sys_prompt.c_str());
    cJSON_AddItemToArray(messages, sys_msg);

    for (int i = 0; i < s_hist_count; ++i) {
        cJSON* h = cJSON_CreateObject();
        cJSON_AddStringToObject(h, "role", "user");
        cJSON_AddStringToObject(h, "content", s_hist_user[i].c_str());
        cJSON_AddItemToArray(messages, h);

        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "role", "assistant");
        cJSON_AddStringToObject(a, "content", s_hist_reply[i].c_str());
        cJSON_AddItemToArray(messages, a);
    }

    cJSON* user_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(user_msg, "role", "user");
    cJSON_AddStringToObject(user_msg, "content", user_text.c_str());
    cJSON_AddItemToArray(messages, user_msg);

    // ★ 温度不覆写，用服务端默认值。
    //   随机性由 seed 控制：笑话/故事这类需要新内容的请求带随机 seed，
    //   否则 GLM 引擎默认 seed=0 → 同一个问题永远给同一个答案（实测现象）。
    //   控制指令不带 seed，保持确定性（同一句话给同一个 JSON）。
    uint32_t seed_val = 0;
    if (wants_fresh_content(user_text)) {
        seed_val = esp_random() & 0x7FFFFFFF;
        cJSON_AddNumberToObject(root, "seed", static_cast<double>(seed_val));
    }
    cJSON_AddNumberToObject(root, "max_tokens", 160);   // 限长：160 token ≈ 100 汉字；更小会把 JSON 截断
    cJSON_AddBoolToObject(root, "stream", true);

    // ★ 诊断：实际发出的关键参数（seed 变没变 / 带了几条历史 / 用户原话）
    ESP_LOGI(kTag, "[LLM请求] seed=%u 历史=%d 条 用户=\"%s\" 流式=1",
             static_cast<unsigned>(seed_val), s_hist_count, user_text.c_str());

    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        return {};
    }

    const std::string auth = std::string("Bearer ") + api_key;

    StreamCtx ctx;
    ctx.cb = &on_delta;

    // ★ 需要新内容的请求（笑话/故事）：先断开现有长连接，强制新建。
    //   智谱网关在复用连接时会忽略 seed，导致每次都返回同一段文本；
    //   新连接则正常随机。控制指令不受影响，继续复用连接（省 300~600ms 握手）。
#if CONFIG_AMYAI_LLM_FRESH_NEW_CONN
    if (wants_fresh_content(user_text)) {
        drop_stream_client();
        ESP_LOGI(kTag, "需要新内容：断开旧连接，新建连接");
    }
#endif

    esp_err_t err    = ESP_FAIL;
    int       status = 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        esp_http_client_handle_t client = ensure_stream_client(auth);
        if (client == nullptr) {
            ESP_LOGE(kTag, "创建流式客户端失败");
            free(body);
            return {};
        }
        esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));

        ctx = StreamCtx{};
        ctx.cb = &on_delta;
        s_cur_stream = &ctx;

        err    = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        s_cur_stream = nullptr;

        if (err == ESP_OK && status == 200) {
            break;
        }
        ESP_LOGW(kTag, "流式请求异常(err=%s, status=%d)%s",
                 esp_err_to_name(err), status, attempt == 0 ? "，重建连接重试" : "");
        drop_stream_client();
    }

    free(body);

    if (err != ESP_OK || status != 200) {
        return {};
    }

    // ★ 模型偶尔会套 Markdown 代码围栏，先剥掉再交给上层解析/缓存
    strip_code_fence(ctx.content);
    push_history(user_text, ctx.content);

    // ★ 值得复用的回复写进缓存（控制指令、固定问答；笑话/音乐/状态查询不缓存）
    if (cacheable_reply(user_text, ctx.content)) {
        llm_cache_put(user_text, ctx.content);
    }
    return ctx.content;
}

void llm_reset_history()
{
    s_hist_count = 0;
    for (int i = 0; i < kMaxHistory; ++i) {
        s_hist_user[i].clear();
        s_hist_reply[i].clear();
    }
}

// 给上层用：判断这句话要不要走"新建连接"的路径（从而先播「让我想想」）
bool llm_wants_fresh_content(const std::string& text)
{
    return wants_fresh_content(text);
}

// 流式过程中已解析到的 intent（未知时返回空串）。
// 上层用它决定"这段回复要不要等主控确认后再播"。
const char* llm_stream_intent()
{
    return s_stream_intent;
}

// 流式过程中解析出的完整指令 JSON（如 {"intent":"control","cmd":"adjust_intensity","delta":-1}）。
// 在 reply 字段开始出现时就已经可用——上层据此立刻下发指令、查音频缓存。
const char* llm_stream_command()
{
    return s_stream_cmd;
}
