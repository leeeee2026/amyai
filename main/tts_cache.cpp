#include "tts_cache.h"

#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* kTag = "ttscache";

constexpr int      kMaxItems    = 32;          // 最多缓存多少条指令回执
constexpr size_t   kMaxTotal    = 2 * 1024 * 1024;   // PSRAM 总占用上限（字节）
constexpr size_t   kMaxKeyBytes = 96;

struct Entry {
    char*    key  = nullptr;   // 指令 key（如 cmd=adjust_intensity;delta=-1;）
    int16_t* pcm  = nullptr;
    size_t   n    = 0;         // 采样数
    int      rate = 0;
    int64_t  last_used = 0;
    uint16_t hits = 0;
};

Entry    s_entries[kMaxItems];
int      s_count = 0;
size_t   s_bytes = 0;
uint32_t s_hit = 0;
uint32_t s_lookup = 0;

int64_t now_ms()
{
    return esp_timer_get_time() / 1000;
}

void free_entry(Entry& e)
{
    if (e.key != nullptr) {
        free(e.key);
        e.key = nullptr;
    }
    if (e.pcm != nullptr) {
        free(e.pcm);
        s_bytes -= std::min(s_bytes, e.n * sizeof(int16_t));
        e.pcm = nullptr;
    }
    e.n = 0;
    e.rate = 0;
    e.hits = 0;
    e.last_used = 0;
}

// 淘汰：先按命中次数，再按最近使用时间
int find_victim()
{
    int worst = -1;
    for (int i = 0; i < kMaxItems; ++i) {
        if (s_entries[i].key == nullptr) {
            continue;
        }
        if (worst < 0) {
            worst = i;
            continue;
        }
        const Entry& a = s_entries[i];
        const Entry& b = s_entries[worst];
        if (a.hits < b.hits || (a.hits == b.hits && a.last_used < b.last_used)) {
            worst = i;
        }
    }
    return worst;
}

int find_free()
{
    for (int i = 0; i < kMaxItems; ++i) {
        if (s_entries[i].key == nullptr) {
            return i;
        }
    }
    return -1;
}

}  // namespace

bool tts_cache_get(const std::string& text, const int16_t** pcm, size_t* samples, int* rate)
{
    if (pcm == nullptr || samples == nullptr || rate == nullptr || text.empty()) {
        return false;
    }
    ++s_lookup;
    for (int i = 0; i < kMaxItems; ++i) {
        Entry& e = s_entries[i];
        if (e.key == nullptr || std::strcmp(e.key, text.c_str()) != 0) {
            continue;
        }
        ++e.hits;
        e.last_used = now_ms();
        ++s_hit;
        *pcm = e.pcm;
        *samples = e.n;
        *rate = e.rate;
        ESP_LOGI(kTag, "命中：「%s」命中 %u 次，共 %d 条（%.0f KB）", text.c_str(),
                 static_cast<unsigned>(e.hits), s_count, s_bytes / 1024.0);
        return true;
    }
    ESP_LOGI(kTag, "未命中：「%s」共 %d 条（%.0f KB）", text.c_str(), s_count, s_bytes / 1024.0);
    return false;
}

void tts_cache_put(const std::string& text, const int16_t* pcm, size_t samples, int rate)
{
    if (text.empty() || pcm == nullptr || samples == 0 || text.size() > kMaxKeyBytes) {
        return;
    }
    const size_t bytes = samples * sizeof(int16_t);
    if (bytes > kMaxTotal) {
        return;
    }

    // 已存在则更新
    for (int i = 0; i < kMaxItems; ++i) {
        Entry& e = s_entries[i];
        if (e.key != nullptr && std::strcmp(e.key, text.c_str()) == 0) {
            return;   // 同一指令只存一次（话术统一，不需要更新）
        }
    }

    int slot = find_free();
    while (slot < 0 || s_bytes + bytes > kMaxTotal) {
        const int v = find_victim();
        if (v < 0) {
            return;
        }
        free_entry(s_entries[v]);
        --s_count;
        slot = find_free();
        if (s_bytes + bytes <= kMaxTotal && slot >= 0) {
            break;
        }
    }

    Entry& e = s_entries[slot];
    e.key = static_cast<char*>(malloc(text.size() + 1));
    e.pcm = static_cast<int16_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (e.pcm == nullptr) {
        e.pcm = static_cast<int16_t*>(malloc(bytes));
    }
    if (e.key == nullptr || e.pcm == nullptr) {
        free_entry(e);
        return;
    }
    memcpy(e.key, text.c_str(), text.size() + 1);
    memcpy(e.pcm, pcm, bytes);
    e.n = samples;
    e.rate = rate;
    e.hits = 0;
    e.last_used = now_ms();
    s_bytes += bytes;
    ++s_count;
    ESP_LOGI(kTag, "写入：「%s」（%u 采样 @%d Hz，共 %d 条 %.0f KB）", text.c_str(),
             static_cast<unsigned>(samples), rate, s_count, s_bytes / 1024.0);
}

void tts_cache_log_stats()
{
    const uint32_t pct = (s_lookup > 0) ? (s_hit * 100 / s_lookup) : 0;
    ESP_LOGI(kTag, "统计：命中 %u / 查询 %u（%u%%），%d 条 %.0f KB",
             static_cast<unsigned>(s_hit), static_cast<unsigned>(s_lookup),
             static_cast<unsigned>(pct), s_count, s_bytes / 1024.0);
}
