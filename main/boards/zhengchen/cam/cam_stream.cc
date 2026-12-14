#include "cam_stream.h"

#include "settings.h"

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpg/image_to_jpeg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <atomic>
#include <mutex>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "CamStream"

namespace dafeiyu {
namespace {

/* ── 2026-11-11 图传 ─────────────────────────────────────────────────────
   用户要求：图传 10fps，且设备屏上的表情必须继续显示（「保持脸」）。

   「保持脸」天然成立：这里只调 esp_camera_fb_get()，**绝不**调
   Esp32Camera::Capture() —— 后者会 SetPreviewImage() 把表情藏起来 5 秒。
   所以推流期间屏幕照常跑表情/时钟。

   10fps 靠两端配合：
     · 相机在小车模式下按 QVGA(320x240) 取流（见 zhengchen_cam_board.cc）
     · 这里每帧把「编码耗时」从 100ms 周期里扣掉，余下补睡
   S3 没有硬件 JPEG 编码器（那是 P4 的），QVGA 软编约 40~80ms，10fps 是上限附近。 */
constexpr int kTargetFps = 10;
constexpr uint32_t kFrameMs = 1000 / kTargetFps;
constexpr int kJpegQuality = 62;   /* 够看清路况，单帧基本在 10KB 上下 */
constexpr const char* kPartHeader = "--camframe\r\nContent-Type: image/jpeg\r\n\r\n";

std::atomic<httpd_handle_t> s_server{nullptr};
std::mutex s_server_mutex;  // 串行化网页、按键和空闲退出的服务器启停。
std::atomic<int> s_stop{0};
std::atomic<int> s_active{0};  // /stream 和 /frame 均须完成最后一次发送后才能停服务器。
std::atomic<int> s_kick{0};
/* 2026-11-15：上次 Stop 没能把推流任务等退出 → 句柄保留、置本标志，
   下次 Start 时再清理。绝不能像以前那样直接把 s_server 置空 ——
   句柄一丢就再也 httpd_stop 不了，81 口被僵尸任务占死只能重启设备。 */
std::atomic<int> s_pending_stop{0};

/* ── 空闲看门狗（2026-11-12 用户反馈「忘了点返回 → 叫不应」）── */
constexpr uint32_t kIdleExitMs = 120 * 1000;
std::atomic<uint32_t> s_last_req_ms{0};
std::atomic<bool> s_idle_exit_pending{false};
CamIdleCallback s_idle_cb = nullptr;
esp_timer_handle_t s_idle_timer = nullptr;

void TouchClient() { s_last_req_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void IdleCheck(void*) {
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (s_server == nullptr || s_idle_cb == nullptr || s_stop ||
        now - s_last_req_ms.load() < kIdleExitMs || s_idle_exit_pending.exchange(true)) {
        return;
    }
    // 停服务器会等待取帧/发送，不能阻塞负责 LVGL tick 的 ESP_TIMER_TASK。
    const BaseType_t created = xTaskCreate(
        [](void*) {
            const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (s_server != nullptr && now - s_last_req_ms.load() >= kIdleExitMs) {
                ESP_LOGW(TAG, "图传空闲 120 秒，自动退出");
                s_idle_cb();
            }
            s_idle_exit_pending = false;
            vTaskDelete(nullptr);
        },
        "cam_idle_exit", 5120, nullptr, 5, nullptr);
    if (created != pdPASS) {
        s_idle_exit_pending = false;
        ESP_LOGW(TAG, "无法创建图传空闲退出任务，稍后重试");
    }
}

// 服务器只有一个工作任务；守卫覆盖取帧、编码及最终响应的所有返回分支。
struct ActiveRequest {
    ActiveRequest() { s_active = 1; }
    ~ActiveRequest() { s_active = 0; }
};

/* 把一帧原样（JPEG）或编码后（RGB565/YUYV/GRAY）作为 multipart 的一部分发出去 */
bool SendPart(httpd_req_t* req, camera_fb_t* fb) {
    if (fb->format == PIXFORMAT_JPEG) {
        char hdr[96];
        const int n = snprintf(hdr, sizeof(hdr),
                               "--camframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                               (unsigned)fb->len);
        if (httpd_resp_send_chunk(req, hdr, n) != ESP_OK) {
            return false;
        }
        return httpd_resp_send_chunk(req, reinterpret_cast<const char*>(fb->buf), fb->len) == ESP_OK;
    }

    v4l2_pix_fmt_t fmt = 0;
    switch (fb->format) {
        case PIXFORMAT_RGB565:
            fmt = V4L2_PIX_FMT_RGB565X;
            break;
        case PIXFORMAT_YUV422:
            fmt = V4L2_PIX_FMT_YUYV;
            break;
        case PIXFORMAT_GRAYSCALE:
            fmt = V4L2_PIX_FMT_GREY;
            break;
        default:
            ESP_LOGW(TAG, "不支持的像素格式 %d", (int)fb->format);
            return false;
    }

    // 相机输出大端 RGB565，由编码器直接转换，避免整帧复制换序。
    struct Ctx {
        httpd_req_t* req;
        bool ok;
    } ctx{req, true};

    const bool ok = image_to_jpeg_cb(
        fb->buf, fb->len, fb->width, fb->height, fmt, static_cast<uint8_t>(kJpegQuality),
        [](void* arg, size_t index, const void* data, size_t len) -> size_t {
            auto* c = static_cast<Ctx*>(arg);
            if (!c->ok) {
                return len;
            }
            if (index == 0) {
                if (httpd_resp_send_chunk(c->req, kPartHeader, strlen(kPartHeader)) != ESP_OK) {
                    c->ok = false;
                    return len;
                }
            }
            if (data != nullptr && len > 0) {
                if (httpd_resp_send_chunk(c->req, static_cast<const char*>(data), len) != ESP_OK) {
                    c->ok = false;
                }
            }
            return len;
        },
        &ctx);
    return ok && ctx.ok;
}

/* 对端还活着吗？浏览器关页面/切后台只断 TCP，send() 在半关闭下不报错，
   不探测就会一直推流 → socket 泄漏 → 再进图传黑屏（C3 那套踩过）。 */
bool PeerGone(httpd_req_t* req) {
    const int sfd = httpd_req_to_sockfd(req);
    if (sfd < 0) {
        return false;
    }
    char c;
    const int r = recv(sfd, &c, 1, MSG_DONTWAIT);
    if (r == 0) {
        return true;
    }
    if (r < 0 && errno != EWOULDBLOCK && errno != EAGAIN) {
        return true;
    }
    return false;
}

esp_err_t StreamHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=camframe");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    ActiveRequest active;
    if (s_stop) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "camera stopping");
    }
    s_kick = 0;
    TouchClient();
    int frames = 0;
    int64_t last_frame_us = esp_timer_get_time();
    ESP_LOGI(TAG, "图传开始（目标 %d fps）", kTargetFps);

