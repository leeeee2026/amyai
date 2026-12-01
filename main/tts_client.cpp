#include "tts_client.h"
#include "wake_word.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "sdkconfig.h"

#include "audio_hub.h"
#include "diag.h"

namespace {

constexpr const char* kTag = "tts";

// ---------------------------------------------------------------------------
// 采集模式：只合成、不播放
//   用途：控制类指令的回执要"等主控确认后再播"，所以先把语音合成好存起来。
//   打开 s_cap.on 后，播放管道解出来的 PCM 会被塞进 s_cap 而不是送去喇叭。
// ---------------------------------------------------------------------------
struct Capture {
    int16_t* buf = nullptr;
    size_t   len = 0;          // 已有采样数
    size_t   cap = 0;          // 容量（采样数）
    int      rate = 0;
    bool     on = false;
    bool     tee = false;      // true = 边播边录；false = 只录不播
};
Capture s_cap;

constexpr size_t kCapMaxSamples = 16000 * 10;   // 最多 10 秒

void cap_append(const int16_t* pcm, size_t n, int rate)
{
    if (!s_cap.on || pcm == nullptr || n == 0) {
        return;
    }
    if (s_cap.buf == nullptr) {
        s_cap.cap = kCapMaxSamples;
        s_cap.buf = static_cast<int16_t*>(
            heap_caps_malloc(s_cap.cap * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_cap.buf == nullptr) {
            s_cap.buf = static_cast<int16_t*>(malloc(s_cap.cap * sizeof(int16_t)));
        }
        if (s_cap.buf == nullptr) {
            s_cap.cap = 0;
            return;
        }
    }
    if (s_cap.rate == 0) {
        s_cap.rate = rate;
    }
    if (s_cap.len + n > s_cap.cap) {
        n = s_cap.cap - s_cap.len;   // 超长截断（控制类回执都很短，不会到）
    }
    memcpy(s_cap.buf + s_cap.len, pcm, n * sizeof(int16_t));
    s_cap.len += n;
}

// 百炼的接口（北京地域）
constexpr const char* kTtsUrl =
    "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation";

constexpr int kMaxChars = 550;     // 接口上限 600，留点余量

// ★ 当前是否有一条正在播放的 TTS 音频流。
//   连续多段语音复用同一条流（不 pipe_reset），上一段还在播时下一段已经在合成，
//   这样段与段之间就没有"重新建连 + 等首包"的空白了。
bool s_stream_open = false;
bool s_paused_by_tts = false;     // 录音暂停是否由 TTS 加的（由 tts_flush 解除）

// ★ 幂等的暂停控制：只关心"当前该不该暂停"，不依赖 s_stream_open 之类会漏复位的状态。
//   以前写成 if (!s_stream_open) { 暂停 }，一旦 s_stream_open 漏复位，
//   之后所有播报都不会暂停录音 —— 设备把自己的播报录进去，形成"自己跟自己聊天"的死循环。
void note_spoken(const std::string& text);   // 前向声明（实现在文件末尾）

void tts_set_paused(bool on)
{
    if (on && !s_paused_by_tts) {
        wake_pause_listening(true);
        s_paused_by_tts = true;
    } else if (!on && s_paused_by_tts) {
        wake_pause_listening(false);
        s_paused_by_tts = false;
    }
}
volatile bool s_cancel = false;   // 打断请求：中止合成 + 清空播放

char s_last_error[160] = "";

void set_error(const char* msg)
{
    std::snprintf(s_last_error, sizeof(s_last_error), "%s", msg);
    if (msg[0] != '\0') {
        ESP_LOGE(kTag, "%s", msg);
    }
}

// ---------------------------------------------------------------- 播放管道
// 网络回调只负责把 PCM 塞进环形缓冲（很快），另一个任务按实时速度往 I2S 喂。
// 之前直接在 HTTP 回调里写 I2S，会把网络接收堵住，导致声音一卡一卡。
struct PcmPipe {
    uint8_t* buf = nullptr;
    size_t cap = 0;
    size_t head = 0;      // 读位置
    size_t tail = 0;      // 写位置
    size_t count = 0;
    SemaphoreHandle_t lock = nullptr;
    SemaphoreHandle_t wake = nullptr;
    volatile bool eos = false;     // 生产结束
    volatile bool active = false;
    int rate = 24000;
    int channels = 1;
    int total = 0;
    volatile int inflight = 0;     // 正在写 I2S 的块数（收尾时要等它归零）
};

PcmPipe s_pipe;
float s_stream_gain = 1.0f;   // TTS 自动增益（每段重置）

void pipe_start();   // 前向声明

void pipe_reset(int rate, int channels)
{
    if (s_pipe.lock == nullptr || s_pipe.wake == nullptr || s_pipe.buf == nullptr) {
        pipe_start();
        if (s_pipe.lock == nullptr || s_pipe.buf == nullptr) {
            return;
        }
    }
    xSemaphoreTake(s_pipe.lock, portMAX_DELAY);
    s_pipe.head = s_pipe.tail = s_pipe.count = 0;
    s_pipe.rate = rate;
    s_pipe.channels = channels;
    s_pipe.total = 0;
    s_pipe.eos = false;
    s_pipe.active = true;
    s_stream_gain = 1.0f;      // 每段语音重新估计响度
    xSemaphoreGive(s_pipe.lock);
}

void pipe_push(const uint8_t* data, size_t len)
{
    if (s_pipe.buf == nullptr || len == 0) {
        return;
    }
    // ★ 已被打断：丢弃后续音频，防止"刚停又被接上"
    //   （预取模式下下一段可能正在下载，不拦的话会立刻续播）
    if (s_cancel) {
        return;
    }
    xSemaphoreTake(s_pipe.lock, portMAX_DELAY);
    const size_t room = s_pipe.cap - s_pipe.count;
    if (len > room) {
        len = room;                    // 缓冲满就丢（正常情况下不会）
    }
    const size_t first = std::min(len, s_pipe.cap - s_pipe.tail);
    std::memcpy(s_pipe.buf + s_pipe.tail, data, first);
    if (len > first) {
        std::memcpy(s_pipe.buf, data + first, len - first);
    }
    s_pipe.tail = (s_pipe.tail + len) % s_pipe.cap;
    s_pipe.count += len;
    xSemaphoreGive(s_pipe.lock);
    xSemaphoreGive(s_pipe.wake);
}

// 消费者：按实时速度喂 I2S
void pipe_consumer(void*)
{
    if (s_pipe.lock == nullptr || s_pipe.wake == nullptr || s_pipe.buf == nullptr) {
        ESP_LOGE(kTag, "播放管道未就绪，任务退出");
        vTaskDelete(nullptr);
        return;
    }
    // ★ 放 PSRAM：静态数组会常驻内部 RAM，开了 AEC+VADNet 后内部 RAM 很紧张
    constexpr size_t kMonoSamples = 2048;
    static int16_t* mono = nullptr;
    if (mono == nullptr) {
        mono = static_cast<int16_t*>(heap_caps_malloc(kMonoSamples * sizeof(int16_t),
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (mono == nullptr) {
            mono = static_cast<int16_t*>(malloc(kMonoSamples * sizeof(int16_t)));
        }
        if (mono == nullptr) {
            ESP_LOGE(kTag, "mono 缓冲分配失败");
            return;
        }
    }
    while (true) {
        if (s_pipe.count > 0) {
            xSemaphoreTake(s_pipe.lock, portMAX_DELAY);
            const size_t bytes_raw = std::min(s_pipe.count, kMonoSamples * sizeof(int16_t));
            const size_t bytes = bytes_raw & ~static_cast<size_t>(1);   // ★ 必须是偶数，否则会把 16bit 采样切成两半
            const size_t first = std::min(bytes, s_pipe.cap - s_pipe.head);
            std::memcpy(mono, s_pipe.buf + s_pipe.head, first);
            if (bytes > first) {
                std::memcpy(reinterpret_cast<uint8_t*>(mono) + first, s_pipe.buf, bytes - first);
            }
            s_pipe.head = (s_pipe.head + bytes) % s_pipe.cap;
            s_pipe.count -= bytes;
            const int ch = s_pipe.channels;
            const int rate = s_pipe.rate;
            xSemaphoreGive(s_pipe.lock);

            s_pipe.inflight = s_pipe.inflight + 1;
            if (ch > 1) {
                const size_t frames = bytes / (2 * ch);
                for (size_t i = 0; i < frames; ++i) {
                    mono[i] = mono[i * ch];
                }
                if (s_cap.on) {
                    cap_append(mono, frames, rate);
                }
                if (!s_cap.on || s_cap.tee) {
                    audio_hub_stream_write(mono, frames, rate);
                }
            } else {
                if (s_cap.on) {
                    cap_append(mono, bytes / 2, rate);
                }
                if (!s_cap.on || s_cap.tee) {
                    audio_hub_stream_write(mono, bytes / 2, rate);
                }
            }
            s_pipe.inflight = s_pipe.inflight - 1;
            s_pipe.total += static_cast<int>(bytes);
        } else if (s_pipe.eos) {
            vTaskDelay(pdMS_TO_TICKS(20));   // 等最后一点播完
            if (s_pipe.count == 0 && s_pipe.inflight == 0) {
                s_pipe.active = false;
                continue;
            }
        } else {
            xSemaphoreTake(s_pipe.wake, pdMS_TO_TICKS(20));
        }
    }
}

void pipe_start()
{
    static bool started = false;
    if (started) {
        return;
    }
    // ★ 先建好同步对象和缓冲，再启动任务；否则任务一跑就拿到空的资源
    if (s_pipe.lock == nullptr) {
        s_pipe.lock = xSemaphoreCreateMutex();
    }
    if (s_pipe.wake == nullptr) {
        s_pipe.wake = xSemaphoreCreateBinary();
    }
    if (s_pipe.buf == nullptr) {
        s_pipe.cap = 256 * 1024;
        s_pipe.buf = static_cast<uint8_t*>(
            heap_caps_malloc(s_pipe.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_pipe.buf == nullptr) {
            s_pipe.buf = static_cast<uint8_t*>(malloc(s_pipe.cap));
        }
    }
    if (s_pipe.lock == nullptr || s_pipe.wake == nullptr || s_pipe.buf == nullptr) {
        ESP_LOGE(kTag, "播放管道创建失败");
        return;
    }
    s_pipe.eos = false;
    s_pipe.head = s_pipe.tail = s_pipe.count = 0;
    started = true;
    // ★ 优先级 8：高于唤醒任务(5)，I2S 喂数据绝不能被打断，否则声音会卡
    // ★ 播放任务绑 core0（和 Wi-Fi/TLS 一起），把 core1 留给硬实时的采集+AFE
    xTaskCreatePinnedToCore(pipe_consumer, "tts_play", 4096, nullptr, 8, nullptr, 0);
    ESP_LOGI(kTag, "播放管道就绪（缓冲 %u KB）", (unsigned)(s_pipe.cap / 1024));
}

// ---------------------------------------------------------------- WAV 头解析
struct WavInfo {
    const uint8_t* pcm = nullptr;
    size_t pcm_len = 0;
    int rate = 24000;
    int channels = 1;
    int bits = 16;
};

bool parse_wav(const std::string& buf, WavInfo* info)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(buf.data());
    const size_t n = buf.size();
    if (n < 44 || std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0) {
        return false;
    }

    size_t pos = 12;
    bool got_fmt = false;
    while (pos + 8 <= n) {
        const char* id = reinterpret_cast<const char*>(p + pos);
        const uint32_t sz = static_cast<uint32_t>(p[pos + 4]) |
                            (static_cast<uint32_t>(p[pos + 5]) << 8) |
                            (static_cast<uint32_t>(p[pos + 6]) << 16) |
                            (static_cast<uint32_t>(p[pos + 7]) << 24);
        const size_t body = pos + 8;

        if (std::memcmp(id, "fmt ", 4) == 0 && body + 16 <= n) {
            info->channels = static_cast<int>(p[body + 2] | (p[body + 3] << 8));
            info->rate = static_cast<int>(p[body + 4] | (p[body + 5] << 8) |
                                          (p[body + 6] << 16) | (p[body + 7] << 24));
            info->bits = static_cast<int>(p[body + 14] | (p[body + 15] << 8));
            got_fmt = true;
        } else if (std::memcmp(id, "data", 4) == 0) {
            if (!got_fmt) {
                return false;
            }
            info->pcm = p + body;
            info->pcm_len = sz;
            if (body + sz > n) {          // 流式 WAV 的长度字段是假的
                info->pcm_len = n - body;
            }
            return info->pcm_len > 0;
        }
        pos = body + sz + (sz & 1);
    }
    return false;                        // 头还没收全
}

// ---------------------------------------------------------------- SSE 流式播放
struct SseCtx {
    std::string line;        // SSE 行缓冲
    std::string head;        // WAV 头 + 首批数据（够解析就开播）
    uint8_t* b64 = nullptr;  // base64 解码缓冲
    size_t b64_cap = 0;
    bool playing = false;
    int rate = 24000;
    int channels = 1;
    int total_pcm = 0;
    int chunks = 0;
    bool error = false;
};

// ★ 连接复用：TLS 握手要 400~600ms，每句话都重连太浪费。
//   SSE 回调的 user_data 在 init 时固定，所以用全局指针在每次请求时切换。
esp_http_client_handle_t s_tts_cli = nullptr;
int64_t g_tts_t0_us = 0;   // 本次 TTS 开始时刻（算首包延迟）
SseCtx* s_cur_ctx = nullptr;

// 把一段 PCM 丢进播放管道（非阻塞）
// 顺便做自动增益：百炼返回的音频峰值只有 0.4~0.5，直接播会比提示音小很多，
// 这里按峰值慢速归一化到 0.85，让所有语音响度一致。
void feed_pcm(SseCtx* ctx, const uint8_t* data, size_t len)
{
    if (len < 2 || !ctx->playing) {
        return;
    }
    const int16_t* src = reinterpret_cast<const int16_t*>(data);
    const size_t total = len / 2;

    // 统计本片峰值
    int peak = 0;
    for (size_t i = 0; i < total; ++i) {
        const int v = (src[i] < 0) ? -src[i] : src[i];
        if (v > peak) peak = v;
    }
    if (peak > 300) {
        float want = 0.85f * 32767.0f / static_cast<float>(peak);
        if (want > 3.5f) want = 3.5f;
        if (want < 0.6f) want = 0.6f;
        s_stream_gain = s_stream_gain * 0.85f + want * 0.15f;   // 慢速跟随，避免忽大忽小
    }

    // ★ 放 PSRAM：顺序扫描访问，PSRAM 有 cache，性能影响很小；省 8KB 内部 RAM
    //   （注意：任务栈不放 PSRAM，栈是随机访问，音频路径对时序敏感）
    constexpr size_t kScaledSamples = 4096;
    static int16_t* scaled = nullptr;
    if (scaled == nullptr) {
        scaled = static_cast<int16_t*>(heap_caps_malloc(kScaledSamples * sizeof(int16_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (scaled == nullptr) {
            scaled = static_cast<int16_t*>(malloc(kScaledSamples * sizeof(int16_t)));
        }
        if (scaled == nullptr) {
            ESP_LOGE(kTag, "scaled 缓冲分配失败");
            return;
        }
    }
    for (size_t off = 0; off < total;) {
        size_t cnt = total - off;
        if (cnt > kScaledSamples) cnt = kScaledSamples;
        for (size_t i = 0; i < cnt; ++i) {
            int v = static_cast<int>(src[off + i] * s_stream_gain);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            scaled[i] = static_cast<int16_t>(v);
        }
        pipe_push(reinterpret_cast<const uint8_t*>(scaled), cnt * 2);
        off += cnt;
    }
    ctx->total_pcm += static_cast<int>(len);
}

// 处理一条 SSE 的 data: 负载
void handle_sse_data(SseCtx* ctx, const char* json)
{
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return;
    }
    cJSON* out = cJSON_GetObjectItem(root, "output");
    cJSON* audio = cJSON_GetObjectItem(out, "audio");
    cJSON* d = cJSON_GetObjectItem(audio, "data");
    if (!cJSON_IsString(d) || d->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return;
    }

    const size_t b64_len = std::strlen(d->valuestring);
    // 注意：base64 解码后只有 3/4 大小，要按解码后长度判断，否则合法分片会被误丢
    const size_t decoded_est = b64_len / 4 * 3 + 4;
    if (decoded_est > ctx->b64_cap) {
        ESP_LOGW(kTag, "分片解码后过大（base64 %u -> 约 %u 字节，上限 %u），忽略",
                 (unsigned)b64_len, (unsigned)decoded_est, (unsigned)ctx->b64_cap);
        cJSON_Delete(root);
        return;
    }
    size_t out_len = 0;
    const int rc = mbedtls_base64_decode(ctx->b64, ctx->b64_cap, &out_len,
                                         reinterpret_cast<const unsigned char*>(d->valuestring),
                                         b64_len);
    cJSON_Delete(root);
    if (rc != 0 || out_len == 0) {
        return;
    }
    ++ctx->chunks;

    if (!ctx->playing) {
        // 还没开播：累积到能解析出 WAV 头为止
        ctx->head.append(reinterpret_cast<const char*>(ctx->b64), out_len);
        WavInfo wi;
        if (!parse_wav(ctx->head, &wi)) {
            return;                      // 头没收全，等下一片
        }
        if (wi.bits != 16) {
            ESP_LOGE(kTag, "只支持 16bit，收到 %d", wi.bits);
            ctx->error = true;
            return;
        }
        ctx->rate = wi.rate;
        ctx->channels = wi.channels;
        pipe_start();
        // ★ 预取关键：只有"当前没有正在播的流"时才重置管道
        //   （pipe_reset 会清空缓冲，每段都调的话上一段剩余音频就丢了，
        //    必然出现段间空白）。连续多段共用一条流 = 无缝衔接。
        const bool need_new_stream = !s_stream_open ||
                                     wi.rate != s_pipe.rate || wi.channels != s_pipe.channels;
        if (need_new_stream) {
            if (s_stream_open) {
                audio_hub_stream_end();     // 极少见：采样率变了，只能断一次
            }
            pipe_reset(wi.rate, wi.channels);
            if (!audio_hub_stream_begin(AUDIO_PRIO_TTS)) {
                ctx->error = true;
                return;
            }
            s_stream_open = true;
        }
        ctx->playing = true;
        if (g_tts_t0_us > 0) {
            ESP_LOGI(kTag, "[耗时] TTS 首包 %lld ms（含 TLS/排队）",
                     static_cast<long long>((esp_timer_get_time() - g_tts_t0_us) / 1000));
        }
        ESP_LOGI(kTag, "首包开播（第 %d 片，%d Hz / %d ch）", ctx->chunks, wi.rate, wi.channels);
        feed_pcm(ctx, wi.pcm, wi.pcm_len);
        ctx->head.clear();
    } else {
        feed_pcm(ctx, ctx->b64, out_len);
    }
}

esp_err_t sse_event(esp_http_client_event_t* evt)
{
    auto* ctx = static_cast<SseCtx*>(evt->user_data);
    if (ctx == nullptr) {
        ctx = s_cur_ctx;   // 复用连接时 user_data 固定为 nullptr，用当前请求的 ctx
    }
    if (s_cancel) {
        return ESP_FAIL;      // 让 esp_http_client 立刻中止本次传输
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA || ctx == nullptr || ctx->error) {
        return ESP_OK;
    }
    ctx->line.append(static_cast<const char*>(evt->data), static_cast<size_t>(evt->data_len));

    size_t start = 0;
    while (true) {
        const size_t nl = ctx->line.find('\n', start);
        if (nl == std::string::npos) {
            break;
        }
        std::string row = ctx->line.substr(start, nl - start);
        start = nl + 1;
        if (!row.empty() && row.back() == '\r') {
            row.pop_back();
        }
        if (row.rfind("data:", 0) != 0) {
            continue;                    // id:/event:/注释行都跳过
        }
        std::string payload = row.substr(5);
        while (!payload.empty() && payload.front() == ' ') {
            payload.erase(payload.begin());
        }
        if (payload == "[DONE]") {
            continue;
        }
        handle_sse_data(ctx, payload.c_str());
    }
    if (start > 0) {
        ctx->line.erase(0, start);
    }
    return ESP_OK;
}

// ---------------------------------------------------------------- 单段合成
bool speak_once(const std::string& text, bool last_segment)
{
    const char* key = CONFIG_AMYAI_TTS_API_KEY;
    if (key == nullptr || key[0] == '\0') {
        set_error("没配置 TTS API Key（CONFIG_AMYAI_TTS_API_KEY）");
        return false;
    }

    g_tts_t0_us = esp_timer_get_time();

    // 构造请求
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", CONFIG_AMYAI_TTS_MODEL);
    cJSON* input = cJSON_CreateObject();
    cJSON_AddStringToObject(input, "text", text.c_str());
    cJSON_AddStringToObject(input, "voice", CONFIG_AMYAI_TTS_VOICE);
    cJSON_AddStringToObject(input, "language_type", "Chinese");
    cJSON_AddItemToObject(root, "input", input);
    cJSON* params = cJSON_CreateObject();
    cJSON_AddNumberToObject(params, "speech_rate", CONFIG_AMYAI_TTS_RATE_PCT / 100.0);
    cJSON_AddItemToObject(root, "parameters", params);
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        set_error("构造请求失败");
        return false;
    }

    SseCtx ctx;
    ESP_LOGI(kTag, "TTS 前内存: 剩余 %u，内部最大块 %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    ctx.b64_cap = 32 * 1024;   // 分片约 17KB，32KB 足够
    ctx.b64 = static_cast<uint8_t*>(heap_caps_malloc(ctx.b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (ctx.b64 == nullptr) {
        ctx.b64 = static_cast<uint8_t*>(malloc(ctx.b64_cap));
    }
    if (ctx.b64 == nullptr) {
        cJSON_free(body);
        set_error("内存不足");
        return false;
    }
    ctx.head.reserve(96 * 1024);

    esp_http_client_config_t cfg = {};
    cfg.url = kTtsUrl;
    cfg.method = HTTP_METHOD_POST;
    cfg.event_handler = sse_event;
    cfg.user_data = nullptr;              // 用全局 s_cur_ctx，便于复用连接
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = 3000;   // 卡住时尽快失败，别拖 30 秒没声音
    cfg.buffer_size = 8192;               // ★ 加大接收缓冲：小缓冲导致 TLS 记录读得太碎，吞吐上不去
    cfg.keep_alive_enable = true;         // ★ 复用 TLS 连接，省掉每次 400~600ms 握手

    ESP_LOGI(kTag, "发起合成：%u 字节文本", (unsigned)text.size());
    esp_err_t err = ESP_FAIL;
    int status = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (s_tts_cli == nullptr) {
            s_tts_cli = esp_http_client_init(&cfg);
            if (s_tts_cli == nullptr) {
                break;
            }
        }
        esp_http_client_set_header(s_tts_cli, "Content-Type", "application/json");
        esp_http_client_set_header(s_tts_cli, "X-DashScope-SSE", "enable");
        std::string auth = std::string("Bearer ") + key;
        esp_http_client_set_header(s_tts_cli, "Authorization", auth.c_str());
        esp_http_client_set_post_field(s_tts_cli, body, static_cast<int>(std::strlen(body)));

        s_cur_ctx = &ctx;
        ctx.error = false;
        err = esp_http_client_perform(s_tts_cli);
        status = esp_http_client_get_status_code(s_tts_cli);
        s_cur_ctx = nullptr;

        if (err == ESP_OK && status == 200) {
            break;
        }
        // 连接可能已被服务端关闭，扔掉重连一次
        ESP_LOGW(kTag, "第 %d 次合成失败(err=%s status=%d errno=%d)",
                 attempt + 1, esp_err_to_name(err), status,
                 esp_http_client_get_errno(s_tts_cli));
        if (s_tts_cli != nullptr) {
            esp_http_client_cleanup(s_tts_cli);
            s_tts_cli = nullptr;
        }
        ctx.line.clear();
        ctx.head.clear();
        ctx.playing = false;
        ctx.chunks = 0;
    }
    cJSON_free(body);

    const bool req_ok = (err == ESP_OK && status == 200 && ctx.playing && !ctx.error);
    if (ctx.playing && (last_segment || !req_ok)) {
        // ★ 只有"最后一段"或"出错"才等播完并关流。
        //   中间段直接返回，让调用方立刻去合成下一段 —— 上一段的音频还在管道里播，
        //   下一段的音频边下边接上去，听感是连续的（这就是预取）。
        s_pipe.eos = true;
        const int64_t deadline = esp_timer_get_time() + 15LL * 1000 * 1000;
        while (s_pipe.count > 0 && esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(30));
        }
        vTaskDelay(pdMS_TO_TICKS(120));   // 等 DMA 余音放完（见 play_prompt 的说明）
        audio_hub_stream_end();
        s_stream_open = false;
        tts_set_paused(false);      // 最后一段自己收尾了，录音也要恢复
    } else if (!last_segment && req_ok) {
        ESP_LOGI(kTag, "本段已送入播放管道，继续合成下一段（预取）");
    }
    free(ctx.b64);

    if (err != ESP_OK || status != 200) {
        ESP_LOGE(kTag, "流式合成失败 err=%d status=%d", err, status);
        set_error("TTS 合成请求失败");
        return false;
    }
    if (!ctx.playing || ctx.error) {
        set_error("合成没有返回音频");
        return false;
    }
    ESP_LOGI(kTag, "播放完成：%d 片，%d 字节 PCM（%.1f 秒）", ctx.chunks, ctx.total_pcm,
             static_cast<float>(ctx.total_pcm) / 2.0f / ctx.rate);
    return true;
}

// 按字节数切分（UTF-8 安全）
size_t split_pos(const std::string& s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s.size();
    size_t p = max_bytes;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) {
        --p;
    }
    if (p == 0) p = max_bytes;
    return p;
}

}  // namespace

void tts_init()
{
    if (CONFIG_AMYAI_TTS_API_KEY[0] == '\0') {
        ESP_LOGW(kTag, "TTS 未配置 Key，聊天播报不可用");
        return;
    }
    pipe_start();   // 开机就把播放管道建好，避免第一次播报时现分配
    ESP_LOGI(kTag, "TTS 就绪（流式）：模型 %s，音色 %s", CONFIG_AMYAI_TTS_MODEL,
             CONFIG_AMYAI_TTS_VOICE);
}

const char* tts_last_error()
{
    return s_last_error;
}

bool tts_speak(const std::string& text, bool last_segment)
{
    if (text.empty()) return false;
    set_error("");

    // ★ 播报期间暂停录音：否则麦克风会把喇叭声录进去，ASR 认出"自己说的话"。
    //   暂停要覆盖"整段话"，所以只在流还是关闭状态时加一次，
    //   由 tts_flush() 负责解除（中间段不能解除，否则下一段会被自己录进去）。
    // ★ 每次播报都确保处于"暂停录音"状态（幂等），不再看 s_stream_open
    tts_set_paused(true);

    // 登记"刚说了什么"：ASR 结果和自己播报高度相似时判定为自身回声
    note_spoken(text);
    if (!s_stream_open) {
        s_cancel = false;      // 新一轮播报：清掉上一轮可能残留的打断标志
    }

    size_t total_chars = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) ++total_chars;
    }

    if (total_chars <= kMaxChars) {
        return speak_once(text, last_segment);
    }

    ESP_LOGW(kTag, "文本 %u 字，超过上限，分段播报", (unsigned)total_chars);
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t cut = split_pos(text.substr(pos), kMaxChars * 3);
        const std::string seg = text.substr(pos, cut);
        const bool last = (pos + cut >= text.size());
        if (!speak_once(seg, last)) {
            // 这一段失败：把已排队的音频正常收尾，避免流一直挂着
            if (!last && s_stream_open) {
                s_pipe.eos = true;
                const int64_t deadline = esp_timer_get_time() + 10LL * 1000 * 1000;
                while (s_pipe.count > 0 && esp_timer_get_time() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(30));
                }
                audio_hub_stream_end();
                s_stream_open = false;
            }
            return false;
        }
        pos += cut;
    }
    return true;
}
// 收尾：把管道里剩下的音频播完，关闭音频流，恢复录音。
// 连续多次 tts_speak(..., false) 预取之后必须调用。
void tts_flush()
{
    if (!s_stream_open) {
        tts_set_paused(false);
        return;
    }
    s_pipe.eos = true;
    const int64_t deadline = esp_timer_get_time() + 30LL * 1000 * 1000;
    while (s_pipe.count > 0 && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    vTaskDelay(pdMS_TO_TICKS(120));   // 等 DMA 余音放完
    audio_hub_stream_end();
    s_stream_open = false;
    tts_set_paused(false);
    ESP_LOGI(kTag, "TTS 流已收尾（管道清空、录音恢复）");
}
// ---------------------------------------------------------------- 打断支持
void tts_request_cancel()
{
    s_cancel = true;
    // 立刻清空播放管道（还没播出去的音频丢弃）
    if (s_pipe.lock != nullptr) {
        xSemaphoreTake(s_pipe.lock, portMAX_DELAY);
        s_pipe.head = s_pipe.tail = s_pipe.count = 0;
        s_pipe.eos = false;
        xSemaphoreGive(s_pipe.lock);
    }
    ESP_LOGW(kTag, "收到打断请求：停止播报 + 中止合成");
}

bool tts_is_cancelled()
{
    return s_cancel;
}

void tts_clear_cancel()
{
    s_cancel = false;
}
// ---------------------------------------------------------------- 自回声文本过滤
//
// AEC 是"尽力而为"的信号域消除，实测小喇叭 + 近场麦克风消不干净：
// 设备偶尔会把自己的播报录进去，形成"自己跟自己聊天"的死循环。
// 这一层是决策域的兜底：我们清楚自己刚说过什么，ASR 结果和它高度相似
// 就判定为自身回声，直接丢弃。开销只有一次字符串比较。
namespace {

constexpr int kSpokenHist = 4;          // 只保留最近几条播报
constexpr int64_t kEchoWindowUs = 10LL * 1000 * 1000;   // 10 秒内才算"刚说过"
constexpr float kEchoSim = 0.6f;        // 相似度阈值

struct SpokenEntry {
    char text[128];
    int64_t ts_us;
};
SpokenEntry s_spoken[kSpokenHist];
int s_spoken_pos = 0;

// 最长公共子串长度（短文本足够快）
size_t lcs_len(const char* a, size_t la, const char* b, size_t lb)
{
    // 逐字节即可：UTF-8 多字节的片段相似度对判定够用
    static size_t prev[128];
    static size_t cur[128];
    size_t best = 0;
    for (size_t j = 0; j <= lb && j < 128; ++j) {
        prev[j] = 0;
    }
    for (size_t i = 1; i <= la && i < 128; ++i) {
        cur[0] = 0;
        for (size_t j = 1; j <= lb && j < 128; ++j) {
            if (a[i - 1] == b[j - 1]) {
                cur[j] = prev[j - 1] + 1;
                if (cur[j] > best) {
                    best = cur[j];
                }
            } else {
                cur[j] = 0;
            }
        }
        for (size_t j = 0; j <= lb && j < 128; ++j) {
            prev[j] = cur[j];
        }
    }
    return best;
}

void note_spoken(const std::string& text)
{
    if (text.empty()) {
        return;
    }
    SpokenEntry& e = s_spoken[s_spoken_pos % kSpokenHist];
    s_spoken_pos = s_spoken_pos + 1;
    std::snprintf(e.text, sizeof(e.text), "%s", text.c_str());
    e.ts_us = esp_timer_get_time();
}

}  // namespace

bool tts_is_self_echo(const char* asr_text)
{
    if (asr_text == nullptr || asr_text[0] == '\0') {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    const size_t la = std::strlen(asr_text);
    // 打断类短指令永不判成回声（「停」「别说了」本来就只有 1~3 个字）
    for (const char* keep : {"停", "闭嘴", "安静", "别说了", "小声点"}) {
        if (std::strstr(asr_text, keep) != nullptr) {
            return false;
        }
    }
    for (int i = 0; i < kSpokenHist; ++i) {
        const SpokenEntry& e = s_spoken[i];
        if (e.text[0] == '\0' || now - e.ts_us > kEchoWindowUs) {
            continue;
        }
        const size_t lb = std::strlen(e.text);
        if (lb == 0) {
            continue;
        }
        const size_t common = lcs_len(asr_text, la, e.text, lb);
        const size_t shorter = (la < lb) ? la : lb;
        const size_t longer  = (la > lb) ? la : lb;
        // ★ 必须"两边都像"才算自回声：
        //   sim  = 公共子串占短文本的比例（原来只看这个）
        //   cov  = 公共子串占长文本的比例
        //   只按 sim 判断时，用户说「笑话」对上一轮播报「笑话来了，一只鸡过马路」，
        //   sim = 100%，真实指令被丢掉。
        const float sim = (shorter > 0) ? static_cast<float>(common) / shorter : 0.0f;
        const float cov = (longer > 0) ? static_cast<float>(common) / longer : 0.0f;
        if (sim >= kEchoSim && cov >= 0.5f) {
            AMYAI_DIAGW(kTag, "自回声拦截：ASR\"%.40s\" 与播报\"%.40s\" 相似度 %.0f%%（覆盖 %.0f%%）",
                        asr_text, e.text, sim * 100.0f, cov * 100.0f);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 只合成、不播放：把 text 合成成 PCM 存进缓冲区，供上层缓存 / 延后播放。
//
// 用途：控制类指令（"轻一点""加大力度"）的回执语音是固定的，
//       事先合成好，等主控确认后再播 —— 播报时机正确、且没有 TTS 延迟。
//
// 返回的 pcm 指向内部缓冲，下次调用会被覆盖，调用方需要自己拷贝。
// ---------------------------------------------------------------------------
bool tts_render(const std::string& text, const int16_t** out_pcm, size_t* out_samples, int* out_rate)
{
    if (out_pcm == nullptr || out_samples == nullptr || out_rate == nullptr) {
        return false;
    }
    *out_pcm = nullptr;
    *out_samples = 0;
    *out_rate = 0;
    if (text.empty()) {
        return false;
    }

    s_cap.len = 0;
    s_cap.rate = 0;
    s_cap.on = true;

    const bool ok = tts_speak(text, true);

    // 等播放管道把这段解完（PCM 在消费任务里进采集缓冲）
    s_pipe.eos = true;
    const int64_t deadline = esp_timer_get_time() + 15LL * 1000 * 1000;
    while ((s_pipe.count > 0 || s_pipe.inflight > 0) && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    tts_flush();          // 关闭音频流、恢复录音（本次没有音频送去喇叭）
    s_cap.on = false;

    if (!ok || s_cap.len == 0) {
        ESP_LOGW(kTag, "合成失败（采集到 %u 采样）", static_cast<unsigned>(s_cap.len));
        return false;
    }
    *out_pcm = s_cap.buf;
    *out_samples = s_cap.len;
    *out_rate = (s_cap.rate > 0) ? s_cap.rate : 24000;
    ESP_LOGI(kTag, "只合成：「%s」→ %u 采样 @%d Hz", text.c_str(),
             static_cast<unsigned>(s_cap.len), *out_rate);
    return true;
}

// 边播边录：开始
void tts_capture_begin()
{
    s_cap.len = 0;
    s_cap.rate = 0;
    s_cap.tee = true;
    s_cap.on = true;
}

// 边播边录：结束，取出录到的 PCM（指向内部缓冲，下次采集会覆盖）
bool tts_capture_end(const int16_t** out_pcm, size_t* out_samples, int* out_rate)
{
    s_cap.on = false;
    s_cap.tee = false;
    if (out_pcm == nullptr || out_samples == nullptr || out_rate == nullptr || s_cap.len == 0) {
        return false;
    }
    *out_pcm = s_cap.buf;
    *out_samples = s_cap.len;
    *out_rate = (s_cap.rate > 0) ? s_cap.rate : 24000;
    return true;
}

// 彻底中止播报：清管道 + **关闭音频流**（只 cancel 不关流的话，audio_hub 会一直
// 认为"还在播"，后续播放叠在一起，听起来就是"语音乱了"）。打断时用这个。
void tts_abort_now()
{
    tts_request_cancel();
    if (s_pipe.lock != nullptr) {
        xSemaphoreTake(s_pipe.lock, portMAX_DELAY);
        s_pipe.head = s_pipe.tail = s_pipe.count = 0;
        s_pipe.eos = true;                 // 让消费任务退出本轮
        xSemaphoreGive(s_pipe.lock);
    }
    if (s_stream_open) {
        audio_hub_stream_end();
        s_stream_open = false;
    }
    tts_set_paused(false);
    ESP_LOGW(kTag, "已强制中止播报（管道清空 + 音频流关闭 + 恢复录音）");
}
