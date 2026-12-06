#include <Arduino.h>
#include <Preferences.h>
#include <SPI.h>
#include <WiFi.h>
#include <driver/gpio.h>
#include <driver/i2s.h>
#include <math.h>
#include <string.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include "wifi_secrets.h"

// === Verified ESP32-S3 DevKitC-1 N16R8 Pin Mapping ===
// 1. LCD ST7789 2.0" (7-pin SPI, no BLK)
static constexpr int LCD_SCK   = 12;
static constexpr int LCD_MOSI  = 11;
static constexpr int LCD_CS    = 10;
static constexpr int LCD_DC    = 9;
static constexpr int LCD_RST   = 13;

// 2. Micro INMP441 (I2S_NUM_1 RX, L/R tied to GND)
static constexpr int MIC_SCK   = 4;
static constexpr int MIC_WS    = 5;
static constexpr int MIC_SD    = 6;

// 3. Amp MAX98357A + 3W Speaker (I2S_NUM_0 TX)
static constexpr int SPK_BCLK  = 15;
static constexpr int SPK_LRC   = 16;
static constexpr int SPK_DIN   = 7;

// 4. Interaction, Safety & Battery ADC Sensors
static constexpr int PIN_TOUCH   = 17;  // TTP223B capacitive touch (HIGH = touched)
static constexpr int PIN_RADAR   = 21;  // HLK-LD2410C mmWave presence (HIGH = human present)
static constexpr int PIN_IR1     = 38;  // TCRT5000 Front (LOW = table SAFE, HIGH = CLIFF)
static constexpr int PIN_IR2     = 39;  // TCRT5000 Rear-Left
static constexpr int PIN_IR3     = 40;  // TCRT5000 Rear-Right
static constexpr int PIN_BAT_ADC = 1;   // ADC1_CH0: 2S battery via 100k/47k divider (ratio ~3.128)

// === Audio & Protocol Constants ===
static constexpr uint32_t SAMPLE_RATE     = 16000;
static constexpr size_t   MIC_FRAME_SAMPS = 640;     // 40ms @ 16kHz
static constexpr size_t   MIC_FRAME_BYTES = MIC_FRAME_SAMPS * sizeof(int16_t);
static constexpr size_t   RING_CAPACITY   = 131072;  // 128 KB PSRAM (~4.09s @ 16kHz mono)

static constexpr uint8_t MSG_AUDIO_IN   = 0x01;
static constexpr uint8_t MSG_EVENT_JSON = 0x02;
static constexpr uint8_t MSG_STATE_JSON = 0x11;
static constexpr uint8_t MSG_TTS_PCM    = 0x12;
static constexpr uint8_t MSG_TTS_END     = 0x13;
static constexpr uint8_t MSG_AUDIO_STOP  = 0x14;
static constexpr uint8_t MSG_PONG        = 0x15;
static constexpr uint8_t MSG_CONFIG_JSON = 0x16;

static constexpr size_t MAX_RX_PAYLOAD = 32768;

enum AgentState {
    STATE_IDLE = 0,
    STATE_LISTENING,
    STATE_THINKING,
    STATE_HITL_CONFIRM,
    STATE_SPEAKING,
    STATE_ALERT
};

// === RGB565 Palette ===
static constexpr uint16_t COL_BG         = 0x0000;
static constexpr uint16_t COL_CARD_DARK  = 0x18E3;
static constexpr uint16_t COL_FRAME      = 0x4208;
static constexpr uint16_t COL_EYE_CYAN   = 0x07FF;
static constexpr uint16_t COL_EYE_GREEN  = 0x2FE8;
static constexpr uint16_t COL_EYE_AMBER  = 0xFD20;
static constexpr uint16_t COL_EYE_ORANGE = 0xFA60;
static constexpr uint16_t COL_EYE_SKY    = 0x3FFF;
static constexpr uint16_t COL_EYE_RED    = 0xF986;
static constexpr uint16_t COL_GREEN      = 0x1607;
static constexpr uint16_t COL_RED        = 0xD8A4;
static constexpr uint16_t COL_ORANGE     = 0xFD20;
static constexpr uint16_t COL_WHITE      = 0xFFFF;
static constexpr uint16_t COL_TEXT_DIM   = 0xAD55;

// === Globals ===
Adafruit_ST7789 tft(&SPI, LCD_CS, LCD_DC, LCD_RST);
Preferences prefs;
WiFiClient tcpClient;

static String cfgSsid = DEFAULT_WIFI_SSID;
static String cfgPass = DEFAULT_WIFI_PASS;
static String cfgHost = DEFAULT_SERVER_HOST;
static uint16_t cfgPort = DEFAULT_SERVER_PORT;

// PSRAM Ring Buffer for MAX98357A speaker output
static uint8_t* ringBuf = nullptr;
static volatile size_t ringHead = 0;
static volatile size_t ringTail = 0;
static volatile size_t ringCount = 0;
static portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;
static volatile int spkOutputLevel = 0;
static volatile bool spkFlushRequested = false;
static volatile bool ttsEndFlag = false;
static volatile int spkVolumePct = 45;
static float batDividerRatio = 3.128f;  // (100k + 47k) / 47k

// Mic accumulation buffer (40ms mono PCM frames)
static int16_t micAccum[MIC_FRAME_SAMPS];
static size_t micAccumPos = 0;
static float hpPrevX = 0.0f;
static float hpPrevY = 0.0f;
static int micRms = 0;
static uint32_t micMuteUntilMs = 0;

// Agent & UI State
static AgentState agentState = STATE_IDLE;
static AgentState renderedState = static_cast<AgentState>(-1);
static uint32_t lastBlinkMs = 0;
static uint32_t lastAnimMs = 0;
static uint8_t animPhase = 0;
static int lastBarFill = -1;
static String lastBanner = "";

// Network State
static uint32_t lastWifiAttemptMs = 0;
static uint32_t lastTcpAttemptMs = 0;
static uint32_t lastPingMs = 0;
static uint32_t lastTelemetryMs = 0;
static bool wifiWasConnected = false;
static bool tcpWasConnected = false;

// TCP Binary RX State Machine
enum RxPhase { RX_HDR, RX_BODY };
static RxPhase rxPhase = RX_HDR;
static uint8_t rxHdr[5];
static size_t rxHdrPos = 0;
static uint8_t rxType = 0;
static uint32_t rxLen = 0;
static uint8_t* rxBody = nullptr;
static size_t rxBodyPos = 0;

