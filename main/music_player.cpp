#include "music_player.h"

#include <atomic>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "audio_hub.h"

namespace {

constexpr const char* kTag = "music";

// 关键词 -> 文件名（先硬编码，正式期改成从服务器拉 JSON 清单）
struct Track {
    const char* keyword;
    const char* file;
    const char* name;
};

const Track kTracks[] = {
    // 用户提供的真实音乐（Pixabay 免费商用）
    {"轻音乐", "bg_soft.wav", "轻音乐"},
    {"音乐", "bg_soft.wav", "轻音乐"},
    {"歌", "bg_soft.wav", "轻音乐"},
    {"背景", "bg_soft.wav", "背景音乐"},
    {"春天", "bg_light.wav", "春日轻快"},
    {"轻快", "bg_light.wav", "春日轻快"},
    {"动感", "bg_up.wav", "动感节奏"},
    {"节奏", "bg_up.wav", "动感节奏"},
    // 合成音效（占位，等真实素材）
    {"雨", "rain_16k.wav", "雨声"},
    {"雨声", "rain_16k.wav", "雨声"},
    {"海浪", "ocean_16k.wav", "海浪"},
    {"海", "ocean_16k.wav", "海浪"},
    {"森林", "forest_16k.wav", "森林"},
    {"鸟", "forest_16k.wav", "森林鸟鸣"},
    {"风", "wind_16k.wav", "风声"},
    {"风声", "wind_16k.wav", "风声"},
    {"大风", "wind_16k.wav", "风声"},
    {"助眠", "sleep_16k.wav", "助眠"},
    {"睡", "sleep_16k.wav", "助眠"},
    {"放松", "sleep_16k.wav", "放松"},
    {"白噪", "rain_16k.wav", "白噪音"},
    {"噪音", "rain_16k.wav", "白噪音"},
    {"小星星", "music_16k.wav", "小星星"},
    {"钢琴", "music_16k.wav", "轻音乐"},
    // 模型有时会把查询翻译成英文，补一组
    {"song", "bg_soft.wav", "轻音乐"},
    {"music", "bg_soft.wav", "轻音乐"},
    {"piano", "bg_soft.wav", "轻音乐"},
    {"rain", "rain_16k.wav", "雨声"},
    {"ocean", "ocean_16k.wav", "海浪"},
    {"wave", "ocean_16k.wav", "海浪"},
    {"forest", "forest_16k.wav", "森林"},
    {"bird", "forest_16k.wav", "森林鸟鸣"},
    {"sleep", "sleep_16k.wav", "助眠"},
    {"relax", "sleep_16k.wav", "放松"},
    {"white noise", "rain_16k.wav", "白噪音"},
};

// ---------------------------------------------------------------- 拼音匹配
// 云端 ASR 的同音错字很常见（"雨声" -> "鱼生"），按中文字符匹配必然失败。
// 这一层按**拼音音节**匹配，并对地区口音做模糊归一：
//   平翘舌   zh→z  ch→c  sh→s
//   前后鼻音 ang→an eng→en ing→in
//   n/l 不分 n→l（只作用于声母）
// 归一后音节序列相同、或编辑距离 ≤ max(1, 音节数/3) 就算命中。
struct PyTrack { const char* py; const char* file; const char* name; };
const PyTrack kPyTracks[] = {
    {"yu sheng", "rain_16k.wav", "雨声"},
    {"xia yu", "rain_16k.wav", "雨声"},
    {"yu", "rain_16k.wav", "雨声"},
    {"bai zao yin", "rain_16k.wav", "白噪音"},
    {"hai lang", "ocean_16k.wav", "海浪"},
    {"da hai", "ocean_16k.wav", "海浪"},
    {"hai", "ocean_16k.wav", "海浪"},
    {"sen lin", "forest_16k.wav", "森林"},
    {"niao", "forest_16k.wav", "森林鸟鸣"},
    {"feng sheng", "wind_16k.wav", "风声"},
    {"da feng", "wind_16k.wav", "风声"},
    {"feng", "wind_16k.wav", "风声"},
    {"qing yin yue", "bg_soft.wav", "轻音乐"},
    {"yin yue", "bg_soft.wav", "轻音乐"},
    {"ge", "bg_soft.wav", "轻音乐"},
    {"zhu mian", "rain_16k.wav", "助眠"},
    {"fang song", "rain_16k.wav", "放松"},
    {"shui mian", "rain_16k.wav", "助眠"},
    {"dong gan", "bg_up.wav", "动感节奏"},
    {"jie zou", "bg_up.wav", "动感节奏"},
    {"chun tian", "bg_light.wav", "春日轻快"},
    {"gang qin", "bg_soft.wav", "轻音乐"},
    {"xiao xing xing", "bg_soft.wav", "小星星"},
};

// 音节归一（地区口音模糊）
std::string fuzzy_syllable(const std::string& s)
{
    std::string r = s;
    // 声母
    if (r.rfind("zh", 0) == 0) {
        r = "z" + r.substr(2);
    } else if (r.rfind("ch", 0) == 0) {
        r = "c" + r.substr(2);
    } else if (r.rfind("sh", 0) == 0) {
        r = "s" + r.substr(2);
    } else if (r.rfind("n", 0) == 0) {
        r = "l" + r.substr(1);          // n/l 不分（只改声母）
    }
    // 前后鼻音
    if (r.size() > 3 && r.compare(r.size() - 3, 3, "ang") == 0) {
        r.replace(r.size() - 3, 3, "an");
    } else if (r.size() > 3 && r.compare(r.size() - 3, 3, "eng") == 0) {
        r.replace(r.size() - 3, 3, "en");
    } else if (r.size() > 3 && r.compare(r.size() - 3, 3, "ing") == 0) {
        r.replace(r.size() - 3, 3, "in");
    }
    return r;
}

void split_py(const std::string& py, std::vector<std::string>& out)
{
    out.clear();
    std::string cur;
    for (char c : py) {
        if (c == ' ' || c == '\t' || c == '\'') {
            if (!cur.empty()) {
                out.push_back(fuzzy_syllable(cur));
                cur.clear();
            }
        } else if (c >= 'A' && c <= 'Z') {
            cur.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if ((c >= 'a' && c <= 'z') || c == '_') {
            cur.push_back(c);
        }
        // 声调数字/符号直接丢掉
    }
    if (!cur.empty()) {
        out.push_back(fuzzy_syllable(cur));
    }
}

int edit_distance(const std::vector<std::string>& a, const std::vector<std::string>& b)
{
    const size_t n = a.size();
    const size_t m = b.size();
    std::vector<std::vector<int>> d(n + 1, std::vector<int>(m + 1, 0));
    for (size_t i = 0; i <= n; ++i) d[i][0] = static_cast<int>(i);
    for (size_t j = 0; j <= m; ++j) d[0][j] = static_cast<int>(j);
    for (size_t i = 1; i <= n; ++i) {
        for (size_t j = 1; j <= m; ++j) {
            const int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost});
        }
    }
    return d[n][m];
}

