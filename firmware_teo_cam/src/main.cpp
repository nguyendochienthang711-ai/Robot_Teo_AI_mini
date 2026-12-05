#include <Arduino.h>
#include <WiFi.h>
#include <esp_camera.h>
#include <esp_http_server.h>
#include <soc/soc.h>
#include <soc/rtc_cntl_reg.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

// AI-Thinker ESP32-CAM Pinout
static constexpr int PWDN_GPIO_NUM  = 32;
static constexpr int RESET_GPIO_NUM = -1;
static constexpr int XCLK_GPIO_NUM  = 0;
static constexpr int SIOD_GPIO_NUM  = 26;
static constexpr int SIOC_GPIO_NUM  = 27;

static constexpr int Y9_GPIO_NUM    = 35;
static constexpr int Y8_GPIO_NUM    = 34;
static constexpr int Y7_GPIO_NUM    = 39;
static constexpr int Y6_GPIO_NUM    = 36;
static constexpr int Y5_GPIO_NUM    = 21;
static constexpr int Y4_GPIO_NUM    = 19;
static constexpr int Y3_GPIO_NUM    = 18;
static constexpr int Y2_GPIO_NUM    = 5;
static constexpr int VSYNC_GPIO_NUM = 25;
static constexpr int HREF_GPIO_NUM  = 23;
static constexpr int PCLK_GPIO_NUM  = 22;
static constexpr int FLASH_LED_PIN  = 4;

static const char* AP_SSID = "Teo-CAM-Test";
static const char* AP_PASS = "12345678";

#define PART_BOUNDARY "123456789000000000000987654321"
static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

bool camReady = false;
httpd_handle_t controlHttpd = nullptr;
httpd_handle_t streamHttpd = nullptr;

// Shared telemetry updated by MJPEG streamer and read by /stats
volatile float g_streamFps = 0.0f;
volatile uint32_t g_lastFrameBytes = 0;
volatile uint32_t g_totalFrames = 0;
volatile int g_quality = 14;
char g_resName[16] = "VGA";

