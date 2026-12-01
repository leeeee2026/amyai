# amyai 按摩椅语音模块 — 工作交接（2026-11-29 更新）

> 本文档记录当前状态、已完成工作、待办事项和开发环境，供下次接手时快速恢复上下文。

---

## 〇、2026-11-29 重要更新（先看这里）

**修掉了一个大坑：麦克风全 0 / 喇叭无声的根因是 ES8311 codec 没有被初始化。**

| 项 | 内容 |
|---|---|
| 现象 | 麦克风 I2S DIN 恒 0、喇叭完全没声（只有功放使能「啪」一声） |
| 根因 | 板上有 **ES8311**（I2C **0x18 / 0x30**）。此前 I2C 扫描按 0x30 查、报出的是 0x18，被误判成"没有 codec"，初始化代码被删 |
| 为什么时好时坏 | ES8311 寄存器**易失**：不断电就一直保留上次配置；一拔电就复位，音频全废 |
| 修复 | `init_codec()` 恢复 ES8311 初始化，提交 `3369640` |
| 另外 | `sdkconfig` 里曾把 `CONFIG_AMYAI_WIFI_SSID` 写死成 `Xiaomi_601`，而代码里**编译期配置优先级高于网页配网**，导致配网"配了不生效"。现已清空 |

**已实测可用（2026-11-29）**：Wi-Fi 配网（网页 `AMYAI-CHAIR`）→ 外网可用=1 →
「小鹿小鹿」唤醒 → 录音 → 云端 ASR → 大模型 → TTS 播报，整条链路正常。

---

## 一、项目概况

| 项 | 内容 |
|---|---|
| 工程路径 | `E:\work\amyai` |
| 当前分支 | `feature/vad-gate` |
| 最新提交 | `3369640 fix(audio): 恢复 ES8311 codec 初始化` |
| 框架 | ESP-IDF v6.1.1 |
| 开发机 | Windows，VS Code + ESP-IDF 插件 |
| 串口 | COM3（CH343） |

### 硬件

| 项 | 内容 |
|---|---|
| 板子 | 正点原子 DNESP32S3B（ESP32S3 BOX） |
| 模组 | ESP32-S3-WROOM-1 **N16R8**（16MB Flash / 8MB 八线 PSRAM @80MHz） |
| 音频输出 | **NS4168 功放 + I2S 直连**（没有 ES8311 之类的 codec 芯片） |
| 音频输入 | 数字麦克风（I2S 16bit） |
| I2S | BCLK=**21**，WS=**13**，DIN=**47**，DOUT=**14**，MCLK=-1 |
| I2C | SDA=**48**，SCL=**45**（XL9555 @0x20，PA 使能位 = port0 bit5） |
| 主控通信 | UART1，TX=**17**，RX=**18**，115200 |

### 软件链路

```
麦克风 → I2S(44.1k) → 重采样(16k) → AFE[AEC → VADNet → WakeNet] → 录音
                                                                    ↓
                                          云端 ASR（智谱 glm-asr-2512）
                                                                    ↓
                                          大模型（智谱 glm-4-flash，流式）
                                                                    ↓
                              TTS（阿里云百炼 qwen3-tts-flash，SSE 流式，Cherry 音色）
                                                                    ↓
                                          播放管道(PSRAM 256KB) → I2S → NS4168 → 喇叭
```

---

## 二、本轮完成的工作（对应提交 5cd552c）

### 1. 语音打断（barge-in）

**问题**：播报期间打断无效。日志里连"打断"字样都没有。

**根因（三处叠加）**：

1. 对话流水线（ASR→LLM→TTS）跑在唤醒任务里同步阻塞 —— 播报时音频循环完全停摆
2. 打断判据用能量阈值，播报时麦克风削顶 32768，`echo_pk*2` 超过满量程，永远不成立
3. **流式播放路径没有抢占检查** —— `audio_hub_stream_write` 里根本没看 `s_preempt_prio`

**改法**：

- 流水线拆到独立任务 `conv`（栈 16KB 放 PSRAM），唤醒任务只做"拷贝录音 + 投递"
- 打断判据改为 VADNet 泄漏积分（人声 +1 / 静音 −1，封顶 20，阈值 17 帧 ≈ 500ms）
- `audio_hub_stream_write` 补上抢占检查
- 打断时：清空播放管道 + `tts_request_cancel()` + 丢弃剩余句子
- 播报中强制开启录音窗口（否则 VAD 检测代码不执行）