// 拼音匹配：返回命中的曲目，没有返回 nullptr
const PyTrack* match_pinyin(const std::string& query_py)
{
    std::vector<std::string> q;
    split_py(query_py, q);
    if (q.empty()) {
        return nullptr;
    }
    const PyTrack* best = nullptr;
    int best_dist = 1000;
    for (const auto& t : kPyTracks) {
        std::vector<std::string> k;
        split_py(t.py, k);
        if (k.empty()) {
            continue;
        }
        const int dist = edit_distance(q, k);
        const int allow = std::max(1, static_cast<int>(k.size()) / 3);
        if (dist <= allow && dist < best_dist) {
            best = &t;
            best_dist = dist;
        }
    }
    return best;
}

const char* const kDefaultFile = "bg_soft.wav";
const char* const kDefaultName = "轻音乐";

// 轮播顺序（"换一首/下一首" 时按这个顺序切）
struct RotEntry { const char* file; const char* name; };
const RotEntry kRotation[] = {
    {"bg_soft.wav",   "轻音乐"},
    {"bg_light.wav",  "春日轻快"},
    {"bg_up.wav",     "动感节奏"},
    {"rain_16k.wav",  "雨声"},
    {"ocean_16k.wav", "海浪"},
    {"forest_16k.wav","森林"},
    {"sleep_16k.wav", "助眠"},
};
int s_rot_idx = -1;