    while (!s_stop && !s_kick) {
        const int64_t t0 = esp_timer_get_time();
        TouchClient();   /* 活着就一直是"有人在看"，别被自己的看门狗掐了 */

        if (PeerGone(req)) {
            ESP_LOGI(TAG, "对端断开，停止推流（已发 %d 帧）", frames);
            break;
        }

        // GRAB_LATEST 已提供最新帧；拿着一帧再取第二帧会与拍照保留的帧互等。
        camera_fb_t* fb = esp_camera_fb_get();
        if (fb == nullptr) {
            // 驱动单次 get 最长阻塞 4 秒，必须计真实耗时，不能按重试次数假定 100ms。
            if (s_stop || s_kick || esp_timer_get_time() - last_frame_us >= 5000000) {
                ESP_LOGW(TAG, "取帧超时或收到停止请求，结束推流（已发 %d 帧）", frames);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        last_frame_us = esp_timer_get_time();
        if (s_stop || s_kick) {
            esp_camera_fb_return(fb);
            break;
        }

        const bool ok = SendPart(req, fb);
        esp_camera_fb_return(fb);
        if (!ok) {
            ESP_LOGW(TAG, "发送失败，结束推流（已发 %d 帧）", frames);
            break;
        }
        if (httpd_resp_send_chunk(req, "\r\n", 2) != ESP_OK) {
            break;
        }
        frames++;

        /* 10fps 节拍：编码已经花掉的时间从周期里扣掉 */
        const int64_t used_ms = (esp_timer_get_time() - t0) / 1000;
        if (used_ms < static_cast<int64_t>(kFrameMs)) {
            vTaskDelay(pdMS_TO_TICKS(kFrameMs - used_ms));
        }
    }

    httpd_resp_send_chunk(req, nullptr, 0);
    /* 栈水位（字节）：编码链最深用到哪。下次再遇到「启动失败/重启」时，
       这条日志能直接告诉我们 6144 到底够不够，不用再猜。 */
    ESP_LOGI(TAG, "图传结束，共 %d 帧，栈余量 %u 字节",
             frames, (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    return ESP_OK;
}

/* 单帧 JPEG：Safari 对 multipart/x-mixed-replace 只渲染第一帧，逐帧轮询兜底。
   编码进一块 PSRAM 缓冲再整块发（一帧 ~10KB，不值得为它牺牲内部 SRAM）。 */
esp_err_t FrameHandler(httpd_req_t* req) {
    ActiveRequest active;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    if (s_stop) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "camera stopping");
    }
    TouchClient();
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb == nullptr) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera busy");
    }
    if (s_stop) {
        esp_camera_fb_return(fb);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "camera stopping");
    }

    bool ok = false;
    if (fb->format == PIXFORMAT_JPEG) {
        httpd_resp_set_type(req, "image/jpeg");
        ok = httpd_resp_send(req, reinterpret_cast<const char*>(fb->buf), fb->len) == ESP_OK;
        esp_camera_fb_return(fb);
        return ok ? ESP_OK : ESP_FAIL;
    }