### 2. 回声消除（AEC）调优

| 项 | 改前 | 改后 | 依据 |
|---|---|---|---|
| 参考延迟 | 40ms | **95ms** | I2S DMA 8×512÷44100 ≈ 93ms + 功放 |
| NLP 等级 | NORMAL | **AGGR** | NORMAL 时残留回声被 VAD 当人声 → 自打断 |
| 播放音量 | 100% | **50%** | 避免麦克风削顶（削顶非线性，AEC 无法建模） |
| 播报闪避 | 开（30%） | **停用** | 动态改音量破坏 AEC 增益模型，反而漏更多回声 |

**实测效果**：参考延迟改对后，播报中 VAD 误判从 24~39 帧/5s 降到 **0 帧**。

### 3. 播报与录音互斥（修"自说自话"死循环）

**症状**：设备把自己的播报录进去 → ASR → 大模型 → 再播 → 无限循环。

**三层防护**：

1. **AEC**（信号域，尽力而为）
2. **播报期间暂停录音**（确定性保护）
   - `tts_set_paused()` 幂等实现，不再依赖会漏复位的 `s_stream_open`
   - 提示音「在的」：暂停 → 播 → 等 DMA 余音 120ms → 恢复
3. **自回声文本拦截**（决策域兜底）
   - 保存最近 4 条播报文本，ASR 结果与之最长公共子串相似度 ≥60% 时丢弃（10 秒窗口）

### 4. 录音窗口过早关闭（"要说两次"）

**症状**：唤醒后录音只录到 1.2 秒就断句，ASR 得到 "#"。

**根因**：提示音「在的」没有暂停录音 → 提示音被录进缓冲 → VAD 判"有人声" →
静音 450ms → 提前关窗（用户还没开口）。

**改法**：

- 提示音改为"暂停录音 → 播 → 等 DMA 排空 120ms → 恢复"
- `s_pause_end_us` 正确置位，500ms（现 200ms）AEC 收敛保护期才真正生效
- 关窗条件改为"**累计语音 ≥400ms**"，提示音余响（100~200ms）不再触发关窗

### 5. TTS 流式预取（消除段间空白）

**问题**：一句话被切成 5~8 段，段间 0.7~1 秒空白。

**根因**：

- `reply_player` 每句话调用一次 `tts_speak`，每次都当"最后一段"→ 等播完才返回
- `pipe_reset()` 每段清空缓冲，上一段没播完的音频直接丢

**改法**：

- `tts_speak(text, last_segment)` 增加参数：中间段推进管道就返回
- 复用同一条流（`s_stream_open` 为真时不再 `pipe_reset`）
- `tts_flush()` 统一收尾
- 首字回看 300ms → **500ms**（= VAD 延迟 250ms + 抖动余量）

### 6. 网络

| 改动 | 效果 |
|---|---|
| TCP 窗口 5760 → **16384** | 流式吞吐 34KB/s → **56~101KB/s**（需求 48KB/s） |
| Wi-Fi 断线守护任务 | 指数退避 2/4/8/16/32/60s，永不放弃 |
| 唤醒门控改为"开机 2 秒" | 不再因为联网慢导致"喊几次才成功一次" |
| `g_net_ready = check_internet()` | 修复"DNS 通但 HTTP 不通"时误判在线 |
| ASR/LLM/TTS 超时 **2/3/3 秒** | 失败即重建连接，修复旧 keep-alive 卡 24 秒 |
| ASR 失败播本地提示音 | 不再静默无反应 |

### 7. 诊断体系

```ini
CONFIG_AMYAI_DIAG=y           # 总开关
CONFIG_AMYAI_DIAG_VERBOSE=y   # 详细级别（5 秒统计/打断状态/闪避）
```

关闭时宏展开为 `((void)0)`，**连格式化字符串常量都不进固件**。

新增运行态诊断行（每 5 秒）：
```
运行态: pause=1 barge_ok=1 vad_run=8 duck=100%
```

---

## 三、当前配置参数速查

