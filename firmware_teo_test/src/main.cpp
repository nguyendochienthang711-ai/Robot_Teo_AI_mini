#include <Arduino.h>
#include <SPI.h>
#include <math.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <driver/i2s.h>

// === Pin Mapping (Matches CAD v10 Breadboard Wiring) ===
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

// 4. Interaction & Safety Sensors
static constexpr int PIN_TOUCH = 17;  // TTP223B capacitive touch (HIGH = touched)
static constexpr int PIN_RADAR = 21;  // HLK-LD2410C mmWave presence (HIGH = human present)
static constexpr int PIN_IR1   = 38;  // TCRT5000 Front (LOW = table SAFE, HIGH = CLIFF)
static constexpr int PIN_IR2   = 39;  // TCRT5000 Rear-Left
static constexpr int PIN_IR3   = 40;  // TCRT5000 Rear-Right

static constexpr uint32_t SAMPLE_RATE = 16000;

Adafruit_ST7789 tft(&SPI, LCD_CS, LCD_DC, LCD_RST);

static constexpr uint16_t COL_BG        = 0x0000;
static constexpr uint16_t COL_CARD_DARK = 0x18E3;
static constexpr uint16_t COL_EYE_CYAN  = 0x07FF;
static constexpr uint16_t COL_EYE_GREEN = 0x2FE8;
static constexpr uint16_t COL_ORANGE    = 0xFD20;
static constexpr uint16_t COL_GREEN     = 0x1607;
static constexpr uint16_t COL_RED       = 0xD8A4;
static constexpr uint16_t COL_WHITE     = 0xFFFF;
static constexpr uint16_t COL_TEXT_DIM  = 0xAD55;
static constexpr uint16_t COL_FRAME     = 0x4208;

static uint16_t currentEyeColor = COL_EYE_CYAN;
static bool listeningMode = false;
static unsigned long listeningUntilMs = 0;
static unsigned long lastBlinkMs = 0;
static unsigned long lastMeterMs = 0;
static unsigned long lastLogMs = 0;

static int noiseFloor = 80;
static int listenThreshold = 220;
static float hpPrevX = 0.0f;
static float hpPrevY = 0.0f;

static int prevTouch = -1;
static int prevRadar = -1;
static int prevIr1 = -1;
static int prevIr2 = -1;
static int prevIr3 = -1;

void drawEyes(uint16_t eyeColor, bool closed = false) {
    const int leftX = 95;
    const int rightX = 225;
    const int eyeY = 66;
    const int eyeW = 76;
    const int eyeH = 76;
    const int eyeR = 20;

    tft.fillRect(40, 18, 240, 96, COL_BG);

    if (closed) {
        tft.fillRoundRect(leftX - eyeW / 2, eyeY - 4, eyeW, 8, 4, eyeColor);
        tft.fillRoundRect(rightX - eyeW / 2, eyeY - 4, eyeW, 8, 4, eyeColor);
        return;
    }

    tft.fillRoundRect(leftX - eyeW / 2, eyeY - eyeH / 2, eyeW, eyeH, eyeR, eyeColor);
    tft.fillRoundRect(rightX - eyeW / 2, eyeY - eyeH / 2, eyeW, eyeH, eyeR, eyeColor);

    tft.fillCircle(leftX - 14, eyeY - 16, 8, COL_WHITE);
    tft.fillCircle(leftX + 9, eyeY + 12, 4, COL_WHITE);
    tft.fillCircle(rightX - 14, eyeY - 16, 8, COL_WHITE);
    tft.fillCircle(rightX + 9, eyeY + 12, 4, COL_WHITE);
}

