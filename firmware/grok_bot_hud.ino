/**
 * GROK BOT // HARDWARE COMPANION HUD - ESP32-S3 Firmware (v1.0)
 *
 * 硬件平台：ESP32-S3-DevKitC-1 (N16R8, 44-Pin)
 * 核心外设：
 *   1. 1.3寸 I2C OLED 显示屏 (SH1106 128x64, SDA=GPIO8, SCL=GPIO9)
 *   2. 3位独立按键模块 (K1 APPROVE=GPIO4, K2 REJECT=GPIO5, K3 PTT/NEXT=GPIO6)
 *   3. I2S 功放喇叭模块 MAX98357 (BCLK=GPIO15, LRC=GPIO16, DIN=GPIO7)
 *   4. I2S 全向数字麦克风 (SCK=GPIO17, WS=GPIO18, SD=GPIO14)
 *
 * 依赖库（Arduino IDE 库管理器安装）：
 *   - U8g2 (by oliver)
 *   - ArduinoJson (可选，用于扩展结构化卡片)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <driver/i2s.h>
#include <math.h>

// ================= 1. Wi-Fi 与 Grok Bot 云端配置 =================
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* GROK_WEBHOOK  = "https://your-grok-bot-bridge.example.com/api/hitl";
const char* DEVICE_ID     = "esp32s3-hud-01";

// ================= 2. 硬件引脚定义 (44P 直插版) =================
// OLED (I2C)
#define PIN_OLED_SDA   8
#define PIN_OLED_SCL   9

// 3位独立按键 (低电平触发，启用内部上拉 INPUT_PULLUP)
#define PIN_BTN_APPROVE 4   // K1: 拍板放行
#define PIN_BTN_REJECT  5   // K2: 物理拦截
#define PIN_BTN_PTT     6   // K3: 语音派活 / 切换任务

// I2S 功放喇叭 (MAX98357 -> I2S_NUM_0)
#define PIN_SPK_BCLK   15
#define PIN_SPK_LRC    16
#define PIN_SPK_DIN     7

// I2S 全向麦克风 (INMP441 / 通用I2S麦 -> I2S_NUM_1)
#define PIN_MIC_SCK    17
#define PIN_MIC_WS     18
#define PIN_MIC_SD     14

// ================= 3. 音频与显示对象 =================
// 1.3寸 OLED 常见主控为 SH1106；若屏幕出现偏移2像素，可改用 U8G2_SSD1306_128X64_NONAME_F_HW_I2C
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);

#define SPK_SAMPLE_RATE 16000
#define MIC_SAMPLE_RATE 16000

// ================= 4. 本地任务队列（离线可演示，联网可同步） =================
struct HitlTask {
  const char* id;
  const char* botName;
  const char* title;
  const char* detail;
  const char* risk;
};

HitlTask taskQueue[] = {
  {"T-101", "Bot-01 供应链", "华强北12家比价完成", "ESP32-S3x50 Y890", "HIGH"},
  {"T-102", "Bot-02 固件管家", "v2.4.1 固件已编译",   "OTA刷入边缘网关?", "MED"},
  {"T-103", "Bot-03 边缘巡检", "机柜峰值温度 48.2C",   "下发PWM降频补丁?", "LOW"}
};
const int TASK_COUNT = sizeof(taskQueue) / sizeof(taskQueue[0]);
int currentTaskIdx = 0;

String statusBanner = "WAIT APPROVE";
unsigned long lastBtnTime = 0;
const unsigned long DEBOUNCE_MS = 220;

// ================= 5. I2S 初始化与提示音合成 =================
void initSpeakerI2S() {
  i2s_config_t spkConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = SPK_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 6,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = true
  };
  i2s_pin_config_t spkPins = {
    .bck_io_num = PIN_SPK_BCLK,
    .ws_io_num = PIN_SPK_LRC,
    .data_out_num = PIN_SPK_DIN,
    .data_in_num = I2S_PIN_NO_CHANGE
  };
  i2s_driver_install(I2S_NUM_0, &spkConfig, 0, NULL);
  i2s_set_pin(I2S_NUM_0, &spkPins);
  i2s_zero_dma_buffer(I2S_NUM_0);
}

void initMicI2S() {
  i2s_config_t micConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = MIC_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 4,
    .dma_buf_len = 256,
    .use_apll = false
  };
  i2s_pin_config_t micPins = {
    .bck_io_num = PIN_MIC_SCK,
    .ws_io_num = PIN_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = PIN_MIC_SD
  };
  i2s_driver_install(I2S_NUM_1, &micConfig, 0, NULL);
  i2s_set_pin(I2S_NUM_1, &micPins);
}

// 通过 I2S 功放合成正弦提示音（零音频素材依赖）
void playTone(float freqHz, int durationMs, int16_t amplitude = 3200) {
  const int totalSamples = (SPK_SAMPLE_RATE * durationMs) / 1000;
  int16_t frame[2]; // stereo frame: L, R
  size_t bytesWritten = 0;

  for (int i = 0; i < totalSamples; i++) {
    float env = 1.0f;
    if (i < 120) env = (float)i / 120.0f;
    if (i > totalSamples - 160) env = (float)(totalSamples - i) / 160.0f;
    int16_t sample = (int16_t)(sinf(2.0f * PI * freqHz * ((float)i / SPK_SAMPLE_RATE)) * amplitude * env);
    frame[0] = sample;
    frame[1] = sample;
    i2s_write(I2S_NUM_0, frame, sizeof(frame), &bytesWritten, portMAX_DELAY);
  }
  i2s_zero_dma_buffer(I2S_NUM_0);
}

void playBootChime()    { playTone(523.25f, 70); playTone(659.25f, 70); playTone(783.99f, 110); }
void playApproveChime() { playTone(587.33f, 80); playTone(880.00f, 140); }
void playRejectChime()  { playTone(311.13f, 95); playTone(220.00f, 150); }
void playPttChime()     { playTone(660.00f, 65); }

// ================= 6. OLED 画面渲染 =================
void renderHud() {
  const HitlTask& t = taskQueue[currentTaskIdx];
  u8g2.clearBuffer();
  u8g2.enableUTF8Print();

  // 顶部状态栏
  u8g2.setFont(u8g2_font_wqy12_t_gb2312);
  u8g2.setCursor(0, 12);
  u8g2.print("GROK HUD");
  u8g2.setCursor(74, 12);
  u8g2.print(WiFi.status() == WL_CONNECTED ? "WiFi:OK" : "OFFLINE");
  u8g2.drawHLine(0, 15, 128);

  // Bot 名称与风控等级
  u8g2.setCursor(0, 29);
  u8g2.print(t.botName);
  u8g2.setCursor(98, 29);
  u8g2.print(t.risk);

  // 任务标题与详情
  u8g2.setCursor(0, 43);
  u8g2.print(t.title);
  u8g2.setCursor(0, 56);
  u8g2.print(t.detail);

  u8g2.sendBuffer();
}

void renderDecisionSplash(const char* actionText, const char* subText) {
  u8g2.clearBuffer();
  u8g2.enableUTF8Print();
  u8g2.drawFrame(0, 0, 128, 64);
  u8g2.setFont(u8g2_font_wqy12_t_gb2312);
  u8g2.setCursor(14, 28);
  u8g2.print(actionText);
  u8g2.setCursor(14, 48);
  u8g2.print(subText);
  u8g2.sendBuffer();
}

// ================= 7. 云端 Webhook 通信（Grok Bot 同步） =================
void sendHitlEvent(const char* action, const char* taskId, int peakMicLevel = 0) {
  Serial.printf("[HITL] action=%s task=%s micPeak=%d\n", action, taskId, peakMicLevel);

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[NET] 离线模式：仅本地确认并记录串口日志");
    return;
  }

  HTTPClient http;
  http.begin(GROK_WEBHOOK);
  http.addHeader("Content-Type", "application/json");
  String body = String("{\"device\":\"") + DEVICE_ID +
                "\",\"task_id\":\"" + taskId +
                "\",\"action\":\"" + action +
                "\",\"mic_peak\":" + String(peakMicLevel) + "}";
  int code = http.POST(body);
  Serial.printf("[NET] Webhook POST -> HTTP %d\n", code);
  http.end();
}

// ================= 8. 麦克风采样（按住 K3 时采集语音音量/音频流） =================
int sampleMicPeak(int durationMs = 600) {
  int32_t samples[128];
  size_t bytesRead = 0;
  int peak = 0;
  unsigned long start = millis();

  while (millis() - start < (unsigned long)durationMs) {
    if (i2s_read(I2S_NUM_1, samples, sizeof(samples), &bytesRead, 20) == ESP_OK) {
      int count = bytesRead / sizeof(int32_t);
      for (int i = 0; i < count; i++) {
        int val = abs(samples[i] >> 14);
        if (val > peak) peak = val;
      }
    }
  }
  return peak;
}

// ================= 9. 初始化与主循环 =================
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== GROK BOT // HARDWARE COMPANION HUD BOOTING ===");

  pinMode(PIN_BTN_APPROVE, INPUT_PULLUP);
  pinMode(PIN_BTN_REJECT,  INPUT_PULLUP);
  pinMode(PIN_BTN_PTT,     INPUT_PULLUP);

  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  u8g2.begin();

  initSpeakerI2S();
  initMicI2S();

  renderDecisionSplash("GROK BOT HUD", "Connecting WiFi...");
  WiFi.mode(WIFI_STA);
  if (String(WIFI_SSID) != "YOUR_WIFI_SSID") {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 5000) {
      delay(200);
    }
  }

  playBootChime();
  renderHud();
  Serial.println("[READY] K1=APPROVE(GPIO4) | K2=REJECT(GPIO5) | K3=PTT/NEXT(GPIO6)");
}

void loop() {
  unsigned long now = millis();
  if (now - lastBtnTime < DEBOUNCE_MS) return;

  // K1: ✓ APPROVE 实体拍板放行
  if (digitalRead(PIN_BTN_APPROVE) == LOW) {
    lastBtnTime = now;
    playApproveChime();
    const HitlTask& t = taskQueue[currentTaskIdx];
    renderDecisionSplash("✓ APPROVED 拍板放行", t.id);
    sendHitlEvent("APPROVE", t.id);
    delay(850);
    currentTaskIdx = (currentTaskIdx + 1) % TASK_COUNT;
    renderHud();
  }
  // K2: ✕ REJECT 物理拦截
  else if (digitalRead(PIN_BTN_REJECT) == LOW) {
    lastBtnTime = now;
    playRejectChime();
    const HitlTask& t = taskQueue[currentTaskIdx];
    renderDecisionSplash("✕ REJECTED 已拦截", t.id);
    sendHitlEvent("REJECT", t.id);
    delay(850);
    currentTaskIdx = (currentTaskIdx + 1) % TASK_COUNT;
    renderHud();
  }
  // K3: 🎙️ 语音派活 / 切换下一个待审批任务
  else if (digitalRead(PIN_BTN_PTT) == LOW) {
    lastBtnTime = now;
    playPttChime();
    renderDecisionSplash("🎙️ 正在聆听语音...", "请对着麦克风说话");
    int micPeak = sampleMicPeak(800);
    if (micPeak > 300) {
      sendHitlEvent("VOICE_PTT", taskQueue[currentTaskIdx].id, micPeak);
      renderDecisionSplash("✓ 语音指令已派发", "Bot 云端执行中");
      delay(800);
    } else {
      // 短按无明显语音输入时，切换查看下一条待拍板任务
      currentTaskIdx = (currentTaskIdx + 1) % TASK_COUNT;
    }
    renderHud();
  }
}