| 参数 | 值 | 位置 |
|---|---|---|
| 唤醒词 | 小鹿小鹿（`wn9_xiaoluxiaolu_tts2`） | `CONFIG_AMYAI_WAKE_MODEL` |
| 唤醒提示音 | 「在的」0.48s（原始版本） | `prompt_zai_de.h` |
| AEC 参考延迟 | 95ms | `CONFIG_AMYAI_AEC_REF_DELAY_MS` |
| AEC NLP | AGGR | `wake_word.cpp` init_afe |
| 播放音量 | 50% | `audio_hub.cpp` `s_volume` |
| 打断阈值 | 500ms 人声（17 帧积分） | `CONFIG_AMYAI_BARGE_MIN_MS` |
| 起播保护期 | 600ms（AEC 收敛） | `wake_word.cpp` |
| 人声起点回看 | 500ms | `wake_word.cpp` `kPreMargin` |
| 关窗条件 | 累计语音 ≥400ms + 450ms 静音 | `wake_word.cpp` |
| 自回声相似度 | ≥60%，10 秒窗口 | `tts_client.cpp` |
| TLS 缓冲 | PSRAM（`EXTERNAL_MEM_ALLOC=y`） | `sdkconfig` |
| TCP 窗口 | 16384 | `sdkconfig` |

---

## 四、已验证可用 ✅

- 唤醒词识别、云端 ASR、大模型、TTS 流式播报
- TTS 段间无缝（预取生效）
- 语音打断（`★ 打断：VAD 连续 N 帧` → 停播 + 停合成 + 丢弃剩余句子）
- 播报期间暂停录音（`pause=1 barge_ok=1`）
- 自回声拦截（`自回声拦截：ASR"来了" 与播报"笑话来了" 相似度 100%`）
- 录音窗口正常（3.8 秒级，不再 1.2 秒早断）
- Wi-Fi 断线自动重连（指数退避）
- 离线时本地提示音（「网络未连接」不依赖网络）
- 识别结果完整（"讲个笑话"不再被切成"个笑话"）

---

## 五、待办与已知问题

### 🔴 阻塞：设备当前外网不通

最后一次测试（22:40 前后）日志：
```
1706   Wi-Fi 关联失败（原因码 203）
9066   拿到 IP，信号 -69 dBm（平时 -55）
17126  HTTP GET baidu 连接失败 → "DNS 通了但 HTTP 不通"
24946  ASR 全部失败 ESP_ERR_HTTP_CONNECT
```

**这不是代码问题**。下次先确认：
1. 路由器外网是否正常
2. 设备离路由器是否太远（-69 dBm 偏弱）
3. 若要换网络：配网页 `http://192.168.4.1/`（AP：`AMYAI-CHAIR` / `Amyai2k8m4x7p`）

### ⚠️ 配网时"搜不到手机热点"

日志确认设备扫描正常（`扫描到 4 个 Wi-Fi`），但用户的热点不在其中。

**原因**：手机连上设备 AP 后，它自己的热点会自动关闭（同一射频不能同时做两件事）。

**解决办法**：
- 用另一台手机开热点
- 或直接用路由器（推荐）
- 若热点确实开着却扫不到：确认是 **2.4GHz**（iPhone 需开「最大兼容性」；安卓需改 AP 频段）

### ⚠️ 需要复测：AGGR 下打断是否仍可用

最后一次烧录把 NLP 从 NORMAL 调回 **AGGR**（因为 NORMAL 会导致自打断），
但**还没有在正常网络下验证"AGGR 下用户说话能否触发打断"**。

下次验证：
```
播报中不说话 → 不应出现 ★ 打断（笑话讲完整）
播报中说「停」→ 应能打断
```
- 若能打断 → 最优配置，保持
- 若打不断 → 提高打断门槛（500ms → 900ms）再试，或回退 NORMAL + 提高门槛

### ⚠️ 偶发误打断

播报中途偶尔出现"自己打断自己"（回声漏 → VAD 误判）。自回声拦截能兜住
ASR 层面，但播报会被截断。若频繁，可提高 `CONFIG_AMYAI_BARGE_MIN_MS`。

### 📋 其他待办

- [ ] 配网页面扫描结果里打印 SSID 到串口（便于排查"扫不到热点"）
- [ ] LLM/TTS 的 3 秒超时若频繁误杀（日志出现"第 1 次失败、第 2 次成功"），放宽到 4~5 秒
- [ ] 开机首次 Wi-Fi 关联失败（原因码 203）—— 重连任务能自愈，但会慢 2~7 秒
- [ ] 考虑把提示音改为异步播放（当前阻塞约 1 秒，期间音频循环停摆）
- [ ] 合并到 `master` 分支（当前在 `feature/vad-gate`）

