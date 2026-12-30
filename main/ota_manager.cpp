#include "ota_manager.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <string>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "sdkconfig.h"
#include "volume_prompt.h"

namespace {

constexpr const char* kTag = "ota";

enum Cmd : int {
    CMD_NONE = 0,
    CMD_CHECK,
    CMD_START,
    CMD_CANCEL,
};

volatile int      s_state       = OTA_IDLE;
volatile int      s_progress    = 0;
volatile int      s_speed_kbps  = 0;     // 下载速度（KB/s），网页显示用
volatile bool     s_cancel_req  = false;
volatile uint32_t s_image_size  = 0;
char              s_latest[32]  = {0};
char              s_message[128] = {0};
char              s_current[32] = {0};

SemaphoreHandle_t s_signal = nullptr;
volatile int      s_pending_cmd = CMD_NONE;

// 正在下载时的句柄（取消时要用）
esp_https_ota_handle_t s_ota_handle = nullptr;

// 升级生命周期回调（由 main 注册）
void (*s_begin_hook)(const char* version) = nullptr;
void (*s_end_hook)(void) = nullptr;

void lifecycle_begin()
{
    if (s_begin_hook != nullptr) {
        s_begin_hook(s_latest);
    }
}

void lifecycle_end()
{
    if (s_end_hook != nullptr) {
        s_end_hook();
    }
}

void set_message(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void set_message(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_message, sizeof(s_message), fmt, ap);
    va_end(ap);
}

// "1.0.42.03" 这种版本号按数字段比较：a>b 返回 1，相等 0，a<b 返回 -1
int version_compare(const char* a, const char* b)
{
    int av[4] = {0, 0, 0, 0};
    int bv[4] = {0, 0, 0, 0};
    sscanf(a, "%d.%d.%d.%d", &av[0], &av[1], &av[2], &av[3]);
    sscanf(b, "%d.%d.%d.%d", &bv[0], &bv[1], &bv[2], &bv[3]);
    for (int i = 0; i < 4; ++i) {
        if (av[i] != bv[i]) {
            return (av[i] > bv[i]) ? 1 : -1;
        }
    }
    return 0;
}

// ---- 下载清单（很小的 JSON）----
struct Buffer {
    std::string data;
};

esp_err_t http_event(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr) {
        auto* b = static_cast<Buffer*>(evt->user_data);
        if (b->data.size() < 2048) {
            b->data.append(static_cast<const char*>(evt->data), evt->data_len);
        }
    }
    return ESP_OK;
}

struct Manifest {
    std::string app_version;
    uint32_t    app_size = 0;
    std::string app_url;
    // 音量素材（可选字段；服务器清单没有这些字段时只更新固件）
    bool        has_asset = false;
    uint32_t    asset_version = 0;
    uint32_t    asset_size = 0;
    std::string asset_url;
    std::string asset_sha256;    // 小写 hex
};

bool fetch_manifest(Manifest* m)
{
    Buffer buf;
    esp_http_client_config_t cfg = {};
    cfg.url               = CONFIG_AMYAI_OTA_MANIFEST_URL;
    cfg.event_handler     = http_event;
    cfg.user_data         = &buf;
    cfg.timeout_ms        = 8000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        set_message("创建请求失败");
        return false;
    }
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200) {
        set_message("连不上升级服务器（%s，HTTP %d）", esp_err_to_name(err), status);
        return false;
    }
    cJSON* root = cJSON_Parse(buf.data.c_str());
    if (root == nullptr) {
        set_message("服务器清单格式不对");
        return false;
    }
    cJSON* v = cJSON_GetObjectItem(root, "version");
    cJSON* u = cJSON_GetObjectItem(root, "url");
    cJSON* s = cJSON_GetObjectItem(root, "size");
    const bool ok = cJSON_IsString(v) && cJSON_IsString(u);
    if (ok) {
        m->app_version = v->valuestring;
        m->app_url = u->valuestring;
        m->app_size = cJSON_IsNumber(s) ? static_cast<uint32_t>(s->valuedouble) : 0;
    } else {
        set_message("服务器清单缺少 version/url");
    }
    // 可选：音量素材包
    if (ok) {
        cJSON* av = cJSON_GetObjectItem(root, "asset_version");
        cJSON* au = cJSON_GetObjectItem(root, "asset_url");
        cJSON* as = cJSON_GetObjectItem(root, "asset_size");
        cJSON* ah = cJSON_GetObjectItem(root, "asset_sha256");
        if (cJSON_IsNumber(av) && cJSON_IsString(au) && cJSON_IsString(ah)) {
            m->has_asset = true;
            m->asset_version = static_cast<uint32_t>(av->valuedouble);
            m->asset_url = au->valuestring;
            m->asset_size = cJSON_IsNumber(as) ? static_cast<uint32_t>(as->valuedouble) : 0;
            m->asset_sha256 = ah->valuestring;
        }
    }
    cJSON_Delete(root);
    return ok;
}

