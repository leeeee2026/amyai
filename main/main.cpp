// amyai —— ESP32-S3 Wi-Fi 上网示例（C++）
//
// 流程：NVS -> netif/event loop -> Wi-Fi STA -> 扫描或连接 -> 获取 IP -> DNS + HTTP 验证上网
// 未配置 SSID 时会自动扫描附近网络并打印列表，方便直接照着填。
// 断线自动重连；联网后每 15 秒打印一次连接质量并重新验证外网。
//
// 编译前请先执行 `idf.py menuconfig` -> "Amyai 配置" 填写 Wi-Fi 名称与密码。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"

#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "sdkconfig.h"

#include "cJSON.h"
#include "mdns.h"
#include "volume_prompt.h"
#include "asr_client.h"
#include "diag.h"
#include "llm_client.h"
#include "reply_player.h"
#include "tts_client.h"
#include "local_cue.h"
#include "local_asr.h"
#include "music_player.h"
#include "uart_link.h"
#include "wake_word.h"
#include "audio_hub.h"
#include "device_cfg.h"
#include "tts_cache.h"
#include "web_portal.h"
#include "ota_manager.h"
#include "wifi_prov.h"

namespace {

constexpr const char* kTag = "amyai";

// 本轮录音是不是用户主动喊唤醒词触发的（用来区分"音乐窗口自动监听"）
static bool g_from_wake = false;

// 网络是否已就绪（连上 WiFi 且拿到 IP 后才允许语音交互）
static volatile bool g_net_ready = false;

// 产品介绍（问"你能干什么"时播报）
constexpr const char* kIntroText =
    "我可以用声音控制按摩椅。比如说：按按肩膀、力度重一点、腿抬高一点、"
    "开个热敷、来个二十分钟，我都能听懂。";

// 用来验证外网的 HTTP 站点（纯 HTTP，不需要证书）
constexpr const char* kTestHost = "www.baidu.com";
constexpr const char* kTestUrl  = "http://www.baidu.com/";

constexpr EventBits_t kGotIpBit  = BIT0;
constexpr EventBits_t kFailedBit = BIT1;

// 重连参数已移到 WifiStation::reconnect_task（指数退避，永不放弃）
constexpr int kConnectTimeoutMs = 30000;
constexpr int kHttpTimeoutMs    = 8000;
constexpr int kPsramCheckMs     = 15000;

// ---------------------------------------------------------------------------
// Wi-Fi STA
// ---------------------------------------------------------------------------
// 把常见的断开原因码翻译成人话
const char* reason_name(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:          return "找不到这个 AP（名称写错/信号太弱/只有 5GHz）";
    case WIFI_REASON_AUTH_FAIL:            return "认证失败（密码错误）";
    case WIFI_REASON_ASSOC_FAIL:           return "关联失败";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:    return "握手超时（密码错误或信号差）";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "四次握手超时（密码错误）";
    case WIFI_REASON_CONNECTION_FAIL:      return "连接失败";
    case WIFI_REASON_BEACON_TIMEOUT:       return "心跳超时（AP 掉线/信号差）";
    case WIFI_REASON_AUTH_EXPIRE:          return "认证过期";
    default:                               return "其他原因";
    }
}

// 手机是否接入了我们自己的 AP（阶段 2：扫码进入配置页的触发条件）
volatile bool g_ap_client_connected = false;

void on_ap_client_event(void* /*arg*/, esp_event_base_t base, int32_t id, void* data)
{
    if (base != WIFI_EVENT) {
        return;
    }
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        g_ap_client_connected = true;
        ESP_LOGW(kTag, "检测到手机接入设备 AP");
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        g_ap_client_connected = false;
        ESP_LOGW(kTag, "手机已断开设备 AP");
    }
    (void)data;
}

class WifiStation {
public:
    // 网络栈 + Wi-Fi 初始化，不涉及具体 AP（也不启动 Wi-Fi）
    esp_err_t init();

    // 启动 Wi-Fi。配网流程内部会自己调用 esp_wifi_start()，
    // 所以非配网路径才需要显式调这个；重复调用是安全的。
    void start();

    // 设置目标 AP 并开始连接
    esp_err_t connect(const char* ssid, const char* password);

    // 等待拿到 IP，超时返回 false
    bool wait_for_ip(TickType_t ticks);

    bool connected() const { return connected_; }

    // 打印当前 IP / 网关 / 信号强度
    void log_link_info() const;

    // 扫描附近网络并打印（未配置 SSID 或连接失败时用）
    void scan_nearby();

private:
    static void on_wifi_event(void* ctx, esp_event_base_t base, int32_t id, void* data);
    static void on_ip_event(void* ctx, esp_event_base_t base, int32_t id, void* data);
    static void reconnect_task(void* ctx);      // 断线守护：指数退避重连，永不放弃

    esp_netif_t* netif_    = nullptr;
    EventGroupHandle_t ev_ = nullptr;
    TaskHandle_t sup_      = nullptr;
    volatile bool connected_ = false;
    bool has_config_       = false;
    int retry_             = 0;
};

esp_err_t WifiStation::init()
{
    ev_ = xEventGroupCreate();
    if (ev_ == nullptr) {
        ESP_LOGE(kTag, "创建事件组失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "创建默认事件循环失败: %s", esp_err_to_name(err));
        return err;
    }

    netif_ = esp_netif_create_default_wifi_sta();
    if (netif_ == nullptr) {
        ESP_LOGE(kTag, "创建 STA 网络接口失败");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiStation::on_wifi_event, this, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &WifiStation::on_ip_event, this, nullptr));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    return ESP_OK;
}

void WifiStation::start()
{
    // 注意：network_prov_mgr_start_provisioning() 内部会自己 esp_wifi_start()，
    // 如果这里提前启动过，配网会因为 "Failed to start Wi-Fi" 直接失败。
    // 所以 init() 只初始化，真正启动放在这里，且允许重复调用。
    const esp_err_t err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
        ESP_LOGE(kTag, "启动 Wi-Fi 失败: %s", esp_err_to_name(err));
        return;
    }

    // 关闭省电模式，降低延迟
    esp_wifi_set_ps(WIFI_PS_NONE);

    // 发射功率拉到最大（单位 0.25dBm，80 = 20dBm）：
    // 信号弱时主要靠这一点提升上行 ACK 的成功率
    esp_wifi_set_max_tx_power(80);

    // ★ 断线守护任务：一次创建，长期运行。
    //   设备放在客厅，路由器重启/信号抖动很常见，必须能自己缓过来。
    if (sup_ == nullptr) {
        xTaskCreate(reconnect_task, "wifi_sup", 3072, this, 3, &sup_);
    }
}

// 指数退避重连：2s → 4s → 8s → 16s → 30s → 60s（封顶），永不放弃
void WifiStation::reconnect_task(void* ctx)
{
    auto* self = static_cast<WifiStation*>(ctx);
    int attempt = 0;
    vTaskDelay(pdMS_TO_TICKS(1000));       // 等首次连接流程走完再开始监视
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (self->connected_) {
            attempt = 0;
            continue;
        }
        if (!self->has_config_) {
            continue;                       // 还没配网，由配网流程负责
        }
        int delay_s = 2 << (attempt < 5 ? attempt : 5);   // 2/4/8/16/32/64
        if (delay_s > 60) {
            delay_s = 60;
        }
        ++attempt;
        ESP_LOGW(kTag, "Wi-Fi 未连接，%d 秒后第 %d 次重连", delay_s, attempt);
        vTaskDelay(pdMS_TO_TICKS(delay_s * 1000));
        if (self->connected_) {
            attempt = 0;
            continue;
        }
        // 有的失败状态必须先断开再连，否则一直返回 ESP_ERR_WIFI_STATE
        esp_wifi_disconnect();
        esp_wifi_connect();
    }
}

esp_err_t WifiStation::connect(const char* ssid, const char* password)
{
    wifi_config_t wifi_cfg{};
    std::strncpy(reinterpret_cast<char*>(wifi_cfg.sta.ssid), ssid,
                 sizeof(wifi_cfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(wifi_cfg.sta.password), password,
                 sizeof(wifi_cfg.sta.password) - 1);

    if (password == nullptr || password[0] == '\0') {
        ESP_LOGW(kTag, "密码为空，按开放网络处理");
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    } else {
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    }
    wifi_cfg.sta.pmf_cfg.capable  = true;
    wifi_cfg.sta.pmf_cfg.required = false;

    has_config_ = true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    ESP_LOGI(kTag, "正在连接 Wi-Fi: \"%s\" ...", ssid);
    return esp_wifi_connect();
}

bool WifiStation::wait_for_ip(TickType_t ticks)
{
    EventBits_t bits = xEventGroupWaitBits(ev_, kGotIpBit | kFailedBit,
                                           pdFALSE, pdFALSE, ticks);
    return (bits & kGotIpBit) != 0;
}

void WifiStation::on_wifi_event(void* ctx, esp_event_base_t /*base*/, int32_t id, void* data)
{
    auto* self = static_cast<WifiStation*>(ctx);

    if (id == WIFI_EVENT_STA_START) {
        // 只有配置好 AP 才自动连接，否则留给扫描流程
        if (self->has_config_) {
            esp_wifi_connect();
        }
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        self->connected_ = false;
        if (!self->has_config_) {
            return;
        }
        const auto* evt = static_cast<const wifi_event_sta_disconnected_t*>(data);
        ESP_LOGW(kTag, "连接断开，原因码=%d (%s)", evt->reason, reason_name(evt->reason));
        // ★ 不在事件回调里重连（这里阻塞会卡住 WiFi 事件任务）。
        //   交给守护任务做指数退避重连，永不放弃。
    }
}

// mDNS：让手机/电脑在同一 Wi-Fi 下用 http://amy.local/ 访问设备，不用记 IP。
// 只在拿到 IP 后启动一次；断线重连不用重启 mDNS（组件会自己重新宣告）。
static void start_mdns_once()
{
    static bool started = false;
    if (started) {
        return;
    }
    const esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "mDNS 初始化失败: %s", esp_err_to_name(err));
        return;
    }
    started = true;
    mdns_hostname_set("amy");            // -> http://amy.local/
    mdns_instance_name_set("Amyai 按摩椅");
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    ESP_LOGI(kTag, "mDNS 已启动：http://amy.local/");
}