void drawMicMeter(int displayLevel) {
    const int barX = 18;
    const int barY = 126;
    const int barW = 284;
    const int barH = 10;

    int maxScale = max(1200, listenThreshold * 3);
    int clamped = constrain(displayLevel, 0, maxScale);
    int fillW = (clamped * barW) / maxScale;
    int activeThr = max(80, listenThreshold - noiseFloor);

    uint16_t fillCol = COL_EYE_CYAN;
    if (displayLevel > activeThr * 2) {
        fillCol = COL_ORANGE;
    } else if (displayLevel >= activeThr) {
        fillCol = COL_EYE_GREEN;
    }

    if (fillW > 0) {
        tft.fillRect(barX, barY, fillW, barH, fillCol);
    }
    if (fillW < barW) {
        tft.fillRect(barX + fillW, barY, barW - fillW, barH, COL_BG);
    }
}

void drawCard(int x, int y, int w, int h, const char* label, uint16_t bgColor, uint16_t txtColor) {
    tft.fillRoundRect(x, y, w, h, 8, bgColor);
    tft.drawRoundRect(x, y, w, h, 8, COL_FRAME);
    tft.setTextSize(2);
    tft.setTextColor(txtColor, bgColor);
    int textLen = strlen(label);
    int tx = x + max(4, (w - textLen * 12) / 2);
    int ty = y + (h - 16) / 2;
    tft.setCursor(tx, ty);
    tft.print(label);
}

void updateSensorDashboard(bool touchActive, bool radarActive, bool ir1Cliff, bool ir2Cliff, bool ir3Cliff) {
    if ((int)touchActive != prevTouch) {
        prevTouch = (int)touchActive;
        drawCard(
            16, 146, 138, 40,
            touchActive ? "TOUCH: ON" : "TOUCH: OFF",
            touchActive ? COL_ORANGE : COL_CARD_DARK,
            touchActive ? COL_BG : COL_TEXT_DIM
        );
    }

    if ((int)radarActive != prevRadar) {
        prevRadar = (int)radarActive;
        drawCard(
            166, 146, 138, 40,
            radarActive ? "RADAR: YES" : "RADAR: NO",
            radarActive ? COL_GREEN : COL_CARD_DARK,
            radarActive ? COL_WHITE : COL_TEXT_DIM
        );
    }

    if ((int)ir1Cliff != prevIr1) {
        prevIr1 = (int)ir1Cliff;
        drawCard(
            16, 194, 90, 38,
            ir1Cliff ? "IR1:CLF" : "IR1:OK",
            ir1Cliff ? COL_RED : COL_GREEN,
            COL_WHITE
        );
    }

    if ((int)ir2Cliff != prevIr2) {
        prevIr2 = (int)ir2Cliff;
        drawCard(
            115, 194, 90, 38,
            ir2Cliff ? "IR2:CLF" : "IR2:OK",
            ir2Cliff ? COL_RED : COL_GREEN,
            COL_WHITE
        );
    }

    if ((int)ir3Cliff != prevIr3) {
        prevIr3 = (int)ir3Cliff;
        drawCard(
            214, 194, 90, 38,
            ir3Cliff ? "IR3:CLF" : "IR3:OK",
            ir3Cliff ? COL_RED : COL_GREEN,
            COL_WHITE
        );
    }
}

void initDisplay() {
    SPI.begin(LCD_SCK, -1, LCD_MOSI, LCD_CS);
    tft.init(240, 320);
    tft.setSPISpeed(40000000);
    tft.setRotation(1);
    tft.invertDisplay(true);
    tft.fillScreen(COL_BG);
    drawEyes(COL_EYE_CYAN, false);
    tft.drawRect(16, 124, 288, 14, COL_FRAME);
    drawMicMeter(0);
    Serial.println("[LCD] OK (ST7789 320x240 Dashboard initialized)");
}

void initSensors() {
    pinMode(PIN_TOUCH, INPUT);
    pinMode(PIN_RADAR, INPUT);
    pinMode(PIN_IR1, INPUT);
    pinMode(PIN_IR2, INPUT);
    pinMode(PIN_IR3, INPUT);
    Serial.println("[SENSORS] OK (GPIO 17, 21, 38, 39, 40 configured)");
}