// Sensor States & Touch Debounce
static bool lastTouchRaw = false;
static uint32_t lastTouchEdgeMs = 0;
static int prevRadar = -1;
static int prevIrAny = -1;
static int prevWifiStat = -1;
static int prevSrvStat = -1;
static int prevVolHud = -1;
static int prevBatHud = -99;
static int batPct = -1;
static float batVolts = 0.0f;
static float batVoltsFiltered = 0.0f;
static uint32_t lastBatSampleMs = 0;
static String serialCmdBuf = "";

// ============================================================================
// Ring Buffer Helpers (Thread-safe between Core 0 Net & Core 1 I2S Speaker)
// ============================================================================
static void initRingBuffer() {
    if (psramFound()) {
        ringBuf = static_cast<uint8_t*>(ps_malloc(RING_CAPACITY));
    }
    if (!ringBuf) {
        ringBuf = static_cast<uint8_t*>(malloc(RING_CAPACITY));
    }
    rxBody = static_cast<uint8_t*>(psramFound() ? ps_malloc(MAX_RX_PAYLOAD + 1) : malloc(MAX_RX_PAYLOAD + 1));
    Serial.printf("[MEM] RingBuffer=%s (%u bytes) | PSRAM free=%u\n",
                  ringBuf ? "OK" : "FAIL", (unsigned)RING_CAPACITY, (unsigned)ESP.getFreePsram());
}

static size_t ringWrite(const uint8_t* data, size_t len) {
    if (!ringBuf || len == 0) return 0;
    size_t written = 0;
    portENTER_CRITICAL(&ringMux);
    size_t avail = RING_CAPACITY - ringCount;
    size_t toWrite = (len < avail) ? len : avail;
    if (toWrite > 0) {
        size_t first = RING_CAPACITY - ringHead;
        if (first > toWrite) first = toWrite;
        memcpy(ringBuf + ringHead, data, first);
        if (toWrite > first) {
            memcpy(ringBuf, data + first, toWrite - first);
        }
        ringHead = (ringHead + toWrite) % RING_CAPACITY;
        ringCount += toWrite;
        written = toWrite;
    }
    portEXIT_CRITICAL(&ringMux);
    return written;
}

static size_t ringRead(uint8_t* out, size_t maxLen) {
    if (!ringBuf || maxLen == 0) return 0;
    size_t readBytes = 0;
    portENTER_CRITICAL(&ringMux);
    size_t toRead = (maxLen < ringCount) ? maxLen : ringCount;
    // Always keep even number of bytes (16-bit PCM sample alignment)
    toRead &= ~static_cast<size_t>(1);
    if (toRead > 0) {
        size_t first = RING_CAPACITY - ringTail;
        if (first > toRead) first = toRead;
        memcpy(out, ringBuf + ringTail, first);
        if (toRead > first) {
            memcpy(out + first, ringBuf, toRead - first);
        }
        ringTail = (ringTail + toRead) % RING_CAPACITY;
        ringCount -= toRead;
        readBytes = toRead;
    }
    portEXIT_CRITICAL(&ringMux);
    return readBytes;
}

static size_t getRingCountSafe() {
    portENTER_CRITICAL(&ringMux);
    size_t c = ringCount;
    portEXIT_CRITICAL(&ringMux);
    return c;
}

static float volumeToGain(int pct) {
    if (pct <= 0) return 0.0f;
    if (pct > 100) pct = 100;
    return 0.60f * powf(static_cast<float>(pct) / 100.0f, 1.35f);
}

static int16_t softLimitSample(float v) {
    const float knee = 28000.0f;
    const float headroom = 4767.0f;
    float av = fabsf(v);
    if (av > knee) {
        float excess = (av - knee) / headroom;
        float compressed = knee + headroom * tanhf(excess);
        v = (v >= 0.0f) ? compressed : -compressed;
    }
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32767.0f) v = -32767.0f;
    return static_cast<int16_t>(v);
}

static void ringClearAndZeroSpeaker() {
    portENTER_CRITICAL(&ringMux);
    ringHead = 0;
    ringTail = 0;
    ringCount = 0;
    portEXIT_CRITICAL(&ringMux);
    ttsEndFlag = false;
    spkOutputLevel = 0;
    spkFlushRequested = true;
}

static void enqueueReadyBeep(float freqHz = 880.0f, int durationMs = 55) {
    if (!ringBuf || spkVolumePct <= 0) return;
    if (getRingCountSafe() > 0) return;

    // Normalize beep in ring buffer so speakerTask volumeToGain(spkVolumePct) scales it consistently
    const float baseAmp = 0.45f;
    const int totalSamples = (SAMPLE_RATE * durationMs) / 1000;
    int16_t buf[128];
    int produced = 0;
    while (produced < totalSamples) {
        int chunk = min(128, totalSamples - produced);
        for (int i = 0; i < chunk; i++) {
            int idx = produced + i;
            float t = static_cast<float>(idx) / static_cast<float>(SAMPLE_RATE);
            float env = 1.0f;
            if (idx < 80) env = static_cast<float>(idx) / 80.0f;
            if (totalSamples - idx < 120) env = min(env, static_cast<float>(totalSamples - idx) / 120.0f);
            buf[i] = static_cast<int16_t>(sinf(2.0f * PI * freqHz * t) * 32767.0f * baseAmp * env);
        }
        ringWrite(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(chunk) * sizeof(int16_t));
        produced += chunk;
    }
    ttsEndFlag = true;
}

// ============================================================================
// Core 1 Task: Drain 16kHz Mono PCM Ring Buffer -> Stereo I2S MAX98357A
// ============================================================================
static void rampDownAndSilence(int16_t* stereoOut, size_t maxStereoFrames, int16_t& lastOutSample) {
    size_t dummy = 0;
    if (lastOutSample != 0) {
        static constexpr size_t RAMP_SAMPS = 128;  // 8ms anti-pop ramp to zero
        for (size_t i = 0; i < RAMP_SAMPS; i++) {
            float k = 1.0f - (static_cast<float>(i + 1) / static_cast<float>(RAMP_SAMPS));
            int16_t s = static_cast<int16_t>(static_cast<float>(lastOutSample) * k);
            stereoOut[2 * i] = s;
            stereoOut[2 * i + 1] = s;
        }
        i2s_write(I2S_NUM_0, stereoOut, RAMP_SAMPS * 2 * sizeof(int16_t), &dummy, 50);
        lastOutSample = 0;
    }
    memset(stereoOut, 0, maxStereoFrames * 2 * sizeof(int16_t));
    i2s_write(I2S_NUM_0, stereoOut, maxStereoFrames * 2 * sizeof(int16_t), &dummy, 50);
    i2s_write(I2S_NUM_0, stereoOut, maxStereoFrames * 2 * sizeof(int16_t), &dummy, 50);
}

