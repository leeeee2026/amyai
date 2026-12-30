#include "volume_prompt.h"

#include <cstring>

#include "audio_hub.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "wake_word.h"

namespace {

constexpr const char* kTag = "volprompt";

constexpr uint32_t kMagic = 0x564F4C50;   // "VOLP"
constexpr uint32_t kFmtV1 = 1;            // 旧格式：magic fmt rate count + 索引 + PCM（无版本/CRC）
constexpr uint32_t kFmtV2 = 2;            // 新格式：+ asset_version / total_bytes / crc32
constexpr int kClipCount = 22;
constexpr int kMaxSentenceSamples = 16000 * 6;   // 最长 6 秒（实际最长约 4.9 秒）
constexpr const char* kPartName = "storage";

// 素材分区（2MB）按 A/B 两个 1MB 槽位用：OTA 写到非活动槽，开机选版本最新且 CRC 通过的
constexpr uint32_t kSlotBase[2] = {0x000000, 0x100000};
constexpr uint32_t kSlotSize = 0x100000;
constexpr uint32_t kV2HeaderSize = 28;

// 片段索引约定（与 tools/gen_volume_prompts.py 的 CLIPS 顺序一致）
constexpr int kIdxPrefixQuery = 0;   // 当前音量是百分之
constexpr int kIdxPrefixSet = 1;     // 音量已调到百分之
constexpr int kIdxDigit0 = 2;        // 零；一..九 = 3..11
constexpr int kIdxTen = 12;          // 十（13..20 = 二十..九十，见 number_clips）
constexpr int kIdxHundred = 21;      // 一百

struct ClipRef {
    uint32_t offset;    // 槽位内字节偏移（也是 mmap 后的偏移）
    uint32_t samples;
};

const esp_partition_t* s_part = nullptr;
const uint8_t* s_map = nullptr;          // 活动槽映射指针（槽位起始）
esp_partition_mmap_handle_t s_map_handle = 0;
ClipRef s_clips[kClipCount] = {};
uint32_t s_rate = 16000;
int s_slot = -1;                         // 活动槽（0/1，-1=无）
uint32_t s_asset_version = 0;            // 活动素材版本（旧格式为 0）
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
    const int tens = n / 10;              // 1..9
    const int ones = n % 10;
    out[0] = kIdxTen + (tens - 1);        // 十 / 二十..九十（kIdxTen=12，+1..8 → 13..20）
    if (ones == 0) {
        return 1;
    }
    out[1] = kIdxDigit0 + ones;           // 个位
    return 2;
}

// 探测一个槽位：头部/索引/CRC 合法则返回 true 并填出
struct SlotInfo {
    int slot = -1;
    uint32_t version = 0;
    uint32_t rate = 16000;
    uint32_t total = 0;
    ClipRef clips[kClipCount] = {};
};

bool probe_slot(int slot, SlotInfo* out)
{
    const uint32_t base = kSlotBase[slot];
    uint8_t head[kV2HeaderSize + kClipCount * 8] = {};
    if (esp_partition_read(s_part, base, head, sizeof(head)) != ESP_OK) {
        return false;
    }
    uint32_t magic = 0, fmt = 0, rate = 0, count = 0;
    std::memcpy(&magic, head + 0, 4);
    std::memcpy(&fmt, head + 4, 4);
    std::memcpy(&rate, head + 8, 4);
    std::memcpy(&count, head + 12, 4);
    if (magic != kMagic || rate == 0 || count != kClipCount) {
        return false;
    }
    uint32_t hdr = 0;
    uint32_t version = 0;
    uint32_t total = 0;
    uint32_t want_crc = 0;
    if (fmt == kFmtV2) {
        hdr = kV2HeaderSize;
        std::memcpy(&version, head + 16, 4);
        std::memcpy(&total, head + 20, 4);
        std::memcpy(&want_crc, head + 24, 4);
        if (total < hdr + kClipCount * 8 || total > kSlotSize) {
            return false;
        }
    } else if (fmt == kFmtV1) {
        hdr = 16;
        version = 0;
        total = kSlotSize;   // 旧格式没有总长，只按索引检查边界
    } else {
        return false;
    }

    uint32_t data_end = hdr + kClipCount * 8;
    for (int i = 0; i < kClipCount; ++i) {
        uint32_t off = 0, n = 0;
        std::memcpy(&off, head + hdr + i * 8, 4);
        std::memcpy(&n, head + hdr + i * 8 + 4, 4);
        if (n == 0 || off + n * 2 > total) {
            return false;
        }
        out->clips[i] = ClipRef{off, n};
        if (off + n * 2 > data_end) {
            data_end = off + n * 2;
        }
    }
    if (fmt == kFmtV1) {
        total = data_end;
    }

    if (fmt == kFmtV2) {
        // CRC32 覆盖 [28, total)：索引 + PCM
        static uint8_t crc_buf[4096];
        uint32_t crc = 0;
        uint32_t pos = hdr;
        while (pos < total) {
            uint32_t n = total - pos;
            if (n > sizeof(crc_buf)) {
                n = sizeof(crc_buf);
            }
            if (esp_partition_read(s_part, base + pos, crc_buf, n) != ESP_OK) {
                return false;
            }
            crc = esp_crc32_le(crc, crc_buf, n);
            pos += n;
        }
        if (crc != want_crc) {
            return false;
        }
    }

    out->slot = slot;
    out->version = version;
    out->rate = rate;
    out->total = total;
    return true;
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
    // 扫描两个槽位，选「版本最新且校验通过」的（旧格式版本算 0）
    SlotInfo best;
    SlotInfo cand;
    for (int slot = 0; slot < 2; ++slot) {
        if (probe_slot(slot, &cand) && (best.slot < 0 || cand.version > best.version)) {
            best = cand;
        }
    }
    if (best.slot < 0) {
        ESP_LOGW(kTag, "%s 分区没有可用素材（v1/v2 都不匹配）：音量播报回退云端 TTS", kPartName);
        return false;
    }
    const void* ptr = nullptr;
    if (esp_partition_mmap(s_part, kSlotBase[best.slot], best.total, ESP_PARTITION_MMAP_DATA,
                           &ptr, &s_map_handle) != ESP_OK ||
        ptr == nullptr) {
        ESP_LOGW(kTag, "映射素材槽失败：音量播报回退云端 TTS");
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
    s_rate = best.rate;
    s_slot = best.slot;
    s_asset_version = best.version;
    std::memcpy(s_clips, best.clips, sizeof(s_clips));
    ESP_LOGI(kTag, "音量播报素材就绪：slot%d v%u，%s 分区，%u 段，%u Hz，%u KB",
             s_slot, static_cast<unsigned>(s_asset_version), kPartName,
             static_cast<unsigned>(kClipCount), static_cast<unsigned>(best.rate),
             static_cast<unsigned>(best.total / 1024));
    return true;
}

int volume_prompt_active_slot()
{
    return s_slot;
}

uint32_t volume_prompt_asset_version()
{
    return s_asset_version;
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