void initSpeakerI2S() {
    i2s_config_t spk_cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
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
    i2s_pin_config_t spk_pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = SPK_BCLK,
        .ws_io_num = SPK_LRC,
        .data_out_num = SPK_DIN,
        .data_in_num = I2S_PIN_NO_CHANGE,
    };
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &spk_cfg, 0, nullptr);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_0, &spk_pins);
    }
    Serial.printf("[SPK] %s (MAX98357A I2S_NUM_0)\n", err == ESP_OK ? "OK" : "ERROR");
}

void playTone(float freqHz, int durationMs, float volume = 0.22f) {
    const int totalSamples = (SAMPLE_RATE * durationMs) / 1000;
    int16_t buf[256 * 2];
    int produced = 0;

    while (produced < totalSamples) {
        int chunk = min(256, totalSamples - produced);
        for (int i = 0; i < chunk; i++) {
            float t = (float)(produced + i) / (float)SAMPLE_RATE;
            float env = 1.0f;
            int idx = produced + i;
            if (idx < 160) env = (float)idx / 160.0f;
            if (totalSamples - idx < 240) env = min(env, (float)(totalSamples - idx) / 240.0f);
            int16_t s = (int16_t)(sinf(2.0f * PI * freqHz * t) * 32767.0f * volume * env);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        size_t written = 0;
        i2s_write(I2S_NUM_0, buf, chunk * 2 * sizeof(int16_t), &written, portMAX_DELAY);
        produced += chunk;
    }

    memset(buf, 0, sizeof(buf));
    size_t written = 0;
    i2s_write(I2S_NUM_0, buf, sizeof(buf), &written, 50);
}

void playWelcomeChime() {
    playTone(523.25f, 120);
    playTone(659.25f, 120);
    playTone(783.99f, 220);
}

void initMicI2S() {
    i2s_config_t mic_cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 6,
        .dma_buf_len = 256,
        .use_apll = false,
        .tx_desc_auto_clear = false,
        .fixed_mclk = 0,
    };
    i2s_pin_config_t mic_pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE,
        .bck_io_num = MIC_SCK,
        .ws_io_num = MIC_WS,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = MIC_SD,
    };
    esp_err_t err = i2s_driver_install(I2S_NUM_1, &mic_cfg, 0, nullptr);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_1, &mic_pins);
    }
    Serial.printf("[MIC] %s (INMP441 64-BCLK stereo I2S_NUM_1)\n", err == ESP_OK ? "OK" : "ERROR");
}

void readMicFrame(int &lRmsOut, int &rRmsOut) {
    static int32_t rawStereo[512];
    size_t bytesRead = 0;
    esp_err_t err = i2s_read(I2S_NUM_1, rawStereo, sizeof(rawStereo), &bytesRead, 50);

    int frames = bytesRead / (2 * sizeof(int32_t));
    if (err != ESP_OK || frames <= 0) {
        lRmsOut = 0;
        rRmsOut = 0;
        return;
    }

    double sumSqL = 0.0;
    double sumSqR = 0.0;
    for (int i = 0; i < frames; i++) {
        float xL = (float)(rawStereo[2 * i] >> 16);
        float xR = (float)(rawStereo[2 * i + 1] >> 16);

        float yL = xL - hpPrevX + 0.96f * hpPrevY;
        hpPrevX = xL;
        hpPrevY = yL;

        sumSqL += (double)yL * (double)yL;
        sumSqR += (double)xR * (double)xR;
    }

    lRmsOut = (int)sqrt(sumSqL / frames);
    rRmsOut = (int)sqrt(sumSqR / frames);
}