static void speakerTask(void* param) {
    (void)param;
    static uint8_t monoRaw[512];     // up to 256 mono samples (16 ms)
    static int16_t stereoOut[256 * 2];
    static constexpr int FADE_IN_SAMPS = 128;
    bool wasPlaying = false;
    int fadeInPos = FADE_IN_SAMPS;
    int16_t lastOutSample = 0;

    while (true) {
        if (spkFlushRequested) {
            spkFlushRequested = false;
            spkOutputLevel = 0;
            rampDownAndSilence(stereoOut, 256, lastOutSample);
            wasPlaying = false;
            fadeInPos = FADE_IN_SAMPS;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        if (!wasPlaying) {
            size_t queued = getRingCountSafe();
            if (queued == 0 || (queued < 2048 && !ttsEndFlag)) {
                spkOutputLevel = 0;
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            fadeInPos = 0;
        }

        size_t got = ringRead(monoRaw, sizeof(monoRaw));
        if (got >= 2) {
            bool firstBurst = !wasPlaying;
            wasPlaying = true;
            size_t samples = got / 2;
            const int16_t* mono = reinterpret_cast<const int16_t*>(monoRaw);
            float gain = volumeToGain(spkVolumePct);
            uint32_t absSum = 0;
            int peak = 0;
            for (size_t i = 0; i < samples; i++) {
                float ramp = 1.0f;
                if (fadeInPos < FADE_IN_SAMPS) {
                    ramp = static_cast<float>(fadeInPos + 1) / static_cast<float>(FADE_IN_SAMPS);
                    fadeInPos++;
                }
                int16_t scaled = softLimitSample(static_cast<float>(mono[i]) * gain * ramp);
                stereoOut[2 * i] = scaled;
                stereoOut[2 * i + 1] = scaled;
                lastOutSample = scaled;
                int a = abs(scaled);
                if (a > peak) peak = a;
                absSum += static_cast<uint32_t>(a);
            }
            spkOutputLevel = static_cast<int>(absSum / samples);
            size_t bytesWritten = 0;
            esp_err_t err = i2s_write(I2S_NUM_0, stereoOut, samples * 2 * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
            if (firstBurst) {
                Serial.printf("[SPK_TASK] start burst: vol=%d%% gain=%.2f samples=%u peak=%d err=%d written=%u\n",
                              spkVolumePct, gain, static_cast<unsigned>(samples), peak,
                              static_cast<int>(err), static_cast<unsigned>(bytesWritten));
            }
        } else {
            spkOutputLevel = 0;
            if (wasPlaying) {
                rampDownAndSilence(stereoOut, 256, lastOutSample);
                wasPlaying = false;
                ttsEndFlag = false;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

// ============================================================================
// Hardware Initialization (LCD, I2S Speaker, I2S Mic, Sensors)
// ============================================================================
static void initDisplay() {
    SPI.begin(LCD_SCK, -1, LCD_MOSI, LCD_CS);
    tft.init(240, 320, SPI_MODE3);
    tft.setRotation(1);
    tft.setSPISpeed(40000000);
    tft.fillScreen(COL_BG);
    tft.setTextWrap(false);
    Serial.println("[LCD] ST7789 320x240 OK");
}

static void initSpeakerI2S() {
    i2s_config_t spkCfg = {
        .mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 6,
        .dma_buf_len = 256,
        .use_apll = false,
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0,
    };
    i2s_pin_config_t spkPins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = SPK_BCLK,
        .ws_io_num = SPK_LRC,
        .data_out_num = SPK_DIN,
        .data_in_num = I2S_PIN_NO_CHANGE,
    };
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &spkCfg, 0, nullptr);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_0, &spkPins);
    }
    Serial.printf("[SPK] %s (MAX98357A I2S_NUM_0)\n", err == ESP_OK ? "OK" : "ERROR");
}

static esp_err_t playBootTone(float freqHz, int durationMs, float volume = 0.25f) {
    const int totalSamples = (SAMPLE_RATE * durationMs) / 1000;
    int16_t buf[256 * 2];
    int produced = 0;
    esp_err_t lastErr = ESP_OK;

    while (produced < totalSamples) {
        int chunk = min(256, totalSamples - produced);
        for (int i = 0; i < chunk; i++) {
            float t = static_cast<float>(produced + i) / static_cast<float>(SAMPLE_RATE);
            float env = 1.0f;
            int idx = produced + i;
            if (idx < 160) env = static_cast<float>(idx) / 160.0f;
            if (totalSamples - idx < 240) env = min(env, static_cast<float>(totalSamples - idx) / 240.0f);
            int16_t s = static_cast<int16_t>(sinf(2.0f * PI * freqHz * t) * 32767.0f * volume * env);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        size_t written = 0;
        lastErr = i2s_write(I2S_NUM_0, buf, chunk * 2 * sizeof(int16_t), &written, portMAX_DELAY);
        produced += chunk;
    }

    memset(buf, 0, sizeof(buf));
    size_t written = 0;
    i2s_write(I2S_NUM_0, buf, sizeof(buf), &written, 50);
    return lastErr;
}

static void playBootWelcomeChime() {
    if (spkVolumePct <= 0) {
        Serial.println("[SPK_BOOT] muted (vol=0%), skipping chime");
        return;
    }
    float bootVol = min(0.15f, 0.04f + 0.25f * volumeToGain(spkVolumePct));
    esp_err_t err = playBootTone(523.25f, 120, bootVol);
    err = playBootTone(659.25f, 120, bootVol);
    err = playBootTone(783.99f, 220, bootVol);
    Serial.printf("[SPK_BOOT] chime done (vol=%d%% amp=%.2f err=%d)\n", spkVolumePct, bootVol, static_cast<int>(err));
}

static void initMicI2S() {
    i2s_config_t micCfg = {
        .mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 8,
        .dma_buf_len = 256,
        .use_apll = false,
        .tx_desc_auto_clear = false,
        .fixed_mclk = 0,
    };
    i2s_pin_config_t micPins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = MIC_SCK,
        .ws_io_num = MIC_WS,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = MIC_SD,
    };
    esp_err_t err = i2s_driver_install(I2S_NUM_1, &micCfg, 0, nullptr);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_1, &micPins);
    }
    Serial.printf("[MIC] %s (INMP441 64-BCLK stereo I2S_NUM_1)\n", err == ESP_OK ? "OK" : "ERROR");
}

static int voltageToBatPct(float v) {
    if (v >= 8.35f) return 100;
    if (v <= 6.40f) return 0;
    if (v >= 7.80f) return 75 + static_cast<int>((v - 7.80f) * (25.0f / 0.55f));
    if (v >= 7.40f) return 45 + static_cast<int>((v - 7.40f) * (30.0f / 0.40f));
    if (v >= 7.00f) return 15 + static_cast<int>((v - 7.00f) * (30.0f / 0.40f));
    return static_cast<int>((v - 6.40f) * (15.0f / 0.60f));
}

static void sampleBattery() {
    // Briefly probe with internal ~45k pulldown to detect an unconnected floating ADC pin
    gpio_pulldown_en(static_cast<gpio_num_t>(PIN_BAT_ADC));
    delayMicroseconds(300);
    uint32_t pdMv = analogReadMilliVolts(PIN_BAT_ADC);
    gpio_pulldown_dis(static_cast<gpio_num_t>(PIN_BAT_ADC));
    delayMicroseconds(300);

    if (pdMv < 500) {
        batPct = -1;
        batVolts = 0.0f;
        batVoltsFiltered = 0.0f;
        return;
    }

    uint32_t mvSum = 0;
    for (int i = 0; i < 16; i++) {
        mvSum += analogReadMilliVolts(PIN_BAT_ADC);
    }
    float avgMv = static_cast<float>(mvSum) / 16.0f;
    float rawV = (avgMv / 1000.0f) * batDividerRatio;
    if (rawV < 4.8f || rawV > 9.2f) {
        batPct = -1;
        batVolts = rawV;
        batVoltsFiltered = 0.0f;
        return;
    }
    batVoltsFiltered = (batVoltsFiltered <= 0.1f) ? rawV : (0.80f * batVoltsFiltered + 0.20f * rawV);
    batVolts = batVoltsFiltered;
    batPct = constrain(voltageToBatPct(batVoltsFiltered), 0, 100);
}

static void initSensors() {
    pinMode(PIN_TOUCH, INPUT);
    pinMode(PIN_RADAR, INPUT);
    pinMode(PIN_IR1, INPUT);
    pinMode(PIN_IR2, INPUT);
    pinMode(PIN_IR3, INPUT);
    analogReadResolution(12);
    analogSetPinAttenuation(PIN_BAT_ADC, ADC_11db);
    sampleBattery();
    Serial.printf("[SENS] Touch + Radar + 3x IR + BatADC(GPIO%d=%d%%, %.2fV)\n",
                  PIN_BAT_ADC, batPct, batVolts);
}

// ============================================================================
// ST7789 Expressive Eyes & Status Bar
// ============================================================================
static uint16_t colorForState(AgentState st) {
    switch (st) {
        case STATE_LISTENING:    return COL_EYE_GREEN;
        case STATE_THINKING:     return COL_EYE_AMBER;
        case STATE_HITL_CONFIRM: return COL_EYE_ORANGE;
        case STATE_SPEAKING:     return COL_EYE_SKY;
        case STATE_ALERT:        return COL_EYE_RED;
        default:                 return COL_EYE_CYAN;
    }
}

static const char* bannerForState(AgentState st) {
    switch (st) {
        case STATE_LISTENING:    return "DANG NGHE SEP NOI...";
        case STATE_THINKING:     return "TEO DANG SUY NGHI...";
        case STATE_HITL_CONFIRM: return "CHAM DAU / NOI 'OK' XAC NHAN";
        case STATE_SPEAKING:     return "TEO DANG TRA LOI";
        case STATE_ALERT:        return "CANH BAO / BAO THUC!";
        default:                 return "CHAM DAU DE NOI VOI TEO";
    }
}

static void drawEyesFrame(uint16_t eyeCol, bool closed, int pupilOffsetX) {
    const int leftX = 96;
    const int rightX = 224;
    const int eyeY = 72;
    const int eyeW = 76;
    const int eyeH = 74;
    const int eyeR = 20;

    tft.fillRect(36, 26, 248, 92, COL_BG);
    if (closed) {
        tft.fillRoundRect(leftX - eyeW / 2, eyeY - 4, eyeW, 8, 4, eyeCol);
        tft.fillRoundRect(rightX - eyeW / 2, eyeY - 4, eyeW, 8, 4, eyeCol);
        return;
    }

    tft.fillRoundRect(leftX - eyeW / 2, eyeY - eyeH / 2, eyeW, eyeH, eyeR, eyeCol);
    tft.fillRoundRect(rightX - eyeW / 2, eyeY - eyeH / 2, eyeW, eyeH, eyeR, eyeCol);

    tft.fillCircle(leftX - 12 + pupilOffsetX, eyeY - 14, 8, COL_WHITE);
    tft.fillCircle(leftX + 10 + pupilOffsetX, eyeY + 11, 4, COL_WHITE);
    tft.fillCircle(rightX - 12 + pupilOffsetX, eyeY - 14, 8, COL_WHITE);
    tft.fillCircle(rightX + 10 + pupilOffsetX, eyeY + 11, 4, COL_WHITE);
}

static void updateTopHud(bool force = false) {
    int volNow = spkVolumePct;
    int batNow = batPct;

    if (force || volNow != prevVolHud) {
        prevVolHud = volNow;
        tft.fillRect(8, 2, 110, 18, COL_BG);
        tft.setTextSize(1);
        tft.setTextColor(volNow == 0 ? COL_RED : COL_TEXT_DIM, COL_BG);
        tft.setCursor(10, 6);
        if (volNow == 0) {
            tft.print("VOL:MUTE");
        } else {
            tft.printf("VOL:%d%%", volNow);
        }
    }

    if (force || batNow != prevBatHud) {
        prevBatHud = batNow;
        tft.fillRect(216, 2, 98, 18, COL_BG);

        uint16_t batCol = COL_TEXT_DIM;
        if (batNow >= 40) batCol = COL_GREEN;
        else if (batNow >= 20) batCol = COL_ORANGE;
        else if (batNow >= 0) batCol = COL_RED;

        // Top-right battery icon (24x12 outline + terminal tip)
        const int bx = 236;
        const int by = 4;
        const int bw = 24;
        const int bh = 12;
        tft.drawRoundRect(bx, by, bw, bh, 2, batCol);
        tft.fillRect(bx + bw, by + 3, 2, 6, batCol);
        if (batNow > 0) {
            int fillW = max(2, ((bw - 4) * batNow) / 100);
            tft.fillRect(bx + 2, by + 2, fillW, bh - 4, batCol);
        }

        tft.setTextSize(1);
        tft.setTextColor(batNow >= 0 ? COL_WHITE : COL_TEXT_DIM, COL_BG);
        tft.setCursor(bx + bw + 5, 6);
        if (batNow >= 0) {
            tft.printf("%d%%", batNow);
        } else {
            tft.print("--%");
        }
    }
}

static void drawBanner(const char* text, uint16_t color) {
    String s(text);
    if (s == lastBanner) return;
    lastBanner = s;
    tft.fillRect(10, 152, 300, 32, COL_BG);
    tft.setTextSize(2);
    tft.setTextColor(color, COL_BG);
    int16_t x1 = 0, y1 = 0;
    uint16_t tw = 0, th = 0;
    tft.getTextBounds(s.c_str(), 0, 0, &x1, &y1, &tw, &th);
    int tx = max(8, (320 - static_cast<int>(tw)) / 2);
    tft.setCursor(tx, 160);
    tft.print(s);
}

static void drawActivityBar(int level, int maxLevel, uint16_t fillCol) {
    const int barX = 24;
    const int barY = 128;
    const int barW = 272;
    const int barH = 12;

    int clamped = constrain(level, 0, maxLevel);
    int fillW = (clamped * barW) / maxLevel;
    if (fillW == lastBarFill) return;

    tft.drawRoundRect(barX - 2, barY - 2, barW + 4, barH + 4, 4, COL_FRAME);
    if (fillW > 0) {
        tft.fillRect(barX, barY, fillW, barH, fillCol);
    }
    if (fillW < barW) {
        tft.fillRect(barX + fillW, barY, barW - fillW, barH, COL_BG);
    }
    lastBarFill = fillW;
}

static void drawBadge(int x, int y, int w, int h, const char* txt, uint16_t bg, uint16_t fg) {
    tft.fillRoundRect(x, y, w, h, 6, bg);
    tft.drawRoundRect(x, y, w, h, 6, COL_FRAME);
    tft.setTextSize(1);
    tft.setTextColor(fg, bg);
    int16_t x1 = 0, y1 = 0;
    uint16_t tw = 0, th = 0;
    tft.getTextBounds(txt, 0, 0, &x1, &y1, &tw, &th);
    tft.setCursor(x + (w - static_cast<int>(tw)) / 2, y + (h - static_cast<int>(th)) / 2);
    tft.print(txt);
}

static void updateStatusBar(bool force = false) {
    int wifiOk = (WiFi.status() == WL_CONNECTED) ? 1 : 0;
    int srvOk = tcpClient.connected() ? 1 : 0;
    int radar = (digitalRead(PIN_RADAR) == HIGH) ? 1 : 0;
    int irAny = (digitalRead(PIN_IR1) == HIGH || digitalRead(PIN_IR2) == HIGH || digitalRead(PIN_IR3) == HIGH) ? 1 : 0;

    if (!force && wifiOk == prevWifiStat && srvOk == prevSrvStat && radar == prevRadar && irAny == prevIrAny) {
        return;
    }

    if (force || wifiOk != prevWifiStat) {
        prevWifiStat = wifiOk;
        drawBadge(10, 200, 70, 30, wifiOk ? "WIFI:OK" : "WIFI:..",
                  wifiOk ? COL_GREEN : COL_ORANGE, COL_WHITE);
    }
    if (force || srvOk != prevSrvStat) {
        prevSrvStat = srvOk;
        drawBadge(86, 200, 70, 30, srvOk ? "AI:ON" : "AI:WAIT",
                  srvOk ? COL_GREEN : COL_RED, COL_WHITE);
    }
    if (force || radar != prevRadar) {
        prevRadar = radar;
        drawBadge(162, 200, 72, 30, radar ? "RDR:YES" : "RDR:NO",
                  radar ? COL_GREEN : COL_CARD_DARK, radar ? COL_WHITE : COL_TEXT_DIM);
    }
    if (force || irAny != prevIrAny) {
        prevIrAny = irAny;
        drawBadge(240, 200, 70, 30, irAny ? "IR:CLIFF" : "IR:OK",
                  irAny ? COL_RED : COL_CARD_DARK, irAny ? COL_WHITE : COL_TEXT_DIM);
    }
}

static void updateUi() {
    uint32_t now = millis();
    uint16_t eyeCol = colorForState(agentState);

    if (agentState != renderedState) {
        renderedState = agentState;
        lastBarFill = -1;
        drawEyesFrame(eyeCol, false, 0);
        drawBanner(bannerForState(agentState), eyeCol);
        lastBlinkMs = now;
        lastAnimMs = now;
    }

    if (agentState == STATE_IDLE) {
        drawActivityBar(0, 1000, COL_EYE_CYAN);
        if (now - lastBlinkMs >= 3500) {
            drawEyesFrame(eyeCol, true, 0);
            delay(85);
            drawEyesFrame(eyeCol, false, 0);
            lastBlinkMs = millis();
        }
    } else if (agentState == STATE_LISTENING) {
        drawActivityBar(micRms, 3000, COL_EYE_GREEN);
    } else if (agentState == STATE_SPEAKING) {
        drawActivityBar(spkOutputLevel, 3800, COL_EYE_SKY);
    } else if (agentState == STATE_THINKING) {
        if (now - lastAnimMs >= 420) {
            static const int offsets[4] = {-8, 0, 8, 0};
            animPhase = (animPhase + 1) & 0x03;
            drawEyesFrame(eyeCol, false, offsets[animPhase]);
            lastAnimMs = now;
        }
        drawActivityBar(350 + (animPhase * 200), 1000, COL_EYE_AMBER);
    } else if (agentState == STATE_ALERT) {
        if (now - lastAnimMs >= 350) {
            animPhase = !animPhase;
            drawEyesFrame(animPhase ? COL_EYE_RED : COL_EYE_ORANGE, false, 0);
            lastAnimMs = now;
        }
        drawActivityBar(1000, 1000, COL_EYE_RED);
    } else if (agentState == STATE_HITL_CONFIRM) {
        drawActivityBar(500, 1000, COL_EYE_ORANGE);
    }

    updateTopHud(false);
    updateStatusBar(false);
}

// ============================================================================
// Binary Framing TX / RX Helpers (Core 0 Only)
// ============================================================================
static bool sendFrame(uint8_t msgType, const uint8_t* payload, uint32_t len) {
    if (!tcpClient.connected()) return false;
    uint8_t hdr[5] = {
        msgType,
        static_cast<uint8_t>((len >> 24) & 0xFF),
        static_cast<uint8_t>((len >> 16) & 0xFF),
        static_cast<uint8_t>((len >> 8) & 0xFF),
        static_cast<uint8_t>(len & 0xFF)
    };
    if (tcpClient.write(hdr, sizeof(hdr)) != sizeof(hdr)) return false;
    if (len > 0 && payload != nullptr) {
        size_t sent = 0;
        while (sent < len) {
            size_t chunk = tcpClient.write(payload + sent, len - sent);
            if (chunk == 0) {
                delay(1);
                if (!tcpClient.connected()) return false;
            }
            sent += chunk;
        }
    }
    return true;
}

static bool sendJsonEvent(const char* json) {
    return sendFrame(MSG_EVENT_JSON, reinterpret_cast<const uint8_t*>(json), static_cast<uint32_t>(strlen(json)));
}

static void applyServerStateJson(const char* json) {
    if (strstr(json, "\"LISTENING\"")) {
        if (agentState != STATE_LISTENING) {
            micAccumPos = 0;
            enqueueReadyBeep(880.0f, 55);
            micMuteUntilMs = millis() + 260;
        }
        agentState = STATE_LISTENING;
    } else if (strstr(json, "\"THINKING\"")) {
        agentState = STATE_THINKING;
    } else if (strstr(json, "\"HITL_CONFIRM\"")) {
        agentState = STATE_HITL_CONFIRM;
    } else if (strstr(json, "\"SPEAKING\"")) {
        agentState = STATE_SPEAKING;
    } else if (strstr(json, "\"ALERT\"")) {
        agentState = STATE_ALERT;
    } else if (strstr(json, "\"IDLE\"")) {
        agentState = STATE_IDLE;
    }
}

static void saveVolumeSetting(int pct) {
    int clamped = constrain(pct, 0, 100);
    spkVolumePct = clamped;
    prefs.begin("teo_net", false);
    prefs.putInt("vol", clamped);
    prefs.end();
    Serial.printf("[CFG] Volume set to %d%%\n", clamped);
}

static void saveBatDividerSetting(float ratio) {
    if (ratio >= 1.0f && ratio <= 10.0f) {
        batDividerRatio = ratio;
        prefs.begin("teo_net", false);
        prefs.putFloat("batdiv", ratio);
        prefs.end();
        Serial.printf("[CFG] Battery divider ratio set to %.3f\n", ratio);
    }
}

static void applyConfigJson(const char* json) {
    const char* key = strstr(json, "\"volume\"");
    if (key) {
        const char* colon = strchr(key, ':');
        if (colon) {
            int val = atoi(colon + 1);
            saveVolumeSetting(val);
        }
    }
}

static void processRxFrame(uint8_t type, const uint8_t* data, uint32_t len) {
    if (type == MSG_TTS_PCM) {
        if (len > 0) {
            ttsEndFlag = false;
            ringWrite(data, len);
        }
    } else if (type == MSG_AUDIO_STOP) {
        ringClearAndZeroSpeaker();
    } else if (type == MSG_STATE_JSON) {
        if (rxBody && len <= MAX_RX_PAYLOAD) {
            rxBody[len] = '\0';
            applyServerStateJson(reinterpret_cast<const char*>(rxBody));
        }
    } else if (type == MSG_CONFIG_JSON) {
        if (rxBody && len <= MAX_RX_PAYLOAD) {
            rxBody[len] = '\0';
            applyConfigJson(reinterpret_cast<const char*>(rxBody));
        }
    } else if (type == MSG_TTS_END) {
        ttsEndFlag = true;
    } else if (type == MSG_PONG) {
        // Keepalive ack
    }
}

static void pollTcpRx() {
    while (tcpClient.connected() && tcpClient.available() > 0) {
        if (rxPhase == RX_HDR) {
            int b = tcpClient.read();
            if (b < 0) break;
            rxHdr[rxHdrPos++] = static_cast<uint8_t>(b);
            if (rxHdrPos == 5) {
                rxType = rxHdr[0];
                rxLen = (static_cast<uint32_t>(rxHdr[1]) << 24) |
                        (static_cast<uint32_t>(rxHdr[2]) << 16) |
                        (static_cast<uint32_t>(rxHdr[3]) << 8) |
                        static_cast<uint32_t>(rxHdr[4]);
                rxHdrPos = 0;
                rxBodyPos = 0;
                if (rxLen == 0) {
                    processRxFrame(rxType, nullptr, 0);
                } else if (rxLen > MAX_RX_PAYLOAD || !rxBody) {
                    Serial.printf("[NET] Oversized RX frame (%u bytes), resetting TCP\n", (unsigned)rxLen);
                    tcpClient.stop();
                    break;
                } else {
                    rxPhase = RX_BODY;
                }
            }
        } else {
            size_t need = rxLen - rxBodyPos;
            int avail = tcpClient.available();
            if (avail <= 0) break;
            size_t toRead = (static_cast<size_t>(avail) < need) ? static_cast<size_t>(avail) : need;
            int got = tcpClient.read(rxBody + rxBodyPos, toRead);
            if (got <= 0) break;
            rxBodyPos += static_cast<size_t>(got);
            if (rxBodyPos >= rxLen) {
                processRxFrame(rxType, rxBody, rxLen);
                rxPhase = RX_HDR;
                rxHdrPos = 0;
                rxBodyPos = 0;
            }
        }
    }
}

// ============================================================================
// Network Config & Provisioning (NVS Preferences + Serial Commands)
// ============================================================================
static void loadNetworkConfig() {
    prefs.begin("teo_net", false);
    String s = prefs.getString("ssid", "");
    String p = prefs.getString("pass", "");
    String h = prefs.getString("host", "");
    uint16_t prt = prefs.getUShort("port", 0);
    int savedVol = prefs.getInt("vol", 45);
    float savedDiv = prefs.getFloat("batdiv", 3.128f);
    prefs.end();

    if (s.length() > 0 && s != "YOUR_2_4GHZ_WIFI_SSID") cfgSsid = s;
    if (p.length() > 0 && p != "YOUR_WIFI_PASSWORD") cfgPass = p;
    if (h.length() > 0) cfgHost = h;
    if (prt > 0) cfgPort = prt;
    spkVolumePct = constrain(savedVol, 0, 100);
    if (savedDiv >= 1.0f && savedDiv <= 10.0f) batDividerRatio = savedDiv;
}

static void saveNetworkConfig(const String& s, const String& p, const String& h, uint16_t prt) {
    prefs.begin("teo_net", false);
    prefs.putString("ssid", s);
    prefs.putString("pass", p);
    prefs.putString("host", h);
    prefs.putUShort("port", prt);
    prefs.end();
    cfgSsid = s;
    cfgPass = p;
    cfgHost = h;
    cfgPort = prt;
}

static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        Serial.printf("[WIFI] Disconnected reason=%u\n",
                      static_cast<unsigned>(info.wifi_sta_disconnected.reason));
    } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        Serial.printf("[WIFI] Got IP: %s\n", IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str());
    }
}

