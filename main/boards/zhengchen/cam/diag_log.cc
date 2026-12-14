#include "diag_log.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/net_sockets.h>

#include <cerrno>

#include <cstdarg>
#include <cstdio>
#include <cstring>

#define TAG "DiagLog"

namespace diaglog {
namespace {

constexpr size_t kRingSize = 6144;  // 约 6KB：够装一次完整对话的状态流转

char s_ring[kRingSize];
size_t s_head = 0;   // 下一个写入位置
size_t s_total = 0;  // 累计写入字节数（判断是否已经绕过一圈）
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
bool s_installed = false;

/* esp_log 的 vprintf 钩子：先抄一份进环形缓冲，再照常输出到串口。
   ⚠️ 这里绝对不能调 ESP_LOG*（会递归致命）。 */
int TeeVprintf(const char* fmt, va_list ap) {
    va_list cp;
    va_copy(cp, ap);
    char tmp[256];
    const int n = vsnprintf(tmp, sizeof(tmp), fmt, cp);
    va_end(cp);

    if (n > 0) {
        size_t len = (size_t)n;
        if (len > sizeof(tmp) - 1) {
            len = sizeof(tmp) - 1;  // 超长行截断，保住后面的日志
        }
        portENTER_CRITICAL(&s_mux);
        for (size_t i = 0; i < len; ++i) {
            s_ring[s_head] = tmp[i];
            s_head = (s_head + 1) % kRingSize;
        }
        s_total = s_total + len < kRingSize ? s_total + len : kRingSize;
        portEXIT_CRITICAL(&s_mux);
    }
    return vprintf(fmt, ap);
}

}  // namespace

void Start() {
    if (s_installed) {
        return;
    }
    s_installed = true;
    esp_log_set_vprintf(TeeVprintf);
    ESP_LOGI(TAG, "日志钩子已装：/api/log 可取最近 %d 字节", (int)kRingSize);
}

size_t Snapshot(char* out, size_t size) {
    if (out == nullptr || size == 0) {
        return 0;
    }
    portENTER_CRITICAL(&s_mux);
    const size_t available = s_total < kRingSize ? s_total : kRingSize;
    const size_t n = available < size - 1 ? available : size - 1;
    const size_t start = (s_head + kRingSize - n) % kRingSize;
    const size_t first = n < kRingSize - start ? n : kRingSize - start;
    memcpy(out, s_ring + start, first);
    memcpy(out + first, s_ring, n - first);
    portEXIT_CRITICAL(&s_mux);
    out[n] = '\0';
    return n;
}

}  // namespace diaglog

namespace {

// Keep transport instrumentation board-local. Other TLS users pass straight through.
bool IsSslReceiveTask() { return strcmp(pcTaskGetName(nullptr), "ssl_receive") == 0; }

portMUX_TYPE s_tls_diag_mux = portMUX_INITIALIZER_UNLOCKED;
int64_t s_tls_diag_last_log[3] = {};

bool ShouldLogTlsCall(unsigned kind, int64_t end_us) {
    portENTER_CRITICAL(&s_tls_diag_mux);
    const bool log = end_us - s_tls_diag_last_log[kind] >= 1000000;
    if (log) {
        s_tls_diag_last_log[kind] = end_us;
    }
    portEXIT_CRITICAL(&s_tls_diag_mux);
    return log;
}

}  // namespace

extern "C" ssize_t __real_esp_tls_conn_read(esp_tls_t* tls, void* data, size_t len);
extern "C" ssize_t __real_esp_tls_conn_write(esp_tls_t* tls, const void* data, size_t len);
extern "C" int __real_mbedtls_net_recv(void* ctx, unsigned char* data, size_t len);

extern "C" ssize_t __wrap_esp_tls_conn_read(esp_tls_t* tls, void* data, size_t len) {
    if (!IsSslReceiveTask()) {
        return __real_esp_tls_conn_read(tls, data, len);
    }
    const int64_t start_us = esp_timer_get_time();
    const ssize_t result = __real_esp_tls_conn_read(tls, data, len);
    const int saved_errno = errno;
    const int64_t end_us = esp_timer_get_time();
    if (end_us - start_us > 150000 && ShouldLogTlsCall(0, end_us)) {
        int fd = -1;
        esp_tls_get_conn_sockfd(tls, &fd);
        ESP_LOGW(TAG, "TLS read: fd=%d start_ms=%lu cost_us=%lu result=%d requested=%u", fd,
                 (unsigned long)(start_us / 1000), (unsigned long)(end_us - start_us), (int)result,
                 (unsigned)len);
    }
    errno = saved_errno;
    return result;
}

extern "C" int __wrap_mbedtls_net_recv(void* ctx, unsigned char* data, size_t len) {
    if (!IsSslReceiveTask()) {
        return __real_mbedtls_net_recv(ctx, data, len);
    }
    const int64_t start_us = esp_timer_get_time();
    const int result = __real_mbedtls_net_recv(ctx, data, len);
    const int saved_errno = errno;
    const int64_t end_us = esp_timer_get_time();
    if (end_us - start_us > 150000 && ShouldLogTlsCall(1, end_us)) {
        const int fd = static_cast<mbedtls_net_context*>(ctx)->fd;
        ESP_LOGW(TAG, "TLS socket read: fd=%d start_ms=%lu cost_us=%lu result=%d requested=%u", fd,
                 (unsigned long)(start_us / 1000), (unsigned long)(end_us - start_us), result,
                 (unsigned)len);
    }
    errno = saved_errno;
    return result;
}

extern "C" ssize_t __wrap_esp_tls_conn_write(esp_tls_t* tls, const void* data, size_t len) {
    if (!IsSslReceiveTask()) {
        return __real_esp_tls_conn_write(tls, data, len);
    }
    const int64_t start_us = esp_timer_get_time();
    const ssize_t result = __real_esp_tls_conn_write(tls, data, len);
    const int saved_errno = errno;
    const int64_t end_us = esp_timer_get_time();
    if (end_us - start_us > 20000 && ShouldLogTlsCall(2, end_us)) {
        int fd = -1;
        esp_tls_get_conn_sockfd(tls, &fd);
        ESP_LOGW(TAG, "TLS RX-task write: fd=%d start_ms=%lu cost_us=%lu result=%d requested=%u",
                 fd, (unsigned long)(start_us / 1000), (unsigned long)(end_us - start_us),
                 (int)result, (unsigned)len);
    }
    errno = saved_errno;
    return result;
}