// ---------------------------------------------------------------- 环形缓冲
// 网络任务只负责往这里灌数据（可能卡顿），播放任务只负责匀速往外取。
// 中间有 6 秒缓冲，网络抖动就吸收掉了。
constexpr size_t kRingBytes = 64 * 1024;    // 2 秒 @16kHz 16bit（6 秒太占内存）

struct Ring {
    uint8_t* buf = nullptr;
    size_t cap = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t count = 0;
    SemaphoreHandle_t lock = nullptr;
    // 注：不加额外信号量，播放任务用轮询 + 缓冲水位控制
    SemaphoreHandle_t has_space = nullptr;  // 有新数据写入（唤醒播放任务）
    bool eof = false;
};

Ring s_ring;

// 每个曲目独立保存的参数（供播放任务使用）
struct Playing {
    int rate = 16000;
    int channels = 1;
    bool rate_known = false;
};

std::atomic<bool> s_playing{false};
std::atomic<bool> s_stop{false};
const char* s_cur_name = "";
std::string s_url;
Playing s_fmt;

size_t ring_free()
{
    return s_ring.cap - s_ring.count;
}

void ring_push(const uint8_t* data, size_t len)
{
    if (s_ring.lock == nullptr || len == 0) {
        return;
    }
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    size_t room = s_ring.cap - s_ring.count;
    if (len > room) {
        len = room;
    }
    const size_t first = (len < s_ring.cap - s_ring.tail) ? len : (s_ring.cap - s_ring.tail);
    std::memcpy(s_ring.buf + s_ring.tail, data, first);
    if (len > first) {
        std::memcpy(s_ring.buf, data + first, len - first);
    }
    s_ring.tail = (s_ring.tail + len) % s_ring.cap;
    s_ring.count += len;
    xSemaphoreGive(s_ring.lock);
}

size_t ring_pop(uint8_t* dst, size_t len)
{
    if (s_ring.lock == nullptr) {
        return 0;
    }
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    if (len > s_ring.count) {
        len = s_ring.count;
    }
    const size_t first = (len < s_ring.cap - s_ring.head) ? len : (s_ring.cap - s_ring.head);
    std::memcpy(dst, s_ring.buf + s_ring.head, first);
    if (len > first) {
        std::memcpy(dst + first, s_ring.buf, len - first);
    }
    s_ring.head = (s_ring.head + len) % s_ring.cap;
    s_ring.count -= len;
    xSemaphoreGive(s_ring.lock);
    return len;
}

// ---------------------------------------------------------------- WAV 头解析
struct WavInfo {
    int rate = 16000;
    int channels = 1;
    size_t data_off = 44;
};

bool parse_wav(const uint8_t* p, size_t n, WavInfo* out)
{
    if (n < 44 || std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0) {
        return false;
    }
    size_t pos = 12;
    bool fmt_ok = false;
    while (pos + 8 <= n) {
        const char* id = reinterpret_cast<const char*>(p + pos);
        const uint32_t sz = static_cast<uint32_t>(p[pos + 4]) | (static_cast<uint32_t>(p[pos + 5]) << 8) |
                            (static_cast<uint32_t>(p[pos + 6]) << 16) | (static_cast<uint32_t>(p[pos + 7]) << 24);
        const size_t body = pos + 8;
        if (std::memcmp(id, "fmt ", 4) == 0 && body + 16 <= n) {
            out->channels = static_cast<int>(p[body + 2] | (p[body + 3] << 8));
            out->rate = static_cast<int>(p[body + 4] | (p[body + 5] << 8) | (p[body + 6] << 16) |
                                         (p[body + 7] << 24));
            fmt_ok = true;
        } else if (std::memcmp(id, "data", 4) == 0 && fmt_ok) {
            out->data_off = body;
            return true;
        }
        pos = body + sz + (sz & 1);
    }
    return false;
}