static void scanWifiNetworks() {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);
    delay(100);
    int n = WiFi.scanNetworks(false, false);
    Serial.printf("[SCAN] Found %d 2.4GHz networks:\n", n);
    int limit = min(n, 12);
    for (int i = 0; i < limit; i++) {
        Serial.printf("  [%02d] '%s' | RSSI=%d dBm | Ch=%d | Auth=%d\n",
                      i + 1,
                      WiFi.SSID(i).c_str(),
                      WiFi.RSSI(i),
                      WiFi.channel(i),
                      static_cast<int>(WiFi.encryptionType(i)));
    }
    WiFi.scanDelete();
}

static void startWifiConnect() {
    if (cfgSsid.length() == 0 || cfgSsid == "YOUR_2_4GHZ_WIFI_SSID") {
        Serial.println("[WIFI] Waiting for SSID (set wifi_secrets.h or send WIFI:<ssid>|<pass>|<ip>)");
        return;
    }
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setMinSecurity(WIFI_AUTH_WPA_PSK);
    WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
    WiFi.setTxPower(WIFI_POWER_15dBm);
    Serial.printf("[WIFI] Connecting to 2.4GHz SSID '%s' (server %s:%u)...\n",
                  cfgSsid.c_str(), cfgHost.c_str(), (unsigned)cfgPort);
}