void WifiStation::on_ip_event(void* ctx, esp_event_base_t /*base*/, int32_t id, void* data)
{
    auto* self = static_cast<WifiStation*>(ctx);

    if (id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<const ip_event_got_ip_t*>(data);
        self->connected_ = true;
        self->retry_     = 0;
        ESP_LOGI(kTag, "已获取 IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(self->ev_, kGotIpBit);
        start_mdns_once();   // 手机同 Wi-Fi 下可用 http://amy.local/ 访问
    }
}

void WifiStation::log_link_info() const
{
    esp_netif_ip_info_t info{};
    if (netif_ != nullptr && esp_netif_get_ip_info(netif_, &info) == ESP_OK) {
        ESP_LOGI(kTag, "IP=" IPSTR "  网关=" IPSTR "  掩码=" IPSTR,
                 IP2STR(&info.ip), IP2STR(&info.gw), IP2STR(&info.netmask));
    }

    wifi_ap_record_t ap{};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        ESP_LOGI(kTag, "AP=\"%s\"  信道=%d  信号=%d dBm",
                 reinterpret_cast<const char*>(ap.ssid), ap.primary, ap.rssi);
    }
}

void WifiStation::scan_nearby()
{
    // 先停掉连接/重连，否则扫描会和连接流程互相干扰，可能扫不到任何 AP
    has_config_ = false;
    connected_  = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));

    wifi_scan_config_t scan_cfg{};
    scan_cfg.show_hidden = false;

    ESP_LOGI(kTag, "开始扫描附近 2.4GHz 网络（约 3 秒）...");
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "扫描失败: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        ESP_LOGW(kTag, "没有扫到任何网络");
        return;
    }

    // ★ 放 PSRAM：扫描记录可能几十 KB，别占内部 RAM
    auto* records = static_cast<wifi_ap_record_t*>(
        heap_caps_calloc(ap_num, sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (records == nullptr) {
        records = static_cast<wifi_ap_record_t*>(std::calloc(ap_num, sizeof(wifi_ap_record_t)));
    }
    if (records == nullptr) {
        ESP_LOGE(kTag, "内存不足");
        return;
    }

    esp_wifi_scan_get_ap_records(&ap_num, records);

    ESP_LOGI(kTag, "附近共 %u 个网络：", static_cast<unsigned>(ap_num));
    for (int i = 0; i < ap_num; ++i) {
        ESP_LOGI(kTag, "  [%2d] %-32s %4d dBm  信道 %2d  %s",
                 i + 1,
                 reinterpret_cast<const char*>(records[i].ssid),
                 records[i].rssi,
                 records[i].primary,
                 records[i].authmode == WIFI_AUTH_OPEN ? "开放" : "加密");
    }

    std::free(records);
    ESP_LOGI(kTag, "把要连的名称和密码填到 menuconfig -> Amyai 配置");
}

// ---------------------------------------------------------------------------
// 联网检测：DNS 解析 + HTTP GET
// ---------------------------------------------------------------------------
bool resolve_host(const char* host)
{
    struct addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    const int rc = getaddrinfo(host, "80", &hints, &res);
    if (rc != 0 || res == nullptr) {
        ESP_LOGE(kTag, "DNS 解析 %s 失败", host);
        return false;
    }
    freeaddrinfo(res);
    ESP_LOGI(kTag, "DNS 解析 %s 成功", host);
    return true;
}

bool http_get_test(const char* url, int* status_code)
{
    esp_http_client_config_t cfg{};
    cfg.url               = url;
    cfg.timeout_ms        = kHttpTimeoutMs;
    cfg.keep_alive_enable = false;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGE(kTag, "创建 HTTP 客户端失败");
        return false;
    }

    bool ok = false;
    // 只取响应头，不下载网页正文（正文有几百 KB，纯属浪费）
    if (esp_http_client_open(client, 0) == ESP_OK) {
        const int content_len = esp_http_client_fetch_headers(client);
        *status_code = esp_http_client_get_status_code(client);
        ESP_LOGI(kTag, "HTTP GET %s -> 状态码 %d，正文 %d 字节（未下载）",
                 url, *status_code, content_len);
        esp_http_client_close(client);
        ok = (*status_code > 0);
    } else {
        ESP_LOGE(kTag, "HTTP GET %s 连接失败", url);
    }

    esp_http_client_cleanup(client);
    return ok;
}

bool check_internet()
{
    if (!resolve_host(kTestHost)) {
        ESP_LOGE(kTag, "结论：未连通外网（DNS 失败）");
        return false;
    }

    int status = 0;
    if (http_get_test(kTestUrl, &status)) {
        ESP_LOGI(kTag, "结论：外网可用 ✅");
        // 新固件（OTA 后首次启动）联网成功 → 确认有效，取消自动回滚
        ota_mark_valid_if_pending();
        return true;
    }
    ESP_LOGE(kTag, "结论：DNS 通了但 HTTP 不通（可能有强制门户/防火墙）");
    return false;
}

// 模型偶尔会把同一个动作输出两遍（会让力度加两次），这里去重
void dedupe_actions(cJSON* obj)
{
    cJSON* acts = cJSON_GetObjectItem(obj, "actions");
    if (!cJSON_IsArray(acts)) {
        return;
    }
    cJSON* uniq = cJSON_CreateArray();
    const int n = cJSON_GetArraySize(acts);
    for (int i = 0; i < n; ++i) {
        cJSON* a = cJSON_GetArrayItem(acts, i);
        char* sa = cJSON_PrintUnformatted(a);
        bool dup = false;
        const int m = cJSON_GetArraySize(uniq);
        for (int j = 0; j < m; ++j) {
            char* sb = cJSON_PrintUnformatted(cJSON_GetArrayItem(uniq, j));
            if (sb != nullptr && sa != nullptr && std::strcmp(sa, sb) == 0) {
                dup = true;
            }
            if (sb != nullptr) cJSON_free(sb);
            if (dup) break;
        }
        if (sa != nullptr) cJSON_free(sa);
        if (!dup) {
            cJSON_AddItemToArray(uniq, cJSON_Duplicate(a, 1));
        }
    }
    const int removed = n - cJSON_GetArraySize(uniq);
    cJSON_DeleteItemFromObject(obj, "actions");
    cJSON_AddItemToObject(obj, "actions", uniq);
    if (removed > 0) {
        ESP_LOGW(kTag, "模型输出了 %d 个重复动作，已去重", removed);
    }
}

// ---------------------------------------------------------------------------
// 大模型指令校验（v2：部位/力度/速度/手法/热敷/零重力/足底滚轮/角度/程序）
// ---------------------------------------------------------------------------
namespace {

const char* const kZones[] = {"neck", "shoulder", "back", "waist", "hip",
                              "leg", "foot", "arm", "full"};
const char* const kModes[] = {"knead", "tap", "press", "knead_tap", "shiatsu", "stretch"};
const char* const kPrograms[] = {
    "sleep", "relax", "neck", "back", "waist", "leg", "foot", "full",
    "office", "sport", "stretch", "heat", "zero_g", "knead", "tap", "shiatsu",
    "morning", "night", "elder", "female", "male", "quick", "deep", "gentle",
};

bool in_list(const char* v, const char* const* arr, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (std::strcmp(v, arr[i]) == 0) return true;
    }
    return false;
}

// 取整数并检查范围
bool need_int(cJSON* o, const char* key, int lo, int hi)
{
    cJSON* it = cJSON_GetObjectItem(o, key);
    if (!cJSON_IsNumber(it)) {
        ESP_LOGW(kTag, "[校验] [REJECT] 缺少或非数字字段 %s", key);
        return false;
    }
    const int v = it->valueint;
    if (v < lo || v > hi) {
        ESP_LOGW(kTag, "[校验] [REJECT] %s=%d 超出范围 %d..%d", key, v, lo, hi);
        return false;
    }
    return true;
}

bool need_bool(cJSON* o, const char* key)
{
    cJSON* it = cJSON_GetObjectItem(o, key);
    if (!cJSON_IsBool(it)) {
        ESP_LOGW(kTag, "[校验] [REJECT] 缺少或非布尔字段 %s", key);
        return false;
    }
    return true;
}

bool need_enum(cJSON* o, const char* key, const char* const* arr, size_t n)
{
    cJSON* it = cJSON_GetObjectItem(o, key);
    if (!cJSON_IsString(it) || !in_list(it->valuestring, arr, n)) {
        ESP_LOGW(kTag, "[校验] [REJECT] 字段 %s 取值非法", key);
        return false;
    }
    return true;
}

bool check_zones(cJSON* o, bool required)
{
    cJSON* z = cJSON_GetObjectItem(o, "zones");
    if (!cJSON_IsArray(z) || cJSON_GetArraySize(z) == 0) {
        if (required) {
            ESP_LOGW(kTag, "[校验] [REJECT] 缺少 zones 数组");
            return false;
        }
        return true;   // 可选
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, z) {
        if (!cJSON_IsString(item) || !in_list(item->valuestring, kZones,
                                              sizeof(kZones) / sizeof(kZones[0]))) {
            ESP_LOGW(kTag, "[校验] [REJECT] zones 里有非法部位");
            return false;
        }
    }
    return true;
}

