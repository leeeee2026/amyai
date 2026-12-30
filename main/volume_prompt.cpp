#include "volume_prompt.h"

#include <cstring>

#include "audio_hub.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "wake_word.h"

namespace {

constexpr const char* kTag = "volprompt";

constexpr uint32_t kMagic = 0x564F4C50;   // "VOLP"
constexpr uint32_t kVersion = 1;
constexpr int kClipCount = 22;
constexpr int kMaxSentenceSamples = 16000 * 6;   // 最长 6 秒（实际最长约 4.9 秒）
constexpr const char* kPartName = "storage";

// 片段索引约定（与 tools/gen_volume_prompts.py 的 CLIPS 顺序一致）
constexpr int kIdxPrefixQuery = 0;   // 当前音量是百分之
constexpr int kIdxPrefixSet = 1;     // 音量已调到百分之
constexpr int kIdxDigit0 = 2;        // 零；一..九 = 3..11
constexpr int kIdxTen = 12;          // 十
constexpr int kIdxTens20 = 13;       // 二十..九十 = 13..20
constexpr int kIdxHundred = 21;      // 一百

struct ClipRef {
    uint32_t offset;    // 分区内字节偏移
    uint32_t samples;
};

const esp_partition_t* s_part = nullptr;
const uint8_t* s_map = nullptr;          // 分区起始的 mmap 指针
esp_partition_mmap_handle_t s_map_handle = 0;
ClipRef s_clips[kClipCount] = {};
uint32_t s_rate = 16000;
int16_t* s_buf = nullptr;

// 把 0..100 拆成数字段索引（输出最多 2 段，返回段数）
int number_clips(int n, int* out)
{
    if (n <= 0) {
        out[0] = kIdxDigit0;              // 零
        return 1;
    }
    if (n >= 100) {
        out[0] = kIdxHundred;             // 一百
        return 1;
    }
    if (n < 10) {
        out[0] = kIdxDigit0 + n;          // 一..九
        return 1;
    }
    if (n == 10) {
        out[0] = kIdxTen;
        return 1;
    }
    const int tens = n / 10;              // 2..9
    const int ones = n % 10;
    out[0] = kIdxTens20 + (tens - 2);     // 二十..九十
    if (ones == 0) {
        return 1;
    }
    out[1] = kIdxDigit0 + ones;           // 个位
    return 2;
}

}  // namespace

bool volume_prompt_init()
{
    if (s_map != nullptr) {
        return true;
    }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kPartName);
    if (s_part == nullptr) {
        ESP_LOGW(kTag, "找不到 %s 分区：音量播报回退云端 TTS", kPartName);
        return false;
    }
    // 头部：magic(4) version(4) rate(4) count(4) + count×{offset(4) samples(4)}
    uint8_t head[16 + kClipCount * 8] = {};
    if (esp_partition_read(s_part, 0, head, sizeof(head)) != ESP_OK) {
        ESP_LOGW(kTag, "读取素材头部失败：音量播报回退云端 TTS");
        return false;
    }
    uint32_t magic = 0, version = 0, rate = 0, count = 0;
    std::memcpy(&magic, head + 0, 4);
    std::memcpy(&version, head + 4, 4);
    std::memcpy(&rate, head + 8, 4);
    std::memcpy(&count, head + 12, 4);
    if (magic != kMagic || version != kVersion || rate == 0 || count != kClipCount) {
        ESP_LOGW(kTag, "素材头部不对（magic=0x%08x ver=%u rate=%u count=%u）：回退云端 TTS",
                 static_cast<unsigned>(magic), static_cast<unsigned>(version),
                 static_cast<unsigned>(rate), static_cast<unsigned>(count));
        return false;
    }
    uint32_t data_end = 16 + count * 8;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = 0, n = 0;
        std::memcpy(&off, head + 16 + i * 8, 4);
        std::memcpy(&n, head + 16 + i * 8 + 4, 4);
        if (n == 0 || off + n * 2 > s_part->size) {
            ESP_LOGW(kTag, "素材索引 %u 越界（off=%u n=%u）：回退云端 TTS",
                     static_cast<unsigned>(i), static_cast<unsigned>(off),
                     static_cast<unsigned>(n));
            return false;
        }
        s_clips[i] = ClipRef{off, n};
        if (off + n * 2 > data_end) {
            data_end = off + n * 2;
        }
    }
    const void* ptr = nullptr;
    if (esp_partition_mmap(s_part, 0, data_end, ESP_PARTITION_MMAP_DATA, &ptr, &s_map_handle) != ESP_OK ||
        ptr == nullptr) {
        ESP_LOGW(kTag, "映射素材分区失败：回退云端 TTS");
        s_map_handle = 0;
        return false;
    }
    if (s_buf == nullptr) {
        s_buf = static_cast<int16_t*>(heap_caps_malloc(kMaxSentenceSamples * sizeof(int16_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (s_buf == nullptr) {
        ESP_LOGE(kTag, "拼接缓冲分配失败（需要 %d KB PSRAM）", kMaxSentenceSamples * 2 / 1024);
        esp_partition_munmap(s_map_handle);
        s_map_handle = 0;
        return false;
    }
    s_map = static_cast<const uint8_t*>(ptr);
    s_rate = rate;
    ESP_LOGI(kTag, "音量播报素材就绪：%s 分区，%u 段，%u Hz，%u KB",
             kPartName, static_cast<unsigned>(count), static_cast<unsigned>(rate),
             static_cast<unsigned>(data_end / 1024));
    return true;
}

bool volume_prompt_play(int volume, bool for_set)
{
    if (s_map == nullptr || s_buf == nullptr) {
        return false;
    }
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    uint32_t total = 0;
    auto copy_clip = [&](int idx) -> bool {
        if (idx < 0 || idx >= kClipCount) {
            return false;
        }
        const ClipRef& c = s_clips[idx];
        if (total + c.samples > static_cast<uint32_t>(kMaxSentenceSamples)) {
            return false;
        }
        // 直接从 mmap 的 flash 拷（不会关 cache，PSRAM 栈任务也能调）
        std::memcpy(s_buf + total, s_map + c.offset, c.samples * 2);
        total += c.samples;
        return true;
    };
    if (!copy_clip(for_set ? kIdxPrefixSet : kIdxPrefixQuery)) {
        return false;
    }
    int parts[2] = {};
    const int n = number_clips(volume, parts);
    for (int i = 0; i < n; ++i) {
        if (!copy_clip(parts[i])) {
            return false;
        }
    }
    // 尾部补 80ms 静音收尾（避免最后一个字被功放关闭掐掉）
    const uint32_t tail = s_rate * 80 / 1000;
    if (total + tail <= static_cast<uint32_t>(kMaxSentenceSamples)) {
        std::memset(s_buf + total, 0, tail * 2);
        total += tail;
    }
    ESP_LOGI(kTag, "播放音量播报：%d%%（%s，%u 采样）", volume, for_set ? "设置" : "查询",
             static_cast<unsigned>(total));
    wake_pause_listening(true);
    audio_hub_play_pcm(s_buf, total, static_cast<int>(s_rate), AUDIO_PRIO_PROMPT);
    wake_pause_listening(false);
    return true;
}