static void handleSerialLine(String line) {
    line.trim();
    if (line.length() == 0) return;

    if (line.startsWith("WIFI:")) {
        String rest = line.substring(5);
        int p1 = rest.indexOf('|');
        int p2 = (p1 >= 0) ? rest.indexOf('|', p1 + 1) : -1;
        if (p1 > 0 && p2 > p1) {
            String newSsid = rest.substring(0, p1);
            String newPass = rest.substring(p1 + 1, p2);
            String tail = rest.substring(p2 + 1);
            int p3 = tail.indexOf('|');
            String newHost = (p3 > 0) ? tail.substring(0, p3) : tail;
            uint16_t newPort = (p3 > 0) ? static_cast<uint16_t>(tail.substring(p3 + 1).toInt()) : cfgPort;
            if (newPort == 0) newPort = DEFAULT_SERVER_PORT;

            saveNetworkConfig(newSsid, newPass, newHost, newPort);
            Serial.printf("[CFG] Saved NVS Wi-Fi '%s' -> %s:%u\n",
                          cfgSsid.c_str(), cfgHost.c_str(), (unsigned)cfgPort);
            tcpClient.stop();
            WiFi.disconnect(true);
            delay(150);
            startWifiConnect();
            lastWifiAttemptMs = millis();
        } else {
            Serial.println("[CFG] Invalid format. Use: WIFI:<ssid>|<pass>|<server_ip>");
        }
    } else if (line.startsWith("VOL:") || line.startsWith("vol:")) {
        int val = line.substring(4).toInt();
        saveVolumeSetting(val);
    } else if (line.startsWith("BATDIV:") || line.startsWith("batdiv:")) {
        float ratio = line.substring(7).toFloat();
        saveBatDividerSetting(ratio);
        sampleBattery();
    } else if (line.equalsIgnoreCase("STATUS")) {
        Serial.printf("[STATUS] WiFi=%s IP=%s RSSI=%d | TCP=%s (%s:%u) | State=%d | Vol=%d%% | Bat=%d%% (%.2fV) | Ring=%u\n",
                      WiFi.status() == WL_CONNECTED ? "OK" : "WAIT",
                      WiFi.localIP().toString().c_str(),
                      WiFi.RSSI(),
                      tcpClient.connected() ? "CONNECTED" : "OFFLINE",
                      cfgHost.c_str(), (unsigned)cfgPort,
                      static_cast<int>(agentState),
                      spkVolumePct,
                      batPct,
                      batVolts,
                      (unsigned)getRingCountSafe());
    } else if (line.equalsIgnoreCase("SCAN")) {
        scanWifiNetworks();
        startWifiConnect();
        lastWifiAttemptMs = millis();
    } else if (line.equalsIgnoreCase("TOUCH")) {
        if (tcpClient.connected()) {
            sendJsonEvent("{\"event\":\"touch\",\"source\":\"serial\"}");
            Serial.println("[SENS] Simulated TOUCH sent");
        }
    }
}

