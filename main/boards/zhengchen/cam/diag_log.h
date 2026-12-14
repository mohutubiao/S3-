#ifndef DAFEIYU_DIAG_LOG_H
#define DAFEIYU_DIAG_LOG_H

#include <cstddef>

/* ── 2026-11-20 网页取日志（/api/log）──────────────────────────────────
   起因：用串口抓日志时，CH340 在设备复位/重新枚举后会断句柄，
   后台脚本随即崩溃，白白浪费两轮现场复现。
   做法：用 esp_log_set_vprintf 挂一层 tee，把最近约 6KB 日志留在 RAM 里，
   网页（或 curl）一次取走；串口输出照旧，不影响原有调试习惯。

   ⚠️ 只在内存里，重启清空；不写 flash（避免磨损）。
   ⚠️ 加的是 esp_log 的全局 vprintf，所有组件的 ESP_LOG* 都会被收到。 */
namespace diaglog {

/** 安装 hook，重复调用安全 */
void Start();

/** 把最近日志（按时间正序）拷出来，size 为容量；返回实际长度 */
size_t Snapshot(char* out, size_t size);

}  // namespace diaglog

#endif  // DAFEIYU_DIAG_LOG_H