// ---- 下载并安装 app 固件 ----
// 成功：写完后重启（不返回）；失败：设 s_state/s_message 并返回 false。
// 生命周期回调 / Wi-Fi 省电由调用方（worker CMD_START）统一处理。
bool download_app(const std::string& url)
{
    s_state = OTA_DOWNLOADING;
    s_progress = 0;

    esp_http_client_config_t cfg = {};
    cfg.url               = url.c_str();
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms        = 15000;
    cfg.keep_alive_enable = false;   // 大文件下载，不复用连接
    cfg.buffer_size       = 4096;    // 单次读 4KB（默认 1KB，太碎）

    esp_https_ota_config_t ota_cfg = {};
    ota_cfg.http_config = &cfg;

    esp_err_t err = esp_https_ota_begin(&ota_cfg, &s_ota_handle);
    if (err != ESP_OK || s_ota_handle == nullptr) {
        set_message("开始下载失败（%s）", esp_err_to_name(err));
        s_state = OTA_ERROR;
        s_ota_handle = nullptr;
        return false;
    }

    const int total = esp_https_ota_get_image_size(s_ota_handle);
    if (total > 0) {
        s_image_size = static_cast<uint32_t>(total);
    }
    ESP_LOGI(kTag, "开始下载固件：%d 字节", total);
    // 诊断：把当前信号强度和链路情况打出来，方便判断"慢"是不是信号问题
    {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(kTag, "下载时 Wi-Fi：SSID=%s RSSI=%d dBm 信道=%d",
                     reinterpret_cast<const char*>(ap.ssid), ap.rssi, ap.primary);
        }
    }
    const int64_t dl_t0 = esp_timer_get_time();
    int since_yield = 0;
    int64_t last_sample_us = esp_timer_get_time();
    int     last_sample_bytes = 0;
    while (true) {
        if (s_cancel_req) {
            ESP_LOGW(kTag, "用户取消，中止下载");
            esp_https_ota_abort(s_ota_handle);
            s_ota_handle = nullptr;
            s_state = OTA_CANCELLED;
            set_message("已取消");
            return false;
        }
        err = esp_https_ota_perform(s_ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        const int read = esp_https_ota_get_image_len_read(s_ota_handle);
        if (total > 0) {
            s_progress = static_cast<int>((static_cast<int64_t>(read) * 100) / total);
            if (s_progress > 99) s_progress = 99;
        }
        // ★ 不要每次读都延时：之前每读 1KB 就睡 20ms，把速度锁死在 50KB/s。
        //   现在每读约 16 次（≈64KB）才让出 1 个 tick，既不饿死其他任务也不拖慢下载。
        if (++since_yield >= 16) {
            since_yield = 0;
            vTaskDelay(1);
        }
        // 每 500ms 更新一次速度（KB/s），网页上显示，方便判断网络是否正常
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_sample_us >= 500LL * 1000) {
            const int64_t dt_us = now_us - last_sample_us;
            const int delta = read - last_sample_bytes;
            s_speed_kbps = static_cast<int>((static_cast<int64_t>(delta) * 1000 / 1024) * 1000 / dt_us);
            last_sample_us = now_us;
            last_sample_bytes = read;
        }
    }

    if (err != ESP_OK) {
        ESP_LOGE(kTag, "下载失败：%s", esp_err_to_name(err));
        set_message("下载失败（%s）", esp_err_to_name(err));
        esp_https_ota_abort(s_ota_handle);
        s_ota_handle = nullptr;
        s_state = OTA_ERROR;
        return false;
    }
    if (!esp_https_ota_is_complete_data_received(s_ota_handle)) {
        set_message("固件下载不完整");
        esp_https_ota_abort(s_ota_handle);
        s_ota_handle = nullptr;
        s_state = OTA_ERROR;
        return false;
    }

    err = esp_https_ota_finish(s_ota_handle);   // 校验 + 设置启动分区
    s_ota_handle = nullptr;
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "固件校验/写入失败：%s", esp_err_to_name(err));
        set_message("固件校验失败（%s）", esp_err_to_name(err));
        s_state = OTA_ERROR;
        return false;
    }

    s_progress = 100;
    s_state = OTA_READY;
    set_message("升级完成，正在重启…");
    {
        const int64_t dt_ms = (esp_timer_get_time() - dl_t0) / 1000;
        const int kbps = (dt_ms > 0) ? static_cast<int>((static_cast<int64_t>(total) * 1000 / 1024) / dt_ms) : 0;
        ESP_LOGI(kTag, "下载完成：%d 字节 / %lld ms，平均 %d KB/s", total,
                 static_cast<long long>(dt_ms), kbps);
    }
    ESP_LOGI(kTag, "升级完成，2 秒后重启");
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