static void pollSerialCommands() {
    while (Serial.available() > 0) {
        char c = static_cast<char>(Serial.read());
        if (c == '\n' || c == '\r') {
            if (serialCmdBuf.length() > 0) {
                handleSerialLine(serialCmdBuf);
                serialCmdBuf = "";
            }
        } else if (serialCmdBuf.length() < 200) {
            serialCmdBuf += c;
        }
    }
}

static void maintainConnections() {
    uint32_t now = millis();
    bool wifiOk = (WiFi.status() == WL_CONNECTED);

    if (wifiOk != wifiWasConnected) {
        wifiWasConnected = wifiOk;
        if (wifiOk) {
            Serial.printf("[WIFI] Connected! IP=%s | RSSI=%d dBm\n",
                          WiFi.localIP().toString().c_str(), WiFi.RSSI());
        } else {
            Serial.println("[WIFI] Disconnected");
            tcpClient.stop();
            tcpWasConnected = false;
            agentState = STATE_IDLE;
        }
    }

    if (!wifiOk) {
        if (now - lastWifiAttemptMs >= 15000) {
            lastWifiAttemptMs = now;
            startWifiConnect();
        }
        return;
    }

    bool tcpOk = tcpClient.connected();
    if (tcpOk != tcpWasConnected) {
        tcpWasConnected = tcpOk;
        rxPhase = RX_HDR;
        rxHdrPos = 0;
        rxBodyPos = 0;
        if (tcpOk) {
            tcpClient.setNoDelay(true);
            Serial.printf("[NET] Connected to Teo AI Server %s:%u\n", cfgHost.c_str(), (unsigned)cfgPort);
            char hello[192];
            snprintf(hello, sizeof(hello),
                     "{\"event\":\"hello\",\"device\":\"esp32s3\",\"ip\":\"%s\",\"psram\":%u}",
                     WiFi.localIP().toString().c_str(), (unsigned)ESP.getFreePsram());
            sendJsonEvent(hello);
            lastPingMs = now;
            lastTelemetryMs = now;
        } else {
            Serial.println("[NET] Server disconnected");
            ringClearAndZeroSpeaker();
            agentState = STATE_IDLE;
        }
    }

    if (!tcpOk) {
        if (now - lastTcpAttemptMs >= 2500) {
            lastTcpAttemptMs = now;
            Serial.printf("[NET] Connecting to %s:%u...\n", cfgHost.c_str(), (unsigned)cfgPort);
            if (!tcpClient.connect(cfgHost.c_str(), cfgPort, 1200)) {
                tcpClient.stop();
            }
        }
        return;
    }

    if (now - lastPingMs >= 5000) {
        lastPingMs = now;
        sendJsonEvent("{\"event\":\"ping\"}");
    }
}