bool validate_obj(cJSON* o)
{
    cJSON* cmd = cJSON_GetObjectItem(o, "cmd");
    if (!cJSON_IsString(cmd)) {
        ESP_LOGW(kTag, "[校验] [REJECT] 缺少 cmd");
        return false;
    }
    const char* c = cmd->valuestring;

    if (!std::strcmp(c, "start") || !std::strcmp(c, "stop") || !std::strcmp(c, "pause") ||
        !std::strcmp(c, "resume") || !std::strcmp(c, "query_status") || !std::strcmp(c, "unknown")) {
        return true;
    }
    if (!std::strcmp(c, "set_zone"))   return check_zones(o, true);
    if (!std::strcmp(c, "set_intensity"))    return need_int(o, "level", 1, 5);
    if (!std::strcmp(c, "adjust_intensity")) return need_int(o, "delta", -2, 2) && check_zones(o, false);
    if (!std::strcmp(c, "set_speed"))        return need_int(o, "level", 1, 5);
    if (!std::strcmp(c, "adjust_speed"))     return need_int(o, "delta", -2, 2);
    if (!std::strcmp(c, "set_mode"))
        return need_enum(o, "mode", kModes, sizeof(kModes) / sizeof(kModes[0]));
    if (!std::strcmp(c, "set_heat") || !std::strcmp(c, "set_zero_gravity") ||
        !std::strcmp(c, "set_foot_roller")) {
        return need_bool(o, "on");
    }
    if (!std::strcmp(c, "set_airbag"))    return need_int(o, "level", 0, 5);
    if (!std::strcmp(c, "set_recline"))   return need_int(o, "angle", 100, 170);
    if (!std::strcmp(c, "adjust_recline")) return need_int(o, "delta", -30, 30);
    if (!std::strcmp(c, "set_leg_rest"))  return need_int(o, "angle", 0, 90);
    if (!std::strcmp(c, "adjust_leg_rest")) return need_int(o, "delta", -30, 30);
    if (!std::strcmp(c, "set_time"))      return need_int(o, "minutes", 5, 60);
    if (!std::strcmp(c, "set_program")) {
        return need_enum(o, "program", kPrograms, sizeof(kPrograms) / sizeof(kPrograms[0]));
    }

    ESP_LOGW(kTag, "[校验] [REJECT] 未知 cmd=\"%s\"", c);
    return false;
}

}  // namespace

// 用"指令内容"生成缓存 key：字段顺序固定，同一动作永远得到同一个 key，
// 这样即使大模型的措辞变了，音频缓存也能命中。
static std::string build_ctrl_key(const char* json)
{
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return std::string(json);
    }
    std::string k;
    static const char* kFields[] = {"cmd", "delta", "level", "angle", "minutes",
                                    "program", "mode", "on", "zones"};
    for (const char* f : kFields) {
        cJSON* v = cJSON_GetObjectItem(root, f);
        if (v == nullptr) {
            continue;
        }
        k += f;
        k += '=';
        if (cJSON_IsString(v)) {
            k += v->valuestring;
        } else if (cJSON_IsBool(v)) {
            k += cJSON_IsTrue(v) ? "1" : "0";
        } else if (cJSON_IsNumber(v)) {
            k += std::to_string(static_cast<int>(v->valuedouble));
        } else if (cJSON_IsArray(v)) {
            for (int i = 0; i < cJSON_GetArraySize(v); ++i) {
                cJSON* e = cJSON_GetArrayItem(v, i);
                if (cJSON_IsString(e)) {
                    k += e->valuestring;
                    k += ',';
                }
            }
        }
        k += ';';
    }
    cJSON_Delete(root);
    return k;
}

// 控制类指令的"统一回执话术"：同一动作永远同一句话，方便用同一份音频缓存。
static std::string canonical_ctrl_reply(const char* json)
{
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return "好的，马上为您调整";
    }
    cJSON* c = cJSON_GetObjectItem(root, "cmd");
    const std::string cmd = cJSON_IsString(c) ? c->valuestring : "";

    auto num = [root](const char* k, int def) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        return cJSON_IsNumber(v) ? static_cast<int>(v->valuedouble) : def;
    };
    auto on = [root](const char* k) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        return cJSON_IsTrue(v);
    };
    auto zone_cn = [](const std::string& z) -> std::string {
        if (z == "neck") return "颈部";
        if (z == "shoulder") return "肩部";
        if (z == "back") return "背部";
        if (z == "waist") return "腰部";
        if (z == "hip") return "臀部";
        if (z == "leg") return "腿部";
        if (z == "foot") return "脚部";
        if (z == "arm") return "手臂";
        if (z == "full") return "全身";
        return "该";
    };

    std::string out;
    if (cmd == "start") {
        out = "已为您开始按摩";
    } else if (cmd == "stop") {
        out = "已为您停止按摩";
    } else if (cmd == "pause") {
        out = "已为您暂停";
    } else if (cmd == "resume") {
        out = "已为您继续";
    } else if (cmd == "adjust_intensity") {
        out = (num("delta", 1) >= 0) ? "已为您调重一点" : "已为您调轻一点";
    } else if (cmd == "set_intensity") {
        out = "力度已调到" + std::to_string(num("level", 3)) + "档";
    } else if (cmd == "adjust_speed") {
        out = (num("delta", 1) >= 0) ? "已为您加快" : "已为您放慢";
    } else if (cmd == "set_speed") {
        out = "速度已调到" + std::to_string(num("level", 2)) + "档";
    } else if (cmd == "set_zone") {
        std::string zone;
        cJSON* z = cJSON_GetObjectItem(root, "zones");
        if (cJSON_IsArray(z) && cJSON_GetArraySize(z) > 0) {
            cJSON* e = cJSON_GetArrayItem(z, 0);
            if (cJSON_IsString(e)) zone = e->valuestring;
        } else {
            cJSON* z1 = cJSON_GetObjectItem(root, "zone");
            if (cJSON_IsString(z1)) zone = z1->valuestring;
        }
        out = "已为您切换到" + zone_cn(zone) + "部位";
    } else if (cmd == "set_mode") {
        out = "已为您切换手法";
    } else if (cmd == "set_heat") {
        out = on("on") ? "已为您打开热敷" : "已为您关闭热敷";
    } else if (cmd == "set_zero_gravity") {
        out = on("on") ? "已开启零重力" : "已关闭零重力";
    } else if (cmd == "set_foot_roller") {
        out = on("on") ? "已开启足底滚轮" : "已关闭足底滚轮";
    } else if (cmd == "set_airbag") {
        out = "气囊强度已调整";
    } else if (cmd == "adjust_recline") {
        out = (num("delta", 1) >= 0) ? "已为您升起靠背" : "已为您放低靠背";
    } else if (cmd == "set_recline") {
        out = "靠背角度已调整";
    } else if (cmd == "adjust_leg_rest") {
        out = (num("delta", 1) >= 0) ? "已为您抬起腿托" : "已为您放下腿托";
    } else if (cmd == "set_leg_rest") {
        out = "腿托角度已调整";
    } else if (cmd == "set_time") {
        out = "时长已设置";
    } else if (cmd == "set_program") {
        out = "已为您切换模式";
    } else if (cmd == "query_status") {
        out = "正在为您查询";
    } else {
        out = "好的，马上为您调整";
    }
    cJSON_Delete(root);
    return out;
}

// 播放控制类回执：本地命令词命中和云端控制类共用同一份缓存（key = 指令内容）。
// 命中 → 直接播 PCM；未命中 → 合成统一话术、存缓存、再播。
static bool play_ctrl_reply(const std::string& cmd_json)
{
    const std::string key = build_ctrl_key(cmd_json.c_str());
    const int16_t* pcm = nullptr;
    size_t n = 0;
    int rate = 0;

    if (!tts_cache_get(key, &pcm, &n, &rate)) {
        const std::string text = canonical_ctrl_reply(cmd_json.c_str());
        if (!tts_render(text, &pcm, &n, &rate)) {
            ESP_LOGW(kTag, "【回执】合成失败：%s", text.c_str());
            return false;
        }
        tts_cache_put(key, pcm, n, rate);
    }
    ESP_LOGI(kTag, "【回执】key=%s", key.c_str());
    wake_pause_listening(true);
    audio_hub_play_pcm(pcm, n, rate, AUDIO_PRIO_PROMPT);
    wake_pause_listening(false);
    return true;
}

bool validate_command(const std::string& text)
{
    cJSON* root = cJSON_Parse(text.c_str());
    if (root == nullptr) {
        ESP_LOGW(kTag, "[校验] [REJECT] 不是合法 JSON");
        return false;
    }

    bool ok = true;
    cJSON* actions = cJSON_GetObjectItem(root, "actions");
    if (cJSON_IsArray(actions)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, actions) {
            if (!validate_obj(item)) ok = false;
        }
        if (cJSON_GetArraySize(actions) == 0) ok = false;
    } else {
        ok = validate_obj(root);
    }

    if (ok) {
        ESP_LOGI(kTag, "[校验] [OK] 合法指令: %s", text.c_str());
    } else {
        ESP_LOGW(kTag, "[校验] [REJECT] 指令不合法，不下发");
    }

    cJSON_Delete(root);
    return ok;
}


}  // namespace

