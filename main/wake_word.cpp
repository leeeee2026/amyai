// 离线唤醒词：I2S 麦克风(16kHz) -> esp-sr AFE + WakeNet
//
// 硬件事实（正点原子 DNESP32S3B，2026-12-01 校正）：
//   I2C:  SDA=IO48  SCL=IO45   XL9555(0x20) 控制功放使能；ES8311(0x18) 是音频 codec
//   I2S:  BCLK=IO21  WS=IO13  DIN=IO47  DOUT=IO14  MCLK 不用
//   采样率: 16kHz。ES8311 支持 8k~48k，早期用的 44.1kHz 是误解（不是硬件限制），
//           16k 时麦克风不需要任何重采样，CPU 最省。
//   关键: I2S 必须同时创建 TX 和 RX 通道，否则时钟不跑、codec/麦克风无数据
//   音频路径: 模拟麦 -> ES8311 ADC -> I2S DIN；I2S DOUT -> ES8311 DAC -> NS4168 功放
//   ⚠️ ES8311 的寄存器是易失的，每次上电都必须重新初始化（见 init_codec）

#include "diag.h"
#include "device_cfg.h"
#include "wake_word.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_codec_dev_types.h"
#include "es8311_codec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_wn_iface.h"
#include "model_path.h"

#include "prompt_zai_de.h"
#include "audio_hub.h"
#include "echo_ref_adc.h"
#include "music_player.h"
#include "tts_client.h"