// ============================================================================
// INMP441 Mic Read & Streaming + Sensors
// ============================================================================
static void pollMicAndStream() {
    if (agentState == STATE_SPEAKING) {
        micRms = 0;
        return;
    }

    bool suppressMic = (getRingCountSafe() > 0) || (static_cast<int32_t>(micMuteUntilMs - millis()) > 0);
    static int32_t rawStereo[512];  // 256 stereo frames = 16ms
    size_t bytesRead = 0;
    esp_err_t err = i2s_read(I2S_NUM_1, rawStereo, sizeof(rawStereo), &bytesRead,
                             suppressMic ? pdMS_TO_TICKS(5) : pdMS_TO_TICKS(15));
    if (suppressMic) {
        micAccumPos = 0;
        micRms = 0;
        return;
    }
    int frames = static_cast<int>(bytesRead / (2 * sizeof(int32_t)));
    if (err != ESP_OK || frames <= 0) return;

    double sumSq = 0.0;
    for (int i = 0; i < frames; i++) {
        float xL = static_cast<float>(rawStereo[2 * i] >> 16);
        float yL = xL - hpPrevX + 0.96f * hpPrevY;
        hpPrevX = xL;
        hpPrevY = yL;

        float boosted = yL * 3.0f;
        if (boosted > 32767.0f) boosted = 32767.0f;
        if (boosted < -32767.0f) boosted = -32767.0f;
        int16_t s = static_cast<int16_t>(boosted);

        sumSq += static_cast<double>(s) * static_cast<double>(s);

        if (agentState == STATE_LISTENING) {
            micAccum[micAccumPos++] = s;
            if (micAccumPos >= MIC_FRAME_SAMPS) {
                if (tcpClient.connected()) {
                    sendFrame(MSG_AUDIO_IN, reinterpret_cast<const uint8_t*>(micAccum), MIC_FRAME_BYTES);
                }
                micAccumPos = 0;
            }
        }
    }
    micRms = static_cast<int>(sqrt(sumSq / frames));
}