---

## 六、开发环境与常用命令

### 环境激活

```powershell
$env:PYTHONUTF8 = '1'
& {. 'C:\Espressif\tools\Microsoft.051e4c4.PowerShell_profile.ps1'}
```

### 编译 / 烧录脚本（已备好）

```
C:\Users\34495\Documents\deepseek-harness\default-workspace\go2.ps1     # 编译 + 烧录
C:\Users\34495\Documents\deepseek-harness\default-workspace\buildonly.ps1  # 只编译
C:\Users\34495\Documents\deepseek-harness\default-workspace\reconf.ps1     # 重新 configure
```

用法：
```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File 'C:\Users\34495\Documents\deepseek-harness\default-workspace\go2.ps1'
```

> ⚠️ Kconfig 改动后必须先跑 `reconf.ps1`，否则新选项不会生成到 sdkconfig。

### 抓串口日志

```powershell
$py = 'C:\Espressif\tools\python\051e4c4\venv\Scripts\python.exe'
& $py 'C:\Users\34495\Documents\deepseek-harness\default-workspace\read-serial.py' 60
# 日志落盘到 serial-log.txt
```

---

## 七、关键代码位置

| 文件 | 职责 | 关键点 |
|---|---|---|
| `main/wake_word.cpp` | 唤醒/录音/VAD/打断/AEC 配置 | `init_afe()`、`play_prompt()`、`run()` 主循环 |
| `main/tts_client.cpp` | TTS 流式合成 + 预取 + 取消 + 自回声 | `speak_once()`、`tts_flush()`、`tts_set_paused()`、`tts_is_self_echo()` |
| `main/reply_player.cpp` | 流式文本切句 + 送 TTS | `split_sentences()`、`consumer_task()` |
| `main/audio_hub.cpp` | 播放/重采样/抢占/AEC 参考信号 | `write_resampled()`、`audio_hub_stream_write()`、`audio_hub_ref_pull()` |
| `main/main.cpp` | 主流程、对话流水线任务、Wi-Fi | `conv_task()`、`conv_submit()`、`WifiStation::reconnect_task()` |
| `main/asr_client.cpp` | 云端 ASR | 超时 2s、失败重建 |
| `main/llm_client.cpp` | 大模型流式 | 超时 3s、失败重建 |
| `main/diag.h` | 两级诊断日志 | `AMYAI_DIAGV` / `AMYAI_DIAGVW` |
| `main/web_page.h` | 配置页（深色科技风 6 面板） | 网络/身体/偏好/智能体/安全/高级 |

---

## 八、调试经验（踩过的坑）

1. **能量阈值不可信**：麦克风在播报时会削顶到 32768，所有基于能量的判据（底噪估计、
   `pk > noise*3`）全部失真。改用 VADNet 的判定结果。
2. **AEC 参考延迟必须对**：差 53ms 就会让回声漏一大半，VAD 误判率相差 20 倍。
3. **不要动态改播放音量**：AEC 的自适应滤波器会重新收敛，收敛期间回声漏得更多。
4. **keep-alive 连接会"悄悄死掉"**：复用前不知道，等到超时才失败。超时要短（2~3 秒），
   失败必须 `cleanup` 重建句柄（不是复用同一个）。
5. **阻塞播放会吞掉用户的话**：提示音播放的 1 秒里，音频循环停摆，麦克风没人读。
6. **`s_stream_open` 这类"一次性状态"极易漏复位**：用它做条件会导致某个功能永久失效。
   改成幂等的"目标状态"写法更安全。
7. **PSRAM 栈/缓冲会影响音频时序**：任务栈放 PSRAM 风险大（随机访问），
   顺序访问的缓冲放 PSRAM 影响小。
8. **Kconfig 改动不进 sdkconfig**：必须 `idf.py reconfigure`，否则新宏不存在。

---

## 九、下次开始时的建议顺序

1. 确认网络（路由器外网正常，设备信号 ≥ -60dBm）
2. 烧录当前固件，抓串口确认 `外网可用=1`
3. 测「小鹿小鹿」→「讲个笑话」，确认完整播报
4. **重点复测**：播报中说「停」能否打断（AGGR 配置下的关键验证）
5. 根据结果决定：保持 AGGR / 提高门槛 / 回退 NORMAL
6. 一切正常后合并到 `master`