static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="vi">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1.0" />
  <title>Teo ESP32-CAM High-FPS MJPEG</title>
  <style>
    :root {
      --bg: #0b1120;
      --card: #111827;
      --border: #1e293b;
      --accent: #38bdf8;
      --btn: #0284c7;
      --btn-active: #10b981;
      --warn: #f59e0b;
      --text: #f8fafc;
      --muted: #94a3b8;
    }
    * { box-sizing: border-box; }
    body {
      font-family: system-ui, -apple-system, sans-serif;
      background: var(--bg);
      color: var(--text);
      text-align: center;
      margin: 0;
      padding: 16px;
    }
    .wrap { max-width: 820px; margin: 0 auto; }
    h2 { margin: 0 0 8px; font-size: 1.35rem; }
    .stats {
      display: inline-flex;
      flex-wrap: wrap;
      gap: 12px;
      justify-content: center;
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 8px 14px;
      margin-bottom: 12px;
      font-size: 0.92rem;
      color: var(--muted);
    }
    .stats strong { color: var(--accent); }
    .viewer {
      background: #020617;
      border-radius: 12px;
      border: 2px solid var(--accent);
      overflow: hidden;
      display: inline-block;
      max-width: 100%;
    }
    img {
      display: block;
      max-width: 100%;
      height: auto;
      margin: 0 auto;
    }
    .panel {
      margin-top: 12px;
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 12px;
      padding: 12px;
    }
    .label {
      font-size: 0.82rem;
      color: var(--muted);
      margin: 6px 0 6px;
      text-transform: uppercase;
      letter-spacing: 0.04em;
    }
    .row {
      display: flex;
      justify-content: center;
      gap: 8px;
      flex-wrap: wrap;
      margin-bottom: 8px;
    }
    button, a.btn {
      padding: 9px 14px;
      border-radius: 8px;
      border: none;
      font-weight: 700;
      font-size: 0.88rem;
      cursor: pointer;
      background: var(--btn);
      color: #fff;
      text-decoration: none;
      display: inline-block;
    }
    button.active { background: var(--btn-active); }
    button.warn { background: var(--warn); color: #09090b; }
    button.ghost { background: #334155; }
  </style>
</head>
<body>
  <div class="wrap">
    <h2>Teo ESP32-CAM Live MJPEG Stream</h2>
    <div class="stats">
      <span>FPS: <strong id="fps">0.0</strong></span>
      <span>Khung hinh: <strong id="kb">0 KB</strong></span>
      <span>Do phan giai: <strong id="res">VGA</strong></span>
      <span>Chat luong: <strong id="qual">Q=14</strong></span>
    </div>

    <div class="viewer">
      <img id="stream" alt="MJPEG Live Stream" />
    </div>

    <div class="panel">
      <div class="label">Do phan giai (Resolution)</div>
      <div class="row">
        <button id="res-qvga" onclick="setRes('qvga')">QVGA (320x240)</button>
        <button id="res-hvga" onclick="setRes('hvga')">HVGA (480x320)</button>
        <button id="res-vga" class="active" onclick="setRes('vga')">VGA (640x480)</button>
        <button id="res-svga" onclick="setRes('svga')">SVGA (800x600)</button>
      </div>

      <div class="label">Chat luong JPEG (Quality)</div>
      <div class="row">
        <button id="q-18" onclick="setQual(18)">Nhanh (Q=18)</button>
        <button id="q-14" class="active" onclick="setQual(14)">Can bang (Q=14)</button>
        <button id="q-10" onclick="setQual(10)">Net (Q=10)</button>
      </div>

      <div class="label">Dieu khien nhanh</div>
      <div class="row">
        <button id="toggleBtn" class="ghost" onclick="toggleStream()">Tam dung Stream</button>
        <button class="warn" onclick="toggleFlash()">Bat / Tat Flash</button>
        <a class="btn" href="/capture" target="_blank">Mo anh chup (/capture)</a>
      </div>
    </div>
  </div>

  <script>
    const host = window.location.hostname || '192.168.4.1';
    const streamUrl = 'http://' + host + ':81/stream';
    const imgEl = document.getElementById('stream');
    let streaming = true;
    let flashOn = false;

    function startStream() {
      imgEl.src = streamUrl + '?t=' + Date.now();
      streaming = true;
      document.getElementById('toggleBtn').textContent = 'Tam dung Stream';
    }

    function stopStream() {
      imgEl.src = '';
      streaming = false;
      document.getElementById('toggleBtn').textContent = 'Tiep tuc Stream';
    }

    function toggleStream() {
      if (streaming) stopStream();
      else startStream();
    }

    function markActive(prefix, val) {
      document.querySelectorAll('button[id^="' + prefix + '"]').forEach(b => b.classList.remove('active'));
      const el = document.getElementById(prefix + val);
      if (el) el.classList.add('active');
    }

    async function setRes(r) {
      markActive('res-', r);
      await fetch('/control?res=' + encodeURIComponent(r));
      fetchStats();
    }

    async function setQual(q) {
      markActive('q-', q);
      await fetch('/control?q=' + encodeURIComponent(q));
      fetchStats();
    }

    async function toggleFlash() {
      flashOn = !flashOn;
      await fetch('/flash?on=' + (flashOn ? '1' : '0'));
    }

    async function fetchStats() {
      try {
        const res = await fetch('/stats', { cache: 'no-store' });
        if (!res.ok) return;
        const d = await res.json();
        document.getElementById('fps').textContent = Number(d.fps || 0).toFixed(1);
        document.getElementById('kb').textContent = ((d.bytes || 0) / 1024).toFixed(1) + ' KB';
        document.getElementById('res').textContent = d.res || 'VGA';
        document.getElementById('qual').textContent = 'Q=' + (d.quality ?? 14);
        if (d.res) markActive('res-', String(d.res).toLowerCase());
        if (d.quality) markActive('q-', String(d.quality));
      } catch (e) {}
    }

    startStream();
    fetchStats();
    setInterval(fetchStats, 1000);
  </script>
</body>
</html>
)rawliteral";

static esp_err_t indexHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t captureHandler(httpd_req_t* req) {
    if (!camReady) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera not initialized");
        return ESP_FAIL;
    }

    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera capture failed");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, reinterpret_cast<const char*>(fb->buf), fb->len);
    esp_camera_fb_return(fb);
    return res;
}