static void pollSensorsAndEvents() {
    uint32_t now = millis();
    bool touchNow = (digitalRead(PIN_TOUCH) == HIGH);
    if (touchNow && !lastTouchRaw && (now - lastTouchEdgeMs >= 300)) {
        lastTouchEdgeMs = now;
        Serial.println("[SENS] TTP223B Touched!");
        if (tcpClient.connected()) {
            sendJsonEvent("{\"event\":\"touch\"}");
        }
    }
    lastTouchRaw = touchNow;

    if (now - lastBatSampleMs >= 2000) {
        lastBatSampleMs = now;
        sampleBattery();
        if (tcpClient.connected()) {
            int radar = (digitalRead(PIN_RADAR) == HIGH) ? 1 : 0;
            int ir1 = (digitalRead(PIN_IR1) == HIGH) ? 1 : 0;
            int ir2 = (digitalRead(PIN_IR2) == HIGH) ? 1 : 0;
            int ir3 = (digitalRead(PIN_IR3) == HIGH) ? 1 : 0;
            char tele[192];
            snprintf(tele, sizeof(tele),
                     "{\"event\":\"telemetry\",\"radar\":%d,\"ir\":[%d,%d,%d],\"rssi\":%d,\"bat_pct\":%d,\"bat_v\":%.2f,\"vol\":%d}",
                     radar, ir1, ir2, ir3, WiFi.RSSI(), batPct, batVolts, spkVolumePct);
            sendJsonEvent(tele);
        }
    }
}

void setup() {
    Serial.begin(115200);
    delay(350);
    Serial.println("\n=== TEO ESP32-S3 LIVE AI AGENT FIRMWARE ===");
    Serial.printf("Chip: %s | Flash: %u MB | PSRAM: %u bytes\n",
                  ESP.getChipModel(),
                  static_cast<unsigned>(ESP.getFlashChipSize() / (1024 * 1024)),
                  static_cast<unsigned>(ESP.getPsramSize()));

    loadNetworkConfig();
    initRingBuffer();
    initDisplay();
    initSensors();
    initSpeakerI2S();
    initMicI2S();
    playBootWelcomeChime();

    xTaskCreatePinnedToCore(speakerTask, "teo_spk", 4096, nullptr, 3, nullptr, 1);

    updateTopHud(true);
    drawBanner("KHOI DONG KET NOI...", COL_EYE_CYAN);
    updateStatusBar(true);

    WiFi.onEvent(onWifiEvent);
    lastWifiAttemptMs = millis();
    startWifiConnect();
}

void loop() {
    pollSerialCommands();
    maintainConnections();
    pollTcpRx();
    pollMicAndStream();
    pollSensorsAndEvents();
    updateUi();
}
