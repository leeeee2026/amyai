#pragma once

// ---------------------------------------------------------------------------
// 诊断日志开关（两级）
//
//   必需日志  ：直接用 ESP_LOGI / ESP_LOGW / ESP_LOGE，任何构建都保留
//               （启动、唤醒命中、识别结果、错误）
//   诊断日志  ：AMYAI_DIAGI/W/E，由 CONFIG_AMYAI_DIAG 控制
//   详细诊断  ：AMYAI_DIAGV/VW，由 CONFIG_AMYAI_DIAG_VERBOSE 控制
//               （5 秒统计、打断状态、闪避等高频日志）
//
// 关闭时宏展开为 ((void)0)，连格式化字符串常量都不会进固件 —— 零 Flash、
// 零 CPU 开销。所以生产固件只需要在 menuconfig 里关掉，不用去各文件删代码。
// ---------------------------------------------------------------------------

#include "esp_log.h"
#include "sdkconfig.h"

// 总开关：由 Kconfig 决定（保留 AMYAI_DIAG_ENABLE 兼容旧的直接定义方式）
#if defined(CONFIG_AMYAI_DIAG)
#define AMYAI_DIAG_ENABLE 1
#else
#define AMYAI_DIAG_ENABLE 0
#endif

#if AMYAI_DIAG_ENABLE
#define AMYAI_DIAGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define AMYAI_DIAGW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#define AMYAI_DIAGE(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)
#else
#define AMYAI_DIAGI(tag, fmt, ...) ((void)0)
#define AMYAI_DIAGW(tag, fmt, ...) ((void)0)
#define AMYAI_DIAGE(tag, fmt, ...) ((void)0)
#endif

// 详细诊断：必须同时满足"总开关打开"和"详细诊断打开"
#if AMYAI_DIAG_ENABLE && defined(CONFIG_AMYAI_DIAG_VERBOSE)
#define AMYAI_DIAGV(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define AMYAI_DIAGVW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#else
#define AMYAI_DIAGV(tag, fmt, ...) ((void)0)
#define AMYAI_DIAGVW(tag, fmt, ...) ((void)0)
#endif