// ---------------------------------------------------------------------------
// 对话流水线任务
//
// 唤醒任务录完一段话后，把 PCM 拷一份投递到这里的队列，立刻回去继续读麦克风。
// 这样播报期间音频循环不停 —— AEC / VAD 照常运行，才能检测"打断"。
// ---------------------------------------------------------------------------
namespace {

std::function<void(const int16_t*, size_t, const char*)> g_pipeline;   // 真正的对话逻辑（在 app_main 里赋值）

struct ConvJob {
    int16_t* pcm;      // PSRAM 里的一份录音
    size_t   n;        // 采样点数
    char*    text;     // 非空 = 跳过 ASR，直接用这段文字走 LLM（播报中说「换一个」用）
};
QueueHandle_t s_conv_q = nullptr;

// ★ 忙标志：一轮 ASR→LLM→TTS 正在处理。
//   这期间用户再说的话默认丢弃（否则会排队，等上一轮播完又播一次，
//   表现就是"以为没听到又重复说，结果听到两个笑话"）。
//   例外：唤醒词（用户明确重新发起）——打断当前这轮，处理新的。
volatile bool g_conv_busy = false;

void conv_task(void*)
{
    ConvJob job{};
    while (true) {
        if (xQueueReceive(s_conv_q, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (g_pipeline && (job.pcm != nullptr || job.text != nullptr)) {
            g_conv_busy = true;          // ★ 忙：ASR/LLM/TTS 整轮处理中
            g_pipeline(job.pcm, job.n, job.text);
            g_conv_busy = false;
        }
        if (job.pcm != nullptr) {
            free(job.pcm);
        }
        if (job.text != nullptr) {
            free(job.text);
        }
        job.pcm = nullptr;
        job.text = nullptr;
    }
}

// 播报中说「换一个」：没有录音可用，直接把文字投给流水线（跳过 ASR）
void conv_submit_text(const char* text)
{
    if (text == nullptr || s_conv_q == nullptr) {
        return;
    }
    if (uxQueueMessagesWaiting(s_conv_q) >= 1) {
        return;
    }
    ConvJob job{};
    job.text = static_cast<char*>(malloc(std::strlen(text) + 1));
    if (job.text == nullptr) {
        return;
    }
    std::strcpy(job.text, text);
    xQueueSend(s_conv_q, &job, 0);
}

// 唤醒任务调用：拷贝录音 + 投递，立刻返回
void conv_submit(const int16_t* pcm, size_t samples)
{
    if (pcm == nullptr || samples == 0 || s_conv_q == nullptr) {
        return;
    }
    // ★ 忙状态：上一轮（ASR→LLM→TTS）还没处理完。
    //   默认丢弃这句录音——用户大概率是"以为没听到"又重复了一遍，
    //   排进队列会在上一轮播完后再说一遍（听到两个笑话）。
    //   例外：唤醒词。用户明确重新喊了唤醒词，说明要打断当前这轮。
    if (g_conv_busy) {
        if (!g_from_wake) {
            ESP_LOGW("amyai", "【忙】上一轮还在处理，丢弃本次录音（播报中请说「停下」打断）");
            return;
        }
        ESP_LOGW("amyai", "【忙】收到唤醒词，打断当前这轮");
        tts_abort_now();
        audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
    }
    // 上一段还在处理就不排队了（用户又说了新的也没意义，还会堆积内存）
    if (uxQueueMessagesWaiting(s_conv_q) >= 1) {
        ESP_LOGW("amyai", "上一段还在处理，丢弃本次录音");
        return;
    }
    int16_t* buf = static_cast<int16_t*>(
        heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        buf = static_cast<int16_t*>(malloc(samples * sizeof(int16_t)));
    }
    if (buf == nullptr) {
        ESP_LOGE("amyai", "录音拷贝失败（%u 样本）", static_cast<unsigned>(samples));
        return;
    }
    memcpy(buf, pcm, samples * sizeof(int16_t));
    ConvJob job{};
    job.pcm = buf;
    job.n = samples;
    job.text = nullptr;
    if (xQueueSend(s_conv_q, &job, 0) != pdTRUE) {
        free(buf);
    } else {
        ESP_LOGI("amyai", "录音已投递给对话任务（%u 样本），唤醒任务继续聆听",
                 static_cast<unsigned>(samples));
    }
}

static WakeWord* g_wake_ptr = nullptr;   // 给文件作用域的回调用
static WakeWord* wake_ptr() { return g_wake_ptr; }

// ---------------------------------------------------------------------------
// 语音音量（页面 / 语音 / 云端控制共用）
//   设备自己调音量：立即生效并保存进 UserPrefs，不下发主控。
// ---------------------------------------------------------------------------

// 云端控制指令里的音量类：set_volume / adjust_volume / query_volume
// ★ 模型偶尔会把指令名写成 "intent":"adjust_volume"（漏了 cmd 字段，
//   实测「调大一点」返回 {"intent":"adjust_volume","delta":10,...}），
//   这里 cmd 和 intent 两处都认，避免整条指令被 [校验][REJECT]。
static const char* volume_cmd_name(cJSON* root)
{
    for (const char* key : {"cmd", "intent"}) {
        cJSON* c = cJSON_GetObjectItem(root, key);
        if (cJSON_IsString(c)) {
            const char* s = c->valuestring;
            if (std::strcmp(s, "set_volume") == 0 || std::strcmp(s, "adjust_volume") == 0 ||
                std::strcmp(s, "query_volume") == 0) {
                return s;
            }
        }
    }
    return nullptr;
}

static bool is_volume_cmd_json(const char* json)
{
    if (json == nullptr) {
        return false;
    }
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return false;
    }
    const bool yes = (volume_cmd_name(root) != nullptr);
    cJSON_Delete(root);
    return yes;
}

// 执行音量类云端指令。返回 false = JSON 不合法或参数缺失。
static bool volume_cmd_apply(const char* json)
{
    if (json == nullptr) {
        return false;
    }
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return false;
    }
    const char* cmd = volume_cmd_name(root);
    if (cmd == nullptr) {
        cmd = "";
    }
    bool ok = true;
    if (std::strcmp(cmd, "set_volume") == 0) {
        cJSON* lv = cJSON_GetObjectItem(root, "level");
        if (!cJSON_IsNumber(lv)) {
            ok = false;
        } else {
            user_volume_apply(static_cast<int>(lv->valuedouble));
        }
    } else if (std::strcmp(cmd, "adjust_volume") == 0) {
        cJSON* d = cJSON_GetObjectItem(root, "delta");
        if (!cJSON_IsNumber(d)) {
            ok = false;
        } else {
            user_volume_apply(audio_hub_get_volume() + static_cast<int>(d->valuedouble));
        }
    } else if (std::strcmp(cmd, "query_volume") == 0) {
        // 只查询，无副作用
    } else {
        ok = false;
    }
    cJSON_Delete(root);
    return ok;
}

// 音量指令的回执话术（用执行后的当前音量）
static std::string volume_cmd_reply_text(const char* json)
{
    const int v = audio_hub_get_volume();
    const bool query = (json != nullptr && std::strstr(json, "query_volume") != nullptr);
    char buf[64];
    std::snprintf(buf, sizeof(buf), query ? "当前音量是百分之%d。" : "音量已调到百分之%d。", v);
    return std::string(buf);
}

// 本地命令词里的音量指令（volume_up / volume_down / query_volume）。
//   speak=true  → TTS 回一句（普通对话；播报期间会暂停录音到播完）
//   speak=false → 静默执行（播放窗口 / 没网络）
// 返回 true 表示这条是音量指令，已处理（上层直接 return，不再走云端/主控）。
static bool handle_volume_local_cmd(const std::string& cmd, bool speak)
{
    const bool up = cmd.find("volume_up") != std::string::npos;
    const bool down = cmd.find("volume_down") != std::string::npos;
    const bool query = cmd.find("query_volume") != std::string::npos;
    if (!up && !down && !query) {
        return false;
    }
    if (up || down) {
        user_volume_apply(audio_hub_get_volume() + (up ? 10 : -10));
    }
    const int v = audio_hub_get_volume();
    ESP_LOGI(kTag, "【音量】语音%s -> %d%%", query ? "查询" : (up ? "调大" : "调小"), v);
    if (speak) {
        // 优先本地拼接素材（不联网、零延迟）；素材不可用时回退云端 TTS
        if (!volume_prompt_play(v, !query)) {
            tts_speak(query ? ("当前音量是百分之" + std::to_string(v) + "。")
                            : ("音量已调到百分之" + std::to_string(v) + "。"));
        }
    }
    return true;
}

// 异步播放音量播报（唤醒任务里不能阻塞，用独立任务）：优先本地素材，否则回退 TTS
static void volume_reply_async(int volume, bool for_set)
{
    struct Args {
        int volume;
        bool for_set;
    };
    auto* a = static_cast<Args*>(malloc(sizeof(Args)));
    if (a == nullptr) {
        return;
    }
    a->volume = volume;
    a->for_set = for_set;
    if (xTaskCreateWithCaps(
            [](void* arg) {
                auto* p = static_cast<Args*>(arg);
                if (!volume_prompt_play(p->volume, p->for_set)) {
                    tts_speak(p->for_set ? ("音量已调到百分之" + std::to_string(p->volume) + "。")
                                         : ("当前音量是百分之" + std::to_string(p->volume) + "。"));
                }
                free(p);
                vTaskDelete(nullptr);
            },
            "volreply", 8 * 1024, a, 4, nullptr, MALLOC_CAP_SPIRAM) != pdPASS) {
        free(a);
    }
}

// 播放窗口指令处理：音乐/TTS 正在播时录到的一句话，只认本地指令。
// ⚠️ 这个函数在【唤醒任务】里同步执行，必须快（本地 MultiNet 约 200~400ms）。
//    不能走对话队列——播报时对话任务正忙着跑 TTS，进队列会被当成"上一段还在处理"丢掉。
static void handle_playback_command(const int16_t* pcm, size_t samples)
{
    (void)pcm;
    (void)samples;
    if (!local_asr_ready()) {
        return;
    }
    size_t afe_len = 0;
    const int16_t* afe_pcm = wake_afe_pcm(&afe_len);
    std::string cmd;
    if (afe_pcm == nullptr || !local_asr_recognize(afe_pcm, afe_len, &cmd)) {
        ESP_LOGI(kTag, "【播放窗口】未命中，忽略（不送云端）");
        return;
    }
    // 1) 音量
    if (cmd.find("volume_up") != std::string::npos ||
        cmd.find("volume_down") != std::string::npos) {
        // 正在播报/放歌时调音量：静默生效（马上能听出变化，不打断播放）
        handle_volume_local_cmd(cmd, false);
        return;
    }
    if (cmd.find("query_volume") != std::string::npos) {
        // 播放中问音量：停掉当前播放，异步播报当前音量（唤醒任务里不能阻塞在 TTS 上）
        const int v = audio_hub_get_volume();
        ESP_LOGI(kTag, "【播放窗口】音量查询 -> %d%%", v);
        if (music_is_playing()) {
            music_stop();
            if (wake_ptr() != nullptr) wake_ptr()->set_music_window(false);
        }
        tts_abort_now();
        audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
        volume_reply_async(v, false);
        return;
    }
    // 2) 「停」：音乐和 TTS 都停，立刻掐断
    if (cmd.find("music_stop") != std::string::npos) {
        ESP_LOGI(kTag, "【播放窗口】停止 -> %s", cmd.c_str());
        if (music_is_playing()) {
            music_stop();
            if (wake_ptr() != nullptr) wake_ptr()->set_music_window(false);
        }
        tts_abort_now();
        audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
        return;
    }
    // 3) 「换」：音乐换歌；讲笑话/讲故事则重新生成一个
    if (cmd.find("music_next") != std::string::npos) {
        if (music_is_playing()) {
            ESP_LOGI(kTag, "【播放窗口】换一首");
            if (music_next()) {
                ESP_LOGI(kTag, "【音乐】换到：%s", music_current());
            }
        } else {
            ESP_LOGI(kTag, "【播放窗口】换一个（重新生成）");
            tts_abort_now();
            audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
            conv_submit_text("换一个");
        }
        return;
    }
    // 4) 按摩类指令（停止/暂停…）：先停播报，再正常下发主控
    if (cmd.find("\"cmd\":") != std::string::npos) {
        ESP_LOGI(kTag, "【播放窗口】按摩指令，先停播报 -> %s", cmd.c_str());
        tts_abort_now();
        if (music_is_playing()) {
            music_stop();
            if (wake_ptr() != nullptr) wake_ptr()->set_music_window(false);
        }
        if (validate_command(cmd)) {
            uart_link_send_command(cmd);
        }
        return;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
extern "C" void app_main(void)
{
    ESP_LOGI(kTag, "================ amyai 启动 ================");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // OTA：记录当前版本、启动升级任务（不自动升级，等网页按钮触发）
    ota_init();

    // ================= 配网判定（必须在音频初始化之前）=================
    // 网页配网模式不初始化音频 / AFE / TTS，把内部 RAM 全让给 AP + HTTP 服务。
    // 凭据来源优先级：编译期配置 > 网页配网保存的 NVS > 旧 BLE 配网留下的配置
    static WifiStation sta;
    if (sta.init() != ESP_OK) {
        ESP_LOGE(kTag, "Wi-Fi 初始化失败");
        return;
    }

#if CONFIG_AMYAI_PROV_ENABLE
    // 开机时按住 BOOT 键 -> 恢复出厂：清掉凭据后重启，下次启动自动进配网
    if (prov_detect_reset_request()) {
        prov_reset();
        user_data_erase();
        ESP_LOGW(kTag, "已恢复出厂设置，1 秒后重启…");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
#endif

    std::string ssid     = CONFIG_AMYAI_WIFI_SSID;
    std::string password = CONFIG_AMYAI_WIFI_PASSWORD;
    if (ssid.empty()) {
        char s_buf[33] = {0};
        char p_buf[65] = {0};
        if (user_wifi_load(s_buf, sizeof(s_buf), p_buf, sizeof(p_buf))) {
            ssid     = s_buf;
            password = p_buf;
            ESP_LOGI(kTag, "使用网页配网保存的 Wi-Fi 凭据: \"%s\"", ssid.c_str());
        }
    }
#if CONFIG_AMYAI_PROV_ENABLE
    if (ssid.empty() && prov_load_credentials(ssid, password)) {
        ESP_LOGI(kTag, "使用旧的 BLE 配网凭据: \"%s\"", ssid.c_str());
    }
#endif

    // 没有任何 Wi-Fi 凭据 -> 进入网页配网（阻塞，保存后重启）
    if (ssid.empty()) {
        web_portal_run();
        return;
    }

    // 主控通信：先初始化 UART，后面识别出的指令直接走它
    if (uart_link_init()) {
        ESP_LOGI(kTag, "主控通信已就绪（UART1）");
    } else {
        ESP_LOGW(kTag, "主控通信未启用，指令只会打印到日志");
    }

    tts_init();
    reply_player_init();   // 流式回复播放器（边生成边播报）


    // 唤醒词：不依赖 Wi-Fi，先启动。引脚没配好时只报警告，不影响后面的联网流程。
#if CONFIG_AMYAI_AUDIO_PROBE
    // ★ 诊断：I2S 初始化前，把麦克风数据脚（IO47）当普通 GPIO 读电平，
    //   判断是"线悬空（麦没驱动）"还是"被拉低（短路/麦不出数据）"。
    {
        const gpio_num_t kMicPin = static_cast<gpio_num_t>(CONFIG_AMYAI_I2S_DIN);
        auto probe = [&](bool pull_up, const char* name) {
            gpio_config_t io = {};
            io.pin_bit_mask = 1ULL << kMicPin;
            io.mode         = GPIO_MODE_INPUT;
            io.pull_up_en   = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
            io.pull_down_en = pull_up ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE;
            io.intr_type    = GPIO_INTR_DISABLE;
            gpio_config(&io);
            int high = 0;
            for (int i = 0; i < 200; ++i) {
                if (gpio_get_level(kMicPin)) {
                    ++high;
                }
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            ESP_LOGW(kTag, "[麦克风线] 内部%s时 IO47 高电平 %d/200", name, high);
        };
        probe(true,  "上拉");
        probe(false, "下拉");
        ESP_LOGW(kTag, "[麦克风线] 判读：上拉读 1 且下拉读 0 = 线悬空（麦没驱动）；"
                       "两次都 0 = 被拉低；两次都 1 = 被拉高");
    }

#endif

    // ★ 对话流水线（ASR→大模型→TTS）放到独立任务里跑。
    //   原因：以前它在唤醒任务的录音回调里同步执行，播报几秒期间音频循环完全停摆，
    //   麦克风没人读、AFE 不跑 —— 所以"打断"根本无从检测。
    //   现在唤醒任务只负责"拷贝这段录音 + 投递"，立刻回去继续听。
    //   （g_pipeline / s_conv_q 定义在文件作用域，见下方 conv_task）

    // 对话任务：栈放 PSRAM（要跑 TLS/JSON，但它是后台活，不能挤占内部 RAM）
    s_conv_q = xQueueCreate(2, sizeof(ConvJob));
    if (s_conv_q == nullptr) {
        ESP_LOGE(kTag, "对话任务队列创建失败");
    } else if (xTaskCreateWithCaps(conv_task, "conv", 16 * 1024, nullptr, 4, nullptr,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(kTag, "对话任务创建失败");
    } else {
        ESP_LOGI(kTag, "对话任务已启动（录音与识别解耦，播报期间仍可监听）");
    }

    static WakeWord wake;
    g_wake_ptr = &wake;

    // ★ 开机 2 秒后就允许唤醒，不等网络流程（Wi-Fi 关联失败 + 联网检测可能拖到十几秒）。
    //   没网时唤醒走离线分支：播固件内置的「网络未连接」，本地命令词仍然可用，
    //   比"喊了没反应"好得多。
    static int64_t s_ready_delay_ms = 2000;
    xTaskCreate(
        [](void* arg) {
            vTaskDelay(pdMS_TO_TICKS(*static_cast<int64_t*>(arg)));
            wake.set_ready(true);
            ESP_LOGI(kTag, "开机初始化完成，唤醒已启用（不依赖网络）");
            vTaskDelete(nullptr);
        },
        "boot_ready", 2560, &s_ready_delay_ms, 3, nullptr);

    // 流水线本体（在独立任务里执行，唤醒任务不再被它阻塞）
    g_pipeline = [&](const int16_t* pcm, size_t samples, const char* preset_text) {
            // 0. 网络没就绪时，仍然给离线命令词一个机会（这正是本地识别最大的价值）
            if (!g_net_ready) {
                std::string local_cmd;
                if (!music_is_playing() && local_asr_recognize(pcm, samples, &local_cmd)) {
                    ESP_LOGI(kTag, "【本地】网络未就绪，但本地识别命中，直接执行");
                    local_play_ack();
                    if (handle_volume_local_cmd(local_cmd, false)) {
                        // 音量不依赖网络：离线也能调；没有 TTS 就不念数字
                        wake.cancel_follow_up();
                        return;
                    }
                    if (validate_command(local_cmd)) {
                        uart_link_send_command(local_cmd);
                    }
                    wake.cancel_follow_up();
                    return;
                }
                ESP_LOGW(kTag, "网络还没连上，播放本地提示音");
                local_play_no_net();   // 本地音频，不依赖网络；15 秒冷却
                wake.cancel_follow_up();
                return;
            }

            // ★ 0. 播放窗口（音乐 / TTS 播报 / 提示音正在放）：只认本地指令，绝不送云端
            //   以前的痛点：
            //     - 放带歌词的歌，歌词被云端 ASR 转成文字，含「停/关掉」就误停
            //     - 讲笑话时录音是暂停的，说「停」完全没反应
            //     - 每段歌词都是一次计费调用
            //   现在统一：播放中继续录音（音量压到 40%），只喂本地 MultiNet（165 条固定词表），
            //   命中"停/换/音量/按摩指令"才执行，其余一律忽略。
            if (preset_text == nullptr && wake_last_utterance_from_playback() && local_asr_ready()) {
                size_t afe_len = 0;
                const int16_t* afe_pcm = wake_afe_pcm(&afe_len);
                std::string local_cmd;
                // 播放窗口放宽到 0.33：播报叠加回声后「停下」置信度偏低，0.40 实测命中不了
                // （延迟 0.40 -> 0.33 后「暂停按摩」以 0.72 命中）。普通对话仍用默认 0.40。
                const bool hit = (afe_pcm != nullptr &&
                                  local_asr_recognize(afe_pcm, afe_len, &local_cmd, 0.33f));
                if (hit) {
                    // 1) 音量
                    if (local_cmd.find("volume_up") != std::string::npos) {
                        int v = audio_hub_get_volume() + 10;
                        if (v > 100) v = 100;
                        audio_hub_set_volume(v);
                        ESP_LOGI(kTag, "【播放窗口】音量 -> %d%%", v);
                        return;
                    }
                    if (local_cmd.find("volume_down") != std::string::npos) {
                        int v = audio_hub_get_volume() - 10;
                        if (v < 10) v = 10;
                        audio_hub_set_volume(v);
                        ESP_LOGI(kTag, "【播放窗口】音量 -> %d%%", v);
                        return;
                    }
                    // 2) 「停」：音乐和 TTS 都停
                    if (local_cmd.find("music_stop") != std::string::npos) {
                        ESP_LOGI(kTag, "【播放窗口】停止 -> %s", local_cmd.c_str());
                        if (music_is_playing()) {
                            music_stop();
                            wake.set_music_window(false);
                        }
                        tts_abort_now();
                        audio_hub_request_preempt(AUDIO_PRIO_PROMPT);   // 立刻掐断当前音频
                        return;
                    }
                    // 3) 「换」：音乐换歌；讲笑话/讲故事则重新生成一个
                    if (local_cmd.find("music_next") != std::string::npos) {
                        if (music_is_playing()) {
                            ESP_LOGI(kTag, "【播放窗口】换一首");
                            if (music_next()) {
                                ESP_LOGI(kTag, "【音乐】换到：%s", music_current());
                            }
                        } else {
                            ESP_LOGI(kTag, "【播放窗口】换一个（重新生成）");
                            tts_abort_now();
                            audio_hub_request_preempt(AUDIO_PRIO_PROMPT);   // 立刻掐断当前音频
                            conv_submit_text("换一个");
                        }
                        return;
                    }
                    // 4) 按摩类指令（停止/暂停…）：先停播报，再正常下发主控
                    if (local_cmd.find("\"cmd\":") != std::string::npos) {
                        ESP_LOGI(kTag, "【播放窗口】按摩指令，先停播报 -> %s", local_cmd.c_str());
                        tts_abort_now();
                        if (music_is_playing()) {
                            music_stop();
                            wake.set_music_window(false);
                        }
                        if (validate_command(local_cmd)) {
                            uart_link_send_command(local_cmd);
                        }
                        return;
                    }
                }
                // 没命中（歌词语音、TTS 回声、环境声）：静默忽略，不送云端
                ESP_LOGI(kTag, "【播放窗口】未命中，忽略（不送云端）");
                return;
            }

            // ★ 1. 本地命令词快路径：不联网、不花调用费、约 200~400ms
            //   音乐播放中不走这条（避免和"停音乐/换歌"混淆，那条仍交给云端）
            //   喂给 MultiNet 的是 AFE 处理后的音频（降噪+增益），不是原始录音
            if (!music_is_playing()) {
                size_t afe_len = 0;
                const int16_t* afe_pcm = wake_afe_pcm(&afe_len);
                std::string local_cmd;
                if (afe_pcm != nullptr && local_asr_recognize(afe_pcm, afe_len, &local_cmd)) {
                    // ★ 退出唤醒：只回一句告别语，不下发主控，之后进入休眠
                    if (local_cmd.find("\"sleep\"") != std::string::npos) {
                        ESP_LOGI(kTag, "【本地】退出唤醒（退下）");
                        if (music_is_playing()) {
                            music_stop();
                            wake.set_music_window(false);
                        }
                        local_play_bye();       // 「好的，有需要随时叫我」
                        wake.sleep_now();       // 停录音，等重新唤醒
                        return;
                    }
                    // 音量指令（调大/调小/问当前音量）：设备本地处理，不联网、不下发主控
                    if (handle_volume_local_cmd(local_cmd, true)) {
                        return;
                    }
                    if (validate_command(local_cmd)) {
#if CONFIG_AMYAI_CMD_WAIT_ACK
                        const bool sent_ok = uart_link_send_command(local_cmd);
#else
                        // 没接主控时不等 ACK（否则每条指令都要等 1 秒超时）
                        uart_link_send_notify(local_cmd);
                        const bool sent_ok = true;
#endif
                        if (sent_ok) {
                            ESP_LOGI(kTag, "【本地】指令已下发主控: %s", local_cmd.c_str());
                        } else {
                            ESP_LOGW(kTag, "【本地】下发失败: %s", local_cmd.c_str());
                        }
                        // 回执：和云端控制类共用同一份音频缓存（key = 指令内容）
                        if (!play_ctrl_reply(local_cmd)) {
                            local_play_ok();   // 合成失败才退回本地 PCM
                        }
                    } else {
                        ESP_LOGW(kTag, "【本地】指令校验未通过: %s", local_cmd.c_str());
                    }
                    return;                              // 不再走云端
                }
                // 本地没命中：直接走云端，不再先播「好的」
                // （用户要求去掉这个无条件抢话；而且它紧跟在唤醒提示音后面，
                //   AEC 还没收敛，容易把自己的播报声当成用户说话）
            }

            // 2. 语音 -> 文字（云端）。preset_text 非空时跳过 ASR（播报中说「换一个」用）
            const int64_t t_cb0 = esp_timer_get_time();
            const std::string text = (preset_text != nullptr) ? std::string(preset_text)
                                                             : asr_transcribe(pcm, samples);
            const int64_t t_asr = (esp_timer_get_time() - t_cb0) / 1000;
            if (text.empty()) {
                ESP_LOGE(kTag, "语音识别失败");
                // ★ 必须给用户明确反馈：网络不通时云端 ASR 会失败，
                //   以前什么都不播，用户以为设备坏了。
                //   这里用固件内置的本地提示音（不依赖网络）。
                local_play_no_net();
                wake.cancel_follow_up();   // 别疯狂重录
                return;
            }
            // ★ 过滤"没有实际内容"的识别结果（"#"、标点、单个符号）
            //   环境噪声触发的误录音会得到这类结果，送去大模型只会得到莫名其妙的回复
            {
                bool has_content = false;
                for (unsigned char c : text) {
                    if (c >= 0x80) {          // 任何 UTF-8 多字节（中文）都算有内容
                        has_content = true;
                        break;
                    }
                    if (c > 0x20 && c < 0x7F && c != '#' && c != '.' && c != ',' && c != '!' &&
                        c != '?' && c != '-' && c != '~') {
                        has_content = true;
                        break;
                    }
                }
                if (!has_content) {
                    ESP_LOGW(kTag, "识别结果无实际内容（\"%s\"），当作噪声丢弃", text.c_str());
                    wake.cancel_follow_up();
                    return;
                }
            }
            // ★ 自回声拦截（决策域兜底）：ASR 结果和刚播报的内容高度相似，
            //   说明录到的是设备自己的声音。AEC 是"尽力而为"的信号域消除，
            //   消不干净时会形成"自己跟自己聊天"的死循环；这一层保证
            //   即使 AEC 漏了，回声也不会进大模型。
            if (tts_is_self_echo(text.c_str())) {
                AMYAI_DIAGW(kTag, "判定为自身回声，丢弃：「%s」", text.c_str());
                wake.cancel_follow_up();
                return;
            }
            ESP_LOGI(kTag, "你说: \"%s\"", text.c_str());

            // ★ 音乐播放窗口：不用唤醒词也能下指令
            //   停止词走本地快路径；换歌/调力度等继续走大模型。
            //   处理完自动进入连续聆听（用户停下音乐通常还有别的话要说）。
            const bool from_wake = g_from_wake;
            g_from_wake = false;
            const bool from_music = music_is_playing() && !from_wake;

            struct FollowUpGuard {
                bool on;
                WakeWord* w;
                ~FollowUpGuard() { if (on && w != nullptr) w->start_follow_up(); }
            } follow_guard{from_music, &wake};

            if (from_music) {
                // ★ 音乐窗口只处理两种事，其余一律忽略、不走云端：
                //   1) 停止类：直接停，静默
                //   2) 换歌类：直接换，静默
                //   音乐声被 ASR 识别出的碎片（"听不清"、""#" 等）太多，
                //   一旦送去云端就会冒出莫名其妙的回复，甚至误判成"放歌"。
                if (local_is_stop_command(text)) {
                    ESP_LOGI(kTag, "【音乐窗口】停止「%s」", text.c_str());
                    music_stop();
                    wake.set_music_window(false);
                    return;   // 返回时 guard 会自动开启连续聆听
                }
                if (local_is_music_command(text)) {
                    ESP_LOGI(kTag, "【音乐窗口】换歌「%s」", text.c_str());
                    if (music_next()) {
                        ESP_LOGI(kTag, "【音乐】换到：%s", music_current());
                    }
                    return;   // 保持音乐窗口，继续听
                }
                ESP_LOGI(kTag, "【音乐窗口】「%s」忽略（不是停止/换歌指令，音乐继续）", text.c_str());
                return;
            }

            // 主动唤醒且音乐在放：先把音乐停掉，把喇叭让给 TTS
            if (music_is_playing() && from_wake) {
                ESP_LOGI(kTag, "用户主动唤醒，先停掉背景音乐");
                music_stop();
                wake.set_music_window(false);
            }

            // 1.5 急停词本地直通：不联网、不走大模型，立刻发 0x04
            if (uart_link_is_estop_text(text)) {
                uart_link_send_estop();
                return;
            }

            // 1.6 单字指令本地直通：ASR 只出一个汉字时（"重一点"→"重"），
            //     交给大模型容易理解反（实测"重"→"已经调轻了"）。
            //     按主流做法直接执行低风险可逆动作，并播报结果；用户听错再纠正即可。
            {
                std::string sc_cmd;
                std::string sc_reply;
                const int sc = local_single_char(text, &sc_cmd, &sc_reply);
                if (sc == 1) {
                    ESP_LOGI(kTag, "【单字】「%s」→ %s（%s）", text.c_str(),
                             sc_cmd.c_str(), sc_reply.c_str());
                    if (validate_command(sc_cmd)) {
                        if (!uart_link_send_command(sc_cmd)) {
                            ESP_LOGW(kTag, "【单字】下发失败");
                        }
                    } else {
                        ESP_LOGW(kTag, "【单字】指令校验未通过: %s", sc_cmd.c_str());
                    }
                    tts_speak(sc_reply);
                    return;
                }
                if (sc == 0) {
                    ESP_LOGI(kTag, "【单字】「%s」不认识，回没听清", text.c_str());
                    tts_speak("没听清，请再说一次。");
                    return;
                }
            }

            // 2.5 「控制类秒回」已按要求去掉：不再预先播「好的」，
            //     等大模型流式回复直接开口（少一次无谓的抢话和 AEC 干扰）

            // 3. 文字 -> 带意图的 JSON（★ 流式：边生成边播报 reply）
            //   ★ 需要新内容（笑话/故事）时这条路会新建连接，多花 300~600ms，
            //     先播一句本地「让我想想」（立即播，不含 500ms 停顿），
            //     免得用户以为没听到又重复一遍。
            if (llm_wants_fresh_content(text)) {
                local_play_thinking();
            }
            const int64_t t_llm0 = esp_timer_get_time();
            int64_t t_first_delta_us = 0;

            // ★ 控制类指令的"早下发 + 音频缓存"
            //   提示词要求 reply 放最后，所以第一段文字到达时，intent/cmd/参数已经收全：
            //     ① 立刻把指令下发给主控（比等整段回复生成完早约 1 秒）
            //     ② 用指令做 key 查音频缓存：命中 → 不播 TTS，直接播缓存 PCM（0 延迟）
            //                                未命中 → 照常流式播，同时把这遍音频录下来存缓存
            //   指令下发失败时不播"已为您…"，改播"指令没送到"。
            bool ctrl_mode = false;
            bool ctrl_ack  = false;
            bool ctrl_volume = false;   // 音量类：设备本地执行，不下发主控
            std::string ctrl_cmd;

            reply_player_begin();
            const std::string reply = ask_llm_stream(
                text, [&](const std::string& delta) {
                    if (t_first_delta_us == 0) {
                        t_first_delta_us = esp_timer_get_time();   // 第一段文字到达时间
                    }
                    if (!ctrl_mode) {
                        const char* intent = llm_stream_intent();
                        const char* cmd = llm_stream_command();
                        // 模型偶尔把音量指令写成 intent="adjust_volume"（没有 cmd），
                        // 也按控制类处理，走设备本地音量逻辑
                        const bool vol_intent =
                            (intent != nullptr) &&
                            (std::strcmp(intent, "set_volume") == 0 ||
                             std::strcmp(intent, "adjust_volume") == 0 ||
                             std::strcmp(intent, "query_volume") == 0);
                        if (cmd != nullptr && cmd[0] != '\0' &&
                            std::strstr(cmd, "\"actions\"") == nullptr &&   // 多动作走原来的路径
                            ((intent != nullptr && std::strcmp(intent, "control") == 0) || vol_intent)) {
                            ctrl_mode = true;
                            ctrl_cmd = cmd;
                            ctrl_volume = is_volume_cmd_json(cmd);
                            if (ctrl_volume) {
                                // 音量：设备自己执行，不下发主控
                                ctrl_ack = volume_cmd_apply(cmd);
                                ESP_LOGI(kTag, "【控制】音量本地执行（%s%s）：%s",
                                         ctrl_ack ? "ok" : "失败",
                                         vol_intent ? "，intent 写法" : "", cmd);
                            } else {
#if CONFIG_AMYAI_CMD_WAIT_ACK
                                ctrl_ack = validate_command(cmd) && uart_link_send_command(cmd);
#else
                                // 没接主控时：发出去就算成功，不等 ACK
                                ctrl_ack = validate_command(cmd);
                                if (ctrl_ack) {
                                    uart_link_send_notify(cmd);
                                }
#endif
                                ESP_LOGI(kTag, "【控制】提前下发（%s）：%s",
                                         ctrl_ack ? "ok" : "失败", cmd);
                            }
                        }
                    }
                    // 控制类：回执统一走本地缓存（不复用模型这句话），这里丢弃流式文字
                    if (!ctrl_mode) {
                        reply_player_feed(delta);
                    }
                });
            // 首字延迟：从发起请求到第一段文字到达（这才是流式的收益点）
            // 如果没有回调过，说明一次就返回了整段（模型很快或没走流式）
            const int64_t t_llm_begin = (t_first_delta_us > 0)
                                            ? (t_first_delta_us - t_llm0) / 1000
                                            : -1;
            reply_player_finish();
            const int64_t t_llm = (esp_timer_get_time() - t_llm0) / 1000;

            // ---- 控制类：指令已经提前下发，这里只播统回执（本地缓存） ----
            if (ctrl_mode) {
                if (ctrl_volume) {
                    // 音量：本地执行 + 本地拼接素材回执（不可用时回退 TTS）
                    if (ctrl_ack) {
                        const bool for_set = (ctrl_cmd.find("query_volume") == std::string::npos);
                        if (!volume_prompt_play(audio_hub_get_volume(), for_set)) {
                            tts_speak(volume_cmd_reply_text(ctrl_cmd.c_str()));
                        }
                    } else {
                        tts_speak("音量没调成，你再说一次。");
                    }
                } else if (!ctrl_ack) {
                    tts_speak("指令没送到。");
                } else if (!play_ctrl_reply(ctrl_cmd)) {
                    local_play_ok();
                }
                tts_cache_log_stats();
                return;
            }
            ESP_LOGI(kTag, "[耗时] ASR=%lld ms, LLM首字=%lld ms, LLM收完=%lld ms, 录音结束→LLM完成=%lld ms",
                     static_cast<long long>(t_asr), static_cast<long long>(t_llm_begin),
                     static_cast<long long>(t_llm),
                     static_cast<long long>((esp_timer_get_time() - t_cb0) / 1000));
            if (reply.empty()) {
                ESP_LOGE(kTag, "大模型调用失败（流式）");
                reply_player_wait_done(3000);
                tts_speak("网络不太好。");
                return;
            }
            ESP_LOGI(kTag, "模型返回: %s", reply.c_str());

            // 3. 按意图分流
            // ★ 模型偶尔会输出 \' （JSON 里非法的转义，多见于讲笑话时引用对话），
            //   先清洗掉，否则整条回复解析失败。
            std::string json_sane = reply;
            {
                size_t p = 0;
                while ((p = json_sane.find("\\'", p)) != std::string::npos) {
                    json_sane.replace(p, 2, "'");
                    ++p;
                }
            }
            cJSON* root = cJSON_Parse(json_sane.c_str());
            if (root == nullptr) {
                // JSON 不合法（最常见原因：回复太长被 max_tokens 截断）。
                // reply 字段的内容已经流式播报过了，这里不要再播兜底语（会打断播报），
                // 也不要下发指令（避免误动作）。
                ESP_LOGW(kTag, "模型返回不是合法 JSON（可能被 max_tokens 截断），保留已播报内容");
                reply_player_wait_done(20000);
                return;
            }
            cJSON* intent_item = cJSON_GetObjectItem(root, "intent");
            const char* intent = cJSON_IsString(intent_item) ? intent_item->valuestring : "control";

            if (std::strcmp(intent, "sleep") == 0) {
                // 云端也支持"退下"：回告别语后休眠
                ESP_LOGI(kTag, "【休眠】");
                if (music_is_playing()) {
                    music_stop();
                    wake.set_music_window(false);
                }
                local_play_bye();
                wake.sleep_now();
                cJSON_Delete(root);
                reply_player_wait_done(20000);
                return;
            }
            if (std::strcmp(intent, "chat") == 0) {
                cJSON* r = cJSON_GetObjectItem(root, "reply");
                if (cJSON_IsString(r) && r->valuestring[0] != '\0') {
                    ESP_LOGI(kTag, "【聊天】%s", r->valuestring);   // 已在流式阶段播过
                } else {
                    ESP_LOGW(kTag, "chat 意图但没给 reply");
                    tts_speak("这个我还没想好。");
                }
            } else if (std::strcmp(intent, "intro") == 0) {
                ESP_LOGI(kTag, "【产品介绍】");
                if (!reply_player_spoke_anything()) {
                    tts_speak(kIntroText);
                }
            } else if (std::strcmp(intent, "music") == 0) {
                // ★ 必须等回复播完再动音乐：流式播报还在响的时候开播，
                //   TTS（高优先级）会抢占音频通道，音乐任务 write 失败会直接退出。
                reply_player_wait_done(15000);
                cJSON* act = cJSON_GetObjectItem(root, "action");
                cJSON* q = cJSON_GetObjectItem(root, "query");
                const char* action = cJSON_IsString(act) ? act->valuestring : "play";
                if (std::strcmp(action, "stop") == 0 || std::strcmp(action, "pause") == 0) {
                    if (music_is_playing()) {
                        music_stop();
                        wake.set_music_window(false);
                        ESP_LOGI(kTag, "【音乐】已停止");   // 停下就好，不播报（用户要求静默）
                    } else {
                        tts_speak("现在没在放音乐。");
                    }
                } else if (std::strcmp(action, "next") == 0) {
                    if (music_next()) {
                        wake.set_music_window(true);
                        ESP_LOGI(kTag, "【音乐】换到：%s", music_current());
                    }
                } else {
                    const char* query = cJSON_IsString(q) ? q->valuestring : "";
                    cJSON* qpy = cJSON_GetObjectItem(root, "query_py");
                    const char* query_py = cJSON_IsString(qpy) ? qpy->valuestring : "";
                    if (music_play(query, query_py)) {
                        wake.set_music_window(true);   // 开启免唤醒词监听（只认"停/换/音量"）
                        ESP_LOGI(kTag, "【音乐】开始播放：%s", music_current());
                    } else {
                        ESP_LOGW(kTag, "【音乐】曲库匹配失败：query=「%s」拼音=「%s」", query, query_py);
                        tts_speak("没听清，请再说一次。");
                    }
                }
            } else if (std::strcmp(intent, "unknown") == 0) {
                ESP_LOGW(kTag, "【未知】");
                if (!reply_player_spoke_anything()) {
                    tts_speak("没听懂，你再说一次。");
                }
            } else {
                // control（或老格式没有 intent 字段）
                // 音量类指令由设备本地执行，不下发主控（校验前拦截）
                if (is_volume_cmd_json(reply.c_str())) {
                    const bool okv = volume_cmd_apply(reply.c_str());
                    ESP_LOGI(kTag, "【控制】音量本地执行（%s）：%s",
                             okv ? "ok" : "失败", reply.c_str());
                    reply_player_wait_done(20000);
                    cJSON_Delete(root);
                    return;
                }
                if (!validate_command(reply)) {
                    ESP_LOGW(kTag, "指令不合法，不下发给主控");
                    tts_speak("这个我不太确定，先不动。");
                } else {
                    // reply 是念给用户听的确认语，下发给主控前要剥掉，保持报文干净
                    std::string cmd_payload = reply;
                    cJSON* clean = cJSON_Parse(reply.c_str());
                    if (clean != nullptr) {
                        cJSON_DeleteItemFromObject(clean, "reply");
                        dedupe_actions(clean);   // 去掉模型偶发的重复动作
                        char* s = cJSON_PrintUnformatted(clean);
                        if (s != nullptr) {
                            cmd_payload = s;
                            cJSON_free(s);
                        }
                        cJSON_Delete(clean);
                    }

                    if (uart_link_send_command(cmd_payload)) {
                        ESP_LOGI(kTag, "指令已送达主控");
#if CONFIG_AMYAI_TTS_CONFIRM
                        // 确认语已经在流式阶段播过了，这里只打个日志
                        cJSON* ack_text = cJSON_GetObjectItem(root, "reply");
                        if (cJSON_IsString(ack_text) && ack_text->valuestring[0] != '\0') {
                            ESP_LOGI(kTag, "【确认】%s", ack_text->valuestring);
                        }
#endif
                    } else {
                        ESP_LOGE(kTag, "主控没有确认，指令可能没送到");
                        tts_speak("指令没送到。");
                    }
                }
            }
            cJSON_Delete(root);
            // 等流式播报播完，再回去继续聆听
            reply_player_wait_done(20000);
    };

    // ★ 唤醒任务只做"拷贝 + 投递"，立刻回去继续读麦克风
    const bool wake_ok = wake.start(
        [&] {
            ESP_LOGI(kTag, ">>> 唤醒成功，正在录音…");
            g_from_wake = true;     // 标记：这一轮是用户主动唤醒的，不是音乐窗口自动监听
            llm_reset_history();    // 新的一段会话，清空对话上下文
        },
        [](const int16_t* pcm, size_t samples) {
            conv_submit(pcm, samples);
        });
    // 播放窗口（音乐/TTS 播放中）录到的指令：在唤醒任务里同步处理
    wake.set_playback_cmd(handle_playback_command);

    // ★ 开机应用 NVS 里保存的用户音量（之前只存不读，重启就回到音频中枢默认的 50%）
    {
        UserPrefs p{};
        user_prefs_load(&p);
        audio_hub_set_volume(p.volume);
        ESP_LOGI(kTag, "开机应用用户音量：%u%%", p.volume);
    }
    // ★ 本地音量播报素材（storage 分区）：可用则语音回复零延迟、不联网
    volume_prompt_init();

    // ★ 升级期间全停（参考主流做法：带机械动作的产品升级前必须停业务）
    //   开始：停音乐、停播报、暂停语音监听、通知主控"我要升级了"
    //   结束（取消/失败）：恢复语音监听
    //   升级成功会直接重启，不回调 end
    ota_set_lifecycle_hook(
        [](const char* version) {
            ESP_LOGW(kTag, "OTA 开始：停音乐/停播报/暂停语音（目标版本 %s）", version);
            music_stop();
            tts_abort_now();
            audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
            if (g_wake_ptr != nullptr) {
                g_wake_ptr->set_music_window(false);
                g_wake_ptr->set_enabled(false);      // 升级期间不监听
            }
            // 通知主控：升级期间心跳会中断，请勿按"失联"处理
            uart_link_send_notify(
                std::string("{\"cmd\":\"notice\",\"event\":\"ota_begin\",\"version\":\"") + version + "\"}");
        },
        []() {
            ESP_LOGW(kTag, "OTA 已取消/失败：恢复语音监听");
            if (g_wake_ptr != nullptr) {
                g_wake_ptr->set_enabled(true);
            }
            uart_link_send_notify("{\"cmd\":\"notice\",\"event\":\"ota_end\"}");
        });
    // ★ 离线命令词识别（MultiNet）：放到独立任务里延迟初始化。
    //   原因：MultiNet 加载模型要 1.5~2 秒，如果放在唤醒监听启动的同一个上下文里跑，
    //   会把 I2S 读取堵住，麦克风直接断流重启。延迟到系统稳定后再建。
    xTaskCreate(
        [](void*) {
            vTaskDelay(pdMS_TO_TICKS(6000));   // 等麦克风声道锁定、网络起来
            if (local_asr_init()) {
                ESP_LOGI(kTag, "离线命令词识别已启用（唤醒后先本地识别，未命中再走云端）");
            } else {
                ESP_LOGW(kTag, "离线命令词识别未启用，全部走云端");
            }
            vTaskDelete(nullptr);
        },
        "asr_init", 8 * 1024, nullptr, 2, nullptr);

    if (wake_ok) {
        ESP_LOGI(kTag, "等待唤醒词: \"%s\"", CONFIG_AMYAI_WAKE_TEXT);
    } else {
        ESP_LOGW(kTag, "唤醒功能未启动（多半是 I2S 引脚没配置），继续跑联网部分");
    }


    // 开机内存快照：内部 RAM 是本板最紧张的资源（WiFi + TLS 都从这里要）
    AMYAI_DIAGI(kTag, "[内存] 连网前：内部 %u 空闲（最大块 %u）| PSRAM %u 空闲",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));


#if CONFIG_AMYAI_SKIP_WIFI_FOR_TEST
    // 排查用：完全不启动 WiFi，观察麦克风断流是否消失。
    // 如果消失 -> 断流与 WiFi/射频/供电有关；如果照旧 -> 与 WiFi 无关。
    ESP_LOGW(kTag, "=== 测试模式：跳过 WiFi，只跑麦克风 ===");
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
#endif

    if (ssid.empty()) {
        ESP_LOGW(kTag, "尚未配置 Wi-Fi 名称，先扫描一下附近有什么网络");
        sta.start();
        sta.scan_nearby();
        wake.set_ready(true);   // 没配网也要能唤醒：走配网/提示音流程
        return;
    }

    // 配网路径里 Wi-Fi 已经被配网管理器启动过，这里重复调用是安全的
    sta.start();

    // 配网流程内部可能已经连上并拿到 IP，已经连通就不再重复连接
    if (!sta.connected()) {
        if (sta.connect(ssid.c_str(), password.c_str()) != ESP_OK) {
            ESP_LOGE(kTag, "发起连接失败");
            wake.set_ready(true);   // 联网失败也要能唤醒：会播本地「网络未连接」
            return;
        }

        if (!sta.wait_for_ip(pdMS_TO_TICKS(kConnectTimeoutMs))) {
            ESP_LOGE(kTag, "连接超时：%d 秒内没拿到 IP", kConnectTimeoutMs / 1000);
            ESP_LOGW(kTag, "下面扫描一下 2.4GHz 频段实际能看到哪些网络，用于核对 SSID：");
            sta.scan_nearby();
            // 联网失败也要能唤醒：会播本地「网络未连接」，并支持离线命令词
            wake.set_ready(true);
            return;
        }
    }

    sta.log_link_info();
    // ★ 用 check_internet() 的真实结果判断"能不能用云端"：
    //   实测出现过"DNS 通、HTTP 不通"（路由器有网但是被挡/外网断），
    //   以前无条件置 true，结果设备以为在线 → 走云端 → 全部失败 → 静默无反应。
    g_net_ready = check_internet();
    wake.set_ready(true);   // 唤醒能力不依赖网络：没网时会播本地「网络未连接」
    ESP_LOGI(kTag, "======== 开机流程完成，外网可用=%d ========", g_net_ready ? 1 : 0);

    // ================= 阶段 2：AP 常开（手机随时可扫码进入配置页）=================
    {
        uint8_t primary = 0;
        wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
        esp_wifi_get_channel(&primary, &second);   // AP 必须跟随 STA 信道
        web_portal_ap_start(primary);
        esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED,
                                            &on_ap_client_event, nullptr, nullptr);
        esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED,
                                            &on_ap_client_event, nullptr, nullptr);
        ESP_LOGW(kTag, "AP 已常开。扫码或手动连上后会自动进入配置模式，"
                       "可修改身体信息；配置完成后需要重新唤醒");
    }

    // 主循环：500ms 一拍，负责配置模式切换 + 网络看门狗
    constexpr int64_t kCfgTimeoutUs = 10LL * 60 * 1000 * 1000;   // 配置模式最长 10 分钟
    int net_fail = 0;
    int tick = 0;
    bool cfg_active = false;        // 配网模式（语音暂停）
    bool http_on = false;           // 配置页（HTTP 服务）是否在跑
    int64_t cfg_start_us = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(500));

        // ---- 每 2 秒处理一次配置模式 ----
        if (++tick % 4 == 0) {
            // 兜底：如果手机在网络就绪之前就连上了，事件会漏掉，这里主动查一次
            if (!g_ap_client_connected && !cfg_active) {
                wifi_sta_list_t sta_list = {};
                if (esp_wifi_ap_get_sta_list(&sta_list) == ESP_OK && sta_list.num > 0) {
                    g_ap_client_connected = true;
                    ESP_LOGW(kTag, "检测到手机接入设备 AP（轮询兜底）");
                }
            }
            const bool want = g_ap_client_connected;

            // ---- HTTP 服务：开机常开（手机连家里 Wi-Fi 也能访问页面 / OTA）----
            //   之前只在"有手机接入设备热点"时才启动，导致连上家里 Wi-Fi 后
            //   用局域网 IP 或 amy.local 都打不开页面。
            if (!http_on) {
                if (web_portal_http_start()) {
                    http_on = true;
                    ESP_LOGW(kTag, "配置页已启动（局域网 / 热点均可访问）");
                } else {
                    // 启动失败（内存/端口）下一拍重试，不能把标志置上假装成功
                    ESP_LOGE(kTag, "配置页启动失败，稍后重试");
                }
            }

            // ---- 语音暂停只看"页面是否请求了配网模式" ----
            //   首次没配网 / 用户点了「重新配置 Wi-Fi」 -> 暂停语音
            //   配网成功或用户退出配网 -> 恢复语音
            // ★ 兜底：配网模式最长 10 分钟，防止用户点进去就不管了导致语音一直停着
            if (cfg_active && esp_timer_get_time() - cfg_start_us > kCfgTimeoutUs) {
                ESP_LOGW(kTag, "配网模式超时，强制退出");
                web_portal_prov_clear();
            }
            const bool prov = want && web_portal_prov_wanted();
            if (prov && !cfg_active) {
                cfg_active = true;
                cfg_start_us = esp_timer_get_time();
                ESP_LOGW(kTag, "==== 进入配网模式：暂停语音 ====");
                if (music_is_playing()) {
                    music_stop();
                    wake.set_music_window(false);
                }
                wake.pause();
            } else if (!prov && cfg_active) {
                cfg_active = false;
                wake.resume();
                wake.sleep_now();          // 回到"需要重新唤醒"状态
                ESP_LOGW(kTag, "==== 退出配网模式：恢复语音，需要重新喊唤醒词 ====");
            }

        }

        // ---- 每 60 秒做一次网络检查（配置模式下跳过，避免误重启）----
        if (tick % 120 == 0 && !cfg_active) {
            sta.log_link_info();
            if (check_internet()) {
                net_fail = 0;
            } else {
                ++net_fail;
                ESP_LOGW(kTag, "连续 %d 次连不上外网", net_fail);
                if (net_fail >= 3) {
                    ESP_LOGE(kTag, "网络持续不可用，重启整机恢复");
                    vTaskDelay(pdMS_TO_TICKS(200));
                    esp_restart();
                }
            }
        }
    }
}