    v4l2_pix_fmt_t fmt = 0;
    switch (fb->format) {
        case PIXFORMAT_RGB565:
            fmt = V4L2_PIX_FMT_RGB565X;
            break;
        case PIXFORMAT_YUV422:
            fmt = V4L2_PIX_FMT_YUYV;
            break;
        case PIXFORMAT_GRAYSCALE:
            fmt = V4L2_PIX_FMT_GREY;
            break;
        default:
            break;
    }
    if (fmt == 0) {
        esp_camera_fb_return(fb);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "bad format");
    }

    uint8_t* jpeg = nullptr;
    size_t jpeg_len = 0;
    ok = image_to_jpeg(fb->buf, fb->len, fb->width, fb->height, fmt,
                       static_cast<uint8_t>(kJpegQuality), &jpeg, &jpeg_len);
    esp_camera_fb_return(fb);

    if (!ok || jpeg_len == 0) {
        free(jpeg);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
    }

    httpd_resp_set_type(req, "image/jpeg");
    const esp_err_t sent = httpd_resp_send(req, reinterpret_cast<const char*>(jpeg), jpeg_len);
    free(jpeg);
    return sent;
}

/* ── 图传遥控页 ─────────────────────────────────────────────────────────
   页面在 :81，摇杆必须打回 :80 的 /api/car（本服务器的任务被 /stream 占着）。
   跨端口 = 跨 origin，所以 /api/car 那边加了 Access-Control-Allow-Origin。
   速度和左右交换用 query 从主页带过来（localStorage 不跨 origin），本页再改就存本页。 */
const char* kPage = R"HTML(<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>图传遥控</title>
<style>
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent;user-select:none;-webkit-user-select:none}
body{margin:0;padding:8px;background:#0d0f14;color:#e8ecf5;font:14px/1.4 system-ui,-apple-system,"Microsoft YaHei",sans-serif;
  min-height:100vh;display:flex;flex-direction:column;align-items:center}