namespace {

constexpr const char* kTag = "wake";

// 读运行时配置的"连续对话保持时长"（秒）。0 = 关闭连聊。
// 以前这里用的是编译期 CONFIG_AMYAI_FOLLOW_UP_SEC（30 秒），
// 网页/配置里设的 600 秒根本没生效 —— 这正是"听完笑话再说话没反应"的根因之一。
int load_follow_up_sec()
{
    UserPrefs p{};
    user_prefs_defaults(&p);
    user_prefs_load(&p);
    return static_cast<int>(p.follow_up_sec);
}

constexpr int kHwRate  = 16000;   // 2026-12-01：统一到 16k（ES8311 支持 8k~48k，44.1k 是历史包袱）
constexpr int kAfeRate = 16000;   // esp-sr 只认这个
constexpr float kStep  = static_cast<float>(kHwRate) / kAfeRate;  // 2.75625

constexpr int kTaskStack = 20 * 1024;   // TLS 证书校验很吃栈，留足
constexpr int kTaskPrio  = 7;           // ★ 采集是硬实时：被播放/联网任务抢占超过 93ms 就会丢帧

i2s_chan_handle_t s_tx = nullptr;
// ★ 提示音播放期间暂停录音：否则喇叭播报会被麦克风录进去，
//   下一句的音频就和"好的马上为您调整"混在一起，识别必然失败。
//   用计数器而不是 bool：万一两个提示音重叠，先结束的那个不会把后来者的暂停清掉。
//   另外带 5 秒超时自恢复：任何异常导致暂停没被解除，也不会让设备永远听不见。
int s_listen_pause_cnt = 0;
int64_t s_pause_since_us = 0;
int64_t s_pause_end_us = 0;     // 播报结束时刻（AEC 收敛保护期用）

// 跨任务读写用原子操作，避免数据竞争，也避开 volatile 自增的编译告警
inline int pause_cnt_get() { return __atomic_load_n(&s_listen_pause_cnt, __ATOMIC_ACQUIRE); }
inline void pause_cnt_set(int v) { __atomic_store_n(&s_listen_pause_cnt, v, __ATOMIC_RELEASE); }
constexpr int64_t kPauseTimeoutUs = 12LL * 1000 * 1000;   // 一句话播报可能 4~6 秒，留足余量

const int16_t* s_afe_pcm = nullptr;   // 最近一次录音的 AFE 输出（给离线命令词）
size_t s_afe_pcm_len = 0;
size_t s_afe_pcm_start = 0;           // 人声起点（样本下标）：VAD 判定人声的位置 - 300ms
i2s_chan_handle_t s_rx = nullptr;
i2c_master_bus_handle_t s_bus = nullptr;
i2c_master_dev_handle_t s_xl = nullptr;   // XL9555 @0x20，控制功放
const audio_codec_if_t* s_codec = nullptr;   // ES8311（0x18/0x30）
// 诊断计数器：播放期间 VAD 判"人声"的帧数 / 总帧数
volatile uint32_t s_diag_vad_speech = 0;
volatile uint32_t s_diag_vad_total = 0;
// 这段录音是不是"播放窗口"里录的（音乐/TTS 播放中）。
// main 据此决定：只做本地播放指令匹配，绝不送云端。
volatile bool s_utt_from_playback = false;
const esp_afe_sr_iface_t* s_afe = nullptr;
esp_afe_sr_data_t* s_afe_data = nullptr;
srmodel_list_t* s_models = nullptr;
char s_model_name[64] = {0};
#if CONFIG_AMYAI_AEC && CONFIG_AMYAI_HW_ECHO_REF
bool s_hw_ref_ok = false;   // 硬件回采是否启动成功；失败退回软件回采
#endif

// ---------------------------------------------------------------- I2S
esp_err_t init_i2s()
{
    const int mclk = CONFIG_AMYAI_I2S_MCLK;
    const int bclk = CONFIG_AMYAI_I2S_BCLK;
    const int ws   = CONFIG_AMYAI_I2S_WS;
    const int din  = CONFIG_AMYAI_I2S_DIN;
    const int dout = CONFIG_AMYAI_I2S_DOUT;

    if (bclk < 0 || ws < 0 || din < 0) {
        ESP_LOGE(kTag, "I2S 引脚未配置：MCLK=%d BCLK=%d WS=%d DIN=%d DOUT=%d",
                 mclk, bclk, ws, din, dout);
        return ESP_ERR_INVALID_STATE;
    }

    i2s_chan_config_t chan_cfg = {};
    chan_cfg.id = I2S_NUM_0;
    chan_cfg.role = I2S_ROLE_MASTER;
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 512;
    chan_cfg.auto_clear_after_cb = true;

    // ★ 必须 TX+RX 双通道，只开 RX 时钟不跑，麦克风没数据
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "i2s_new_channel 失败: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std = {};
    std.clk_cfg.sample_rate_hz = kHwRate;
    std.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    std.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    std.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_16BIT;
    std.slot_cfg.ws_pol = false;
    std.slot_cfg.bit_shift = true;
    std.slot_cfg.left_align = true;
    std.gpio_cfg.mclk = (mclk < 0) ? I2S_GPIO_UNUSED : static_cast<gpio_num_t>(mclk);
    std.gpio_cfg.bclk = static_cast<gpio_num_t>(bclk);
    std.gpio_cfg.ws   = static_cast<gpio_num_t>(ws);
    std.gpio_cfg.din  = static_cast<gpio_num_t>(din);
    std.gpio_cfg.dout = (dout < 0) ? I2S_GPIO_UNUSED : static_cast<gpio_num_t>(dout);

    if (i2s_channel_init_std_mode(s_tx, &std) != ESP_OK ||
        i2s_channel_init_std_mode(s_rx, &std) != ESP_OK) {
        ESP_LOGE(kTag, "i2s 通道初始化失败");
        return ESP_FAIL;
    }

    // ★ 先把静音预装进 TX DMA（在 enable 之前）。
    //   不预装的话，通道刚使能时 DMA 是空的：i2s_channel_write 一直等不到空间，
    //   开机后约 5 秒内保活写入全部 ESP_ERR_TIMEOUT（实测 29 次、每次 ~160ms）。
    //   这段时间 BCLK 不输出 → 麦克风没有时钟 → 采到全 0，
    //   表现就是"刚开机那几秒叫不醒"。
    {
        static uint8_t s_silence[8192] = {};   // 8KB ≈ 4 个 DMA 描述符
        size_t preloaded = 0;
        const esp_err_t pre = i2s_channel_preload_data(s_tx, s_silence, sizeof(s_silence), &preloaded);
        if (pre != ESP_OK) {
            ESP_LOGW(kTag, "TX DMA 预装静音失败: %s", esp_err_to_name(pre));
        } else {
            ESP_LOGI(kTag, "TX DMA 预装静音 %u 字节（让 BCLK 立刻跑起来）",
                     static_cast<unsigned>(preloaded));
        }
    }

    if (i2s_channel_enable(s_tx) != ESP_OK || i2s_channel_enable(s_rx) != ESP_OK) {
        ESP_LOGE(kTag, "i2s 通道使能失败");
        return ESP_FAIL;
    }

    ESP_LOGI(kTag, "I2S 就绪 @%d Hz: MCLK=%d BCLK=%d WS=%d DIN=%d DOUT=%d",
             kHwRate, mclk, bclk, ws, din, dout);
    return ESP_OK;
}

void pa_set(bool on);   // 前向声明（定义在后面）
static int s_pa_gpio = -1;   // >=0：功放由该 GPIO 控制（新板 SPKEN=GPIO3）；-1：走 XL9555

// ---------------------------------------------------------------- 初始化
// ★ 这块板子上有 ES8311 codec（I2C 地址 0x18，8 位写法 0x30）。
//   麦克风（模拟）→ ES8311 ADC → I2S DIN；I2S DOUT → ES8311 DAC → 功放。
//   注意：ES8311 的寄存器是易失的，每次上电都必须重新初始化，
//   否则麦克风没有数据（DIN 全 0）、喇叭只有"啪"的一声。
esp_err_t init_codec()
{
    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port = I2C_NUM_0;
    bus_cfg.sda_io_num = static_cast<gpio_num_t>(CONFIG_AMYAI_I2C_SDA);
    bus_cfg.scl_io_num = static_cast<gpio_num_t>(CONFIG_AMYAI_I2C_SCL);
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&bus_cfg, &s_bus) != ESP_OK) {
        ESP_LOGE(kTag, "I2C 总线初始化失败");
        return ESP_FAIL;
    }

    i2c_device_config_t xl_cfg = {};
    xl_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    xl_cfg.device_address = 0x20;          // XL9555
    xl_cfg.scl_speed_hz = 400000;
    if (i2c_master_bus_add_device(s_bus, &xl_cfg, &s_xl) != ESP_OK) {
        ESP_LOGE(kTag, "XL9555 挂在 I2C 上失败，功放将无法控制");
        s_xl = nullptr;
    }

    // ---- ES8311 codec 初始化（关键：必须在每次上电后执行）----
    audio_codec_i2c_cfg_t i2c_cfg = {};
    i2c_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;   // 0x30（8 位）= 0x18（7 位）
    i2c_cfg.bus_handle = s_bus;

    const audio_codec_ctrl_if_t* ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl == nullptr) {
        ESP_LOGE(kTag, "codec 控制接口创建失败");
        return ESP_FAIL;
    }
    const audio_codec_gpio_if_t* gpio = audio_codec_new_gpio();
    if (gpio == nullptr) {
        ESP_LOGE(kTag, "codec GPIO 接口创建失败");
        return ESP_FAIL;
    }

    es8311_codec_cfg_t cc = {};
    cc.ctrl_if = ctrl;
    cc.gpio_if = gpio;
    cc.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;   // 麦克风 + 喇叭都要
    cc.pa_pin = -1;                                  // 功放由 XL9555 控制，不用 codec 的 PA 脚
    cc.master_mode = false;                          // ESP32 是 I2S master
    cc.use_mclk = (CONFIG_AMYAI_I2S_MCLK >= 0);
    cc.digital_mic = false;                          // 板上是模拟麦
    cc.mclk_div = 256;
    cc.hw_gain.pa_voltage = 5.0;
    cc.hw_gain.codec_dac_voltage = 3.3;

    const audio_codec_if_t* codec_if = es8311_codec_new(&cc);
    if (codec_if == nullptr) {
        ESP_LOGE(kTag, "es8311_codec_new 失败");
        return ESP_FAIL;
    }
    if (codec_if->open(codec_if, &cc, sizeof(cc)) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(kTag, "ES8311 打开失败");
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {};
    fs.bits_per_sample = 16;
    fs.channel = 1;
    fs.sample_rate = kHwRate;
    fs.mclk_multiple = 256;
    if (codec_if->set_fs != nullptr && codec_if->set_fs(codec_if, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(kTag, "ES8311 set_fs 返回非 0");
    }
    if (codec_if->set_mic_gain != nullptr) {
        // 18dB：实测说话峰值约 14000，内部还有余量不削顶；
        // 36dB 会直接削顶（MIC 峰值恒 32768），24dB 则接近满量程没有余量。
        codec_if->set_mic_gain(codec_if, 18.0f);
    }
    if (codec_if->enable != nullptr) {
        codec_if->enable(codec_if, true);
    }
    if (codec_if->set_vol != nullptr) {
        codec_if->set_vol(codec_if, -6.0f);   // DAC 留 6dB 余量，音量统一由 audio_hub 数字调节
    }
    if (codec_if->mute != nullptr) {
        codec_if->mute(codec_if, false);
    }
    s_codec = codec_if;

    // ---- 探测 XL9555（决定功放走 XL9555 还是 GPIO3，兼容两种板子）----
    {
        // XL9555 是否在（0x20）
        i2c_device_config_t xcfg = {};
        xcfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        xcfg.device_address = 0x20;
        xcfg.scl_speed_hz = 400000;
        i2c_master_dev_handle_t xdev = nullptr;
        if (i2c_master_bus_add_device(s_bus, &xcfg, &xdev) == ESP_OK) {
            uint8_t r = 0;
            uint8_t v = 0;
            const esp_err_t xr = i2c_master_transmit_receive(xdev, &r, 1, &v, 1, 50);
            ESP_LOGI(kTag, "XL9555 探测(0x20)：%s（读回 0x%02X）",
                     (xr == ESP_OK) ? "在线" : "不在", v);
            if (xr != ESP_OK) {
                // 新板（AI_Audio）：没有 XL9555，SPKEN 直连 ESP32 的 GPIO3（原理图第 15 脚）
                s_pa_gpio = 3;
                gpio_config_t gio = {};
                gio.pin_bit_mask = 1ULL << s_pa_gpio;
                gio.mode = GPIO_MODE_OUTPUT;
                gio.pull_up_en = GPIO_PULLUP_DISABLE;
                gio.pull_down_en = GPIO_PULLDOWN_DISABLE;
                gio.intr_type = GPIO_INTR_DISABLE;
                gpio_config(&gio);
                gpio_set_level(static_cast<gpio_num_t>(s_pa_gpio), 0);
                ESP_LOGI(kTag, "功放改用 GPIO%d（SPKEN），初始关闭", s_pa_gpio);
            }
            i2c_master_bus_rm_device(xdev);
        }
    }

    // 先把功放关掉，避免上电爆音
    pa_set(false);
    ESP_LOGI(kTag, "ES8311 就绪（模拟麦 + DAC，麦克风增益 18dB）");
    return ESP_OK;
}


// ---------------------------------------------------------------- 功放 + 提示音
// 旧板（DNESP32S3B）：SPK_CTRL 接 XL9555(0x20) 的 IO0_5
// 新板（AI_Audio）：没有 XL9555，SPKEN 直连 ESP32 的 GPIO3（高电平使能）
// 检测不到 XL9555 时自动改用 GPIO3，兼容两种板子。
static bool s_pa_state = false;

void pa_set(bool on)
{
    if (s_pa_gpio >= 0) {
        gpio_set_level(static_cast<gpio_num_t>(s_pa_gpio), on ? 1 : 0);
        s_pa_state = on;
        return;
    }
    if (s_xl == nullptr) {
        return;
    }
    uint8_t b[3];
    // config0: bit5 设为输出(0)，其余保持输入(1)
    b[0] = 0x06;
    b[1] = static_cast<uint8_t>(0xFF & ~(1u << 5));
    b[2] = 0xFF;
    for (int i = 0; i < 2; ++i) {
        if (i2c_master_transmit(s_xl, b, 3, 100) == ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    // output0: bit5 拉高/拉低（NS4168: CTRL 高电平 = 使能 + 右声道）
    b[0] = 0x02;
    b[1] = on ? static_cast<uint8_t>(1u << 5) : 0x00;
    b[2] = 0xFF;
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3; ++i) {
        err = i2c_master_transmit(s_xl, b, 3, 100);
        if (err == ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "功放控制写入失败: %s", esp_err_to_name(err));
    } else {
        // 回读输出寄存器，确认 XL9555 真的写进去了（否则说明 I2C 假的成功）
        uint8_t reg = 0x02;
        uint8_t val = 0xFF;
        if (i2c_master_transmit_receive(s_xl, &reg, 1, &val, 1, 100) == ESP_OK) {
            if ((val & 0x20) != ((on ? 1u : 0u) << 5)) {
                ESP_LOGW(kTag, "功放回读不一致：写 %s，回读 0x%02X", on ? "ON" : "OFF", val);
            } else if (on != s_pa_state) {
                s_pa_state = on;
                ESP_LOGI(kTag, "功放 %s（回读 0x%02X 确认）", on ? "ON" : "OFF", val);
            }
        } else {
            ESP_LOGW(kTag, "功放寄存器回读失败");
        }
    }
}

// 把「在的」播出去（走 AudioHub）
// 放慢到 0.85 倍速播放：小喇叭上太快会听不清，稍微拉长并降低音调更好辨认
void play_prompt()
{
    // 延迟 500ms 再播：和本地应答保持一致的节奏
    vTaskDelay(pdMS_TO_TICKS(500));
    const int slow_rate = kPromptZaiDeRate * 85 / 100;
    // ★ 提示音必须"暂停录音 → 播 → 恢复录音"：
    //   1) 否则提示音会被录进缓冲，VAD 把它当人声 → 静音 450ms 就提前断句
    //      （用户还没开口窗口就关了，表现为"要说两次"）
    //   2) 恢复时 wake_pause_listening 会置 s_pause_end_us，
    //      后面的 500ms "AEC 收敛保护期"才有依据
    // ★ 唤醒应答和正常播放一致：不再额外压到 40%
    //   （播报闪避现在只在 VAD 听到人声时触发，播放时默认 100%）
    audio_hub_set_duck(100);
    wake_pause_listening(true);
    audio_hub_play_pcm(kPromptZaiDe, kPromptZaiDeLen, slow_rate, AUDIO_PRIO_PROMPT);
    // ★ 等 I2S DMA 里的余音放完（93ms）再恢复录音：
    //   播放函数返回只代表"写完"，喇叭其实还在响；这段尾音 AEC 无法消除
    //   （参考信号已经没了），留着会被 VAD 当成人声。
    vTaskDelay(pdMS_TO_TICKS(120));
    wake_pause_listening(false);
    audio_hub_set_duck(100);
}

// ---------------------------------------------------------------- AFE
esp_err_t init_afe()
{
    s_models = esp_srmodel_init("model");
    if (s_models == nullptr || s_models->num <= 0) {
        ESP_LOGE(kTag, "model 分区加载失败");
        return ESP_FAIL;
    }
    if (esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr) == nullptr) {
        ESP_LOGE(kTag, "model 分区里没有 WakeNet 模型");
        return ESP_FAIL;
    }

    std::strncpy(s_model_name, CONFIG_AMYAI_WAKE_MODEL, sizeof(s_model_name) - 1);

    // 输入格式：M=麦克风，R=播放参考通道（AEC 必需），N=未使用
#if CONFIG_AMYAI_AEC
    const char* input_fmt = "MR";     // 1 路麦克风 + 1 路喇叭参考
#else
    const char* input_fmt = "M";      // 只有麦克风
#endif
    afe_config_t* cfg = afe_config_init(input_fmt, s_models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (cfg == nullptr) {
        ESP_LOGE(kTag, "afe_config_init 失败");
        return ESP_FAIL;
    }
    cfg->wakenet_init = true;
    cfg->wakenet_model_name = s_model_name;
    cfg->pcm_config.sample_rate = kAfeRate;

    // ★ 显式关闭降噪（NS）
    //   esp-sr 对 AFE_TYPE_SR（语音识别）本来就默认不启用 NS：
    //     - WakeNet 和云端 ASR 自身抗噪，NS 的谱减失真反而会降低唤醒/识别率
    //     - 我们已经用 AEC（消自己回声）+ VADNet（只放人声段）做净化
    //   注意：esp-sr 的 NS 库（libnsnet3）仍会被 AFE 的模型注册表引用进固件，
    //         这部分静态占用去不掉；能省的是运行时缓冲。
    cfg->ns_init = false;
#if CONFIG_AMYAI_AEC
    // 打开声学回声消除：AFE 的输入变成"麦克风 + 参考信号"两路交织，
    // 输出的是消掉喇叭声音之后的干净人声。这样播报时也能继续听（打断的前提）。
    cfg->aec_init = true;
    // ★ NLP 用 VERYAGGR（最强回声抑制）。
    //   之前 AGGR 时启动日志打的是 `AEC(SR_HIGH_PERF, NLP_OFF)`，
    //   而播报期间 VAD 仍持续判人声——回声没被消掉，导致"自己打断自己"
    //   和"自问自答"循环。VERYAGGR 是 esp-sr 提供的最高档。
    cfg->aec_nlp_level = AEC_NLP_LEVEL_VERYAGGR;
#endif
#if CONFIG_AMYAI_VAD_GATE
    // 人声检测优先用神经网络模型（vadnet1_medium），没有就退回 WebRTC。
    // 业界早已从 GMM(WebRTC) 转向神经网络 VAD（Silero 那一类）：
    // 安静房间里 WebRTC 也会把底噪大面积判成人声（实测 106/156 帧），
    // 换 VADNet 后同样的环境只剩个位数帧。
    cfg->vad_init = true;
    char* vad_model = esp_srmodel_filter(s_models, ESP_VADN_PREFIX, nullptr);
    if (vad_model != nullptr) {
        cfg->vad_model_name = vad_model;
        ESP_LOGI(kTag, "VAD 使用神经网络模型：%s", vad_model);
    } else {
        // 退回 WebRTC：mode 2 是业界推荐默认值（0 最宽松、3 最严格）
        cfg->vad_mode = VAD_MODE_2;
        ESP_LOGW(kTag, "分区里没有 VADNet 模型，退回 WebRTC VAD（mode 2）");
    }
    // 参数取业界默认：
    //   最短人声 250ms  <- Silero min_speech_duration_ms
    //   最短静音 500ms  <- ZEGO SilenceSegmentation / 讯飞断句建议
    //   前置延迟 300ms  <- Silero speech_pad_ms
    cfg->vad_min_speech_ms = CONFIG_AMYAI_VAD_MIN_SPEECH_MS;
    cfg->vad_min_noise_ms  = CONFIG_AMYAI_VAD_MIN_NOISE_MS;
    cfg->vad_delay_ms      = CONFIG_AMYAI_VAD_GATE_MS;
#endif

    s_afe = esp_afe_handle_from_config(cfg);
    if (s_afe == nullptr) {
        ESP_LOGE(kTag, "AFE 句柄获取失败");
        afe_config_free(cfg);
        return ESP_FAIL;
    }
    s_afe_data = s_afe->create_from_config(cfg);
    afe_config_free(cfg);
    if (s_afe_data == nullptr) {
        ESP_LOGE(kTag, "AFE 创建失败（内存不足？）");
        return ESP_FAIL;
    }
    ESP_LOGI(kTag, "AFE 就绪 @%d Hz，唤醒词 = \"%s\"", kAfeRate, CONFIG_AMYAI_WAKE_TEXT);
    return ESP_OK;
}

}  // namespace

void WakeWord::task_entry(void* arg)
{
    static_cast<WakeWord*>(arg)->run();
}

void WakeWord::run()
{
    const int chunk = s_afe->get_feed_chunksize(s_afe_data);
    const int ch    = s_afe->get_feed_channel_num(s_afe_data);
    const int need  = chunk;          // ★ 固定按"单声道样本数"计，通道交织单独处理

    ESP_LOGI(kTag, "AFE: chunk=%d 通道=%d（%s）", chunk, ch,
             (ch >= 2) ? "麦克风+参考信号，AEC 已开" : "仅麦克风");

    // 硬件采集缓冲：16kHz 立体声（ES8311 输出在左槽位，右槽位为空）
    constexpr int kHwFrames = 512;
    static int16_t hw[kHwFrames * 2];

    // 麦克风单声道样本（AFE 的每帧输入）
    int16_t* mono = static_cast<int16_t*>(
        heap_caps_malloc(need * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (mono == nullptr) {
        mono = static_cast<int16_t*>(malloc(need * sizeof(int16_t)));
    }
    if (mono == nullptr) {
        ESP_LOGE(kTag, "麦克风缓冲分配失败");
        vTaskDelete(nullptr);
    }

    // 最终喂给 AFE 的缓冲：开了 AEC 就是 [mic, ref] 交织
    int16_t* feed = static_cast<int16_t*>(
        heap_caps_malloc(need * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (feed == nullptr) {
        feed = static_cast<int16_t*>(malloc(need * 2 * sizeof(int16_t)));
    }
    if (feed == nullptr) {
        ESP_LOGE(kTag, "交织缓冲分配失败");
        vTaskDelete(nullptr);
    }

#if CONFIG_AMYAI_AEC
    // AEC 参考信号缓冲 + 延迟补偿（毫秒 -> 采样点）
    int16_t* refbuf = static_cast<int16_t*>(malloc(need * sizeof(int16_t)));
    uint32_t aec_active_cnt = 0;    // 播放中（参考有效）的帧数，诊断用
    uint32_t aec_frame_cnt  = 0;
    if (refbuf == nullptr) {
        ESP_LOGE(kTag, "参考信号缓冲分配失败");
        vTaskDelete(nullptr);
    }
#endif

    // 降采样状态
    float pos = 0.0f;      // 下一个输出样本在输入块中的位置
    int16_t tail = 0;      // 上一块最后一个样本（用于跨块插值）
    int filled = 0;        // feed 里已填多少
    int silent_secs = 0;   // 连续静音秒数，用于断流自愈
    bool mic_dead = false; // 判定麦克风硬件故障（停止重启，语音输入停用）
    int  mic_retry_secs = 0;  // 故障状态下每隔一段时间再试一次
    int read_fail = 0;     // I2S 读取失败次数（诊断用）
    int good_secs = 0;     // 连续有真实音频的秒数（判定恢复用）
    int log_sec = 0;       // 日志节拍（每 5 秒打一次电平）
    int fed_chunks = 0;    // 已喂给 AFE 的块数（诊断）
    int res_cnt = 0;       // AFE 返回结果的次数（诊断）
    int last_st = 0;       // 最近一次 AFE 状态（诊断）
    (void)last_st;
    int l_pk = 0, r_pk = 0;  // 左右声道峰值（诊断）
    bool follow_up_mode = false;   // 连续对话：回复完继续聆听，不用再喊唤醒词
    int follow_up_turns = 0;       // 连续对话轮数
    // ★ 连续对话的时长用【运行时配置】(UserPrefs.follow_up_sec)，不是编译期常量：
    //   以前用 CONFIG_AMYAI_FOLLOW_UP_SEC（30 秒），网页里设的 600 秒根本没生效。
    int follow_up_sec = 300;       // 当前生效值（0 = 关闭连聊），进入连聊时从 NVS 刷新
    int follow_up_idle_chunks = 0; // 本轮连聊里累计"没听到人声"的时长（100 块 = 1 秒）
    // ★ 麦克风声道判定：这块板子的数字麦固定只输出在某一路，开机统计 1 秒后锁定，
    //   不要用"开机至今累加"来比较（会 int 溢出，导致选到空声道被误判成断流）
    uint32_t ch_vote_left = 0;
    uint32_t ch_vote_right = 0;
    bool ch_locked = false;
    bool use_left = false;

    // 麦克风电平统计（每秒打印一次，用来确认音频真的进来了）
    uint32_t lvl_sum = 0;
    uint32_t lvl_max = 0;
    int lvl_cnt = 0;

    // 唤醒后的录音缓冲（最长 6 秒 @16kHz = 96000 样本 = 192KB，放 PSRAM）
    // 正常会用 VAD 自动断句（说完就停），只有一直没停才录满 6 秒
    constexpr int kRecordSamples = kAfeRate * 5;   // 最长 5 秒（原 6 秒）：控制 ASR 上传量和响应延迟
    auto* rec = static_cast<int16_t*>(
        heap_caps_malloc(kRecordSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (rec == nullptr) {
        rec = static_cast<int16_t*>(malloc(kRecordSamples * sizeof(int16_t)));
    }
    // ★ 同时缓存一份 AFE 处理后的音频（降噪+增益），给离线命令词识别用。
    //   官方要求 MultiNet 吃 AFE 输出而不是原始麦克风数据，识别率差很多。
    auto* afe_pcm = static_cast<int16_t*>(
        heap_caps_malloc(kRecordSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (afe_pcm == nullptr) {
        afe_pcm = static_cast<int16_t*>(malloc(kRecordSamples * sizeof(int16_t)));
    }
    int afe_fill = 0;
    s_afe_pcm = afe_pcm;
    s_afe_pcm_len = 0;
    AMYAI_DIAGI(kTag, "录音缓冲: rec=%s(%d KB) afe_pcm=%s(%d KB)",
             rec ? "OK" : "NULL", kRecordSamples * 2 / 1024,
             afe_pcm ? "OK" : "NULL", kRecordSamples * 2 / 1024);

    bool recording = false;
    int rec_fill = 0;

    // VAD 断句状态
    int speech_start = 0;      // 人声起点（AFE 缓冲下标，给离线识别用）
    int speech_start_raw = 0;  // 人声起点（rec 原始缓冲下标，给云端 ASR 用）
    int dbg_pk_max = 0;        // 本秒内 10ms 块的最大峰值（诊断）
    int vad_acc = 0;           // 当前 10ms 块的能量累加
    int vad_n = 0;             // 当前块已累计样本数
    bool speech_seen = false;  // 本次录音是否已经检测到人声
    int quiet_chunks = 0;      // 人声之后连续安静的 10ms 块数
    int total_chunks = 0;      // 本次录音总块数（用于最短录音保护）
    int ov_playing = 0;        // 本次录音窗口里"喇叭正在响"的块数（回声污染时长）

    int speech_chunks = 0;     // 连续有声的块数（要求持续 150ms 才算开始说话）
    int speech_total = 0;      // 本次录音累计有声道块数（不因静音清零）：关窗要求 ≥400ms 语音
    int noise_pk = 1200;       // 环境底噪峰值估计（自适应）
    uint32_t vad_pk = 0;       // 当前 10ms 块的峰值
    bool barge_done = false;   // 本轮播报是否已经触发过打断
#if CONFIG_AMYAI_BARGE_IN
    bool barge_ok = false;     // 当前是否允许打断（AEC 收敛后）
    int  barge_tick = 0;       // 10ms 节拍计数
    int  echo_pk = 0;          // 播放期间的残余回声峰值基线（自适应）
    int64_t barge_last_us = 0; // 上次打断时刻（冷却用）
#endif

#if CONFIG_AMYAI_VAD_GATE
    // ★ WebRTC VAD 人声门控
    //   AFE 内部一直在跑 VAD(WebRTC)（基于频谱的人声检测，纯本地），
    //   以前我们没用它的结果，只靠"能量超过底噪 N 倍"判断说话，
    //   结果电视声、关门声这类"很响但不像人声"的声音会误触发。
    //   现在要求：能量达标 AND 最近 CONFIG_AMYAI_VAD_GATE_MS 内 VAD 报过人声。
    int64_t afe_speech_us = 0;      // 最近一次 VAD 判定为人声的时刻
    int vad_run_frames = 0;         // VAD 连续判为人声的帧数（每帧 32ms），打断判据
    bool afe_vad_now = false;       // 当前 VAD 帧的瞬时判定（人声/非人声），录音断句用
    int64_t vad_last_speech_us = 0; // 最近一次 VAD 判定人声的时刻（闪避恢复用）
    int64_t playback_start_us = 0;  // 本次播放开始时刻（播报闪避只认"播放开始之后"的人声）
    bool was_playing = false;       // 上一拍是否在播放（上升沿记开始时刻）
    uint32_t afe_speech_cnt = 0;    // 累计人声帧（诊断）
    uint32_t afe_frame_cnt  = 0;    // 累计帧（诊断）
    uint32_t vad_reject_cnt = 0;    // 因 VAD 否决而丢弃的"响但不似人声"次数（诊断）
#endif

    while (true) {
        // 配置模式暂停：不读 I2S、不喂 AFE，把 CPU 和音频通道让给配置页面
        // 空闲时也要处理休眠请求（配置模式退出会调用 sleep_now()，那时没有录音回调）
        if (sleep_request_ && !recording) {
            sleep_request_ = false;
            sleeping_ = true;
            follow_up_mode = false;
            follow_up_turns = 0;
            enabled_ = false;
            ESP_LOGI(kTag, "已休眠：停止响应，需重新喊唤醒词");
        }

        if (pause_request_) {
            if (recording) {
                recording = false;
                rec_fill = 0;
                afe_fill = 0;
                speech_seen = false;
                quiet_chunks = 0;
                total_chunks = 0;
                speech_chunks = 0;
                speech_total = 0;
                silent_secs = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        size_t got = 0;
        if (i2s_channel_read(s_rx, hw, sizeof(hw), &got, pdMS_TO_TICKS(1000)) != ESP_OK || got < 8) {
            ++read_fail;
            continue;
        }
        const int frames = static_cast<int>(got / 4);  // 16bit × 2 声道

        // 判断麦克风在哪一路（左右声道能量对比）
        int le = 0, re = 0;
        for (int i = 0; i < frames; ++i) {
            const int l = hw[i * 2];
            const int r = hw[i * 2 + 1];
            const int la = (l < 0) ? -l : l;
            const int ra = (r < 0) ? -r : r;
            le += la;
            re += ra;
            if (la > l_pk) l_pk = la;
            if (ra > r_pk) r_pk = ra;
        }
        // 声道判定：前 1 秒（约 86 块）投票，之后锁定，运行期不再切换
        if (!ch_locked) {
            if (le > re) {
                ++ch_vote_left;
            } else if (re > le) {
                ++ch_vote_right;
            }
            if (ch_vote_left + ch_vote_right >= 86) {
                use_left = (ch_vote_left >= ch_vote_right);
                ch_locked = true;
                ESP_LOGI(kTag, "麦克风声道锁定：%s声道（左票 %u / 右票 %u）",
                         use_left ? "左" : "右",
                         static_cast<unsigned>(ch_vote_left),
                         static_cast<unsigned>(ch_vote_right));
            }
        }

        // 16k 直采（不需要重采样；kStep == 1 时下面的插值退化为直通）
        while (pos < frames) {
            // pos 可能是负数（跨块插值借用上一块最后一个样本），必须向下取整
            const int i0 = static_cast<int>(std::floor(pos));
            const float frac = pos - i0;
            const int16_t a = (i0 < 0) ? tail : hw[i0 * 2 + (use_left ? 0 : 1)];
            const int16_t b = (i0 + 1 < frames) ? hw[(i0 + 1) * 2 + (use_left ? 0 : 1)] : a;
            const int16_t v = static_cast<int16_t>(a + (b - a) * frac);

            mono[filled++] = v;

            // 录音状态：把降采样后的 16k 样本存进缓冲
            const bool listen_paused = (pause_cnt_get() > 0);
            // ★ 播放窗口：只要"有声音在放"（音乐 / TTS / 提示音）就一直听。
            //   以前 TTS 播放期间是彻底不听（discard_input），导致"说停没反应"；
            //   现在统一成：播放中继续录音 + 把播放音量压到 40% 给麦克风留余地，
            //   识别结果只交给本地 MultiNet 做"停/换/音量"这类指令（见 main）。
            const bool playback_window = audio_hub_busy();
#if CONFIG_AMYAI_BARGE_IN
            // ★ 打断（barge-in）：靠 AEC 把喇叭自己的声音消掉，播报期间也继续听。
            //   但播报刚开始的 600ms 内仍按"暂停"处理：AEC 还没收敛，
            //   起播瞬态容易被误判成人声，导致"自己把自己打断"。
            //   每 10ms 才更新一次窗口，避免每个样本都读一次定时器。
            if (--barge_tick <= 0) {
                barge_tick = kAfeRate / 100;
                barge_ok = listen_paused &&
                           (esp_timer_get_time() - s_pause_since_us > 600LL * 1000);   // 600ms：AEC 收敛需要时间
#if CONFIG_AMYAI_VAD_GATE
                // ★ 还没进入"可打断"状态时（没在播报 / 起播 600ms 收敛期内），
                //   必须把连续人声帧清零。否则播报前用户说的话、提示音的余响
                //   都会攒进计数，等 barge_ok 一变 true 立刻触发打断
                //   —— 表现就是"笑话刚开口就自己断了"。
                if (!barge_ok) {
                    vad_run_frames = 0;
                }
#endif
                // 播放时默认「正常音量」，不压低；只有 VAD 判到人声（用户开口）才压到 50%，
                // 人声消失后再保持 1 秒恢复 100%（防 VAD 抖动导致音量忽大忽小）。
                // ★ 只认「本次播放开始之后」的人声：用户刚说完指令、紧接着的回复/提示音
                //   不应该被上一句话的 VAD 尾音压住（否则回复开头 1~2 秒还是小声）。
                if (!playback_window) {
                    barge_done = false;   // 播报结束，下一轮可以再次打断
                    audio_hub_set_duck(100);
                    was_playing = false;
                } else {
                    const int64_t now_us = esp_timer_get_time();
                    if (!was_playing) {
                        was_playing = true;
                        playback_start_us = now_us;
                    }
                    const bool voice_recent =
                        (afe_speech_us > playback_start_us) &&
                        (now_us - afe_speech_us < 1000LL * 1000);
                    audio_hub_set_duck(voice_recent ? 50 : 100);
                }
            }
#if CONFIG_AMYAI_BARGE_VOICE
            const bool barge_window = barge_ok || playback_window;
#else
            // 播放窗口：有声音在放就一直录音（不再丢弃输入），交给本地指令匹配
            const bool barge_window = playback_window;
#endif
#else
            const bool barge_window = playback_window;
#endif
            // ★ 播报期间也要"开一个录音窗口"，否则 VAD 检测代码根本不执行
            //   （播报时正常流程里 recording 是 false，等于关掉了耳朵）
            if (barge_window && !recording && (enabled_ || playback_window) && !mic_dead) {
                // ★ 播放中不看 enabled_：TTS 播报时 enabled_ 是 false（唤醒后要等整轮
                //   处理完才置回 true），但这时恰恰最需要听「停」。
                recording = true;
                s_utt_from_playback = true;   // 标记：这段录音来自播放窗口
                rec_fill = 0;
                afe_fill = 0;
                speech_start = 0;
                vad_acc = 0;
                vad_n = 0;
                speech_seen = false;
                quiet_chunks = 0;
                total_chunks = 0;
                speech_chunks = 0;
                speech_total = 0;
            }
            const bool discard_input = listen_paused && !barge_window;

            if (recording && discard_input) {
                // 提示音正在播：这期间的音频丢掉，播完从零开始一个新窗口，
                // 避免喇叭声被录进来污染下一句。
                rec_fill = 0;
                afe_fill = 0;
                speech_start = 0;
                vad_acc = 0;
                vad_n = 0;
                speech_seen = false;
                quiet_chunks = 0;
                total_chunks = 0;
                speech_chunks = 0;
                speech_total = 0;
            }
            if (recording && rec != nullptr && !discard_input && !mic_dead) {
                // ★ 硬保护：绝不能写越界（越界会破坏堆，导致状态机卡死）
                if (rec_fill < kRecordSamples) {
                    rec[rec_fill++] = v;
                }

                // ---- VAD 断句：用"峰值"判断，说话峰值远大于底噪（实测 7000+ vs 1700）----
                const uint32_t av = static_cast<uint32_t>(v < 0 ? -v : v);
                vad_acc += av;
                if (av > vad_pk) {
                    vad_pk = av;
                }
                if (++vad_n >= kAfeRate / 100) {          // 10ms 一块
                    const int pk = static_cast<int>(vad_pk);
                    vad_acc = 0;
                    vad_pk = 0;
                    vad_n = 0;
                    ++total_chunks;
                    // ★ 统计"这段录音里喇叭正在响"的时长：它是回声污染的量化指标，
                    //   也用来判断这段录音到底是"播放窗口指令"还是"普通对话"。
                    if (total_chunks == 1) {
                        ov_playing = 0;
                    }
                    if (audio_hub_busy()) {
                        ++ov_playing;
                    }

                    // 底噪峰值自适应：慢速跟随最小值
                    if (pk < noise_pk) {
                        noise_pk = (noise_pk * 7 + pk) / 8;
                    } else if (pk < noise_pk * 2) {
                        noise_pk = (noise_pk * 31 + pk) / 32;
                    }
                    if (noise_pk < 250) noise_pk = 250;
                    if (pk > dbg_pk_max) dbg_pk_max = pk;

                    // 说话阈值：要明显高于底噪，但别高到把人声挡掉。
                    // 2026-11-29 实测（旧板 18dB 增益）：底噪峰值 110~560，说话峰值 2500~4300。
                    // 2026-12-30 新板（硬件回采改版）实测：空闲峰值 ~330、说话峰值 1100~1500，
                    // 比旧板低 7~10 倍；原阈值 max(底噪*2, 1500) 和底噪下限 800 会让新板
                    // 「一个字都判不成语音」→ 录音不送 ASR（"讲个笑话"没反应）。
                    // 现在下限/阈值随实测下调，底噪自适应仍按 2 倍留余量。
                    const int speech_pk_thresh = music_window_
                                                     ? ((noise_pk * 3 > 2000) ? (noise_pk * 3) : 2000)
                                                     : ((noise_pk * 2 > 600) ? (noise_pk * 2) : 600);
                    const int quiet_pk_thresh = music_window_
                                                    ? ((noise_pk * 2 > 1000) ? (noise_pk * 2) : 1000)
                                                    : ((noise_pk * 2 > 700) ? (noise_pk * 2) : 700);

#if CONFIG_AMYAI_VAD_GATE
                    // 人声门控：能量要达标，同时最近 N 毫秒内人声检测报过人声。
                    // 两者都满足才认。被否决掉的"很响但不像人声"单独计数，方便调参。
                    const bool vad_says_speech =
                        (afe_speech_us != 0) &&
                        (esp_timer_get_time() - afe_speech_us <
                         static_cast<int64_t>(CONFIG_AMYAI_VAD_GATE_MS) * 1000);
                    if (!vad_says_speech && pk > speech_pk_thresh && !speech_seen) {
                        ++vad_reject_cnt;   // 纯响，但 VAD 说不是人声
                    }
#else
                    const bool vad_says_speech = true;
#endif

#if CONFIG_AMYAI_BARGE_IN
                    // 播放期间测"残余回声基线"：没被判成人声的块，把峰值慢慢平均进来。
                    // 打断要求能量明显超过这个基线，避免 AEC 没消干净的回声触发打断。
                    if (listen_paused) {
                        if (!((pk > speech_pk_thresh) && vad_says_speech)) {
                            echo_pk = (echo_pk > 0) ? ((echo_pk * 15 + pk) / 16) : pk;
                        }
                    } else {
                        echo_pk = 0;   // 没在播就清空基线
                    }
#endif

                    if (total_chunks > 20) {
                        // ★ 纯 VAD 判据：不再要求能量超过自适应阈值。
                        //   能量阈值在麦克风削顶（播报时 32768）或环境骤变时会失真，
                        //   而 VADNet 本身就是专用的人声检测，实测分得很准。
                        //   能量只保留为诊断输出（串口照常打 MIC 峰值）。
#if CONFIG_AMYAI_VAD_GATE
                        // ★ 播报刚结束的 500ms 内不认人声：
                        //   唤醒后立刻播「在的」，AEC 收敛需要时间，残留会被 VAD 当成人声；
                        //   提示音一停就"静音 450ms → 断句"，用户的指令还没说出口就被截断
                        //   —— 这就是"要说两次"的根因。
                        const bool vad_settle =
                            (esp_timer_get_time() - s_pause_end_us) < 500LL * 1000;   // 提示音余响 + 房间混响，给用户留反应时间
                        // 断句判据：以能量为主。
                        // 实测 VADNet 要连续 ~250ms 人声才报"人声"，像「讲个笑话」这种
                        // 短句会被它漏掉；而能量阈值（1600，实测底噪 110~560、
                        // 人声 2500~4300）已经能把噪声和说话分得很开。
                        // VAD 只在"打断"和"否决响噪"里继续用。
                        const bool speech_now = !vad_settle && pk > speech_pk_thresh;
#else
                        const bool speech_now = (pk > speech_pk_thresh);   // 关了 VAD 时退回能量判据
#endif
                        if (speech_now) {
                            ++speech_chunks;
                            ++speech_total;      // 累计语音（不清零）：关窗门槛用
                            // ★ 不直接清零：VAD 帧级会偶发闪一下人声，
                            //   清零会导致"说完"永远凑不满 450ms 静音（表现为录满 6 秒上限）
                            quiet_chunks -= 1;   // 平等权重：VAD 闪一下不至于把累积清零
                            if (quiet_chunks < 0) {
                                quiet_chunks = 0;
                            }
#if CONFIG_AMYAI_BARGE_IN
                            // ★ 打断判定改为"VAD 连续人声帧"，见 fetch 处的 vad_run_frames
                            //   （播报时麦克风常被喇叭打到削顶 32768，能量基线和阈值全部失真，
                            //    原来的 pk > echo_pk*2 永远不可能满足）
                            (void)barge_window;
#endif
                            if (speech_chunks >= (music_window_ ? 8 : 10)) {
                                if (!speech_seen && music_window_) {
                                    ESP_LOGI(kTag, "音乐窗口：检测到人声（峰值 %d）", pk);
                                }
                                if (!speech_seen) {
                                    // ★ 记下人声起点：VAD 判定的这一刻往回留 300ms。
                                    //   AFE 缓冲给离线识别用，rec 原始缓冲给云端 ASR 用——
                                    //   两路都用 VAD 的精确边界，不再靠阈值猜裁剪位置。
                                    // ★ 回看 500ms = VAD 延迟(250ms) + 抖动余量(250ms)
                //   我们的 vad_min_speech_ms=250：VADNet 必须听到 250ms 人声才报"开始"，
                //   这是硬延迟。回看 300ms 只剩 50ms 余量，实测会切掉第一个字
                //   （"讲个笑话"→"个笑话"）；500ms 与主流断句方案（讯飞/ZEGO 300ms 起）一致。
                constexpr int kPreMargin = kAfeRate * 500 / 1000;
                                    speech_start = (afe_fill > kPreMargin) ? (afe_fill - kPreMargin) : 0;
                                    speech_start_raw = (rec_fill > kPreMargin) ? (rec_fill - kPreMargin) : 0;
                                    AMYAI_DIAGI(kTag, "人声起点：AFE 第 %d 样本（%d ms），原始第 %d 样本",
                                             speech_start, speech_start * 1000 / kAfeRate,
                                             speech_start_raw);
                                }
                                speech_seen = true;
                            }
                        } else {
                            if (!speech_seen) {
                                // ★ 字与字之间会自然掉音，这里只衰减不清零，
                                //   否则语速正常的一句话永远凑不满"连续 N 块"，
                                //   实测表现为"说了没反应，要说好几遍才触发"。
                                speech_chunks -= 2;
                                if (speech_chunks < 0) {
                                    speech_chunks = 0;
                                }
                            } else {
                                speech_chunks = 0;
                                if (!speech_now) {      // VAD 判为静音（不再看能量）
                                    ++quiet_chunks;
                                }
                            }
                        }
                    }
                }
                // 结束条件：确实说过话 + 静音（音乐窗口 500ms，正常 600ms）+ 最短录音；或录满上限
                const int quiet_need = music_window_ ? 45 : 45;   // 450ms 静音即断句
                const int min_chunks = music_window_ ? 30 : 80;   // 音乐窗口至少要 300ms 人声
                // ★ 关窗必须"累计真实语音 ≥ 400ms"：
                //   提示音余响只有 100~200ms，凑不够这个量，因此不会把窗口提前关掉；
                //   而用户真正说的话（≥400ms）即使落在收敛保护期里也能正常收进来。
                const int speech_need = 30;   // 300ms 累计语音就算"用户开口"（能量门控已挡掉噪声）
                const bool vad_done = speech_seen && speech_total >= speech_need &&
                                      quiet_chunks >= quiet_need && total_chunks >= min_chunks;
                const int rec_limit = music_window_ ? (kAfeRate * 5 / 2) : kRecordSamples;   // 音乐窗口最多 2.5 秒

                // ★ 连续对话的时长判定放在下面"没听到人声"的分支里（按累计空闲时长算），
                //   这里只保留原来的"单个窗口超长"兜底，正常情况下不会触发。
                const int kFollowUpChunks = follow_up_sec * 100;
                if (follow_up_mode && !music_window_ && !speech_seen && kFollowUpChunks > 0 &&
                    total_chunks >= kFollowUpChunks) {
                    recording = false;
                    follow_up_mode = false;
                    rec_fill = 0;
                    afe_fill = 0;
                    enabled_ = true;
                    follow_up_idle_chunks = 0;
                    ESP_LOGI(kTag, "连续对话窗口结束（没听到说话），回到唤醒词模式");
                } else if (vad_done || rec_fill >= rec_limit) {
                    recording = false;
                    // ★ 整段都没检测到人声：不送云端识别（否则 ASR 返回乱码，白花一次调用）
                    if (!speech_seen) {
                        rec_fill = 0;
                        afe_fill = 0;
                        vad_acc = 0;
                        vad_n = 0;
                        quiet_chunks = 0;
                        total_chunks = 0;
                        speech_chunks = 0;
                        speech_total = 0;
                        if (music_window_) {
                            static int s_idle = 0;
                            if ((++s_idle % 5) == 1) {
                                ESP_LOGI(kTag, "音乐窗口：这一轮没听到人声，继续监听（第 %d 轮）", s_idle);
                            }
                            recording = true;      // 音乐窗口：继续听
                            noise_pk = 1200;
                        } else if (follow_up_mode) {
                            // ★ 没听到人声：累计空闲时长，没到时限就重开一个窗口继续听。
                            //   以前这里是"一个空窗口就退出"，所以回复完 5 秒就回唤醒词模式，
                            //   用户听完笑话再说「再讲一个」已经完全没反应。
                            follow_up_idle_chunks += total_chunks;
                            const int limit = follow_up_sec * 100;
                            if (follow_up_sec > 0 && follow_up_idle_chunks < limit) {
                                recording = true;      // 继续听下一句
                                noise_pk = 1200;
                            } else {
                                ESP_LOGI(kTag, "连续对话结束（累计 %d 秒无人说话），回到唤醒词模式",
                                         follow_up_idle_chunks / 100);
                                enabled_ = true;
                                follow_up_mode = false;
                                follow_up_idle_chunks = 0;
                            }
                        } else {
                            enabled_ = true;
                            follow_up_mode = false;
                            ESP_LOGI(kTag, "没听到人声，回到唤醒词模式");
                        }
                    } else {
                        AMYAI_DIAGI(kTag, "录音结束：%d 样本（%.1f 秒）%s（累计语音 %d 块 / 静音 %d 块 / 已开口 %d）",
                                 rec_fill, static_cast<float>(rec_fill) / kAfeRate,
                                 vad_done ? "，VAD 断句" : "，录满上限",
                                 speech_total, quiet_chunks, speech_seen ? 1 : 0);

                        if (on_utterance_) {
                            s_afe_pcm_len = static_cast<size_t>(afe_fill);
                            s_afe_pcm_start = static_cast<size_t>(speech_start);

                            // ★ 云端 ASR 只去掉前导静音（按 VAD 起点），不再裁尾部。
                            //   以前按 quiet_chunks 裁尾，实测会把用户的话整段裁掉：
                            //   录了 5.3 秒，最后只送 1.0 秒（内容是提示音余响），ASR 返回 "#"。
                            //   云端 ASR 本身能容忍静音，多送比少送安全。
                            size_t speech_len = static_cast<size_t>(rec_fill);
                            if (speech_start_raw > 0 &&
                                static_cast<size_t>(speech_start_raw) < speech_len) {
                                speech_len -= static_cast<size_t>(speech_start_raw);
                            } else {
                                speech_start_raw = 0;
                            }
                            AMYAI_DIAGI(kTag, "交给云端 ASR：%u 样本（%.1f 秒，仅去前导静音）",
                                        static_cast<unsigned>(speech_len),
                                        static_cast<float>(speech_len) / kAfeRate);
                            // ★ 来源判定改成"看这段录音本身"：
                            //   窗口里有一半以上的时间是喇叭在响 → 当播放窗口指令处理；
                            //   否则当普通对话。不再依赖开窗时留下的标记（会串味）。
                            const bool mostly_playing =
                                (total_chunks > 0) && (ov_playing * 2 >= total_chunks);
                            const bool from_playback = audio_hub_busy() || mostly_playing;
                            s_utt_from_playback = from_playback;

                            // ★ 每次送给 ASR 前记一条质量账：
                            //   语音块 = 能量判定的"有人说话"时长（近似真人声）
                            //   播放重叠 = 录音期间喇叭在响的时长（回声污染的量）
                            AMYAI_DIAGI(kTag,
                                        "[ASR输入] %.1f 秒 | 峰值 %d | 语音 %d/%d 块(%.0f%%) | "
                                        "播放重叠 %d 块(%.0f%%) | 来源=%s",
                                        static_cast<float>(speech_len) / kAfeRate,
                                        dbg_pk_max,
                                        speech_total, total_chunks,
                                        total_chunks ? 100.0f * speech_total / total_chunks : 0.0f,
                                        ov_playing,
                                        total_chunks ? 100.0f * ov_playing / total_chunks : 0.0f,
                                        from_playback ? "播放窗口" : "普通对话");

                            // ★ 回声/噪声过滤：普通对话路径下，如果这段录音大部分时间
                            //   喇叭都在响、而"有人说话"的占比又不高，基本就是回声被能量判据
                            //   误当成说话。这种不送云端 ASR——省一次调用，也避免莫名其妙
                            //   的回复（实测：讲笑话期间录到 1.3 秒回声，云端识别出乱七八糟的文字）。
                            const float voice_ratio =
                                total_chunks ? static_cast<float>(speech_total) / total_chunks : 0.0f;
                            const float echo_ratio =
                                total_chunks ? static_cast<float>(ov_playing) / total_chunks : 0.0f;
                            const bool suspicious_echo =
                                (echo_ratio >= 0.35f) && (voice_ratio < 0.55f);

                            // 播放窗口录到的话 → 直接回调处理（停/换/音量），不进对话队列。
                            // 播报时对话任务正忙着跑 TTS，进队列会被当成"上一段还在处理"丢掉。
                            if (from_playback && on_playback_cmd_) {
                                on_playback_cmd_(rec + speech_start_raw, speech_len);
                            } else if (suspicious_echo) {
                                AMYAI_DIAGW(kTag,
                                            "[跳过ASR] 疑似回声：语音 %.0f%% / 播放重叠 %.0f%%",
                                            100.0f * voice_ratio, 100.0f * echo_ratio);
                            } else if (on_utterance_) {
                                on_utterance_(rec + speech_start_raw, speech_len);
                            }
#if AMYAI_DIAG_ENABLE
                            // 处理完一轮后打一次资源水位：查栈溢出 / 内存泄漏
                            AMYAI_DIAGV(kTag, "[资源] 唤醒任务剩余栈 %u 字节 | 内部RAM %u 空闲(最大块 %u) | PSRAM %u 空闲",
                                        static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                                        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
#endif
                        }
                        rec_fill = 0;
                        afe_fill = 0;
                        speech_start = 0;
                        // 处理完（ASR+大模型，几秒）再恢复唤醒检测，并丢弃期间堆积的音频
                        size_t drained = 0;
                        while (i2s_channel_read(s_rx, hw, sizeof(hw), &drained, 0) == ESP_OK && drained > 0) {
                        }
                        // ★ 连续对话：处理完直接进入下一轮录音（不需要唤醒词）
                        //   但如果正在放音乐，不能进连续聆听（否则喇叭声会被当成说话）
                        if (music_window_) {
                            // 音乐窗口：处理完继续监听下一条短指令
                            rec_fill = 0;
                            afe_fill = 0;
                            vad_acc = 0;
                            vad_n = 0;
                            speech_seen = false;
                            quiet_chunks = 0;
                            total_chunks = 0;
                            speech_chunks = 0;
                            recording = true;
                            enabled_ = true;            // 音乐窗口里也允许说唤醒词
                            noise_pk = 1200;
                            audio_hub_set_music_volume(CONFIG_AMYAI_MUSIC_DUCK_PERCENT);   // 只压低音乐（TTS/提示音不受影响）
                        } else if (sleep_request_) {
                            sleep_request_ = false;
                            sleeping_ = true;
                            recording = false;
                            follow_up_mode = false;
                            follow_up_turns = 0;
                            enabled_ = false;
                            ESP_LOGI(kTag, "已休眠：停止录音，只有重新喊唤醒词才会响应");
                        } else if (cancel_follow_up_) {
                            cancel_follow_up_ = false;
                            recording = false;
                            follow_up_mode = false;
                            enabled_ = true;
                            ESP_LOGI(kTag, "已取消连续聆听，回到唤醒词模式");
                        } else if (follow_up_mode && !music_is_playing() && ++follow_up_turns < 200) {
                            rec_fill = 0;
                            afe_fill = 0;
                            vad_acc = 0;
                            vad_n = 0;
                            speech_seen = false;
                            quiet_chunks = 0;
                            total_chunks = 0;
                            speech_chunks = 0;
                            follow_up_idle_chunks = 0;   // 每成功一轮就是新的一段，重新计时
                            recording = true;   // ★ 必须真的开始录音，否则只是"看起来在听"
                            noise_pk = 1200;
                            ESP_LOGI(kTag, "继续聆听（连续对话第 %d 轮），可以直接说话", follow_up_turns);
                        } else {
                            enabled_ = true;
                            follow_up_mode = false;
                        }
                    }
                }
            }

            {
                const uint32_t a = static_cast<uint32_t>(v < 0 ? -v : v);
                lvl_sum += a;
                if (a > lvl_max) lvl_max = a;
                if (++lvl_cnt >= kAfeRate) {
                    const uint32_t mean = lvl_sum / lvl_cnt;
                    const bool silent_now = (lvl_max == 0);
                    // 用均值判断"真实音频"：单个 32768 尖峰的均值只有个位数，真实说话在几百以上
                    const bool has_real = (mean > 50);
                    ++log_sec;
                    // 麦克风判定故障后，每隔 60 秒再试一次（接触问题可能自己恢复）
                    if (mic_dead) {
                        if (++mic_retry_secs >= 60) {
                            mic_retry_secs = 0;
                            mic_dead = false;
                            silent_secs = 0;
                            good_secs = 0;
                            ESP_LOGW(kTag, "重新检测麦克风…");
                        }
                    }
                    // 暂停超时自恢复：防止提示音任务异常导致设备永久"失聪"
                    if (pause_cnt_get() > 0 &&
                        esp_timer_get_time() - s_pause_since_us > kPauseTimeoutUs) {
                        ESP_LOGE(kTag, "播报暂停超过 12 秒未解除，强制恢复录音");
                        pause_cnt_set(0);
                    }
                    if (recording) {
                        AMYAI_DIAGI(kTag, "[录音诊断] fill=%d speech=%d quiet=%d chunks=%d noise=%d 本秒峰值=%d 连续语音块=%d 累计语音=%d",
                                 rec_fill, speech_seen ? 1 : 0, quiet_chunks,
                                 total_chunks, noise_pk, dbg_pk_max, speech_chunks, speech_total);
                        dbg_pk_max = 0;
                        // ★ 保险：缓冲写满却没结束，说明判定逻辑异常，强制收尾（防止卡死）
                        if (rec_fill >= kRecordSamples) {
                            AMYAI_DIAGE(kTag, "录音缓冲写满仍未结束，强制收尾（丢弃本次录音）");
                            recording = false;
                            rec_fill = 0;
                            afe_fill = 0;
                            vad_acc = 0;
                            vad_n = 0;
                            speech_seen = false;
                            quiet_chunks = 0;
                            total_chunks = 0;
                            speech_chunks = 0;
                            enabled_ = true;
                            follow_up_mode = false;
                        }
                    }
                    if ((log_sec % 5) == 0) {
                        AMYAI_DIAGV(kTag, "MIC 峰值=%u 均值=%u | L=%d R=%d 用%s | AFE: 结果 %d, 状态 %d",
                                 static_cast<unsigned>(lvl_max),
                                 static_cast<unsigned>(mean),
                                 l_pk, r_pk, use_left ? "左" : "右",
                                 res_cnt, last_st);
#if CONFIG_AMYAI_VAD_GATE
                        AMYAI_DIAGV(kTag, "VAD 门控: 人声 %u/%u 帧 | 否决响噪 %u 次",
                                 static_cast<unsigned>(afe_speech_cnt),
                                 static_cast<unsigned>(afe_frame_cnt),
                                 static_cast<unsigned>(vad_reject_cnt));
                        afe_speech_cnt = 0;
                        afe_frame_cnt  = 0;
                        vad_reject_cnt = 0;
#endif
                        // ★ 打断/闪避的运行时状态：一次测试就能定位
                        //   "为什么说了话却不打断"
#if CONFIG_AMYAI_BARGE_IN
                        AMYAI_DIAGV(kTag, "运行态: pause=%d barge_ok=%d vad_run=%d duck=%d%% | 播放中VAD人声 %u/%u",
                                 pause_cnt_get(),
                                 barge_ok ? 1 : 0,
                                 vad_run_frames,
                                 audio_hub_duck_pct(),
                                 static_cast<unsigned>(s_diag_vad_speech),
                                 static_cast<unsigned>(s_diag_vad_total));
                        s_diag_vad_speech = 0;   // 每 5 秒重置，方便读比例
                        s_diag_vad_total  = 0;
                        // ★ 掉帧诊断：5 秒应该喂 156 帧（每帧 32ms）。明显偏少 = 采集循环被抢占
                        AMYAI_DIAGV(kTag, "[采集] 5 秒喂 AFE %d 帧（正常 156）| 录音缓冲 %d 样本",
                                 fed_chunks, rec_fill);
                        fed_chunks = 0;
#else
                        AMYAI_DIAGV(kTag, "运行态: pause=%d duck=%d%%",
                                 pause_cnt_get(), audio_hub_duck_pct());
#endif
#if CONFIG_AMYAI_AEC
                        AMYAI_DIAGV(kTag, "AEC: 参考信号有效 %u/%u 帧（0 说明没在放声音）",
                                 static_cast<unsigned>(aec_active_cnt),
                                 static_cast<unsigned>(aec_frame_cnt));
                        aec_active_cnt = 0;
                        aec_frame_cnt  = 0;
#endif
                        l_pk = 0;
                        r_pk = 0;
                    }
                    lvl_sum = 0;
                    lvl_max = 0;
                    lvl_cnt = 0;



                    // 断流判定：只有"真实音频"才算恢复。
                    // 重放配置会产生一个 32768 的瞬态尖峰，不能当成有声音。
                    if (has_real) {
                        ++good_secs;
                    } else {
                        good_secs = 0;
                    }
                    if (good_secs >= 3) {
                        // 连续 3 秒有真实声音：确认已恢复
                        silent_secs = 0;
                    } else if (silent_now) {
                        ++silent_secs;
                    }

                    if (silent_secs >= 3 && !mic_dead) {
                        // 实测：寄存器重放 / I2S 重建 / 换电源 / 断 WiFi 都救不回来，
                        // 只有整机重启有时能恢复（麦克风接触不良时）。
                        // 但重启次数要限制：换麦克风后仍然全 0 的板子会无限重启，
                        // 那样连 WiFi / 配网 / TTS 都用不了，所以要能"放弃重启"。
                        static RTC_NOINIT_ATTR uint32_t s_mic_restart_cnt;
                        static RTC_NOINIT_ATTR uint32_t s_mic_magic;
                        // RTC 内存掉电不清零，初值是随机的，必须用魔数判断是否有效
                        if (esp_reset_reason() == ESP_RST_POWERON || s_mic_magic != 0xA5A5C0DEu) {
                            s_mic_magic = 0xA5A5C0DEu;
                            s_mic_restart_cnt = 0;
                        }
                        if (s_mic_restart_cnt < 5) {
                            ++s_mic_restart_cnt;
                            ESP_LOGE(kTag, "麦克风断流（%d 秒全 0），第 %u 次重启整机",
                                     silent_secs, s_mic_restart_cnt);
                            // 新板（AI_Audio）麦克风硬件还在排查：只记录日志，不自动重启
                            vTaskDelay(pdMS_TO_TICKS(100));
                            esp_restart();
                        }
                        // 连续 5 次都救不回来 -> 判定硬件故障，停止重启，其他功能继续跑
                        mic_dead = true;
                        recording = false;
                        speech_seen = false;
                        ESP_LOGE(kTag, "麦克风连续 %u 次开机都断流，判定硬件故障："
                                       "停止重启，语音输入停用（WiFi / 配网 / 播报仍可用）",
                                 s_mic_restart_cnt);
                    }
                }
            }
            if (filled >= need) {
                // 喂给 AFE：开了 AEC 时要交织"麦克风 + 喇叭参考"两路
                if (ch >= 2) {
#if CONFIG_AMYAI_AEC
                    bool ref_active = false;
#if CONFIG_AMYAI_HW_ECHO_REF
                    if (s_hw_ref_ok) {
                        // 硬件回采：功放后信号经 ADC 采样，延迟只有 ADC/滤波的固定延迟
                        const int aec_delay = CONFIG_AMYAI_HW_ECHO_REF_DELAY_MS * kAfeRate / 1000;
                        echo_ref_adc_pull(refbuf, need, aec_delay, &ref_active);
                    } else
#endif
                    {
                        // 软件回采（没开硬件回采，或硬件回采启动失败时的兜底）
                        const int aec_delay = CONFIG_AMYAI_AEC_REF_DELAY_MS * kAfeRate / 1000;
                        audio_hub_ref_pull(refbuf, need, aec_delay, &ref_active);
                    }
                    for (int i = 0; i < need; ++i) {
                        feed[i * 2]     = mono[i];
                        feed[i * 2 + 1] = refbuf[i];
                    }
                    s_afe->feed(s_afe_data, feed);
                    ++aec_frame_cnt;
                    if (ref_active) {
                        ++aec_active_cnt;
                    }
#else
                    s_afe->feed(s_afe_data, mono);   // 配置不一致时的兜底
#endif
                } else {
                    s_afe->feed(s_afe_data, mono);
                }
                filled = 0;
                ++fed_chunks;

                afe_fetch_result_t* res = s_afe->fetch(s_afe_data);
                if (res != nullptr && res->ret_value != -1) {
                    ++res_cnt;
                    last_st = res->wakeup_state;
#if CONFIG_AMYAI_VAD_GATE
                    // 记录 WebRTC VAD 的人声判定（每帧 32ms）
                    ++afe_frame_cnt;
                    afe_vad_now = (res->vad_state == VAD_SPEECH);   // 瞬时状态，断句用
                    // TEMP-DIAG：统计"播放期间 VAD 判人声"的比例（调 AEC 参考延迟用）
                    if (audio_hub_busy()) {
                        s_diag_vad_total = s_diag_vad_total + 1;
                        if (afe_vad_now) {
                            s_diag_vad_speech = s_diag_vad_speech + 1;
                        }
                    }
                    if (res->vad_state == VAD_SPEECH) {
                        afe_speech_us = esp_timer_get_time();
                        ++afe_speech_cnt;
                        // ★ 打断判定用"VAD 连续人声帧数"，不用能量：
                        //   播报时麦克风经常被喇叭声打到削顶(32768)，能量基线和阈值全失真，
                        //   但 VADNet 只放 TTS 时是 0 帧、用户说话时明显上升，判得很准。
                        // ★ 播报闪避（2026-12-30 改）：播放时默认 100% 正常音量，
                        //   VAD 判到人声才压到 50%（保持 1 秒），由主循环 10ms 节拍统一设置。
                        //   硬件回采 AEC 生效后，回采/回声已能消干净，无需全程压到 40%。
                        vad_last_speech_us = esp_timer_get_time();
                        // 泄漏积分：有人声 +1，没声 -1，容忍字间掉音（连续判据会被抖动打断）
                        if (vad_run_frames < 20) {
                            ++vad_run_frames;
                        }
                    } else if (vad_run_frames > 0) {
                        --vad_run_frames;
                    }
#endif
#if CONFIG_AMYAI_BARGE_VOICE
                    // ★ 打断：VAD 连续判为人声够久 → 停播放 + 停合成
                    //   不用能量阈值：播报时麦克风会被喇叭声打到削顶 32768，
                    //   能量基线和阈值全部失真（echo_pk*2 超过满量程，永远不可能满足）。
                    //   VADNet 本身分得很准（只放 TTS 时 0 帧，用户说话时明显上升）。
                    {
                        const int need_frames = (CONFIG_AMYAI_BARGE_MIN_MS + 63) / 32;   // 泄漏积分阈值
                        if (barge_ok && !barge_done && vad_run_frames >= need_frames &&
                            esp_timer_get_time() - barge_last_us > 2000000LL) {
                            barge_done = true;
                            barge_last_us = esp_timer_get_time();
                            ESP_LOGW(kTag, "★ 打断：VAD 连续 %d 帧人声（%d ms）",
                                     vad_run_frames, vad_run_frames * 32);
                            audio_hub_request_preempt(AUDIO_PRIO_PROMPT);   // 停播放
                            tts_request_cancel();                            // 停合成
                        }
                    }
#endif
                    // 录音期间把 AFE 处理后的音频存一份（给 MultiNet 用）
                    // ★ 播放中（audio_hub_busy）也要存：TTS 播报会 tts_set_paused(true)，
                    //   如果只认 pause_cnt==0，播放窗口录到的音频根本不会进这个缓冲，
                    //   MultiNet 拿到的是上一轮的旧音频 → 说「停」永远识别不出来。
                    if (recording && (pause_cnt_get() == 0 || audio_hub_busy()) && res->data != nullptr &&
                        res->data_size > 0 && afe_pcm != nullptr) {
                        const int n = res->data_size / static_cast<int>(sizeof(int16_t));
                        if (afe_fill + n <= kRecordSamples) {
                            std::memcpy(afe_pcm + afe_fill, res->data, res->data_size);
                            afe_fill += n;
                            s_afe_pcm_len = afe_fill;
                        }
                    }
                    if (res->wakeup_state == WAKENET_DETECTED) {
                        AMYAI_DIAGW(kTag, "AFE 检测到唤醒词！enabled_=%d", enabled_ ? 1 : 0);
                    }
                    // ★ 网络没就绪时完全不响应唤醒：开机联网期间喊它不该有任何反应
                    //   （否则用户喊了没回应，会以为设备坏了）
                    if (res->wakeup_state == WAKENET_DETECTED && !ready_) {
                        AMYAI_DIAGW(kTag, "唤醒词命中，但初始化未完成，忽略");
                    }
                    // ★ 只要听到唤醒词就一定回应：即使正在录音/聆听中也重新开始一轮
                    if (res->wakeup_state == WAKENET_DETECTED && ready_) {
                        if (!enabled_) {
                            ESP_LOGI(kTag, "录音中再次听到唤醒词，重新开始一轮");
                        }
                        if (sleeping_) {
                            ESP_LOGI(kTag, "从休眠中被唤醒");
                            sleeping_ = false;
                        }
                        ESP_LOGI(kTag, "★ 唤醒命中: \"%s\"", CONFIG_AMYAI_WAKE_TEXT);
                        // ★ 播报中被唤醒 = 一次"唤醒词打断"：停播报 + 丢弃剩余句子
                        if (pause_cnt_get() > 0) {
                            ESP_LOGW(kTag, "★ 唤醒词打断：停止当前播报，进入新一轮");
                            tts_request_cancel();
                            audio_hub_request_preempt(AUDIO_PRIO_PROMPT);
                        }
                        enabled_ = false;   // 录音+处理期间不再响应唤醒，避免连续触发
                        if (on_wake_) {
                            on_wake_();
                        }
                        play_prompt();          // 先回一句「在的」
                        recording = true;
                        s_utt_from_playback = false;   // 唤醒后的录音走完整流程
                        rec_fill = 0;
                        afe_fill = 0;
                        vad_acc = 0;
                        vad_n = 0;
                        speech_seen = false;
                        quiet_chunks = 0;
                        total_chunks = 0;
                        speech_chunks = 0;
                        speech_total = 0;
                        follow_up_mode = true;   // 回复完之后继续聆听
                        follow_up_turns = 0;
                        follow_up_sec = load_follow_up_sec();   // 用运行时配置（默认 5 分钟）
                        follow_up_idle_chunks = 0;
                        ESP_LOGI(kTag, "开始录音（说完自动结束，最长 6 秒）");
                    }
                }
            }
            // 音乐播放窗口：不需要唤醒词，直接开始监听短指令（"停""关掉"）
            // 监听期间把音乐音量压低到 20%，否则喇叭声会盖住人说话，云端识别只能得到乱码
            if (music_window_ && enabled_ && !recording && s_tx != nullptr) {
                recording = true;
                rec_fill = 0;
                afe_fill = 0;
                vad_acc = 0;
                vad_n = 0;
                speech_seen = false;
                quiet_chunks = 0;
                total_chunks = 0;
                speech_chunks = 0;
                speech_total = 0;
                noise_pk = 1200;
                enabled_ = true;            // 音乐窗口里也允许说唤醒词
                audio_hub_set_music_volume(CONFIG_AMYAI_MUSIC_DUCK_PERCENT);
                ESP_LOGI(kTag, "音乐窗口：开始监听短指令（音乐压低到 20%%，否则识别不出人声）");
            }

            // 外部要求"接着说"（比如刚停下音乐）：直接进入连续聆听，不用唤醒词
            if (force_follow_up_ && enabled_ && !recording && !music_is_playing() && s_tx != nullptr) {
                force_follow_up_ = false;
                follow_up_mode = true;
                follow_up_turns = 0;
                follow_up_sec = load_follow_up_sec();
                follow_up_idle_chunks = 0;
                recording = true;
                rec_fill = 0;
                afe_fill = 0;
                vad_acc = 0;
                vad_n = 0;
                speech_seen = false;
                quiet_chunks = 0;
                total_chunks = 0;
                speech_chunks = 0;
                speech_total = 0;
                noise_pk = 1200;
                ESP_LOGI(kTag, "自动进入连续聆听，可以直接说话");
            }
            pos += kStep;
        }
        pos -= frames;
        tail = hw[(frames - 1) * 2 + (use_left ? 0 : 1)];
    }
}

bool WakeWord::start(OnWake on_wake, OnUtterance on_utterance)
{
    on_wake_ = std::move(on_wake);
    on_utterance_ = std::move(on_utterance);

    if (init_codec() != ESP_OK) return false;
    if (init_i2s() != ESP_OK) return false;
    if (init_afe() != ESP_OK) return false;

#if CONFIG_AMYAI_AEC && CONFIG_AMYAI_HW_ECHO_REF
    // 硬件回声回采：IO9（ADC1_CH8）采功放输出，作为 AEC 的参考信号
    s_hw_ref_ok = echo_ref_adc_start(CONFIG_AMYAI_HW_ECHO_REF_GPIO, kAfeRate);
    if (s_hw_ref_ok) {
        ESP_LOGI(kTag, "AEC 参考源：硬件回采 IO%d（ADC1）", CONFIG_AMYAI_HW_ECHO_REF_GPIO);
    } else {
        ESP_LOGW(kTag, "硬件回采启动失败，AEC 退回软件回采（延迟 %d ms）",
                 CONFIG_AMYAI_AEC_REF_DELAY_MS);
    }
#elif CONFIG_AMYAI_AEC
    ESP_LOGI(kTag, "AEC 参考源：软件回采（延迟 %d ms）", CONFIG_AMYAI_AEC_REF_DELAY_MS);
#endif

    // I2S TX 已就绪，把功放开关交给 AudioHub 托管
    // ★ drain_ms 必须覆盖 I2S DMA 的缓冲深度（init_i2s: 8 个描述符 × 512 帧），
    //   否则播放结束后立刻关功放，DMA 里剩下的音频会被掐掉（尾音变短）。
    constexpr int kDmaFrames = 8 * 512;
    audio_hub_init(s_tx, &pa_set, kDmaFrames * 1000 / kHwRate + 30);

    // ★ 采集任务绑 core1：core0 上有 Wi-Fi/TLS 中断，和硬实时的音频循环抢不住
    if (xTaskCreatePinnedToCore(WakeWord::task_entry, "wake_word", kTaskStack, this, kTaskPrio,
                                nullptr, 1) != pdPASS) {
        ESP_LOGE(kTag, "创建任务失败");
        return false;
    }
    ESP_LOGI(kTag, "唤醒监听已启动，请说：\"%s\"", CONFIG_AMYAI_WAKE_TEXT);
    return true;
}

// 供离线命令词模块复用模型表（AFE 初始化时已 mmap 好 model 分区）
void* wake_model_list() { return static_cast<void*>(s_models); }

// 提示音播放期间暂停录音：防止喇叭播报被麦克风录进来，污染下一句识别
void wake_pause_listening(bool pause)
{
    const int cur = pause_cnt_get();
    if (pause) {
        if (cur == 0) {
            s_pause_since_us = esp_timer_get_time();
        }
        pause_cnt_set(cur + 1);
        AMYAI_DIAGV(kTag, "录音暂停 ON（cnt=%d，调用者=%s）", cur + 1, pcTaskGetName(nullptr));
    } else if (cur > 0) {
        pause_cnt_set(cur - 1);
        if (cur == 1) {
            // 播报刚结束：记下时刻，供录音侧"AEC 收敛保护期"使用
            s_pause_end_us = esp_timer_get_time();
        }
    }
}

// 取最近一次录音的 AFE 处理后音频（16k 单声道），给离线命令词识别用
const int16_t* wake_afe_pcm(size_t* samples)
{
    // ★ 直接从人声起点返回，调用方不用再做静音裁剪
    if (s_afe_pcm == nullptr || s_afe_pcm_len <= s_afe_pcm_start) {
        if (samples != nullptr) *samples = 0;
        return s_afe_pcm;
    }
    if (samples != nullptr) *samples = s_afe_pcm_len - s_afe_pcm_start;
    return s_afe_pcm + s_afe_pcm_start;
}

// ===== TEMP-DIAG（测完删除）：播放期间 VAD 人声帧数（调 AEC 用）=====
void wake_diag_vad_reset()
{
    s_diag_vad_speech = 0;
    s_diag_vad_total = 0;
}

// 最近这段录音是不是"播放窗口"里录的（音乐/TTS 播放中）。
// main 据此只做本地播放指令匹配，不送云端。
bool wake_last_utterance_from_playback()
{
    return s_utt_from_playback;
}

void wake_diag_vad_get(uint32_t* speech, uint32_t* total)
{
    if (speech != nullptr) *speech = s_diag_vad_speech;
    if (total != nullptr) *total = s_diag_vad_total;
}
