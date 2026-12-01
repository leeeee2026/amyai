#include "llm_cache.h"

#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* kTag = "llmcache";

constexpr int kCapacity       = 200;      // 最多缓存多少条
constexpr int kMaxKeyBytes    = 160;      // 单条文本上限（超过就不缓存）
constexpr int kMaxJsonBytes   = 640;      // 单条回复上限
constexpr int kPromoteHits    = 3;        // 命中满 3 次视为"高频"，不再按 TTL 清
constexpr int64_t kTtlMs      = 7LL * 24 * 3600 * 1000;   // 低频项 7 天过期
constexpr int kLogEveryLookups = 10;      // 每 10 次查询打一次统计

struct Entry {
    char*    key   = nullptr;   // 规范化后的用户文本
    char*    json  = nullptr;   // 模型返回的完整 JSON
    uint16_t count = 0;         // 命中次数
    int64_t  last_used = 0;     // 最近命中时间（ms）
    int64_t  created   = 0;     // 写入时间（ms）
};

Entry*   s_entries = nullptr;
int      s_count   = 0;
uint32_t s_hits    = 0;
uint32_t s_lookups = 0;

int64_t now_ms()
{
    return esp_timer_get_time() / 1000;
}

char* dup_psram(const std::string& s)
{
    char* p = static_cast<char*>(heap_caps_malloc(s.size() + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (p == nullptr) {
        p = static_cast<char*>(malloc(s.size() + 1));
    }
    if (p != nullptr) {
        memcpy(p, s.c_str(), s.size() + 1);
    }
    return p;
}

void ensure_storage()
{
    if (s_entries == nullptr) {
        s_entries = static_cast<Entry*>(
            heap_caps_malloc(sizeof(Entry) * kCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_entries == nullptr) {
            s_entries = static_cast<Entry*>(malloc(sizeof(Entry) * kCapacity));
        }
        if (s_entries != nullptr) {
            for (int i = 0; i < kCapacity; ++i) {
                s_entries[i] = Entry{};
            }
            ESP_LOGI(kTag, "缓存就绪：最多 %d 条（%u 字节）", kCapacity,
                     static_cast<unsigned>(sizeof(Entry) * kCapacity));
        } else {
            ESP_LOGE(kTag, "缓存分配失败，本次不启用缓存");
        }
    }
}

void free_entry(Entry& e)
{
    if (e.key != nullptr) {
        free(e.key);
        e.key = nullptr;
    }
    if (e.json != nullptr) {
        free(e.json);
        e.json = nullptr;
    }
    e.count = 0;
    e.last_used = 0;
    e.created = 0;
}

// 找一个空位；没有就淘汰"最不值得留"的（count 升序，其次 last_used 升序）
int find_slot()
{
    if (s_count < kCapacity) {
        return s_count;             // 追加（s_count 之前的位置都有效）
    }
    int worst = 0;
    for (int i = 1; i < kCapacity; ++i) {
        const Entry& a = s_entries[i];
        const Entry& b = s_entries[worst];
        if (a.count < b.count || (a.count == b.count && a.last_used < b.last_used)) {
            worst = i;
        }
    }
    free_entry(s_entries[worst]);
    return worst;
}

// 低频项过期清理：只在缓存接近满时做，避免每次写都扫一遍
void sweep_expired()
{
    if (s_count < kCapacity * 3 / 4) {
        return;
    }
    const int64_t t = now_ms();
    int removed = 0;
    for (int i = 0; i < kCapacity; ++i) {
        Entry& e = s_entries[i];
        if (e.key == nullptr) {
            continue;
        }
        if (e.count < kPromoteHits && t - e.last_used > kTtlMs) {
            free_entry(e);
            ++removed;
        }
    }
    // 清掉的槽位会变成空位，下次写入时复用
    int live = 0;
    for (int i = 0; i < kCapacity; ++i) {
        if (s_entries[i].key != nullptr) {
            ++live;
        }
    }
    s_count = live;
    if (removed > 0) {
        ESP_LOGI(kTag, "清理低频过期项 %d 条（剩余 %d）", removed, live);
    }
}

// 找可用的空槽（从 0 开始找 key==nullptr 的）
int find_free_slot()
{
    for (int i = 0; i < kCapacity; ++i) {
        if (s_entries[i].key == nullptr) {
            return i;
        }
    }
    return -1;
}

}  // namespace

std::string llm_cache_normalize(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        // ASCII：丢掉空白和标点
        if (c < 0x80) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                continue;
            }
            if (c >= 0x21 && c <= 0x7E) {
                // 保留字母数字，丢掉常见 ASCII 标点
                const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                   (c >= 'A' && c <= 'Z');
                if (alnum) {
                    out.push_back(static_cast<char>(c));
                }
            }
            continue;
        }
        // 中文标点（UTF-8 三字节）：，。！？、；：""''（）【】《》…—· 等
        if (i + 2 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned int cp = (c << 16) | (c1 << 8) | c2;
            switch (cp) {
                case 0xEFBC8C:   // ，
                case 0xE38082:   // 。
                case 0xEFBC81:   // ！
                case 0xEFBC9F:   // ？
                case 0xE38081:   // 、
                case 0xEFBC9B:   // ；
                case 0xEFBC9A:   // ：
                case 0xE2809C:   // “
                case 0xE2809D:   // ”
                case 0xE28098:   // ‘
                case 0xE28099:   // ’
                case 0xEFBC88:   // （
                case 0xEFBC89:   // ）
                case 0xE38090:   // 【
                case 0xE38091:   // 】
                case 0xE280A6:   // …
                case 0xE28094:   // —
                case 0xC2B7:     // ·（两字节，单独处理不了，留原样）
                    i += 2;
                    continue;
                default:
                    break;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

bool llm_cache_get(const std::string& text, std::string* json)
{
    ensure_storage();
    if (s_entries == nullptr || json == nullptr) {
        return false;
    }
    const std::string key = llm_cache_normalize(text);
    if (key.empty()) {
        return false;
    }
    ++s_lookups;
    for (int i = 0; i < kCapacity; ++i) {
        Entry& e = s_entries[i];
        if (e.key == nullptr || std::strcmp(e.key, key.c_str()) != 0) {
            continue;
        }
        ++e.count;
        e.last_used = now_ms();
        ++s_hits;
        *json = e.json;
        ESP_LOGI(kTag, "命中：「%s」命中 %u 次，共 %d 条", key.c_str(),
                 static_cast<unsigned>(e.count), s_count);
        if (s_lookups % kLogEveryLookups == 0) {
            llm_cache_log_stats();
        }
        return true;
    }
    ESP_LOGI(kTag, "未命中：「%s」共 %d 条", key.c_str(), s_count);
    if (s_lookups % kLogEveryLookups == 0) {
        llm_cache_log_stats();
    }
    return false;
}

void llm_cache_put(const std::string& text, const std::string& json)
{
    ensure_storage();
    if (s_entries == nullptr) {
        return;
    }
    const std::string key = llm_cache_normalize(text);
    if (key.empty() || key.size() > kMaxKeyBytes || json.empty() || json.size() > kMaxJsonBytes) {
        return;                     // 太长的不缓存（大概率是一次性内容）
    }

    // 已存在就更新
    for (int i = 0; i < kCapacity; ++i) {
        Entry& e = s_entries[i];
        if (e.key != nullptr && std::strcmp(e.key, key.c_str()) == 0) {
            free(e.json);
            e.json = dup_psram(json);
            e.last_used = now_ms();
            return;
        }
    }

    sweep_expired();

    int slot = find_free_slot();
    if (slot < 0) {
        slot = find_slot();         // 满了就淘汰
    }
    if (slot < 0) {
        return;
    }
    Entry& e = s_entries[slot];
    free_entry(e);
    e.key = dup_psram(key);
    e.json = dup_psram(json);
    if (e.key == nullptr || e.json == nullptr) {
        free_entry(e);
        return;
    }
    e.count = 0;
    e.created = now_ms();
    e.last_used = e.created;
    ++s_count;
    ESP_LOGI(kTag, "写入：「%s」（%u 字节，共 %d 条）", key.c_str(),
             static_cast<unsigned>(json.size()), s_count);
}

void llm_cache_log_stats()
{
    const uint32_t pct = (s_lookups > 0) ? (s_hits * 100 / s_lookups) : 0;
    ESP_LOGI(kTag, "统计：命中 %u / 查询 %u（%u%%），当前 %d 条",
             static_cast<unsigned>(s_hits), static_cast<unsigned>(s_lookups),
             static_cast<unsigned>(pct), s_count);
}