// ---- 音量素材包：下载 → 写非活动槽 → sha256 校验 ----
// 槽位：storage 分区 2MB 分两个 1MB 槽（0x0 / 0x100000），开机选版本最新且 CRC 通过的槽。
// 返回 false 时 s_state/s_message 已设置。
constexpr uint32_t kAssetSlotSize = 0x100000;

bool download_asset(const Manifest& m)
{
    const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                           ESP_PARTITION_SUBTYPE_ANY, "storage");
    if (part == nullptr) {
        set_message("找不到素材分区（storage）");
        return false;
    }
    if (m.asset_size < 64 || m.asset_size > kAssetSlotSize) {
        set_message("素材大小不对（%u）", static_cast<unsigned>(m.asset_size));
        return false;
    }
    // 写非活动槽；当前没有有效素材时写槽 0
    const int cur_slot = volume_prompt_active_slot();
    const int dst_slot = (cur_slot == 0) ? 1 : 0;
    const uint32_t dst = (dst_slot == 0) ? 0u : kAssetSlotSize;

    const uint32_t erase_len = (m.asset_size + 4095u) & ~4095u;
    if (esp_partition_erase_range(part, dst, erase_len) != ESP_OK) {
        set_message("擦除素材槽失败");
        return false;
    }

    esp_http_client_config_t cfg = {};
    cfg.url           = m.asset_url.c_str();
    cfg.timeout_ms    = 15000;
    cfg.keep_alive_enable = false;
    cfg.buffer_size   = 4096;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        set_message("创建素材请求失败");
        return false;
    }
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    if (esp_http_client_open(client, 0) != ESP_OK) {
        set_message("连不上素材地址");
        esp_http_client_cleanup(client);
        return false;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        set_message("素材下载 HTTP %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    auto* buf = static_cast<uint8_t*>(malloc(4096));
    if (buf == nullptr) {
        set_message("内存不足");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    psa_crypto_init();   // 幂等
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        ESP_LOGE(kTag, "sha256 初始化失败");
        set_message("素材校验初始化失败");
        free(buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    uint32_t total = 0;
    bool ok = true;
    bool cancelled = false;
    int64_t last_sample_us = esp_timer_get_time();
    int last_sample_bytes = 0;
    while (true) {
        if (s_cancel_req) {
            cancelled = true;
            ok = false;
            break;
        }
        const int r = esp_http_client_read(client, reinterpret_cast<char*>(buf), 4096);
        if (r < 0) {
            ESP_LOGE(kTag, "素材下载失败（errno=%d）", errno);
            set_message("素材下载失败");
            ok = false;
            break;
        }
        if (r == 0) {
            break;   // 读完
        }
        if (total + static_cast<uint32_t>(r) > m.asset_size) {
            set_message("素材比清单大");
            ok = false;
            break;
        }
        if (esp_partition_write(part, dst + total, buf, static_cast<size_t>(r)) != ESP_OK) {
            set_message("素材写入失败");
            ok = false;
            break;
        }
        if (psa_hash_update(&hash, buf, static_cast<size_t>(r)) != PSA_SUCCESS) {
            set_message("素材校验计算失败");
            ok = false;
            break;
        }
        total += static_cast<uint32_t>(r);
        s_progress = static_cast<int>((static_cast<uint64_t>(total) * 100) / m.asset_size);
        if (s_progress > 99) {
            s_progress = 99;
        }
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_sample_us >= 500LL * 1000) {
            const int64_t dt_us = now_us - last_sample_us;
            const int delta = static_cast<int>(total) - last_sample_bytes;
            s_speed_kbps = static_cast<int>((static_cast<int64_t>(delta) * 1000 / 1024) * 1000 / dt_us);
            last_sample_us = now_us;
            last_sample_bytes = static_cast<int>(total);
        }
        vTaskDelay(1);   // 让出 CPU 给网页轮询/看门狗
    }
    uint8_t digest[32] = {};
    size_t digest_len = 0;
    const psa_status_t pst = psa_hash_finish(&hash, digest, sizeof(digest), &digest_len);
    if (pst != PSA_SUCCESS || digest_len != sizeof(digest)) {
        ESP_LOGE(kTag, "sha256 finish 失败（psa=%d）", static_cast<int>(pst));
        set_message("素材校验计算失败");
        ok = false;
    }
    free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (cancelled) {
        s_state = OTA_CANCELLED;
        set_message("已取消");
        return false;
    }
    if (!ok) {
        s_state = OTA_ERROR;
        return false;
    }
    if (total != m.asset_size) {
        set_message("素材下载不完整（%u/%u）", static_cast<unsigned>(total),
                    static_cast<unsigned>(m.asset_size));
        s_state = OTA_ERROR;
        return false;
    }
    char hex[65];
    for (int i = 0; i < 32; ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[64] = '\0';
    if (!m.asset_sha256.empty() && strcasecmp(hex, m.asset_sha256.c_str()) != 0) {
        ESP_LOGE(kTag, "素材校验失败：期望 %s，实际 %s", m.asset_sha256.c_str(), hex);
        set_message("素材校验失败");
        s_state = OTA_ERROR;
        return false;
    }
    uint8_t magic[4] = {};
    if (esp_partition_read(part, dst, magic, sizeof(magic)) != ESP_OK ||
        magic[0] != 'V' || magic[1] != 'O' || magic[2] != 'L' || magic[3] != 'P') {
        set_message("素材文件头不对");
        s_state = OTA_ERROR;
        return false;
    }
    ESP_LOGI(kTag, "音量素材写入槽 %d：%u 字节，sha256=%s", dst_slot,
             static_cast<unsigned>(total), hex);
    s_progress = 100;
    return true;
}

void worker_task(void*)
{
    while (true) {
        xSemaphoreTake(s_signal, portMAX_DELAY);
        const int cmd = s_pending_cmd;
        s_pending_cmd = CMD_NONE;
        switch (cmd) {
            case CMD_CHECK: {
                s_state = OTA_CHECKING;
                s_progress = 0;
                s_message[0] = '\0';
                Manifest m;
                if (!fetch_manifest(&m)) {
                    s_state = OTA_ERROR;
                    break;
                }
                strncpy(s_latest, m.app_version.c_str(), sizeof(s_latest) - 1);
                s_latest[sizeof(s_latest) - 1] = '\0';
                s_image_size = m.app_size;
                const uint32_t cur_asset = volume_prompt_asset_version();
                const bool app_newer = version_compare(s_latest, s_current) > 0;
                const bool asset_newer = m.has_asset && (m.asset_version > cur_asset);
                if (app_newer || asset_newer) {
                    s_state = OTA_AVAILABLE;
                    if (app_newer && asset_newer) {
                        set_message("发现新版本 %s（含音量素材 v%u）", s_latest,
                                    static_cast<unsigned>(m.asset_version));
                    } else if (app_newer) {
                        set_message("发现新版本 %s", s_latest);
                    } else {
                        set_message("发现新音量素材 v%u", static_cast<unsigned>(m.asset_version));
                    }
                    ESP_LOGI(kTag, "发现更新：固件 %s（当前 %s）%s，素材 v%u（当前 v%u）",
                             s_latest, s_current, app_newer ? "要更新" : "无变化",
                             static_cast<unsigned>(m.has_asset ? m.asset_version : 0),
                             static_cast<unsigned>(cur_asset));
                } else {
                    s_state = OTA_UP_TO_DATE;
                    set_message("已是最新版本");
                    ESP_LOGI(kTag, "已是最新：%s（素材 v%u）", s_current,
                             static_cast<unsigned>(cur_asset));
                }
                break;
            }
            case CMD_START: {
                // 先确认清单（页面可能在没检查过的情况下直接点更新）
                Manifest m;
                if (!fetch_manifest(&m)) {
                    s_state = OTA_ERROR;
                    break;
                }
                strncpy(s_latest, m.app_version.c_str(), sizeof(s_latest) - 1);
                s_latest[sizeof(s_latest) - 1] = '\0';
                s_image_size = m.app_size;
                const uint32_t cur_asset = volume_prompt_asset_version();
                const bool app_newer = version_compare(s_latest, s_current) > 0;
                const bool asset_newer = m.has_asset && (m.asset_version > cur_asset);
                if (!app_newer && !asset_newer) {
                    s_state = OTA_UP_TO_DATE;
                    set_message("已是最新版本");
                    break;
                }
                s_cancel_req = false;
                s_state = OTA_DOWNLOADING;
                s_progress = 0;
                // ★ 升级期间全停：停音乐/播报、暂停语音监听、通知主控（由 main 注册的回调实现）
                lifecycle_begin();
                // ★ 关掉 Wi-Fi 省电模式：省电时设备会周期性睡眠，大文件下载吞吐会被压到几十 KB/s
                wifi_ps_type_t old_ps = WIFI_PS_MIN_MODEM;
                const bool ps_saved = (esp_wifi_get_ps(&old_ps) == ESP_OK);
                esp_wifi_set_ps(WIFI_PS_NONE);
                ESP_LOGI(kTag, "OTA 开始：固件%s，素材%s（v%u → v%u）",
                         app_newer ? "要更新" : "无变化",
                         asset_newer ? "要更新" : "无变化",
                         static_cast<unsigned>(cur_asset),
                         static_cast<unsigned>(m.has_asset ? m.asset_version : 0));
                bool ok = true;
                if (asset_newer) {
                    set_message("正在下载音量素材…");
                    ok = download_asset(m);
                }
                if (ok && app_newer) {
                    set_message("正在下载固件…");
                    // 成功会写 app 分区并重启（不返回）；失败返回 false 并已设 state/message
                    ok = download_app(m.app_url);
                }
                if (ps_saved) {
                    esp_wifi_set_ps(old_ps);
                }
                if (!ok) {
                    if (s_cancel_req && s_state != OTA_CANCELLED) {
                        s_state = OTA_CANCELLED;
                        set_message("已取消");
                    }
                    lifecycle_end();
                    break;
                }
                // 只更新了音量素材：重启让开机重新扫描槽位生效
                s_progress = 100;
                s_state = OTA_READY;
                set_message("音量素材已更新，正在重启…");
                ESP_LOGI(kTag, "音量素材已更新，2 秒后重启");
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_restart();
                break;
            }
            case CMD_CANCEL:
                s_cancel_req = true;
                break;
            default:
                break;
        }
    }
}

void post_cmd(int cmd)
{
    s_pending_cmd = cmd;
    if (s_signal != nullptr) {
        xSemaphoreGive(s_signal);
    }
}

}  // namespace

void ota_init()
{
    const esp_app_desc_t* d = esp_app_get_description();
    strncpy(s_current, (d != nullptr) ? d->version : "unknown", sizeof(s_current) - 1);

    s_signal = xSemaphoreCreateBinary();
    if (s_signal == nullptr) {
        ESP_LOGE(kTag, "创建信号量失败，OTA 不可用");
        return;
    }
    xTaskCreate(worker_task, "ota", 8192, nullptr, 3, nullptr);
    ESP_LOGI(kTag, "OTA 就绪：当前版本 %s，清单 %s", s_current,
             CONFIG_AMYAI_OTA_MANIFEST_URL);
}

const char* ota_current_version() { return s_current; }
const char* ota_latest_version()  { return s_latest; }
const char* ota_message()         { return s_message; }
uint32_t    ota_image_size()      { return s_image_size; }
int         ota_state()           { return s_state; }
int         ota_progress()        { return s_progress; }
int         ota_speed_kbps()      { return s_speed_kbps; }

void ota_request_check()  { post_cmd(CMD_CHECK); }
void ota_request_start()  { post_cmd(CMD_START); }
void ota_request_cancel() { post_cmd(CMD_CANCEL); }

void ota_set_lifecycle_hook(void (*on_begin)(const char* version), void (*on_end)(void))
{
    s_begin_hook = on_begin;
    s_end_hook = on_end;
}

void ota_mark_valid_if_pending()
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr) {
        return;
    }
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            ESP_LOGI(kTag, "新固件确认有效（已取消回滚）");
        }
    }
}