static esp_err_t flashHandler(httpd_req_t* req) {
    char query[64] = {0};
    char val[16] = {0};
    bool on = false;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "on", val, sizeof(val)) == ESP_OK) {
            on = (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
        }
    }

    digitalWrite(FLASH_LED_PIN, on ? HIGH : LOW);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, on ? "FLASH=ON" : "FLASH=OFF", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t controlHandler(httpd_req_t* req) {
    if (!camReady) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera not initialized");
        return ESP_FAIL;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (!s) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sensor unavailable");
        return ESP_FAIL;
    }

    char query[128] = {0};
    char resArg[16] = {0};
    char qArg[16] = {0};

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "res", resArg, sizeof(resArg)) == ESP_OK) {
            for (size_t i = 0; resArg[i]; ++i) {
                resArg[i] = static_cast<char>(tolower(static_cast<unsigned char>(resArg[i])));
            }
            framesize_t fs = FRAMESIZE_VGA;
            const char* label = "VGA";
            bool validRes = true;
            if (strcmp(resArg, "qvga") == 0) {
                fs = FRAMESIZE_QVGA;
                label = "QVGA";
            } else if (strcmp(resArg, "hvga") == 0) {
                fs = FRAMESIZE_HVGA;
                label = "HVGA";
            } else if (strcmp(resArg, "vga") == 0) {
                fs = FRAMESIZE_VGA;
                label = "VGA";
            } else if (strcmp(resArg, "svga") == 0) {
                fs = FRAMESIZE_SVGA;
                label = "SVGA";
            } else {
                validRes = false;
            }
            if (validRes && s->set_framesize(s, fs) == 0) {
                strncpy(g_resName, label, sizeof(g_resName) - 1);
                g_resName[sizeof(g_resName) - 1] = '\0';
            }
        }

        if (httpd_query_key_value(query, "q", qArg, sizeof(qArg)) == ESP_OK) {
            int q = atoi(qArg);
            if (q < 10) q = 10;
            if (q > 40) q = 40;
            if (s->set_quality(s, q) == 0) {
                g_quality = q;
            }
        }
    }

    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"res\":\"%s\",\"quality\":%d}", g_resName, g_quality);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t statsHandler(httpd_req_t* req) {
    char json[160];
    snprintf(json, sizeof(json),
             "{\"fps\":%.1f,\"bytes\":%lu,\"frames\":%lu,\"res\":\"%s\",\"quality\":%d}",
             static_cast<double>(g_streamFps),
             static_cast<unsigned long>(g_lastFrameBytes),
             static_cast<unsigned long>(g_totalFrames),
             g_resName,
             g_quality);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t streamHandler(httpd_req_t* req) {
    if (!camReady) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera not initialized");
        return ESP_FAIL;
    }

    esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
    if (res != ESP_OK) return res;

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "X-Framerate", "30");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");

    char partBuf[96];
    uint32_t winStartMs = millis();
    uint32_t lastLogMs = winStartMs;
    uint32_t winFrames = 0;
    uint8_t nullRetries = 0;

    while (true) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            if (++nullRetries <= 10) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            Serial.println("[STREAM] Camera frame capture failed");
            res = ESP_FAIL;
            break;
        }
        nullRetries = 0;

        size_t hdrLen = static_cast<size_t>(
            snprintf(partBuf, sizeof(partBuf), STREAM_PART, static_cast<unsigned>(fb->len)));

        res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, partBuf, hdrLen);
        }
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(fb->buf), fb->len);
        }

        uint32_t frameBytes = fb->len;
        esp_camera_fb_return(fb);

        if (res != ESP_OK) {
            break;
        }

        g_lastFrameBytes = frameBytes;
        g_totalFrames = g_totalFrames + 1;
        winFrames++;

        uint32_t nowMs = millis();
        uint32_t elapsedMs = nowMs - winStartMs;
        if (elapsedMs >= 1000) {
            g_streamFps = (static_cast<float>(winFrames) * 1000.0f) / static_cast<float>(elapsedMs);
            winFrames = 0;
            winStartMs = nowMs;
        }
        if (nowMs - lastLogMs >= 3000) {
            Serial.printf("[STREAM] %.1f FPS | %u bytes | %s Q=%d\n",
                          static_cast<double>(g_streamFps),
                          static_cast<unsigned>(frameBytes),
                          g_resName,
                          g_quality);
            lastLogMs = nowMs;
        }
    }

    g_streamFps = 0.0f;
    return res;
}

bool startCameraServers() {
    httpd_config_t ctrlCfg = HTTPD_DEFAULT_CONFIG();
    ctrlCfg.server_port = 80;
    ctrlCfg.ctrl_port = 32768;
    ctrlCfg.lru_purge_enable = true;
    ctrlCfg.max_uri_handlers = 8;
    ctrlCfg.stack_size = 6144;

    esp_err_t errCtrl = httpd_start(&controlHttpd, &ctrlCfg);
    if (errCtrl == ESP_OK) {
        const httpd_uri_t indexUri   = { "/",        HTTP_GET, indexHandler,   nullptr };
        const httpd_uri_t captureUri = { "/capture", HTTP_GET, captureHandler, nullptr };
        const httpd_uri_t flashUri   = { "/flash",   HTTP_GET, flashHandler,   nullptr };
        const httpd_uri_t controlUri = { "/control", HTTP_GET, controlHandler, nullptr };
        const httpd_uri_t statsUri   = { "/stats",   HTTP_GET, statsHandler,   nullptr };
        httpd_register_uri_handler(controlHttpd, &indexUri);
        httpd_register_uri_handler(controlHttpd, &captureUri);
        httpd_register_uri_handler(controlHttpd, &flashUri);
        httpd_register_uri_handler(controlHttpd, &controlUri);
        httpd_register_uri_handler(controlHttpd, &statsUri);
    } else {
        Serial.printf("[HTTP] Control server :80 failed: 0x%x\n", errCtrl);
    }

    httpd_config_t streamCfg = HTTPD_DEFAULT_CONFIG();
    streamCfg.server_port = 81;
    streamCfg.ctrl_port = 32769;
    streamCfg.lru_purge_enable = true;
    streamCfg.max_uri_handlers = 2;
    streamCfg.stack_size = 6144;
    streamCfg.core_id = 1;

    esp_err_t errStream = httpd_start(&streamHttpd, &streamCfg);
    if (errStream == ESP_OK) {
        const httpd_uri_t streamUri = { "/stream", HTTP_GET, streamHandler, nullptr };
        httpd_register_uri_handler(streamHttpd, &streamUri);
    } else {
        Serial.printf("[HTTP] Stream server :81 failed: 0x%x\n", errStream);
    }

    return (errCtrl == ESP_OK && errStream == ESP_OK);
}

