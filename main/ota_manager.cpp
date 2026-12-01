#include "ota_manager.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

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

// 返回 true 表示拿到了清单；url/sha/version 填充
bool fetch_manifest(std::string* version, uint32_t* size, std::string* url)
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
        *version = v->valuestring;
        *url = u->valuestring;
        *size = cJSON_IsNumber(s) ? static_cast<uint32_t>(s->valuedouble) : 0;
    } else {
        set_message("服务器清单缺少 version/url");
    }
    cJSON_Delete(root);
    return ok;
}

// ---- 下载并安装 ----
void do_download(const std::string& url)
{
    s_state = OTA_DOWNLOADING;
    s_progress = 0;
    s_cancel_req = false;

    // ★ 升级期间全停：停音乐/播报、暂停语音监听、通知主控（由 main 注册的回调实现）
    lifecycle_begin();

    // ★ 关掉 Wi-Fi 省电模式：省电时设备会周期性睡眠，大文件下载吞吐会被压到几十 KB/s
    //   （实测 RSSI -74dBm 时尤其明显）。下载完/失败后恢复。
    wifi_ps_type_t old_ps = WIFI_PS_MIN_MODEM;
    const bool ps_saved = (esp_wifi_get_ps(&old_ps) == ESP_OK);
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(kTag, "已关闭 Wi-Fi 省电模式（原值 %d），下载结束恢复", static_cast<int>(old_ps));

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
        if (ps_saved) { esp_wifi_set_ps(old_ps); }
        lifecycle_end();
        return;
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
            if (ps_saved) { esp_wifi_set_ps(old_ps); }
        lifecycle_end();
            return;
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
        if (ps_saved) { esp_wifi_set_ps(old_ps); }
        lifecycle_end();
        return;
    }
    if (!esp_https_ota_is_complete_data_received(s_ota_handle)) {
        set_message("固件下载不完整");
        esp_https_ota_abort(s_ota_handle);
        s_ota_handle = nullptr;
        s_state = OTA_ERROR;
        if (ps_saved) { esp_wifi_set_ps(old_ps); }
        lifecycle_end();
        return;
    }

    err = esp_https_ota_finish(s_ota_handle);   // 校验 + 设置启动分区
    s_ota_handle = nullptr;
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "固件校验/写入失败：%s", esp_err_to_name(err));
        set_message("固件校验失败（%s）", esp_err_to_name(err));
        s_state = OTA_ERROR;
        if (ps_saved) { esp_wifi_set_ps(old_ps); }
        lifecycle_end();
        return;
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
                std::string ver, url;
                uint32_t size = 0;
                if (!fetch_manifest(&ver, &size, &url)) {
                    s_state = OTA_ERROR;
                    break;
                }
                strncpy(s_latest, ver.c_str(), sizeof(s_latest) - 1);
                s_image_size = size;
                if (version_compare(s_latest, s_current) > 0) {
                    s_state = OTA_AVAILABLE;
                    set_message("发现新版本 %s", s_latest);
                    ESP_LOGI(kTag, "发现新版本：%s（当前 %s，%u 字节）",
                             s_latest, s_current, static_cast<unsigned>(size));
                } else {
                    s_state = OTA_UP_TO_DATE;
                    set_message("已是最新版本");
                    ESP_LOGI(kTag, "已是最新：%s", s_current);
                }
                break;
            }
            case CMD_START: {
                // 先确认清单（页面可能在没检查过的情况下直接点更新）
                std::string ver, url;
                uint32_t size = 0;
                if (!fetch_manifest(&ver, &size, &url)) {
                    s_state = OTA_ERROR;
                    break;
                }
                strncpy(s_latest, ver.c_str(), sizeof(s_latest) - 1);
                s_image_size = size;
                if (version_compare(s_latest, s_current) <= 0) {
                    s_state = OTA_UP_TO_DATE;
                    set_message("已是最新版本");
                    break;
                }
                do_download(url);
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
