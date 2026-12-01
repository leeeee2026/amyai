#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// OTA 升级（服务器模式：板子自己从 HTTP(S) 服务器下载）
//
// 交互约定（按产品要求）：
//   - 板子**绝不自动升级**，所有动作都由网页上的按钮触发
//   - 网页显示：当前版本 / 服务器上的最新版本
//   - 点「更新」后下载，网页轮询进度；可随时「取消」
//   - 下载完成 → 校验 → 重启到新分区；新固件起不来会自动回滚
//
// 使用：
//   ota_init();                    // 开机一次
//   ota_request_check();           // 网页点"检查更新"
//   ota_request_start();           // 网页点"更新"
//   ota_request_cancel();          // 网页点"取消"
//   ota_state()/ota_progress()     // 网页轮询
// ---------------------------------------------------------------------------

enum OtaState : int {
    OTA_IDLE = 0,        // 空闲
    OTA_CHECKING = 1,    // 正在查询服务器
    OTA_UP_TO_DATE = 2,  // 已是最新
    OTA_AVAILABLE = 3,   // 有新版本（等待用户点更新）
    OTA_DOWNLOADING = 4, // 下载中
    OTA_READY = 5,       // 下载完成，即将重启
    OTA_CANCELLED = 6,   // 用户取消
    OTA_ERROR = 7,       // 出错
};

void ota_init();

const char* ota_current_version();   // 本机固件版本
const char* ota_latest_version();    // 服务器上的最新版本（未查到时为空串）
const char* ota_message();           // 最近一次提示/错误原因
uint32_t    ota_image_size();        // 新固件大小（字节，未知为 0）

void ota_request_check();
void ota_request_start();
void ota_request_cancel();

// 生命周期回调：下载开始前 / 未升级就结束（取消或失败）时调用。
// main 用它做"升级期间全停"：停音乐、停播报、暂停语音、通知主控；
// 结束（取消/失败）时恢复语音。升级成功会直接重启，不会回调 end。
void ota_set_lifecycle_hook(void (*on_begin)(const char* version), void (*on_end)(void));

int ota_state();                     // OtaState
int ota_progress();                  // 0~100
int ota_speed_kbps();                // 当前下载速度（KB/s，仅下载中有意义）

// 新固件首次启动且联网成功后调用：确认有效，取消自动回滚
void ota_mark_valid_if_pending();