// ---------------------------------------------------------------- 读取任务
// 只做一件事：从 HTTP 拉数据塞进环形缓冲，拉完就重连循环。
void reader_task(void*)
{
    // ★ 放 PSRAM：静态数组常驻内部 RAM，内部 RAM 要留给 AFE 和加密库
    constexpr size_t kReadBufBytes = 4096;
    static uint8_t* buf = nullptr;
    if (buf == nullptr) {
        buf = static_cast<uint8_t*>(heap_caps_malloc(kReadBufBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf == nullptr) {
            buf = static_cast<uint8_t*>(malloc(kReadBufBytes));
        }
    }
    if (buf == nullptr) {
        ESP_LOGE(kTag, "读取缓冲分配失败");
        vTaskDeleteWithCaps(nullptr);
    }
    ESP_LOGI(kTag, "读取任务启动：%s", s_url.c_str());

    while (!s_stop) {
        const std::string url = s_url;
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.timeout_ms = 15000;
        cfg.buffer_size = 4096;
        esp_http_client_handle_t cli = esp_http_client_init(&cfg);
        if (cli == nullptr) {
            break;
        }
        esp_http_client_set_header(cli, "Connection", "close");

        if (esp_http_client_open(cli, 0) != ESP_OK) {
            ESP_LOGE(kTag, "连接失败，1 秒后重试");
            esp_http_client_cleanup(cli);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        esp_http_client_fetch_headers(cli);
        ESP_LOGI(kTag, "连接成功，开始灌数据");

        // 读头部
        int got = esp_http_client_read(cli, reinterpret_cast<char*>(buf), kReadBufBytes);
        WavInfo wi;
        if (got <= 0 || !parse_wav(buf, static_cast<size_t>(got), &wi)) {
            ESP_LOGE(kTag, "不是合法 WAV（%d 字节）", got);
            esp_http_client_close(cli);
            esp_http_client_cleanup(cli);
            break;
        }
        s_fmt.rate = wi.rate;
        s_fmt.channels = wi.channels;
        s_fmt.rate_known = true;
        ESP_LOGI(kTag, "WAV: %d Hz / %d ch", wi.rate, wi.channels);

        // 头部剩余的 PCM 也灌进去
        if (static_cast<size_t>(got) > wi.data_off + 1) {
            ring_push(buf + wi.data_off, static_cast<size_t>(got) - wi.data_off);
        }

        while (!s_stop) {
            const int n = esp_http_client_read(cli, reinterpret_cast<char*>(buf), kReadBufBytes);
            if (n <= 0) {
                break;                      // 文件播完，重连循环
            }
            // 缓冲满就等播放任务消耗一点
            int guard = 0;
            while (ring_free() < static_cast<size_t>(n) && !s_stop && ++guard < 300) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            ring_push(buf, static_cast<size_t>(n));
        }

        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        ESP_LOGI(kTag, "本轮读完，重新连接以循环播放");
    }

    s_ring.eof = true;
    ESP_LOGI(kTag, "读取任务退出");
    vTaskDeleteWithCaps(nullptr);
}

// ---------------------------------------------------------------- 播放任务
// 从环形缓冲取 PCM，匀速喂 I2S。缓冲攒够 1 秒才开播，避免开头断音。
void player_task(void*)
{
    // ★ 放 PSRAM（同上）
    constexpr size_t kPcmSamples = 2048;
    static int16_t* pcm = nullptr;
    if (pcm == nullptr) {
        pcm = static_cast<int16_t*>(heap_caps_malloc(kPcmSamples * sizeof(int16_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (pcm == nullptr) {
            pcm = static_cast<int16_t*>(malloc(kPcmSamples * sizeof(int16_t)));
        }
    }
    if (pcm == nullptr) {
        ESP_LOGE(kTag, "播放缓冲分配失败");
        vTaskDeleteWithCaps(nullptr);
    }
    constexpr size_t kPrebufferBytes = 8000;   // 约 250ms（16kHz 16bit），够起播即可

    ESP_LOGI(kTag, "播放任务启动，等待预缓冲…");
    int wait_ms = 0;
    while (!s_stop && s_ring.count < kPrebufferBytes && s_ring.eof == false && wait_ms < 5000) {
        vTaskDelay(pdMS_TO_TICKS(20));
        wait_ms += 20;
    }
    if (s_stop || s_ring.count < 2) {
        ESP_LOGE(kTag, "预缓冲失败（%d ms 内没拿到音频），放弃播放", wait_ms);
        s_playing = false;
        vTaskDeleteWithCaps(nullptr);
        return;
    }
    ESP_LOGI(kTag, "预缓冲 %u 字节，开始播放", (unsigned)s_ring.count);

    if (!audio_hub_stream_begin(AUDIO_PRIO_MUSIC)) {
        ESP_LOGE(kTag, "占用音频通道失败");
        s_playing = false;
        vTaskDeleteWithCaps(nullptr);
        return;
    }

    while (!s_stop) {
        const size_t n = ring_pop(reinterpret_cast<uint8_t*>(pcm), kPcmSamples * sizeof(int16_t));
        if (n < 2) {
            if (s_ring.eof && s_ring.count == 0) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        const int rate = s_fmt.rate;
        const int ch = s_fmt.channels;
        if (ch > 1) {
            const size_t frames = (n / 2) / static_cast<size_t>(ch);
            for (size_t i = 0; i < frames; ++i) {
                pcm[i] = pcm[i * ch];
            }
            if (!audio_hub_stream_write(pcm, frames, rate)) {
                break;
            }
        } else {
            if (!audio_hub_stream_write(pcm, n / 2, rate)) {
                break;
            }
        }
    }

    audio_hub_stream_end();
    s_playing = false;
    ESP_LOGI(kTag, "播放任务退出");
    vTaskDeleteWithCaps(nullptr);
}

// 只重置状态，不释放内存/信号量——避免任务还在退出时被删掉导致崩溃
void music_reset_ring()
{
    if (s_ring.lock != nullptr) {
        xSemaphoreTake(s_ring.lock, portMAX_DELAY);
        s_ring.count = s_ring.head = s_ring.tail = 0;
        s_ring.eof = false;
        xSemaphoreGive(s_ring.lock);
    }
}

// 一次性分配
bool music_ensure_ring()
{
    if (s_ring.buf != nullptr && s_ring.lock != nullptr) {
        return true;
    }
    s_ring.cap = kRingBytes;
    s_ring.buf = static_cast<uint8_t*>(heap_caps_malloc(kRingBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_ring.buf == nullptr) {
        s_ring.buf = static_cast<uint8_t*>(malloc(kRingBytes));
    }
    if (s_ring.lock == nullptr) {
        s_ring.lock = xSemaphoreCreateMutex();
    }
    if (s_ring.buf == nullptr || s_ring.lock == nullptr) {
        ESP_LOGE(kTag, "环形缓冲创建失败");
        return false;
    }
    return true;
}

}  // namespace

static bool start_track(const char* file, const char* name)
{
    if (s_playing) {
        music_stop();
        // ★ 旧任务（reader/player）必须彻底退出后才能开新曲目：
        //   否则两套任务会共用同一份环形缓冲和 static PCM 缓冲，
        //   旧任务的 audio_hub_stream_end() 还会把新曲目的音频流关掉。
        if (s_playing) {
            ESP_LOGW(kTag, "上一曲的播放任务还没退出，本轮拒绝启动新曲目");
            return false;
        }
    }
    if (!music_ensure_ring()) {
        return false;
    }
    music_reset_ring();

    s_url = std::string(CONFIG_AMYAI_MUSIC_BASE_URL) + "/" + file;
    s_cur_name = name;
    s_fmt = Playing{};
    s_stop = false;
    s_playing = true;

    ESP_LOGI(kTag, "曲目「%s」-> %s", name, s_url.c_str());
    // ★ 任务栈放 PSRAM（每个 6KB），内部 RAM 留给 AFE 和加密库
    if (xTaskCreateWithCaps(reader_task, "music_rd", 6144, nullptr, 3, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS ||
        xTaskCreateWithCaps(player_task, "music_pl", 6144, nullptr, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(kTag, "创建任务失败");
        s_stop = true;
        s_playing = false;
        return false;
    }
    return true;
}

bool music_next()
{
    const int n = static_cast<int>(sizeof(kRotation) / sizeof(kRotation[0]));
    s_rot_idx = (s_rot_idx + 1) % n;
    ESP_LOGI(kTag, "换下一首（第 %d/%d 首）", s_rot_idx + 1, n);
    return start_track(kRotation[s_rot_idx].file, kRotation[s_rot_idx].name);
}

bool music_play(const std::string& query, const std::string& query_py)
{
    if (query.empty() && query_py.empty()) {
        return false;
    }
    // "换一首 / 下一首 / 换个别的" 这类：直接切到轮播的下一首
    if (query.find("换") != std::string::npos || query.find("下一") != std::string::npos ||
        query.find("别的") != std::string::npos || query.find("其他") != std::string::npos ||
        query.find("其它") != std::string::npos || query.find("next") != std::string::npos) {
        return music_next();
    }

    // ★ 优先按拼音匹配（容忍同音错字 + 地区口音）
    const Track* hit = nullptr;
    const PyTrack* py_hit = match_pinyin(query_py);
    if (py_hit != nullptr) {
        ESP_LOGI(kTag, "拼音命中：「%s」-> %s", query_py.c_str(), py_hit->name);
        return start_track(py_hit->file, py_hit->name);
    }
    // 拼音没给或没命中，退回中文子串匹配
    for (const auto& t : kTracks) {
        if (std::strstr(query.c_str(), t.keyword) != nullptr) {
            hit = &t;
            break;
        }
    }
    if (hit != nullptr) {
        // 记住轮播位置，方便下次"下一首"接得上
        const int n = static_cast<int>(sizeof(kRotation) / sizeof(kRotation[0]));
        for (int i = 0; i < n; ++i) {
            if (std::strstr(kRotation[i].file, hit->file) != nullptr) {
                s_rot_idx = i;
                break;
            }
        }
        return start_track(hit->file, hit->name);
    }

    // ★ 不再默默播默认曲：交给上层反问「没听清，请再说一次」
    ESP_LOGW(kTag, "曲库里没有匹配「%s」（拼音「%s」）", query.c_str(), query_py.c_str());
    return false;
}

void music_stop()
{
    if (!s_playing) {
        return;
    }
    s_stop = true;
    for (int i = 0; i < 30 && s_playing; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_playing) {
        // 3 秒还没退出：不硬删任务（会踩已持有的锁），只记录，下次 start_track 会拒绝启动
        ESP_LOGE(kTag, "播放任务 3 秒内未退出（s_playing 仍为真）");
    }
    music_reset_ring();
    audio_hub_set_music_volume(100);   // 监听时压低过音乐音量，停止后恢复
}

bool music_is_playing()
{
    return s_playing;
}

const char* music_current()
{
    return s_cur_name;
}