void calibrateNoiseFloor() {
    drawCard(16, 146, 288, 40, "CALIBRATING MIC...", COL_CARD_DARK, COL_EYE_CYAN);
    delay(300);

    long totalL = 0;
    int blocks = 0;
    unsigned long tStart = millis();
    while (millis() - tStart < 1200) {
        int lRms = 0, rRms = 0;
        readMicFrame(lRms, rRms);
        totalL += lRms;
        blocks++;
    }
    noiseFloor = (blocks > 0) ? (int)(totalL / blocks) : 80;
    listenThreshold = max(180, (int)(noiseFloor * 2.4f));
    tft.fillRect(16, 146, 288, 40, COL_BG);
    Serial.printf("[MIC] Calibrated: FLOOR=%d | THR=%d\n", noiseFloor, listenThreshold);
}

void setup() {
    Serial.begin(115200);
    delay(400);
    Serial.println("\n=== TEO HARDWARE DASHBOARD TEST (ESP32-S3 N16R8) ===");
    Serial.printf("Chip: %s Rev %d | Cores: %d | CPU: %d MHz\n",
                  ESP.getChipModel(), ESP.getChipRevision(), ESP.getChipCores(), ESP.getCpuFreqMHz());
    Serial.printf("Flash: %u MB | PSRAM: %u bytes\n",
                  ESP.getFlashChipSize() / (1024 * 1024), ESP.getPsramSize());

    initDisplay();
    initSensors();
    initSpeakerI2S();
    initMicI2S();
    playWelcomeChime();
    calibrateNoiseFloor();

    lastBlinkMs = millis();
    lastMeterMs = millis();
    lastLogMs = millis();
}

void loop() {
    int lRms = 0, rRms = 0;
    readMicFrame(lRms, rRms);
    int displayLevel = max(0, lRms - noiseFloor);

    bool touchActive = (digitalRead(PIN_TOUCH) == HIGH);
    bool radarActive = (digitalRead(PIN_RADAR) == HIGH);
    int ir1Raw = digitalRead(PIN_IR1);
    int ir2Raw = digitalRead(PIN_IR2);
    int ir3Raw = digitalRead(PIN_IR3);
    bool ir1Cliff = (ir1Raw == HIGH);
    bool ir2Cliff = (ir2Raw == HIGH);
    bool ir3Cliff = (ir3Raw == HIGH);

    unsigned long now = millis();
    if (now - lastMeterMs >= 50) {
        drawMicMeter(displayLevel);
        lastMeterMs = now;
    }

    updateSensorDashboard(touchActive, radarActive, ir1Cliff, ir2Cliff, ir3Cliff);

    if (lRms > listenThreshold) {
        listeningMode = true;
        listeningUntilMs = now + 900;
    } else if (listeningMode && now > listeningUntilMs) {
        listeningMode = false;
    }

    uint16_t desiredEyeColor = COL_EYE_CYAN;
    if (touchActive) {
        desiredEyeColor = COL_ORANGE;
    } else if (listeningMode) {
        desiredEyeColor = COL_EYE_GREEN;
    }

    if (desiredEyeColor != currentEyeColor) {
        currentEyeColor = desiredEyeColor;
        drawEyes(currentEyeColor, false);
    }

    if (now - lastBlinkMs > 3500) {
        drawEyes(currentEyeColor, true);
        delay(100);
        drawEyes(currentEyeColor, false);
        lastBlinkMs = millis();
    }

    if (now - lastLogMs >= 500) {
        Serial.printf(
            "[SENSORS] TOUCH=%d | RADAR=%d | IR1=%s(%d) IR2=%s(%d) IR3=%s(%d) | MIC=%d/%d\n",
            touchActive ? 1 : 0,
            radarActive ? 1 : 0,
            ir1Cliff ? "CLIFF" : "OK", ir1Raw,
            ir2Cliff ? "CLIFF" : "OK", ir2Raw,
            ir3Cliff ? "CLIFF" : "OK", ir3Raw,
            lRms,
            listenThreshold
        );
        lastLogMs = now;
    }
}