bool initCamera() {
    camera_config_t config = {};
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;
    config.pin_d0       = Y2_GPIO_NUM;
    config.pin_d1       = Y3_GPIO_NUM;
    config.pin_d2       = Y4_GPIO_NUM;
    config.pin_d3       = Y5_GPIO_NUM;
    config.pin_d4       = Y6_GPIO_NUM;
    config.pin_d5       = Y7_GPIO_NUM;
    config.pin_d6       = Y8_GPIO_NUM;
    config.pin_d7       = Y9_GPIO_NUM;
    config.pin_xclk     = XCLK_GPIO_NUM;
    config.pin_pclk     = PCLK_GPIO_NUM;
    config.pin_vsync    = VSYNC_GPIO_NUM;
    config.pin_href     = HREF_GPIO_NUM;
    config.pin_sccb_sda = SIOD_GPIO_NUM;
    config.pin_sccb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn     = PWDN_GPIO_NUM;
    config.pin_reset    = RESET_GPIO_NUM;
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.grab_mode    = CAMERA_GRAB_LATEST;

    if (psramFound()) {
        config.frame_size   = FRAMESIZE_VGA;
        config.jpeg_quality = 14;
        config.fb_count     = 3;
        config.fb_location  = CAMERA_FB_IN_PSRAM;
        g_quality = 14;
        strcpy(g_resName, "VGA");
    } else {
        config.frame_size   = FRAMESIZE_CIF;
        config.jpeg_quality = 16;
        config.fb_count     = 1;
        config.fb_location  = CAMERA_FB_IN_DRAM;
        g_quality = 16;
        strcpy(g_resName, "CIF");
    }

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("[CAM] Init FAILED: 0x%x\n", err);
        return false;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        uint16_t pid = s->id.PID;
        const char* modelName = "UNKNOWN";
        if (pid == OV3660_PID) {
            modelName = "OV3660";
            s->set_vflip(s, 1);
            s->set_brightness(s, 1);
            s->set_saturation(s, -2);
        } else if (pid == OV2640_PID) {
            modelName = "OV2640";
        }
        Serial.printf("[CAM] Sensor detected: %s (PID=0x%04X)\n", modelName, pid);
    }
    return true;
}

void setup() {
    WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
    Serial.begin(115200);
    delay(400);

    pinMode(FLASH_LED_PIN, OUTPUT);
    digitalWrite(FLASH_LED_PIN, LOW);

    Serial.println("\n=== TEO ESP32-CAM HIGH-FPS MJPEG ===");
    Serial.printf("Chip: %s | Flash: %u MB | PSRAM: %s (%u bytes)\n",
                  ESP.getChipModel(),
                  ESP.getFlashChipSize() / (1024 * 1024),
                  psramFound() ? "OK" : "NONE",
                  ESP.getPsramSize());

    camReady = initCamera();
    if (camReady) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (fb) {
            bool hdrOk = (fb->len >= 2 && fb->buf[0] == 0xFF && fb->buf[1] == 0xD8);
            Serial.printf("[CAM] Capture OK! %u bytes | %ux%u | JPEG_HDR=%s\n",
                          static_cast<unsigned>(fb->len),
                          static_cast<unsigned>(fb->width),
                          static_cast<unsigned>(fb->height),
                          hdrOk ? "OK" : "BAD");
            g_lastFrameBytes = fb->len;
            esp_camera_fb_return(fb);
        } else {
            Serial.println("[CAM] Capture FAILED (fb is null)");
        }
    }

    WiFi.mode(WIFI_AP);
    WiFi.setSleep(false);
    WiFi.softAP(AP_SSID, AP_PASS, 1, 0, 4);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);

    Serial.printf("[WIFI] SoftAP '%s' (pass: %s) -> http://%s/\n",
                  AP_SSID, AP_PASS, WiFi.softAPIP().toString().c_str());

    if (startCameraServers()) {
        Serial.println("[HTTP] Control :80 & MJPEG Stream :81/stream started");
    } else {
        Serial.println("[HTTP] Server startup FAILED");
    }
}

void loop() {
    delay(1000);
}