.cam{width:100%;max-width:520px;background:#000;border:1px solid #2a3348;border-radius:12px;overflow:hidden}
.cam img{display:block;width:100%;height:min(52vh,320px);object-fit:contain}
#tip{color:#fbbf24;font-size:12px;min-height:16px;margin:6px 0;text-align:center}
#pad,#hpad{position:relative;width:100%;aspect-ratio:1/1;margin:0;border-radius:50%;
  background:radial-gradient(circle,#232a3a,#171b26);border:1px solid #2a3348;touch-action:none}
#knob{position:absolute;left:50%;top:50%;width:64px;height:64px;margin:-32px 0 0 -32px;border-radius:50%;
  background:#3d5afe;box-shadow:0 4px 14px rgba(61,90,254,.5)}
#hpad{background:radial-gradient(circle,#2a2434,#171b26);border-color:#3a2f48}
#hknob{position:absolute;left:50%;top:50%;width:56px;height:56px;margin:-28px 0 0 -28px;border-radius:50%;
  background:#ffb038;box-shadow:0 4px 14px rgba(255,176,56,.45)}
.cross{position:absolute;left:50%;top:8%;bottom:8%;width:1px;background:#3a2f48}
.cross.h{left:8%;right:8%;top:50%;bottom:auto;width:auto;height:1px}
.card{width:100%;max-width:520px;background:#1b1f2b;border:1px solid #2a3348;border-radius:12px;padding:12px;margin:5px 0}
.padrow{display:grid;grid-template-columns:1fr 1fr;gap:0;margin:6px 0 8px}
.padcell{min-width:0}.padlab{text-align:center;font-size:12px;color:#8a93a8;margin-bottom:4px}
.hint{font-size:12px;color:#8a93a8;margin-top:6px}.chips{display:flex;flex-wrap:wrap;gap:8px;margin-top:8px}
.chips button{flex:0 1 auto;padding:9px 12px}.val{min-width:32px;text-align:right;font-variant-numeric:tabular-nums}
button:disabled{opacity:.5}
.row{display:flex;gap:8px;align-items:center;width:100%;max-width:520px;margin:5px 0}
button{padding:13px 6px;border:0;border-radius:10px;background:#2a3348;color:#fff;font-size:14px;flex:1}
#stop{background:#b3261e}
#spd{flex:1}
.lbl{font-size:12px;color:#8a93a8}
</style></head><body>
<div class="cam"><img id="v" alt=""></div>
<div id="tip">连接图传中…</div>
<div class="card"><b>双摇杆</b>
  <div class="padrow">
    <div class="padcell"><div class="padlab">走路</div><div id="pad"><div id="knob"></div></div></div>
    <div class="padcell"><div class="padlab">头部</div><div id="hpad"><div class="cross"></div><div class="cross h"></div><div id="hknob"></div></div></div>
  </div>
  <div class="row"><span class="lbl">steer</span><span class="val" id="jS">0</span><span class="lbl">thr</span><span class="val" id="jT">0</span></div>
  <div class="row"><span class="lbl">点头</span><span class="val" id="hN">90</span><span class="lbl">摇头</span><span class="val" id="hK">90</span></div>
  <div class="hint">左圆走路，松手停车；右圆摆头，上推抬头，松手保持。两手可同时操作。</div>
</div>
<div class="row">
  <button id="stop">■ 停车</button>
  <button id="camT">📷 关闭画面</button>
  <button id="poll">逐帧</button>
  <button id="back">⌂ 返回</button>
</div>
<div class="row"><span class="lbl">速度</span>
  <input type="range" id="spd" min="30" max="100" step="5">
  <span class="lbl" id="spdV" style="width:42px;text-align:right">80%</span></div>
<div class="row"><label class="lbl"><input type="checkbox" id="swp"> 左右轮交换</label></div>
<div class="card"><b>头部动作</b>
  <div class="row"><span class="lbl">速度</span><input type="range" id="hspd" min="30" max="50" step="5" value="40" style="flex:1"><span class="val" id="hspdv">40%</span></div>
  <div class="chips">
    <button data-head="1">点头 ×2</button><button data-head="2">摇头 ×2</button>
    <button data-head="3">回中</button><button data-head="6">放松</button>
    <button data-head="7">左看</button><button data-head="8">右看</button>
    <button data-head="9">抬头</button><button data-head="10">低头</button>
    <button data-head="15">歪头</button><button data-head="16">张望</button>
    <button data-head="11">点头+左看</button><button data-head="12">点头+右看</button>
  </div>
  <div class="hint" id="headmsg">速度上限 50%，默认 40%；头部摇杆松手平滑回中，回中后保活 1.5 秒。</div>
</div>
<script>
const $ = s => document.querySelector(s);
const ROOT = 'http://' + location.hostname;
const CAM = ROOT + ':81';
const clamp = (n, lo, hi) => Math.max(lo, Math.min(hi, n));
const q = new URLSearchParams(location.search);
function saved(k){ try { return localStorage.getItem(k); } catch(e){ return null; } }
function save(k, v){ try { localStorage.setItem(k, v); } catch(e){} }
function number(v, d){ const n = parseInt(v, 10); return Number.isFinite(n) ? n : d; }
let spd = clamp(number(saved('c81spd'), number(q.get('spd'), 80)), 30, 100);
let swp = saved('c81swp');
swp = swp === null ? q.get('swp') === '1' : swp === '1';
let headSpd = clamp(number(saved('head_speed'), 40), 30, 50);
$('#spd').value = spd; $('#spdV').textContent = spd + '%'; $('#swp').checked = swp;
$('#hspd').value = headSpd; $('#hspdv').textContent = headSpd + '%';

/* 一条在途请求 + 最新状态槽；两只手共用 40ms 节流和 200ms 心跳。
   保活在途时只留一个待发标记；停车必须先于重新按下的运动发出。
   全局速度只由 /api/speed 同步，ctrl 的 s 仅为舵机速度。 */
let carS = 0, carT = 0, carActive = false, carDirty = false, stopPending = false;
let headN = 90, headK = 90, headActive = false, headDirty = false, headHoldTimer = null;
let action = null, speedDirty = true, ctrlBusy = false, ctrlTimer = null, ctrlLast = 0;
let ctrlDue = false, motionLast = 0;
let leaving = false, ctrlAbort = null;
function scheduleControl(){
  if (leaving || ctrlBusy) return;
  if (ctrlTimer){
    if (!stopPending) return;
    clearTimeout(ctrlTimer);
  }
  ctrlTimer = setTimeout(() => { ctrlTimer = null; flushControl(); }, stopPending ? 0 : Math.max(0, 40 - (Date.now() - ctrlLast)));
}
async function flushControl(){
  if (leaving || ctrlBusy) return;
  const parts = [];
  let path = '', gesture = false;
  const stopping = stopPending;
  /* 停车立即发；持续车控距上次发送 >=160ms 时先续租，配置不能饿死 500ms 租约。 */
  const controlUrgent = (carActive || headActive) && Date.now() - motionLast >= 160;
  if (!stopping && !controlUrgent && speedDirty){ speedDirty = false; path = '/api/speed?pct=' + spd; }
  else if (!stopping && !controlUrgent && action !== null){
    const a = action; action = null; gesture = true;
    path = '/api/head?a=' + a + '&n=' + (a === '1' || a === '2' ? 2 : 1) + '&s=' + headSpd;
  } else {
    if (stopping || carDirty || carActive){
      parts.push('steer=' + (stopping ? 0 : swp ? -carS : carS), 'thr=' + (stopping ? 0 : carT), 'ms=500');
      carDirty = stopping && carActive;
      stopPending = false;
    }
    ctrlDue = false;
    if (headDirty || headActive){
      parts.push('nod=' + headN, 'shk=' + headK, 's=' + headSpd);
      headDirty = false;
    }
    if (parts.length){ path = '/api/ctrl?' + parts.join('&'); motionLast = Date.now(); }
  }
  if (!path) return;
  ctrlBusy = true; ctrlLast = Date.now();
  const controller = new AbortController(); ctrlAbort = controller;
  const timeout = setTimeout(() => controller.abort(), 1500);
  try {
    const r = await fetch(ROOT + path, {method:'POST', signal:controller.signal, cache:'no-store'});
    const text = await r.text();
    if (gesture && !leaving) $('#headmsg').textContent = r.ok ? text : '头部动作发送失败';
  } catch(e){ if (gesture && !leaving) $('#headmsg').textContent = '连不上设备，请重试'; }
  finally {
    clearTimeout(timeout); ctrlAbort = null;
    ctrlBusy = false;
    if (stopPending || carDirty || headDirty || (ctrlDue && (carActive || headActive)) || action !== null || speedDirty) scheduleControl();
  }
}
$('#spd').oninput = () => { spd = +$('#spd').value; $('#spdV').textContent = spd + '%'; };
$('#spd').onchange = () => { save('c81spd', spd); speedDirty = true; scheduleControl(); };
$('#swp').onchange = () => { swp = $('#swp').checked; save('c81swp', swp ? '1' : '0'); if (carActive){ carDirty = true; scheduleControl(); } };
$('#hspd').oninput = () => {
  headSpd = clamp(+$('#hspd').value, 30, 50);
  $('#hspdv').textContent = headSpd + '%'; save('head_speed', headSpd);
  if (headActive){ headDirty = true; scheduleControl(); }
};
function knobAt(knob, dx, dy){
  knob.style.left = 'calc(50% + ' + dx + 'px)'; knob.style.top = 'calc(50% + ' + dy + 'px)';
}
function bindStick(pad, knob, move, release){
  let pointer = null;
  const update = e => {
    const r = pad.getBoundingClientRect(), max = Math.max(1, r.width / 2 - knob.offsetWidth / 2);
    let dx = e.clientX - r.left - r.width / 2, dy = e.clientY - r.top - r.height / 2;
    const scale = Math.max(1, Math.hypot(dx, dy) / max); dx /= scale; dy /= scale;
    knobAt(knob, dx, dy); move(dx / max, dy / max);
  };
  function end(e){
    if (pointer === null || (e && e.pointerId !== pointer)) return;
    const id = pointer; pointer = null;
    if (pad.hasPointerCapture(id)) pad.releasePointerCapture(id);
    release();
  }
  pad.addEventListener('pointerdown', e => {
    if (leaving || document.hidden || pointer !== null || (e.pointerType === 'mouse' && e.button !== 0)) return;
    e.preventDefault(); pointer = e.pointerId; pad.setPointerCapture(pointer); update(e);
  });
  pad.addEventListener('pointermove', e => { if (e.pointerId === pointer) update(e); });
  ['pointerup','pointercancel','lostpointercapture'].forEach(t => pad.addEventListener(t, end));
  return () => end();
}
function halt(){
  carS = carT = 0; carActive = false; carDirty = true; stopPending = true;
  knobAt($('#knob'), 0, 0); $('#jS').textContent = 0; $('#jT').textContent = 0;
  scheduleControl();
}
const releaseCar = bindStick($('#pad'), $('#knob'), (x,y) => {
  const s = Math.round(x * 100), t = Math.round(-y * 100);
  if (carActive && s === carS && t === carT) return;
  carS = s; carT = t; carActive = true; carDirty = true;
  $('#jS').textContent = carS; $('#jT').textContent = carT; scheduleControl();
}, halt);
function showHead(){ $('#hN').textContent = headN; $('#hK').textContent = headK; }
function clearHeadHold(){ clearTimeout(headHoldTimer); headHoldTimer = null; }
const releaseHead = bindStick($('#hpad'), $('#hknob'), (x,y) => {
  /* 舵机反装：右拖角度减小，上推点头角度减小。 */
  const n = Math.round(90 + y * 40), k = Math.round(90 - x * 55);
  const changed = !headActive || headHoldTimer !== null || n !== headN || k !== headK;
  clearHeadHold(); action = null;
  if (!changed) return;
  headN = n; headK = k;
  headActive = true; headDirty = true; showHead(); scheduleControl();
}, () => {
  /* 与主遥控一致：通过绝对角度平滑回中，有限续命，不自动运行手势。 */
  clearHeadHold(); headN = headK = 90; headActive = true; headDirty = true;
  showHead(); knobAt($('#hknob'), 0, 0); scheduleControl();
  headHoldTimer = setTimeout(() => { headHoldTimer = null; headActive = false; }, 1500);
});
document.querySelectorAll('[data-head]').forEach(b => {
  b.onclick = () => {
    if (leaving || document.hidden) return;
    releaseHead(); clearHeadHold(); headActive = false; headDirty = false; action = b.dataset.head;
    if (action === '3' || action === '6'){
      headN = headK = 90; showHead(); knobAt($('#hknob'), 0, 0);
    }
    scheduleControl();
  };
});
function stopControls(){
  releaseCar(); releaseHead(); halt();
  /* 丢弃尚未发送的手势，保留松手回中；未操作头部时不新增角度。 */
  action = null;
}
$('#stop').onclick = stopControls;
window.addEventListener('blur', stopControls);
document.addEventListener('visibilitychange', () => { if (document.hidden) stopControls(); });
const ctrlKeep = setInterval(() => {
  if (carActive || headActive){ ctrlDue = true; scheduleControl(); }
}, 200);
scheduleControl(); // 只同步全局速度，不发送开机角度或车身运动。

/* 默认 fetch/blob 串行单帧；完成下载及解码后才请求下一帧，首帧也有超时。
   MJPEG 的 onload 在部分浏览器直到结束才触发，因此不周期性重启它。 */
const v = $('#v');
let camOn = false, mode = 'frame', generation = 0, videoTimer = null, loadTimer = null;
let startAbort = null, frameUrl = null, failures = 0;
const retryDelays = [500, 1000, 2000, 4000, 8000];
function setTip(s){ $('#tip').textContent = s || ''; }
function current(g){ return camOn && !leaving && g === generation; }
function cancelVideo(){
  generation++;
  clearTimeout(videoTimer); videoTimer = null; clearTimeout(loadTimer); loadTimer = null;
  if (startAbort){ startAbort.abort(); startAbort = null; }
  v.onload = v.onerror = null; v.removeAttribute('src');
  if (frameUrl){ URL.revokeObjectURL(frameUrl); frameUrl = null; }
}
function stopCam(){
  camOn = false; cancelVideo(); $('#camT').textContent = '📷 打开画面'; setTip('');
}
function videoFailed(g, message){
  if (!current(g)) return;
  cancelVideo();
  if (failures >= retryDelays.length){
    camOn = false; $('#camT').textContent = '📷 重启图传';
    setTip(message + '；自动重试已暂停，请手动重启'); return;
  }
  const delay = retryDelays[failures++], next = generation;
  setTip(message + '；' + delay / 1000 + ' 秒后重连（' + failures + '/' + retryDelays.length + '）');
  videoTimer = setTimeout(() => { videoTimer = null; if (current(next)) connectVideo(next); }, delay);
}
async function requestFrame(g, forStream){
  if (!current(g)) return;
  const started = Date.now(), controller = new AbortController();
  startAbort = controller;
  let settled = false;
  const finish = ok => {
    if (settled || !current(g)) return;
    settled = true; clearTimeout(loadTimer); loadTimer = null; v.onload = v.onerror = null;
    if (!ok){ videoFailed(g, '画面加载失败或超时'); return; }
    startAbort = null;
    if (frameUrl){ URL.revokeObjectURL(frameUrl); frameUrl = null; }
    setTip('');
    if (forStream){
      /* 先确认可取首帧再接连续流；不拿不可靠的 MJPEG onload 当健康心跳。 */
      v.onerror = () => { mode = 'frame'; updateMode(); videoFailed(g, '连续流断开，切回逐帧'); };
      v.src = CAM + '/stream?t=' + Date.now();
    } else {
      failures = 0;
      videoTimer = setTimeout(() => { videoTimer = null; requestFrame(g, false); }, Math.max(0, 100 - (Date.now() - started)));
    }
  };
  loadTimer = setTimeout(() => finish(false), 10000);
  try {
    const r = await fetch(CAM + '/frame?t=' + Date.now(), {signal:controller.signal, cache:'no-store'});
    if (!r.ok) throw new Error('frame status');
    const blob = await r.blob();
    if (!current(g) || settled) return;
    if (!blob.size) throw new Error('empty frame');
    frameUrl = URL.createObjectURL(blob);
    v.onload = () => finish(true); v.onerror = () => finish(false); v.src = frameUrl;
  } catch(e){ finish(false); }
}
async function connectVideo(g){
  if (!current(g)) return;
  const controller = new AbortController(); startAbort = controller;
  loadTimer = setTimeout(() => controller.abort(), 10000);
  try {
    const r = await fetch(ROOT + '/api/camstart', {method:'POST', signal:controller.signal, cache:'no-store'});
    const text = (await r.text()).trim();
    if (!current(g)) return;
    if (!r.ok || text !== 'ok') throw new Error(text || '图传启动失败');
    clearTimeout(loadTimer); loadTimer = null; startAbort = null;
    /* :81 单任务，断开旧请求后留出退出时间，再发唯一一条视频请求。 */
    videoTimer = setTimeout(() => {
      videoTimer = null; if (current(g)) requestFrame(g, mode === 'stream');
    }, 300);
  } catch(e){ if (current(g)) videoFailed(g, e.name === 'AbortError' ? '图传启动超时' : '图传连接失败'); }
}
function updateMode(){ $('#poll').textContent = mode === 'frame' ? '连续画面' : '逐帧'; }
function startStream(){
  if (leaving) return;
  cancelVideo(); camOn = true; failures = 0;
  $('#camT').textContent = '📷 关闭画面'; setTip('启动图传…'); updateMode();
  connectVideo(generation);
}
$('#camT').onclick = () => { camOn ? stopCam() : startStream(); };
$('#poll').onclick = () => { mode = mode === 'frame' ? 'stream' : 'frame'; startStream(); };

/* 离页先断视频，清掉所有调度；零速用 keepalive 发出，不等导航完成。 */
let keepTimer = null, keepBusy = false, keepAbort = null, keepTimeout = null;
function leavePage(){
  if (leaving) return;
  stopControls(); leaving = true; stopCam();
  if (ctrlAbort) ctrlAbort.abort();
  clearTimeout(ctrlTimer); ctrlTimer = null; clearInterval(ctrlKeep); clearInterval(keepTimer);
  clearHeadHold(); clearTimeout(keepTimeout); if (keepAbort) keepAbort.abort();
  const head = headActive || headDirty ? '&nod=90&shk=90&s=' + headSpd : '';
  fetch(ROOT + '/api/ctrl?steer=0&thr=0&ms=500' + head, {method:'POST', keepalive:true, cache:'no-store'}).catch(() => {});
}
$('#back').onclick = async () => {
  leavePage(); setTip('正在退出图传…'); $('#back').disabled = true;
  const controller = new AbortController(), timeout = setTimeout(() => controller.abort(), 10000);
  try { await fetch(ROOT + '/api/camstop', {method:'POST', signal:controller.signal}); } catch(e){}
  finally { clearTimeout(timeout); location.href = ROOT + '/'; }
};
window.addEventListener('pagehide', leavePage);
/* 单帧本身续命；只在手动关闭画面时另发心跳，不与连续流争 :81 单任务。 */
keepTimer = setInterval(async () => {
  if (leaving || camOn || keepBusy) return;
  keepBusy = true;
  const controller = new AbortController(); keepAbort = controller;
  keepTimeout = setTimeout(() => controller.abort(), 5000);
  try { await fetch(CAM + '/api/keepalive', {signal:controller.signal}); } catch(e){}
  finally { clearTimeout(keepTimeout); keepTimeout = null; keepAbort = null; keepBusy = false; }
}, 30000);
startStream();
</script></body></html>)HTML";

esp_err_t PageHandler(httpd_req_t* req) {
    TouchClient();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kPage, HTTPD_RESP_USE_STRLEN);
}

/* 心跳：页面每 20 秒打一次。用户点「关闭画面」只停视频、不算离开，
   靠这个把图传模式留住，不至于 90 秒就被看门狗掐掉。 */
esp_err_t KeepAliveHandler(httpd_req_t* req) {
    TouchClient();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "ok");
}

/* 关 Nagle：每帧 JPEG 一次写，开着会被 delayed ACK 拖成几十上百毫秒一帧 */
esp_err_t NoDelay(httpd_handle_t /*hd*/, int sockfd) {
    int nodelay = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return ESP_OK;
}

}  // namespace

const char* CamPageHtml() { return kPage; }

void KickCamStream() {
    if (s_active) {
        ESP_LOGW(TAG, "踢掉旧推流（新页面/重连进来）");
        s_kick = 1;
    }
}

bool CamStreamRunning() {
    /* pending_stop：服务器句柄还在但上次没停干净，实际不可用 ——
       对上层必须报 false，否则 /api/camstart 会走「已在运行就踢流」
       的捷径，永远不触发清理，81 口就一直占着。 */
    return s_server != nullptr && !s_pending_stop && !s_stop;
}

void SetCamIdleCallback(CamIdleCallback cb) { s_idle_cb = cb; }

bool StartCamStreamServer() {
    std::lock_guard<std::mutex> lock(s_server_mutex);
    if (s_server != nullptr && !s_pending_stop && !s_stop) {
        return true;
    }
    /* 2026-11-15：上次 Stop 没把推流任务等退出，句柄被保留下来了。
       这里再给一次清理机会 —— 推流任务通常早已自己退出，此时
       httpd_stop 能干净收掉，81 口就能重新 bind。
       这就是「点重启图传能自愈」的关键（以前句柄被丢，永远自愈不了）。 */
    if (s_server != nullptr && s_pending_stop) {
        ESP_LOGW(TAG, "上次图传没停干净，先清理旧的 81 口服务器");
        s_stop = 1;
        for (int i = 0; i < 40 && s_active != 0; i++) {   /* 最多再等 2 秒 */
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (s_active != 0) {
            ESP_LOGE(TAG, "81 口仍被上次的推流占着（%d），只能重启设备", (int)s_active);
            return false;
        }
        const esp_err_t err = httpd_stop(s_server);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "旧图传服务器清理失败: %s", esp_err_to_name(err));
            return false;
        }
        s_server = nullptr;
        s_pending_stop = 0;
        s_stop = 0;
        ESP_LOGW(TAG, "旧 81 口服务器已清理，继续启动新服务器");
    }
    /* 只有小车模式才需要图传：正常模式下多起一台 httpd（16KB 栈）不值当，
       内部 SRAM 本来就紧（实测低谷只剩 40KB 上下）。 */
    Settings ls("lcd_display", false);
    if (ls.GetInt("car_mode", 0) == 0) {
        ESP_LOGI(TAG, "非小车模式，图传服务器不启动");
        return false;
    }

    s_stop = 0;
    s_kick = 0;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 81;
    cfg.ctrl_port = 32769;        /* 与主 httpd 的 32768 错开 */
    cfg.max_open_sockets = 3;     /* 1 条 /stream + 逐帧轮询 + 余量 */
    cfg.max_uri_handlers = 8;
    /* ⚠️ 2026-11-12 实测教训：这里原来是 16384（照抄 C3 那套带 TLS 的图传）。
       本服务器是**明文** HTTP，根本用不到 TLS 的大栈，却照样把 16KB 内部 RAM 拿走，
       车模式下稳态只剩 6547 字节 → mbedTLS 申请 AES 上下文失败
       →「esp-aes: Failed to allocate memory / SSL send failed errno=119」
       → WS 发不出去，表现为「设备连不上服务器」。
       改成 6144（和主控制页一致），把 10KB 还给 TLS。 */
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;
    cfg.keep_alive_enable = true;
    cfg.keep_alive_idle = 10;
    cfg.send_wait_timeout = 3;    /* 丢包时别让整条流卡 30 秒 */
    cfg.task_priority = 4;        /* 低于主 httpd：摇杆请求要能抢占 */
    cfg.core_id = 1;              /* 网络任务全部避开核 0（音频/唤醒词） */
    cfg.open_fn = NoDelay;

    /* ⚠️ 2026-11-12 用户实测：点图传报「内部内存不足」，但空闲时明明还有 28KB。
       原因是内部 SRAM 是浮动的 —— 刚聊完天时 WS+TLS 会话没断、音频管线还在跑，
       那一刻可能只剩几 KB，6KB 的栈就申请不到。
       改成按档位退让：6144 → 5120 → 4608。每档都打剩余量和 esp_err_t，
       下次再失败就能一眼看出是「没内存」还是「端口被占」，不用猜。 */
    const size_t kStackLadder[] = {6144, 5120, 4608};
    esp_err_t err = ESP_FAIL;
    for (size_t st : kStackLadder) {
        cfg.stack_size = st;
        const uint32_t free_int = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const uint32_t free_blk = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        httpd_handle_t hd = nullptr;
        err = httpd_start(&hd, &cfg);
        if (err == ESP_OK) {
            s_server = hd;
            ESP_LOGI(TAG, "图传服务器已启动，栈 %u（启动前内部SRAM：空闲 %u / 最大块 %u）",
                     (unsigned)st, free_int, free_blk);
            break;
        }
        ESP_LOGW(TAG, "图传启动失败 stack=%u err=%s 内部SRAM 空闲 %u / 最大块 %u",
                 (unsigned)st, esp_err_to_name(err), free_int, free_blk);
        if (err != ESP_ERR_HTTPD_TASK && err != ESP_ERR_HTTPD_ALLOC_MEM) {
            break;   /* 不是内存问题（例如 81 口被占），降栈也没用 */
        }
    }
    if (s_server == nullptr) {
        ESP_LOGE(TAG, "图传服务器起不来，最后错误 %s", esp_err_to_name(err));
        return false;
    }

    const httpd_uri_t routes[] = {
        {"/", HTTP_GET, PageHandler, nullptr},
        {"/stream", HTTP_GET, StreamHandler, nullptr},
        {"/frame", HTTP_GET, FrameHandler, nullptr},
        {"/api/keepalive", HTTP_GET, KeepAliveHandler, nullptr},
    };
    for (const auto& r : routes) {
        httpd_register_uri_handler(s_server, &r);
    }

    /* 看门狗：15 秒查一次，90 秒没请求就回调上层退出图传模式 */
    TouchClient();
    if (s_idle_timer == nullptr) {
        const esp_timer_create_args_t targs = {
            .callback = &IdleCheck,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "cam_idle",
            .skip_unhandled_events = true,
        };
        esp_timer_create(&targs, &s_idle_timer);
    }
    if (s_idle_timer != nullptr) {
        esp_timer_stop(s_idle_timer);
        esp_timer_start_periodic(s_idle_timer, 15 * 1000 * 1000);
    }
    ESP_LOGI(TAG, "图传已就绪 -> http://<设备IP>:81/ （内部SRAM剩余 %u 字节）",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

bool StopCamStreamServer() {
    std::lock_guard<std::mutex> lock(s_server_mutex);
    if (s_server == nullptr) {
        return true;
    }
    /* ⚠️ 顺序铁律：httpd_stop() 是靠往 ctrl 端口发消息、然后**死等**任务退出
       （httpd_main.c 里 while(hd_td.status != THREAD_STOPPED) sleep(100)）。
       而 httpd 是单任务，正在跑 /stream 的 handler 根本没法回头处理那条消息
       → 直接 httpd_stop 会把调用者（配网流程）永久卡死。
       所以先置停止位、等 handler 自己退干净，再停服务器。 */
    if (s_idle_timer != nullptr) {
        esp_timer_stop(s_idle_timer);   /* 先停看门狗，别在停服务器过程中又回调一次 */
    }
    s_stop = 1;
    /* 等 9 秒：推流循环最坏情况 5 秒（拿不到帧的自愈超时）+ send 3 秒 = 8 秒。
       原来是 6 秒，覆盖不住最坏情况 → 经常走到「放弃」分支留下僵尸。 */
    for (int i = 0; i < 180 && s_active != 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    /* ⚠️ 任务还没退就绝不能 httpd_stop —— 它是死等任务退出的，
       而本函数是被 80 口 handler 调的，卡在这里等于把整个控制页一起弄死
       （用户实测「点返回后车不动、所有接口连不上」就是这么来的）。
       2026-11-15 修正：**保留句柄**并置 s_pending_stop，下次 Start 再清理。
       以前在这里 s_server = nullptr，句柄一丢就永远 httpd_stop 不了，
       81 口被僵尸任务占死、点「重启图传」也没用，只能重启设备。 */
    if (s_active != 0) {
        ESP_LOGE(
            TAG,
            "推流任务 9 秒内没退出，保留句柄待下次 Start 清理（不 httpd_stop，避免卡死调用者）");
        s_pending_stop = 1;
        return false;
    }
    const esp_err_t err = httpd_stop(s_server);
    if (err != ESP_OK) {
        s_pending_stop = 1;
        ESP_LOGE(TAG, "图传服务器停止失败: %s", esp_err_to_name(err));
        return false;
    }
    s_server = nullptr;
    s_pending_stop = 0;
    ESP_LOGI(TAG, "图传服务器已停止");
    return true;
}

}  // namespace dafeiyu
