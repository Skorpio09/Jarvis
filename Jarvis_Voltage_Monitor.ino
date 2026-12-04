// Desk Buddy "Jarvis" - ESP32-C3 + SSD1306 OLED + INMP441 + MAX98357A + BME280 + Groq STT/LLM/Orpheus TTS
// Partition Scheme: "Huge APP (3MB No OTA/1MB SPIFFS)"
// Orpheus WAV is streamed in small blocks; no MP3 decoder or full audio buffer is used.

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_BME280.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <time.h>

// Phil Schatzmann Audio Libraries (I2S only; no local TTS engine)
#include <AudioTools.h>

// ======== CONFIGURATION: fill these three values before flashing ========


const char* WIFI_SSID = "";
const char* WIFI_PASS = "";
const char* GROQ_KEY  = "";

// Optional logic outputs from a compatible battery-management board.
// Disabled until the actual board's signal pins and polarity are confirmed.
// Enable only after a qualified person verifies a safe, calibrated ADC signal.
const int BATTERY_ADC_PIN = -1;
const float BATTERY_VOLTAGE_SCALE = 0.0f;
const float BATTERY_LOW_V = 3.50f;
const unsigned long BATTERY_CHECK_MS = 1000;
const int USB_PRESENT_PIN = -1;
const int USB_PRESENT_ACTIVE = HIGH;

const char* TZ_INFO   = "EET-2EEST,M3.5.0/3,M10.5.0/4";

// ======== GROQ AI MODELS ========
const char* API_HOST  = "api.groq.com";
const char* STT_MODEL = "whisper-large-v3-turbo";
const char* STT_LANG  = "en";
const char* LLM_MODEL = "openai/gpt-oss-20b";
const char* TTS_MODEL = "canopylabs/orpheus-v1-english";
const char* TTS_VOICE = "daniel";     // autumn, diana, hannah, austin, daniel, troy
const int TTS_SAMPLE_RATE = 24000;

// Hardware Pin Configuration (ESP32-C3)
#define SDA_PIN 10
#define SCL_PIN 8
#define BTN     9
#define I2S_BCK 4
#define I2S_WS  5
#define I2S_SD  6
#define SPK_BCK 0
#define SPK_WS  1
#define SPK_DIN 7

// Sleep / Timing Parameters
const unsigned long SLEEPY_AFTER       = 60000UL;
const unsigned long NAP_AFTER          = 180000UL;
const unsigned long FOLLOW_MS          = 15000UL;
const unsigned long EMOTION_MIN_MS     = 5000UL;
const unsigned long EMOTION_MAX_MS     = 11000UL;
const unsigned long EYES_CLOSE_MS      = 4500UL;
const unsigned long SLEEP_SCREEN_MS    = 90000UL;
const unsigned long WAKE_ANIM_MS       = 1800UL;
const unsigned long POWER_ON_ANIM_MS   = 1800UL;
const int           END_SILENCE_FRAMES = 32;

Adafruit_SSD1306 display(128, 64, &Wire, -1, 400000UL, 100000UL);
Adafruit_BME280 bme;
bool bmeReady = false;
float bmeTemperature = 0.0f;
float bmeHumidity = 0.0f;
float bmePressure = 0.0f;
unsigned long lastBMERead = 0;
const unsigned long BME_READ_INTERVAL = 10000UL;

enum Mood {
  NORMAL, HAPPY, SAD, ANGRY, SURPRISED, CONFUSED, SLEEPY, LISTEN, THINK, MUTED
};
Mood mood = NORMAL;

bool napping = false;
bool showZ = false;
int  mouthOpen = 0;
bool speaking = false;
unsigned long lastSpeechFrame = 0;
bool poweredOff = false;
bool screenOff = false;
bool timeSynced = false;
unsigned long sensorDisplayUntil = 0;
unsigned long sleepStarted = 0;
uint8_t sensorDisplayMask = 0;
int pendingPowerAction = 0;
const unsigned long SENSOR_DISPLAY_MS = 10000;

#define FRAME   256
#define RATE 16000
#define MAXSEC 3
int maxS = RATE * MAXSEC;

#define WAV_HDR 44
#define RING    8

uint8_t* rec = nullptr;
int16_t* recS = nullptr;
int16_t ring[RING][FRAME];
int ringPos = 0;
float noiseFloor = 100;
int curLevel = 0;
int loudCount = 0;

unsigned long lastActivity = 0, followUntil = 0, moodUntil = 0;
unsigned long nextBlink = 0, blinkEnd = 0, nextLook = 0;
unsigned long nextEmotion = 0;
int lookX = 0, lookY = 0;
float smoothLevel = 0;

bool micEnabled = true;
bool micDriverReady = false;
bool responseCancelled = false;
bool aiThinking = false;
const unsigned long DOUBLE_CLICK_MS = 450;
const unsigned long LONG_PRESS_MS   = 1200;

volatile bool askDone = false;
String ansText;
String heardG;
int ansCode = 0;
String promptG;
int nSamplesG = 0;

struct HttpBody {
  WiFiClientSecure* c = nullptr;
  bool chunked = false;
  long chunkLeft = 0;
  long contentLeft = -1;
  bool done = false;
  bool chunkCRLF = false;
};

// Shared I2S stream: microphone RX and speaker TX
I2SStream i2sStream;

void render(int dx, int dy, int h, Mood m, int bar, int dots);
void updatePower();
void micStop();
void freeRec();
void chargingAnimation();
void lowBatteryShutdown();
void stopServices();
bool lowBatteryPending = false;
bool usbPresent = false;
bool chargingPending = false;
unsigned long lastPowerCheck = 0;
unsigned long lastBatteryCheck = 0;
float batteryVoltage = 0.0f;
int batteryPercent = -1;
uint8_t consecutiveLow = 0;
bool batteryValid = false;
unsigned long lastIdleFrame = 0;
float eyeX = 0, eyeY = 0, eyeH = 40;
float ease(float p) { p = constrain(p, 0.0f, 1.0f); return p*p*(3.0f-2.0f*p); }
void contrast(uint8_t v) { display.ssd1306_command(SSD1306_SETCONTRAST); display.ssd1306_command(v); }
int estimateBatteryPercent(float v) {
  // Rough voltage-based indication for a conventional single-cell Li-ion.
  // Load, temperature and cell chemistry affect the actual state of charge.
  return constrain((int)roundf((v - 3.4f) * 125.0f), 0, 100);
}
void updatePower() {
  unsigned long now = millis();
  if (now - lastPowerCheck < 250) return;
  lastPowerCheck = now;
  bool plugged = USB_PRESENT_PIN >= 0 && digitalRead(USB_PRESENT_PIN) == USB_PRESENT_ACTIVE;
  if (plugged && !usbPresent) chargingPending = true;
  usbPresent = plugged;
  if (usbPresent) { consecutiveLow = 0; lowBatteryPending = false; }
  if (BATTERY_ADC_PIN < 0 || BATTERY_VOLTAGE_SCALE <= 0.0f) return;
  if (now - lastBatteryCheck < BATTERY_CHECK_MS) return;
  lastBatteryCheck = now;
  uint32_t sum = 0;
  for (int i = 0; i < 8; ++i) sum += analogReadMilliVolts(BATTERY_ADC_PIN);
  float v = (sum / 8000.0f) * BATTERY_VOLTAGE_SCALE;
  if (!isfinite(v) || v < 2.0f || v > 4.35f) {
    batteryValid = false; batteryPercent = -1; consecutiveLow = 0;
    Serial.println("[POWER] Invalid battery measurement; verify ADC signal.");
    return;
  }
  batteryVoltage = batteryValid ? batteryVoltage * 0.65f + v * 0.35f : v;
  batteryValid = true;
  batteryPercent = estimateBatteryPercent(batteryVoltage);
  if (!usbPresent && batteryVoltage <= BATTERY_LOW_V) {
    if (consecutiveLow < 3) ++consecutiveLow;
    if (consecutiveLow >= 3) lowBatteryPending = true;
  } else {
    consecutiveLow = 0;
  }
  static unsigned long lastLog = 0;
  if (now - lastLog >= 10000) {
    lastLog = now;
    Serial.printf("[POWER] %.2f V | estimated %d%%\n", batteryVoltage, batteryPercent);
  }
}
void checkThinkingButton();
void deepNap();
void enterSleep();
String normalizedCommand(String phrase);
void stopServices();
void wakeJarvis();
void sleepAnimation(bool shutdown);
void updateSleeping();
int detectPowerAction(String phrase);
uint8_t detectSensorRequest(String phrase);
void bootAnimation();
void showTextMessage(const char* title, const String& message);
void initBME280();
void updateBME280(bool forceRead = false);
String buildJarvisPrompt();

// =====================================================
//                 BME280 ENVIRONMENT SENSOR
// =====================================================

void initBME280() {
    uint8_t address = 0x76;

    bmeReady = bme.begin(address, &Wire);

    if (!bmeReady) {
        address = 0x77;
        bmeReady = bme.begin(address, &Wire);
    }

    if (!bmeReady) {
        Serial.println("[BME280] Sensor not found!");
        return;
    }

    bme.setSampling(
        Adafruit_BME280::MODE_NORMAL,
        Adafruit_BME280::SAMPLING_X1,
        Adafruit_BME280::SAMPLING_X1,
        Adafruit_BME280::SAMPLING_X1,
        Adafruit_BME280::FILTER_X4,
        Adafruit_BME280::STANDBY_MS_1000
    );

    Serial.printf("[BME280] Connected at 0x%02X\n", address);
    updateBME280(true);
}

void updateBME280(bool forceRead) {
  if (!bmeReady) return;

  unsigned long now = millis();
  if (!forceRead && now - lastBMERead < BME_READ_INTERVAL) return;
  lastBMERead = now;

  float temperature = bme.readTemperature();
  float humidity = bme.readHumidity();
  float pressure = bme.readPressure() / 100.0F;

  if (!isfinite(temperature) || !isfinite(humidity) || !isfinite(pressure)) {
    bmeReady = false;
    Serial.println("[BME280] Invalid sensor reading.");
    return;
  }

  bmeTemperature = temperature;
  bmeHumidity = humidity;
  bmePressure = pressure;

  Serial.printf("[BME280] %.1f C | %.1f %% | %.1f hPa\n",
                bmeTemperature, bmeHumidity, bmePressure);
}

// =====================================================
//               RECORDING BUFFER MANAGEMENT
// =====================================================

bool allocRec() {
  if (rec) return true;

  // Headroom left for the TLS handshake after the buffer is taken.
  // Try the comfortable value first, then squeeze.
  const size_t headrooms[] = {50000, 40000, 32000};

  for (size_t h = 0; h < sizeof(headrooms) / sizeof(headrooms[0]); h++) {
    for (int sec = MAXSEC; sec >= 1; sec--) {
      size_t needed = WAV_HDR + (size_t)RATE * sec * 2;
      if (ESP.getMaxAllocHeap() >= needed + headrooms[h]) {
        rec = (uint8_t*)malloc(needed);
        if (rec) {
          maxS = RATE * sec;
          recS = (int16_t*)(rec + WAV_HDR);
          Serial.printf("Rec buffer: %d s, free heap %u, max block %u\n",
                        sec, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
          return true;
        }
      }
    }
  }

  static unsigned long lastWarn = 0;
  if (millis() - lastWarn > 5000) {
    lastWarn = millis();
    Serial.printf("Rec buffer alloc FAILED. Free heap %u, max block %u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  }
  return false;
}

void freeRec() {
  if (rec) {
    free(rec);
    rec = nullptr;
    recS = nullptr;
  }
}

// =====================================================
//                     MICROPHONE
// =====================================================

void micInit() {
  if (micDriverReady) return;

  auto cfg = i2sStream.defaultConfig(RX_MODE);

  cfg.sample_rate = RATE;
  cfg.channels = 1;
  cfg.bits_per_sample = 32;

  cfg.pin_bck = I2S_BCK;
  cfg.pin_ws = I2S_WS;
  cfg.pin_data = I2S_SD;

  cfg.channel_format = I2SChannelSelect::Left;

  micDriverReady = i2sStream.begin(cfg);

  if (!micDriverReady) {
    Serial.println("[I2S] Microphone initialization failed!");
    return;
  }

  Serial.println("[I2S] Microphone initialized.");
}

void micStop() {
  if (!micDriverReady) return;

  i2sStream.end();
  micDriverReady = false;
}

void micStart() {
  micStop();
  micInit();
}

int readFrame(int16_t* out) {
  static int32_t raw[FRAME];
  static float dc = 0;

  size_t bytesRead = i2sStream.readBytes(
    reinterpret_cast<uint8_t*>(raw),
    sizeof(raw)
  );

  int got = bytesRead / sizeof(int32_t);
  long sum = 0;

  for (int i = 0; i < FRAME; i++) {
    int s = 0;

    if (i < got) {
      s = raw[i] >> 14;
    }

    dc += (s - dc) * 0.001f;
    s -= (int)dc;

    s = constrain(s, -32768, 32767);

    out[i] = (int16_t)s;
    sum += abs(s);
  }

  return (int)(sum / FRAME);
}

int voiceThreshold() {
    return max(800, (int)(noiseFloor * 3.5f + 250));
}

bool listenStep() {
  int16_t* f = ring[ringPos];
  int lvl = readFrame(f);
  ringPos = (ringPos + 1) % RING;
  curLevel = lvl;
  smoothLevel = smoothLevel * 0.7f + lvl * 0.3f;

  if (lvl < voiceThreshold()) {
    noiseFloor = noiseFloor * 0.98f + lvl * 0.02f;
    if (noiseFloor < 60) noiseFloor = 60;
    if (loudCount > 0) loudCount--;
  } else {
    loudCount++;
  }
  if (loudCount >= 8) { loudCount = 0; return true; }
  return false;
}

void writeWavHeader(int nSamples) {
  uint32_t dataBytes = nSamples * 2;
  uint32_t fileSize = dataBytes + 36;
  uint32_t sr = RATE, br = RATE * 2, fmtLen = 16;
  uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
  uint8_t* p = rec;
  memcpy(p, "RIFF", 4);         memcpy(p + 4, &fileSize, 4);
  memcpy(p + 8, "WAVEfmt ", 8);
  memcpy(p + 16, &fmtLen, 4);    memcpy(p + 20, &pcm, 2);
  memcpy(p + 22, &ch, 2);        memcpy(p + 24, &sr, 4);
  memcpy(p + 28, &br, 4);        memcpy(p + 32, &align, 2);
  memcpy(p + 34, &bits, 2);      memcpy(p + 36, "data", 4);
  memcpy(p + 40, &dataBytes, 4);
}

int recordRest() {
  int n = 0;
  for (int i = 0; i < RING; i++) {
    memcpy(recS + n, ring[(ringPos + i) % RING], FRAME * 2);
    n += FRAME;
  }
  int speech = 3, silent = 0;
  while (n + FRAME <= maxS) {
    int lvl = readFrame(recS + n);
    n += FRAME;
    if (lvl > voiceThreshold()) { speech++; silent = 0; } else silent++;
    int bar = constrain(lvl / 40, 0, 120);
    updatePower();
    if (lowBatteryPending) return 0;
    static unsigned long lastFrame = 0;
    if (millis() - lastFrame >= 33) {
      lastFrame = millis();
      render(0, 0, 40 + constrain(lvl / 100, 0, 8), LISTEN, bar, 0);
    }
    if (silent >= END_SILENCE_FRAMES) break;
  }
  if (speech < 6) return 0;
  return n;
}

// =====================================================
//                    DISPLAY / EYES
// =====================================================
void softDim() {
  display.ssd1306_command(SSD1306_SETCONTRAST);
  display.ssd1306_command(45);
}

// bar: -1 none, else 0..120 level bar   dots: 0 none, else animated dots
void render(int dx, int dy, int h, Mood m, int bar, int dots) {
  if (screenOff) return;
  unsigned long now = millis();
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // Muted has its own dedicated face (not shown during sleep/wake animations).
  if (!micEnabled && !aiThinking && !napping) {
    m = MUTED;
  }

  h = constrain(h, 2, 50);
  const int w = 36;
  int xs[2] = {36 + dx, 92 + dx};
  int y = 28 + dy;

  for (int i = 0; i < 2; i++) {
    int x = xs[i];
    int r = (h < 20) ? h / 2 : 10;
    int x0 = x - w / 2, y0 = y - h / 2;

    display.fillRoundRect(x0, y0, w, h, r, SSD1306_WHITE);

    if (m == HAPPY) {
      // Smile-shaped eyes.
      display.fillCircle(x, y + 24, 22, SSD1306_BLACK);
    } else if (m == SLEEPY) {
      // Heavy eyelids.
      display.fillRect(x0 - 1, y0 - 1, w + 2, h / 2 + 2, SSD1306_BLACK);
    } else if (m == SURPRISED) {
      // Pupils make the eyes look wide/open.
      display.fillCircle(x, y, 7, SSD1306_BLACK);
    }
  }

  // Emotion-specific eyebrows / mouth.
  if (m == HAPPY) {
    display.drawLine(54, 56, 64, 60, SSD1306_WHITE);
    display.drawLine(64, 60, 74, 56, SSD1306_WHITE);
  }
  else if (m == SAD) {
    display.drawLine(46, 10, 58, 14, SSD1306_WHITE);
    display.drawLine(70, 14, 82, 10, SSD1306_WHITE);
    display.drawLine(54, 56, 64, 52, SSD1306_WHITE);
    display.drawLine(64, 52, 74, 56, SSD1306_WHITE);
    display.fillCircle(50, 45, 2, SSD1306_WHITE);
    display.fillCircle(78, 45, 2, SSD1306_WHITE);
  }
  else if (m == ANGRY) {
    display.drawLine(18, 7, 52, 18, SSD1306_WHITE);
    display.drawLine(76, 18, 110, 7, SSD1306_WHITE);
    display.drawLine(54, 58, 74, 58, SSD1306_WHITE);
  }
  else if (m == SURPRISED) {
    display.drawCircle(64, 57, 5, SSD1306_WHITE);
    display.fillCircle(64, 57, 2, SSD1306_BLACK);
  }
  else if (m == CONFUSED) {
    display.drawLine(20, 13, 50, 8, SSD1306_WHITE);
    display.drawLine(78, 8, 108, 14, SSD1306_WHITE);
    display.drawLine(58, 58, 64, 55, SSD1306_WHITE);
    display.drawLine(64, 55, 70, 58, SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(61, 0);
    display.print("?");
  }
  else if (m == SLEEPY) {
    display.setTextSize(1);
    display.setCursor(100, 4);
    display.print("z Z");
  }
  else if (m == MUTED) {
    display.drawLine(48, 10, 58, 7, SSD1306_WHITE);
    display.drawLine(70, 7, 80, 10, SSD1306_WHITE);
  }

  if (bar >= 0) {
    int bw = constrain(bar, 2, 120);
    display.fillRect(64 - bw / 2, 60, bw, 3, SSD1306_WHITE);
  }

  if (dots) {
    int a = (millis() / 250) % 3;
    for (int i = 0; i < 3; i++)
      display.fillCircle(54 + i * 10, 59, (i == a) ? 3 : 1, SSD1306_WHITE);
  }

  // Dedicated muted mouth: a small X (hidden while thinking).
  if (m == MUTED) {
    display.fillRect(59, 44, 11, 11, SSD1306_BLACK);
    display.drawLine(61, 46, 68, 53, SSD1306_WHITE);
    display.drawLine(68, 46, 61, 53, SSD1306_WHITE);
  }

  if (speaking) {
    mouthOpen = 3 + (int)(fabs(sin(millis() / 85.0f)) * 5);
  }

  // Open mouth (yawn)
  if (mouthOpen > 1) {
    display.fillCircle(64, 54, mouthOpen, SSD1306_WHITE);
    display.fillCircle(64, 54, mouthOpen - 1, SSD1306_BLACK);
  }

  // Floating z's while sleeping
  if (showZ) {
    display.setTextColor(SSD1306_WHITE);
    for (int i = 0; i < 3; i++) {
      int p = (millis() / 80 + i * 14) % 42;          // position along the path
      int sz = (p < 14) ? 1 : 2;                      // z's grow as they float up
      display.setTextSize(sz);
      display.setCursor(74 + p * 4 / 5, 22 - p / 2);
      display.print(sz == 1 ? "z" : "Z");
    }
    display.setTextSize(1);
  }

  if (sensorDisplayMask && (int32_t)(sensorDisplayUntil - now) > 0 && !speaking && !aiThinking && !napping && bar < 0 && !dots) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println("ROOM SENSOR");
    display.drawFastHLine(0, 10, 128, SSD1306_WHITE);
    int y = 16;
    if (!bmeReady) {
      display.setCursor(0, y);
      display.println("Sensor unavailable");
    } else {
      if (sensorDisplayMask & 1) {
        display.setCursor(0, y);
        display.print("Temp: "); display.print(bmeTemperature, 1); display.print(" C");
        y += 14;
      }
      if (sensorDisplayMask & 2) {
        display.setCursor(0, y);
        display.print("Humidity: "); display.print(bmeHumidity, 0); display.print("%");
        y += 14;
      }
      if (sensorDisplayMask & 4) {
        display.setCursor(0, y);
        display.print("Air: "); display.print(bmePressure, 0); display.print(" hPa");
      }
    }
  } else if (!speaking && !aiThinking && (int32_t)(sensorDisplayUntil - now) <= 0) {
    sensorDisplayMask = 0;
  }

  display.display();
}

void drawThink() {
  int wob = (millis() / 300) % 2;
  render(8, -6 + wob, 30, THINK, -1, 1);
}

void bootAnimation() {
  if (screenOff) return;
  contrast(127);
  unsigned long start = millis();
  while (millis() - start < 1100) {
    float p = (millis() - start) / 1100.0f;
    display.clearDisplay(); display.setTextSize(1); display.setTextColor(SSD1306_WHITE);
    display.setCursor(34, 0); display.print("J.A.R.V.I.S");
    int r = 3 + 19 * ease(p);
    display.drawCircle(64, 32, r, SSD1306_WHITE);
    display.drawCircle(64, 32, max(1, r-4), SSD1306_WHITE);
    for (int i=0;i<8;i++) {
      float a = i*0.785398f + p*6.28318f;
      display.fillCircle(64+cosf(a)*r, 32+sinf(a)*r, 2, SSD1306_WHITE);
    }
    display.drawRoundRect(14, 58, 100, 5, 2, SSD1306_WHITE);
    display.fillRect(16, 60, (int)(96*ease(p)), 1, SSD1306_WHITE);
    display.display(); delay(8);
  }
  for (int i=0;i<=24;i++) { render(0,0,2+38*ease(i/24.0f),NORMAL,-1,0); delay(8); }
}

void chargingAnimation() {
  if (screenOff) return;
  unsigned long start = millis();
  while (millis()-start < 1250) {
    float p = (millis()-start)/1250.0f;
    display.clearDisplay(); display.setTextSize(1); display.setTextColor(SSD1306_WHITE);
    display.setCursor(22, 3); display.print("POWER CONNECTED");
    display.drawRoundRect(33, 19, 58, 30, 5, SSD1306_WHITE);
    display.fillRoundRect(92, 28, 4, 12, 1, SSD1306_WHITE);
    int w = 5 + 47*ease(p);
    display.fillRoundRect(36, 22, w, 24, 2, SSD1306_WHITE);
    display.fillTriangle(65,24,55,35,64,35,SSD1306_BLACK);
    display.fillTriangle(64,33,73,33,61,44,SSD1306_BLACK);
    display.setCursor(28, 55); display.print("EXTERNAL POWER");
    display.display(); delay(8);
  }
  render(0,0,40,HAPPY,-1,0);
}

void lowBatteryShutdown() {
  screenOff = false; display.ssd1306_command(SSD1306_DISPLAYON);
  contrast(127); sensorDisplayMask = 0;
  display.clearDisplay(); display.setTextSize(1); display.setTextColor(SSD1306_WHITE);
  display.setCursor(31, 4); display.print("LOW BATTERY");
  display.drawRoundRect(39, 19, 46, 25, 4, SSD1306_WHITE);
  display.fillRect(85, 26, 4, 11, SSD1306_WHITE);
  display.fillRect(43, 23, 5, 17, SSD1306_WHITE);
  if (batteryValid) {
    display.setCursor(16, 53); display.print(batteryVoltage, 2);
    display.print("V  ~"); display.print(batteryPercent); display.print("%");
  } else {
    display.setCursor(22, 53); display.print("Powering down");
  }
  display.display();
  micStop(); micEnabled = false; speaking = false; mouthOpen = 0;
  freeRec(); delay(650);
  for (int stage=0; stage<3; stage++) {
    if (stage == 1) { WiFi.setAutoReconnect(false); WiFi.mode(WIFI_OFF); }
    if (stage == 2 && bmeReady) bme.setSampling(Adafruit_BME280::MODE_SLEEP);
    display.clearDisplay(); display.setCursor(22, 5); display.print("SYSTEM SHUTDOWN");
    display.setCursor(10, 20); display.print("MIC / AUDIO OFF");
    display.setCursor(10, 32); display.print(stage>=1 ? "NETWORK OFF" : "NETWORK ...");
    display.setCursor(10, 44); display.print(stage>=2 ? "SENSORS OFF" : "SENSORS ...");
    display.drawRect(10, 57, 108, 5, SSD1306_WHITE);
    display.fillRect(12, 59, (stage+1)*34, 1, SSD1306_WHITE);
    display.display(); delay(220);
  }
  stopServices(); napping = true; showZ = false;
  for (int i=0;i<=30;i++) {
    float p = ease(i/30.0f);
    render(0, 4*p, max(2, (int)(40-38*p)), NORMAL,-1,0);
    contrast((uint8_t)(127*(1-p))); delay(8);
  }
  display.clearDisplay(); display.display(); display.ssd1306_command(SSD1306_DISPLAYOFF);
  screenOff = true; poweredOff = true;
  Serial.println("[POWER] Low battery deep sleep. Reset/power cycle after recharge.");
  Serial.flush();
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_deep_sleep_start();
}

void showTextMessage(const char* title, const String& message) {
  if (lowBatteryPending || screenOff) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(title);
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  int x = 0;
  int y = 15;
  for (int i = 0; i < (int)message.length() && y <= 55; i++) {
    char ch = message[i];
    if (ch == '\n' || x >= 126) {
      x = 0;
      y += 10;
      if (ch == '\n') continue;
    }
    if (y > 55) break;
    display.setCursor(x, y);
    display.write((uint8_t)ch);
    x += 6;
  }
  display.display();
  delay(2200);
  render(0, 0, 40, mood, -1, 0);
}

// =====================================================
//                    WIFI + TIME
// =====================================================
void syncTime() {
  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  struct tm t;
  timeSynced = getLocalTime(&t, 100);
}

bool ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  Serial.println("\n[WiFi] Starting connection...");

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  for (int attempt = 1; attempt <= 2; attempt++) {
    Serial.printf("[WiFi] Attempt %d\n", attempt);
    WiFi.disconnect(true, true);
    delay(500);
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);   // fixes auth failures (reason 2) on many C3 boards

    unsigned long start = millis();
    while (millis() - start < 8000) {
      updatePower(); if (lowBatteryPending) return false;
      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\n[WiFi] CONNECTED!");
        Serial.print("[WiFi] IP: ");
        Serial.println(WiFi.localIP());
        if (!timeSynced) syncTime();
        return true;
      }
      delay(250);
    }
  }

  Serial.println("\n[WiFi] CONNECTION FAILED!");
  Serial.printf("[WiFi] Final status: %d\n", WiFi.status());
  return false;
}

// =====================================================
//                GROQ PARSING & API HELPERS
// =====================================================
String jsonEscape(const String& input);

String parseJsonStr(const String& resp, const char* key) {
  int p = resp.indexOf(key);
  if (p < 0) return "";
  p += strlen(key);
  while (p < (int)resp.length() && (resp[p] == ' ' || resp[p] == '\n' || resp[p] == '\r' || resp[p] == '\t')) p++;
  if (p >= (int)resp.length() || resp[p] != '"') return "";
  p++;
  String out = "";
  for (int i = p; i < (int)resp.length(); i++) {
    char c = resp[i];
    if (c == '"') break;
    if (c == '\\' && i + 1 < (int)resp.length()) {
      char n = resp[++i];
      if (n == 'n' || n == 't') out += ' ';
      else if (n == '"') out += '"';
      else if (n == '\\') out += '\\';
      continue;
    }
    if ((uint8_t)c >= 128) continue;
    out += c;
  }
  out.trim();
  return out;
}

String jsonEscape(const String& input) {
  String out;
  out.reserve(input.length() + 16);
       for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (c == '\n' || c == '\r') out += ' ';
    else if ((uint8_t)c >= 32) out += c;
  }
  return out;
}

void animateNetworkWait() {
  static unsigned long lastFrame = 0;
  if (aiThinking && millis() - lastFrame >= 120) {
    lastFrame = millis();
    drawThink();
  }
}

static bool writeAll(WiFiClientSecure& c, const uint8_t* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    updatePower(); if (lowBatteryPending) return false;
    animateNetworkWait();
    if (!c.connected() && !c.available()) return false;
    size_t left = len - sent;
    if (left > 1024) left = 1024;
    size_t n = c.write(data + sent, left);
    if (n > 0) sent += n;
    else delay(2);
  }
  return true;
}

static bool writeAll(WiFiClientSecure& c, const String& s) {
  return writeAll(c, (const uint8_t*)s.c_str(), s.length());
}

static bool readLine(WiFiClientSecure& c, String& line, unsigned long timeoutMs) {
  line = "";
  unsigned long t0 = millis();
  while (millis() - t0 < timeoutMs) {
    updatePower(); if (lowBatteryPending) return false;
    animateNetworkWait();
    if (c.available()) {
      char ch = (char)c.read();
      if (ch == '\n') return true;
      if (ch != '\r') line += ch;
      t0 = millis();
    } else {
      if (!c.connected()) return false;
      delay(1);
    }
  }
  return false;
}

int readHeaders(WiFiClientSecure& c, HttpBody& hb) {
  hb.c = &c;
  hb.chunked = false;
  hb.chunkLeft = 0;
  hb.contentLeft = -1;
  hb.done = false;
  hb.chunkCRLF = false;

  String line;
  if (!readLine(c, line, 30000) || !line.startsWith("HTTP/")) return 0;
  int code = line.substring(9, 12).toInt();
  while (readLine(c, line, 10000)) {
    if (line.length() == 0) return code;
    String lower = line;
    lower.toLowerCase();
    if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0)
      hb.chunked = true;
    if (lower.startsWith("content-length:"))
      hb.contentLeft = lower.substring(15).toInt();
  }
  return 0;
}

bool readRawByte(WiFiClientSecure& c, uint8_t& value, unsigned long timeoutMs = 30000) {
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    updatePower(); if (lowBatteryPending) return false;
    if (c.available()) {
      int v = c.read();
      if (v >= 0) { value = (uint8_t)v; return true; }
    }
    if (!c.connected() && !c.available()) return false;
    delay(1);
  }
  return false;
}

bool readBodyByte(HttpBody& hb, uint8_t& value) {
  if (hb.done || !hb.c) return false;

  if (hb.chunked) {
    if (hb.chunkLeft == 0) {
      if (hb.chunkCRLF) {
        uint8_t a, b;
        if (!readRawByte(*hb.c, a) || !readRawByte(*hb.c, b)) {
          hb.done = true; return false;
        }
        hb.chunkCRLF = false;
      }
      String sizeLine;
      if (!readLine(*hb.c, sizeLine, 30000)) {
        hb.done = true; return false;
      }
      int semicolon = sizeLine.indexOf(';');
      if (semicolon >= 0) sizeLine = sizeLine.substring(0, semicolon);
      sizeLine.trim();
      hb.chunkLeft = strtoul(sizeLine.c_str(), nullptr, 16);
      if (hb.chunkLeft == 0) {
        while (readLine(*hb.c, sizeLine, 3000) && sizeLine.length() != 0) {}
        hb.done = true;
        return false;
      }
    }
    if (!readRawByte(*hb.c, value)) { hb.done = true; return false; }
    hb.chunkLeft--;
    if (hb.chunkLeft == 0) hb.chunkCRLF = true;
    return true;
  }

  if (hb.contentLeft == 0) {
    hb.done = true;
    return false;
  }
  if (!readRawByte(*hb.c, value)) {
    hb.done = true;
    return false;
  }
  if (hb.contentLeft > 0) hb.contentLeft--;
  return true;
}

bool readRawBlock(WiFiClientSecure& c, uint8_t* dst, size_t count) {
  size_t received = 0;
  unsigned long started = millis();

  while (received < count && millis() - started < 30000UL) {
    updatePower(); if (lowBatteryPending) return false;
    int availableBytes = c.available();
    if (availableBytes > 0) {
      size_t take = (size_t)availableBytes;
      if (take > count - received) take = count - received;
      int got = c.read(dst + received, take);
      if (got > 0) {
        received += (size_t)got;
        started = millis();
      }
    } else {
      if (!c.connected()) return false;
      delay(1);
    }
  }

  return received == count;
}

bool readBodyBlock(HttpBody& hb, uint8_t* dst, size_t count) {
  size_t received = 0;

  while (received < count) {
    if (hb.done || !hb.c) return false;

    if (!hb.chunked) {
      if (hb.contentLeft == 0) {
        hb.done = true;
        return false;
      }

      size_t take = count - received;
      if (hb.contentLeft > 0 && (long)take > hb.contentLeft)
        take = (size_t)hb.contentLeft;

      if (!readRawBlock(*hb.c, dst + received, take)) {
        hb.done = true;
        return false;
      }
      if (hb.contentLeft > 0) hb.contentLeft -= (long)take;
      received += take;
      continue;
    }

    if (hb.chunkLeft == 0) {
      if (hb.chunkCRLF) {
        uint8_t crlf[2];
        if (!readRawBlock(*hb.c, crlf, 2)) {
          hb.done = true;
          return false;
        }
        hb.chunkCRLF = false;
      }

      String sizeLine;
      if (!readLine(*hb.c, sizeLine, 30000)) {
        hb.done = true;
        return false;
      }
      int semicolon = sizeLine.indexOf(';');
      if (semicolon >= 0) sizeLine = sizeLine.substring(0, semicolon);
      sizeLine.trim();
      hb.chunkLeft = strtoul(sizeLine.c_str(), nullptr, 16);

      if (hb.chunkLeft == 0) {
        while (readLine(*hb.c, sizeLine, 3000) && sizeLine.length() != 0) {}
        hb.done = true;
        return received == count;
      }
    }

    size_t take = count - received;
    if ((long)take > hb.chunkLeft) take = (size_t)hb.chunkLeft;
    if (!readRawBlock(*hb.c, dst + received, take)) {
      hb.done = true;
      return false;
    }

    received += take;
    hb.chunkLeft -= (long)take;
    if (hb.chunkLeft == 0) hb.chunkCRLF = true;
  }

  return true;
}

bool readBodyExact(HttpBody& hb, uint8_t* dst, size_t count) {
  return readBodyBlock(hb, dst, count);
}

String bodyToString(HttpBody& hb, size_t maxLen) {
  String result;
  result.reserve(maxLen);
  uint8_t ch;
  while (result.length() < maxLen && readBodyByte(hb, ch))
    result += (char)ch;
  return result;
}

bool connectApi(WiFiClientSecure& c) {
  c.setInsecure();
  c.setTimeout(20);
  c.setHandshakeTimeout(30);

  Serial.printf("Groq connect: WiFi=%d, free heap=%u, largest block=%u\n",
                (int)WiFi.status(), (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap());

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Groq connect skipped: Wi-Fi is not connected");
    return false;
  }

  if (!c.connect(API_HOST, 443)) {
    Serial.printf("Groq TLS connect FAILED. Free heap %u, largest block %u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    return false;
  }
  Serial.println("Groq TLS connected!");
  return true;
}

int doTranscribe() {
  heardG = "";
  WiFiClientSecure c;
  if (!connectApi(c)) return -1;

  writeWavHeader(nSamplesG);
  size_t total = WAV_HDR + (size_t)nSamplesG * 2;

  const String B = "----JarvisFormBoundary7MA4YWxk";
  auto field = [&](const char* name, const char* value) {
    return String("--") + B + "\r\nContent-Disposition: form-data; name=\"" + name + "\"\r\n\r\n" + value + "\r\n";
  };
  String pre = field("model", STT_MODEL) + field("response_format", "json") + field("temperature", "0");
  if (STT_LANG[0]) pre += field("language", STT_LANG);
  pre += String("--") + B +
         "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
         "Content-Type: audio/wav\r\n\r\n";
  String post = String("\r\n--") + B + "--\r\n";
  size_t contentLen = pre.length() + total + post.length();

  String headers = String("POST /openai/v1/audio/transcriptions HTTP/1.1\r\n") +
                   "Host: api.groq.com\r\n" +
                   "Authorization: Bearer " + GROQ_KEY + "\r\n" +
                   "Content-Type: multipart/form-data; boundary=" + B + "\r\n" +
                   "Content-Length: " + String(contentLen) + "\r\n" +
                   "Connection: close\r\n\r\n";

  if (!(writeAll(c, headers) && writeAll(c, pre) && writeAll(c, rec, total) && writeAll(c, post))) {
    c.stop();
    return -2;
  }

  HttpBody hb;
  int code = readHeaders(c, hb);
  String body = bodyToString(hb, 4000);
  c.stop();

  if (code == 200) {
    heardG = parseJsonStr(body, "\"text\":");
    Serial.printf("Groq STT: %s\n", heardG.c_str());
  } else {
    Serial.printf("Groq STT Error: HTTP %d, Body: %s\n", code, body.c_str());
  }
  return code;
}

int doChat(const String& userText) {
  ansText = "";
  WiFiClientSecure c;
  if (!connectApi(c)) return -1;

  String body = String("{\"model\":\"") + LLM_MODEL +
                "\",\"messages\":[{\"role\":\"system\",\"content\":\"" + jsonEscape(promptG) +
                "\"},{\"role\":\"user\",\"content\":\"" + jsonEscape(userText) +
                "\"}],\"max_tokens\":400,\"temperature\":0.7,\"reasoning_effort\":\"low\"}";

  String headers = String("POST /openai/v1/chat/completions HTTP/1.1\r\n") +
                   "Host: api.groq.com\r\n" +
                   "Authorization: Bearer " + GROQ_KEY + "\r\n" +
                   "Content-Type: application/json\r\n" +
                   "Content-Length: " + String(body.length()) + "\r\n" +
                   "Connection: close\r\n\r\n";

  if (!(writeAll(c, headers) && writeAll(c, body))) {
    c.stop();
    return -2;
  }

  HttpBody hb;
  int code = readHeaders(c, hb);
  String resp = bodyToString(hb, 6000);
  c.stop();

  if (code == 200) {
    ansText = parseJsonStr(resp, "\"content\":");
    Serial.printf("Groq Chat: %s\n", ansText.c_str());
  } else {
    Serial.printf("Groq Chat Error: HTTP %d, Body: %s\n", code, resp.c_str());
  }
  return code;
}

// Inline processing directly in loop context to save 8KB - 16KB FreeRTOS task stack RAM
void askAI(const String& prompt, int nSamples) {
  promptG = prompt;
  nSamplesG = nSamples;
  aiThinking = true;
  drawThink();

  Serial.printf("\n[AI] Starting Transcribe. Free Heap: %u, Max Block: %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  ansText = "";
  micStop();

  ansCode = doTranscribe();

  freeRec();
  if (lowBatteryPending) lowBatteryShutdown();
  Serial.printf("[AI] STT ansCode: %d, Heard: '%s'\n", ansCode, heardG.c_str());

  heardG.trim();
  pendingPowerAction = 0;
  if (ansCode == 200) {
    pendingPowerAction = detectPowerAction(heardG);
    if (pendingPowerAction) {
      aiThinking = false;
      return;
    }
    sensorDisplayMask = detectSensorRequest(heardG);
    if (sensorDisplayMask) {
      updateBME280(true);
      sensorDisplayUntil = millis() + SENSOR_DISPLAY_MS;
    }
  }
  if (ansCode == 200 && heardG.length() >= 3) {
    drawThink();
    Serial.printf("[AI] Requesting Chat Completion...\n");
    ansCode = doChat(heardG);
    if (lowBatteryPending) lowBatteryShutdown();
    Serial.printf("[AI] LLM ansCode: %d, Response: '%s'\n", ansCode, ansText.c_str());
  } else {
    Serial.println("[AI] STT yielded no actionable text or failed.");
  }

  aiThinking = false;

  if (micEnabled) {
      micInit();
  }
}

// =====================================================
//              GROQ ORPHEUS WAV STREAMING TTS
// =====================================================

static uint32_t readLE32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool readWavDataHeader(HttpBody& hb, uint32_t& dataBytes,
                       uint32_t& sampleRate, uint16_t& channels,
                       uint16_t& bitsPerSample) {
  uint8_t head[12];
  if (!readBodyExact(hb, head, 12)) return false;
  if (memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "WAVE", 4) != 0)
    return false;

  bool gotFormat = false;
  while (!hb.done) {
    uint8_t chunk[8];
    if (!readBodyExact(hb, chunk, 8)) return false;
    uint32_t chunkSize = readLE32(chunk + 4);

    if (memcmp(chunk, "fmt ", 4) == 0) {
      if (chunkSize < 16 || chunkSize > 128) return false;
      uint8_t fmt[128];
      if (!readBodyExact(hb, fmt, chunkSize)) return false;
      uint16_t format = (uint16_t)fmt[0] | ((uint16_t)fmt[1] << 8);
      channels = (uint16_t)fmt[2] | ((uint16_t)fmt[3] << 8);
      sampleRate = readLE32(fmt + 4);
      bitsPerSample = (uint16_t)fmt[14] | ((uint16_t)fmt[15] << 8);
      if (format != 1) return false; // PCM only
      gotFormat = true;
      if (chunkSize & 1) {
        uint8_t pad;
        if (!readBodyExact(hb, &pad, 1)) return false;
      }
    } else if (memcmp(chunk, "data", 4) == 0) {
      dataBytes = chunkSize;
      return gotFormat;
    } else {
      // Skip unknown RIFF chunks without allocating a buffer.
      uint8_t discard[32];
      uint32_t left = chunkSize;
      while (left > 0) {
        size_t take = left > sizeof(discard) ? sizeof(discard) : left;
        if (!readBodyExact(hb, discard, take)) return false;
        left -= take;
      }
      if (chunkSize & 1) {
        uint8_t pad;
        if (!readBodyExact(hb, &pad, 1)) return false;
      }
    }
  }
  return false;
}

bool speakAnswer(const String& textIn) {
  if (textIn.length() == 0) return false;

  if (WiFi.status() != WL_CONNECTED && !ensureWiFi()) {
    showTextMessage("JARVIS - OFFLINE", textIn);
    return false;
  }

  String ttsText = textIn;
  if (mood == HAPPY) ttsText = "[cheerful] " + ttsText;
  else if (mood == SAD) ttsText = "[warm] " + ttsText;
  else if (mood == SURPRISED) ttsText = "[excited] " + ttsText;
  else if (mood == ANGRY) ttsText = "[authoritatively] " + ttsText;
  if (ttsText.length() > 195) ttsText = ttsText.substring(0, 192) + "...";

  micStop();
  freeRec();

  WiFiClientSecure c;
  if (!connectApi(c)) {
    showTextMessage("TTS CONNECTION", textIn);
    allocRec();
    if (micEnabled) micInit();
    return false;
  }

  String json = String("{\"model\":\"") + TTS_MODEL +
                "\",\"input\":\"" + jsonEscape(ttsText) +
                "\",\"voice\":\"" + TTS_VOICE +
                "\",\"response_format\":\"wav\",\"sample_rate\":" +
                String(TTS_SAMPLE_RATE) + "}";

  String headers = String("POST /openai/v1/audio/speech HTTP/1.1\r\n") +
                   "Host: api.groq.com\r\n" +
                   "Authorization: Bearer " + GROQ_KEY + "\r\n" +
                   "Content-Type: application/json\r\n" +
                   "Content-Length: " + String(json.length()) + "\r\n" +
                   "Connection: close\r\n\r\n";

  if (!(writeAll(c, headers) && writeAll(c, json))) {
    c.stop();
    showTextMessage("TTS SEND FAILED", textIn);
    allocRec();
    if (micEnabled) micInit();
    return false;
  }

  HttpBody hb;
  int code = readHeaders(c, hb);
  if (code != 200) {
    String errorBody = bodyToString(hb, 350);
    Serial.printf("[TTS] HTTP %d: %s\n", code, errorBody.c_str());
    c.stop();

    if (code == 402 || code == 429) {
      showTextMessage("TTS LIMIT / CREDITS", textIn);
    } else if (code == 401 || code == 403) {
      showTextMessage("TTS API KEY / ACCESS", textIn);
    } else {
      showTextMessage("TTS ERROR - TEXT", textIn);
    }
    allocRec();
    if (micEnabled) micInit();
    return false;
  }

  uint32_t dataBytes = 0;
  uint32_t sampleRate = 0;
  uint16_t channels = 0, bits = 0;
  if (!readWavDataHeader(hb, dataBytes, sampleRate, channels, bits) ||
      bits != 16 || (channels != 1 && channels != 2) ||
      sampleRate < 8000 || sampleRate > 48000) {
    Serial.println("[TTS] Unsupported or invalid WAV header.");
    c.stop();
    showTextMessage("TTS WAV FORMAT", textIn);
    allocRec();
    if (micEnabled) micInit();
    return false;
  }

  auto cfg = i2sStream.defaultConfig(TX_MODE);
  cfg.sample_rate = sampleRate;
  cfg.channels = channels;
  cfg.bits_per_sample = bits;
  cfg.pin_bck = SPK_BCK;
  cfg.pin_ws = SPK_WS;
  cfg.pin_data = SPK_DIN;

  bool audioReady = i2sStream.begin(cfg);
  if (!audioReady) {
    Serial.println("[TTS] Speaker I2S initialization failed.");
    c.stop();
    showTextMessage("SPEAKER ERROR", textIn);
    allocRec();
    if (micEnabled) micInit();
    return false;
  }

  Serial.printf("[TTS] Orpheus streaming: %lu Hz, %u-bit, %u channel, %lu bytes\n",
                (unsigned long)sampleRate, bits, channels, (unsigned long)dataBytes);
  speaking = true;
  lastSpeechFrame = millis();
  // Larger blocks reduce network and I2S call overhead. Keep every block
  // aligned to a complete 16-bit sample / stereo frame.
  static uint8_t audioBuffer[2048];
  bool unknownSize = dataBytes == 0xFFFFFFFFUL;
  uint32_t remaining = dataBytes;
  bool streamOK = true;
  unsigned long lastFaceUpdate = 0;
  size_t frameBytes = (size_t)channels * 2;
  size_t totalPlayed = 0;
  while (unknownSize || remaining > 0) {
    updatePower(); if (lowBatteryPending) { streamOK = false; break; }
    size_t wanted = sizeof(audioBuffer);
    if (!unknownSize && remaining < wanted) wanted = remaining;
    size_t received = 0;
    uint8_t value;
    if (!unknownSize) {
      if (readBodyBlock(hb, audioBuffer, wanted)) received = wanted;
    } else {
      while (received < wanted && readBodyByte(hb, value)) audioBuffer[received++] = value;
    }
    if (lowBatteryPending) { streamOK = false; break; }
    size_t playable = received - received % frameBytes;
    size_t sent = 0;
    unsigned long lastWrite = millis();
    while (sent < playable) {
      size_t n = i2sStream.write(audioBuffer + sent, playable - sent);
      if (n) { sent += n; lastWrite = millis(); }
      else if (millis() - lastWrite > 3000) { streamOK = false; break; }
      else delay(1);
    }
    totalPlayed += sent;
    if (!unknownSize) remaining -= received;
    if (millis() - lastFaceUpdate >= 33) {
      render(0, 0, 40, mood, -1, 0);
      lastFaceUpdate = millis();
    }
    if (!streamOK) break;
    if (received < wanted) {
      if (!unknownSize && remaining) streamOK = false;
      break;
    }
  }
  if (!totalPlayed) streamOK = false;

  speaking = false;
  mouthOpen = 0;
  i2sStream.end();
  c.stop();

  if (lowBatteryPending) lowBatteryShutdown();
  if (!streamOK) {
    Serial.println("[TTS] WAV stream ended early.");
    showTextMessage("AUDIO INTERRUPTED", textIn);
  }

  allocRec();
  if (micEnabled) micInit();
  render(0, 0, 40, mood, -1, 0);
  return streamOK;
}

void checkThinkingButton() {
  if (poweredOff) return;
  static bool wasDown = false;
  bool down = (digitalRead(BTN) == LOW);

  if (down && !wasDown) {
    if (micEnabled) {
      responseCancelled = true;
      micEnabled = false;
      micStop();
      loudCount = 0;
      ringPos = 0;
      smoothLevel = 0;
      lastActivity = millis();
    } else {
      micStart();
      micEnabled = micDriverReady;
      loudCount = 0;
      ringPos = 0;
      smoothLevel = 0;
      lastActivity = millis();
    }
  }
  wasDown = down;
}

const char* P_Q =
  "You are Jarvis, a tiny desk robot with a personality. The person's words come from speech-to-text. "
  "Return exactly one line in this format: EMOTION: <normal|happy|sad|angry|surprised|confused> "
  "REPLY: <your reply>. Reply in at most 10 words, plain ASCII, no emoji, no markdown.";

String buildJarvisPrompt() {
  String prompt = String(P_Q);
  prompt += " Current BME280 environmental sensor readings: ";

  if (bmeReady) {
    prompt += "temperature " + String(bmeTemperature, 1) + " degrees Celsius, ";
    prompt += "humidity " + String(bmeHumidity, 1) + " percent, ";
    prompt += "air pressure " + String(bmePressure, 1) + " hPa. ";
    prompt += "If asked about current temperature, humidity or pressure, answer using these readings. ";
  } else {
    prompt += "BME280 is unavailable. Do not invent temperature, humidity or pressure readings. ";
  }

  return prompt;
}

void setEmotionFromText(String emotion) {
  emotion.toLowerCase();
  emotion.trim();

  if (emotion.indexOf("happy") >= 0) mood = HAPPY;
  else if (emotion.indexOf("sad") >= 0) mood = SAD;
  else if (emotion.indexOf("angry") >= 0) mood = ANGRY;
  else if (emotion.indexOf("surprised") >= 0) mood = SURPRISED;
  else if (emotion.indexOf("confused") >= 0) mood = CONFUSED;
  else mood = NORMAL;

  moodUntil = millis() + 4500;
  nextEmotion = moodUntil + random(EMOTION_MIN_MS, EMOTION_MAX_MS);
  display.dim(false);
}

void parseEmotionAndReply() {
  int e = ansText.indexOf("EMOTION:");
  int r = ansText.indexOf("REPLY:");

  if (r < 0) return;

  if (e >= 0 && e < r) {
    String emotion = ansText.substring(e + 8, r);
    emotion.trim();
    setEmotionFromText(emotion);
  }

  ansText = ansText.substring(r + 6);
  ansText.trim();
}

void toggleMic() {
  if (micEnabled) {
    micEnabled = false;
    micStop();
  } else {
    micStart();
    micEnabled = micDriverReady;
  }
  loudCount = 0;
  ringPos = 0;
  smoothLevel = 0;
  lastActivity = millis();
}

void handleButton() {
  static bool raw = false, stable = false, longDone = false;
  static unsigned long changed = 0, pressed = 0, released = 0;
  static bool clickPending = false;
  unsigned long now = millis();
  bool down = digitalRead(BTN) == LOW;
  if (down != raw) { raw = down; changed = now; }
  if (now - changed >= 25 && stable != raw) {
    stable = raw;
    if (stable) { pressed = now; longDone = false; }
    else if (!longDone && !poweredOff && !napping) {
      if (clickPending && now-released <= DOUBLE_CLICK_MS) { clickPending = false; toggleMic(); }
      else { clickPending = true; released = now; lastActivity = now; }
    }
  }
  if (stable && !longDone && now-pressed >= LONG_PRESS_MS) {
    longDone = true; clickPending = false;
    if (poweredOff || napping) wakeJarvis(); else deepNap();
  }
  if (clickPending && now-released > DOUBLE_CLICK_MS) clickPending = false;
}

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\nJarvis booting (Groq Orpheus TTS + BME280).");
  if (String(WIFI_SSID) == "YOUR_WIFI_NAME" ||
      String(WIFI_PASS) == "YOUR_WIFI_PASSWORD" ||
      String(GROQ_KEY) == "YOUR_GROQ_API_KEY") {
    Serial.println("[CONFIG] Enter your Wi-Fi name, Wi-Fi password and Groq API key before use.");
  }

  pinMode(BTN, INPUT_PULLUP);
  if (BATTERY_ADC_PIN >= 0 && BATTERY_VOLTAGE_SCALE > 0.0f) pinMode(BATTERY_ADC_PIN, INPUT);
  if (USB_PRESENT_PIN >= 0) pinMode(USB_PRESENT_PIN, INPUT);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);

  initBME280();

  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      Serial.printf("\n[WiFi] Disconnect reason: %d\n",
                    info.wifi_sta_disconnected.reason);
    }
  });

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("OLED not at 0x3C, checking 0x3D...");
    if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3D)) {
      Serial.println("ERROR: OLED not found!");
    }
  }

  display.clearDisplay();
  display.display();
  if (USB_PRESENT_PIN >= 0 && digitalRead(USB_PRESENT_PIN) == USB_PRESENT_ACTIVE) {
    usbPresent = true; chargingAnimation();
  }
  bootAnimation();
  updatePower();
  if (lowBatteryPending) lowBatteryShutdown();

  Serial.printf("[HEAP] boot: free %u, max block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // 1. Initialize Wi-Fi first
  ensureWiFi();
  Serial.printf("[HEAP] after WiFi: free %u, max block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // 2. Initialize Microphone
  micInit();
  Serial.printf("[HEAP] after mic: free %u, max block %u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // 3. Allocate recording buffer (keeps headroom for TLS)
  allocRec();

  randomSeed(esp_random());
  lastActivity = millis();
  nextEmotion = millis() + EMOTION_MIN_MS;
  Serial.println("Jarvis ready and listening.");
}

Mood randomIdleEmotion() {
  int r = random(0, 6);
  switch (r) {
    case 0: return NORMAL;
    case 1: return HAPPY;
    case 2: return SAD;
    case 3: return ANGRY;
    case 4: return SURPRISED;
    default: return CONFUSED;
  }
}

void triggerIdleEmotion() {
  Mood next = randomIdleEmotion();

  // Avoid repeating the same emotion over and over.
  if (next == mood) {
    next = (next == HAPPY) ? CONFUSED : HAPPY;
  }

  mood = next;
  moodUntil = millis() + random(2200UL, 4500UL);
  nextEmotion = millis() + random(EMOTION_MIN_MS, EMOTION_MAX_MS);
  display.dim(false);
}


void animateIdleFace() {
  unsigned long now = millis();
  if (now - lastIdleFrame < 33) return;
  lastIdleFrame = now;
  unsigned long idle = now - lastActivity;
  // Personality emotions are temporary. When one finishes, return to NORMAL.
  bool timedEmotion = (mood == HAPPY || mood == SAD || mood == ANGRY ||
                       mood == SURPRISED || mood == CONFUSED ||
                       mood == LISTEN || mood == THINK);

  if (timedEmotion && now >= moodUntil) {
    mood = NORMAL;
    display.dim(false);
    nextEmotion = now + random(EMOTION_MIN_MS, EMOTION_MAX_MS);
  }

  // After enough inactivity, get sleepy and dim.
  if (idle > SLEEPY_AFTER) {
    if (mood != SLEEPY) {
      mood = SLEEPY;
      softDim();
    }
  } else if (mood == SLEEPY) {
    mood = NORMAL;
    display.dim(false);
    nextEmotion = now + random(EMOTION_MIN_MS, EMOTION_MAX_MS);
  }

  // While awake and idle, Jarvis occasionally changes expression by himself.
  if (idle <= SLEEPY_AFTER && mood == NORMAL && now >= nextEmotion) {
    triggerIdleEmotion();
  }

  // Animate eyes.
  int h = 40, dx = 0, dy = 0;

  if (mood == NORMAL) {
    if (now > nextLook) {
      lookX = random(-8, 9);
      lookY = random(-4, 5);
      nextLook = now + random(1500, 4000);
    }

    dx = lookX;
    dy = lookY;

    if (now > nextBlink) {
      blinkEnd = now + 180;
      nextBlink = now + random(2500, 6000);
    }

    if (now < blinkEnd) h = 40 - 36 * sinf(3.1415926f * (1.0f - (blinkEnd-now)/180.0f));
    else h = 40 + constrain((int)((smoothLevel - noiseFloor) / 40), 0, 10);
  }
  else if (mood == HAPPY) {
    dy = ((now / 150) % 2) ? -2 : 2;
    dx = ((now / 350) % 2) ? 1 : -1;
  }
  else if (mood == SAD) {
    dy = 2;
    h = 34;
  }
  else if (mood == ANGRY) {
    dy = -1;
    h = 38;
  }
  else if (mood == SURPRISED) {
    h = 46;
    dx = ((now / 120) % 2) ? 1 : -1;
  }
  else if (mood == CONFUSED) {
    dx = ((now / 500) % 2) ? 5 : -5;
    dy = 1;
  }
  else if (mood == LISTEN) {
    h = 34 + ((now / 180) % 2) * 8;
  }
  else if (mood == THINK) {
    h = 30;
    dy = ((now / 300) % 2) ? -2 : 2;
  }
  else if (mood == SLEEPY) {
    h = 26;
  }

  eyeX += (dx-eyeX)*0.28f; eyeY += (dy-eyeY)*0.28f;
  eyeH += (h-eyeH)*0.65f;
  render(roundf(eyeX), roundf(eyeY), roundf(eyeH), mood, -1, 0);
}

void loop() {
  updatePower();
  if (lowBatteryPending) lowBatteryShutdown();
  if (chargingPending) { chargingPending = false; if (!screenOff) chargingAnimation(); }
  handleButton();
  if (poweredOff || napping) {
    updateSleeping();
    delay(25);
    return;
  }
  updateBME280();

  if (micEnabled && !rec && !allocRec()) {
    delay(200);
    return;
  }

  if (!micEnabled || !micDriverReady || poweredOff) {
    animateIdleFace();
    delay(35);
    return;
  }

  if (listenStep()) {
    lastActivity = millis();
    int nSamp = recordRest();
    if (lowBatteryPending) lowBatteryShutdown();

    if (nSamp > 0) {
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("Reconnecting WiFi before Groq call...");
        ensureWiFi();
      }

      if (WiFi.status() == WL_CONNECTED) {
        askAI(buildJarvisPrompt(), nSamp);
        if (pendingPowerAction) {
          int action = pendingPowerAction;
          pendingPowerAction = 0;
          if (action == 2) deepNap();
          else enterSleep();
          return;
        }

        if (ansCode == 200 && ansText.length() > 0) {
          parseEmotionAndReply();
          if (sensorDisplayMask) sensorDisplayUntil = millis() + SENSOR_DISPLAY_MS;
          if (ansText.length() > 0) speakAnswer(ansText);
          if (sensorDisplayMask) sensorDisplayUntil = millis() + SENSOR_DISPLAY_MS;
        } else if (ansCode == 402 || ansCode == 429) {
          showTextMessage("GROQ LIMIT", "The AI service limit was reached. Please try again later.");
        } else if (ansCode != 200) {
          showTextMessage("GROQ ERROR", "Code: " + String(ansCode));
        }
      } else {
        Serial.println("Skipping AI call: No WiFi connection available.");
        showTextMessage("JARVIS OFFLINE", "I cannot reach Groq right now.");
      }
    }
  }

  animateIdleFace();
}

String normalizedCommand(String phrase) {
  phrase.toLowerCase();
  for (unsigned int i = 0; i < phrase.length(); i++) {
    char c = phrase[i];
    if (c < 'a' || c > 'z') phrase.setCharAt(i, ' ');
  }
  phrase.trim();
  while (phrase.indexOf("  ") >= 0) phrase.replace("  ", " ");
  const char* fillers[] = {"jarvis", "jervis", "hey", "please", "can you", "could you", "would you", "now", "for me"};
  for (const char* filler : fillers) {
    String padded = " " + phrase + " ";
    padded.replace(" " + String(filler) + " ", " ");
    padded.trim(); phrase = padded;
  }
  return phrase;
}

int detectPowerAction(String phrase) {
  phrase = normalizedCommand(phrase);
  const char* off[] = {"power off", "poweroff", "shut down", "shutdown", "turn off", "turn yourself off", "turn off yourself", "switch off", "switch yourself off", "power down", "shut yourself down", "turn off everything", "shut down everything", "turn off the robot", "shut down the system", "turn off the system", "go offline"};
  for (const char* command : off) if (phrase == command) return 2;
  const char* sleep[] = {"go to sleep", "sleep", "sleep mode", "enter sleep mode", "go to bed", "take a nap", "good night", "goodnight", "rest", "go to sleep mode", "time to sleep"};
  for (const char* command : sleep) if (phrase == command) return 1;
  return 0;
}

uint8_t detectSensorRequest(String phrase) {
  phrase.toLowerCase();
  uint8_t mask = 0;
  if (phrase.indexOf("temperature") >= 0 || phrase.indexOf("how hot") >= 0 || phrase.indexOf("how cold") >= 0 || phrase.indexOf("how warm") >= 0) mask |= 1;
  if (phrase.indexOf("humidity") >= 0 || phrase.indexOf("how humid") >= 0) mask |= 2;
  if (phrase.indexOf("pressure") >= 0) mask |= 4;
  if (phrase.indexOf("sensor readings") >= 0 || phrase.indexOf("room conditions") >= 0) mask = 7;
  if (phrase.indexOf("what") < 0 && phrase.indexOf("how") < 0 && phrase.indexOf("show") < 0 && phrase.indexOf("tell") < 0 && phrase.indexOf("give") < 0 && phrase.indexOf("check") < 0 && phrase.indexOf("read") < 0 && phrase.indexOf("current") < 0 && phrase != "temperature" && phrase != "humidity" && phrase != "pressure") return 0;
  return mask;
}

bool buttonHit() {
  static unsigned long started = 0;
  if (digitalRead(BTN) != LOW) { started = 0; return false; }
  if (!started) started = millis();
  if (millis() - started < LONG_PRESS_MS) return false;
  while (digitalRead(BTN) == LOW) delay(10);
  started = 0;
  return true;
}

bool fallAsleepAnimation() {
  napping = true;
  showZ = false;
  mouthOpen = 0;
  display.dim(false);

  const unsigned long FINAL_MS = 1400UL;           // final droop + close
  unsigned long drowsyMs = (EYES_CLOSE_MS > FINAL_MS + 1000UL) ? EYES_CLOSE_MS - FINAL_MS : 1000UL;
  int nCycles = (int)(drowsyMs / 4000UL);
  if (nCycles < 1) nCycles = 1;
  unsigned long cycleMs = drowsyMs / nCycles;

  unsigned long t0 = millis();
  while (millis() - t0 < drowsyMs) {
    unsigned long el = millis() - t0;
    int cyc = (int)(el / cycleMs);
    float f = (float)(el % cycleMs) / (float)cycleMs;        // 0..1 inside this nod
    float prog = (nCycles > 1) ? (float)cyc / (float)(nCycles - 1) : 1.0f;
    int minH = 26 - (int)(18.0f * prog);                      // sleepier and sleepier over the whole minute
    bool yawn = (cyc % 3 == 2);
    int h = 34, dx = 0, dy = 0;
    mouthOpen = 0;

    if (f < 0.25f) {                                          // eyelids sink
      h = 36 - (int)((36 - minH) * (f / 0.25f));
      dy = (36 - h) / 6;
    } else if (f < 0.42f) {                                   // heavy, nearly asleep
      h = minH;
      dy = (36 - minH) / 6;
    } else if (f < 0.62f) {                                   // jerks awake, glances around
      h = 38;
      dx = ((el / 400) % 2) ? 3 : -3;
    } else if (f < 0.66f) {                                   // blink
      h = 4;
    } else if (yawn && f < 0.94f) {                           // big yawn
      float w = sinf(3.1416f * (f - 0.66f) / 0.28f);
      mouthOpen = (int)(10.0f * w);
      h = 34 - (int)(26.0f * w);
    }

    render(dx, dy, h, NORMAL, -1, 0);
    updatePower(); if (lowBatteryPending) lowBatteryShutdown();
    if (buttonHit()) { mouthOpen = 0; return true; }
    delay(30);
  }
  mouthOpen = 0;

  // Final droop and eyes closing (about 2 s)
  t0 = millis();
  while (millis() - t0 < 800) {
    render(0, 1, 26, SLEEPY, -1, 0);
    if (buttonHit()) return true;
    delay(30);
  }
  t0 = millis();
  while (millis() - t0 < 1400) {
    float p = (float)(millis() - t0) / 1400.0f;
    int h = 26 - (int)(23.0f * p);
    if (p > 0.7f) showZ = true;
    render(0, (26 - h) / 6 + 1, h, NORMAL, -1, 0);
    if (buttonHit()) return true;
    delay(30);
  }

  showZ = true;
  softDim();
  return false;
}

// Screen stays ON (dim, sleeping face). Returns true if BOOT woke it.

void wakeUpAnimation(unsigned long totalMs) {
  showZ = false;
  mouthOpen = 0;
  render(0, 0, 2, NORMAL, -1, 0);
  display.ssd1306_command(SSD1306_DISPLAYON);
  display.dim(false);

  const unsigned long S = totalMs * 40 / 100;      // stirring
  const unsigned long Y = totalMs * 13 / 100;      // yawn
  const unsigned long B = totalMs * 17 / 100;      // sleepy blinks
  const unsigned long L = totalMs * 20 / 100;      // look around
  const unsigned long O = totalMs - S - Y - B - L; // wide awake
  unsigned long t0;
  float p;

  // Stirring: three times the eyes crack open a bit more, then fall shut again
  t0 = millis();
  while (millis() - t0 < S) {
    p = (float)(millis() - t0) / (float)S;
    int c = (int)(p * 3.0f);
    if (c > 2) c = 2;
    float q = p * 3.0f - c;
    int maxH = 12 + c * 8;
    int h;
    if (q < 0.15f)      h = 2 + (int)((maxH - 2) * (q / 0.15f));
    else if (q < 0.60f) h = maxH;
    else if (q < 0.75f) h = maxH - (int)((maxH - 2) * ((q - 0.60f) / 0.15f));
    else                h = 2;
    render(0, 0, h, NORMAL, -1, 0);
    if (buttonHit()) goto done;
    delay(30);
  }

  // Big yawn
  t0 = millis();
  while (millis() - t0 < Y) {
    p = (float)(millis() - t0) / (float)Y;
    float w = sinf(3.1416f * p);
    mouthOpen = (int)(10.0f * w);
    render(0, 0, 22 - (int)(14.0f * w), NORMAL, -1, 0);
    if (buttonHit()) goto done;
    delay(30);
  }
  mouthOpen = 0;

  // Three sleepy blinks
  t0 = millis();
  while (millis() - t0 < B) {
    p = (float)(millis() - t0) / (float)B;
    float q = p * 3.0f;
    q -= (int)q;
    float bump = (q < 0.4f) ? sinf(3.1416f * q / 0.4f) : 0.0f;
    render(0, 1, 26 - (int)(22.0f * bump), NORMAL, -1, 0);
    if (buttonHit()) goto done;
    delay(30);
  }

  // Eyes open up and look around
  t0 = millis();
  while (millis() - t0 < L) {
    p = (float)(millis() - t0) / (float)L;
    int h = 26 + (int)(14.0f * fminf(1.0f, p / 0.15f));
    int dx = (p > 0.2f) ? (int)(9.0f * sinf(6.2832f * (p - 0.2f) / 0.8f)) : 0;
    render(dx, 0, h, NORMAL, -1, 0);
    if (buttonHit()) goto done;
    delay(30);
  }

  // Wide awake, one happy blink
  t0 = millis();
  while (millis() - t0 < O) {
    p = (float)(millis() - t0) / (float)O;
    int h = 44 - (int)(4.0f * p);
    if (p > 0.55f && p < 0.65f) h = 4;
    render(0, 0, h, NORMAL, -1, 0);
    if (buttonHit()) goto done;
    delay(30);
  }

done:
  mouthOpen = 0;
  render(0, 0, 40, NORMAL, -1, 0);
}

void sleepAnimation(bool shutdown) {
  sensorDisplayMask = 0;
  sensorDisplayUntil = 0;
  display.dim(false);
  for (int h = 40; h >= 4; h -= 3) {
    display.clearDisplay();
    display.fillRoundRect(18, 30 - h / 2, 36, h, min(h / 2, 10), SSD1306_WHITE);
    display.fillRoundRect(74, 30 - h / 2, 36, h, min(h / 2, 10), SSD1306_WHITE);
    display.drawFastHLine(59, 52, 10, SSD1306_WHITE);
    display.display();
    delay(65);
  }
  if (shutdown) {
    for (int w = 36; w > 0; w -= 3) {
      display.clearDisplay();
      display.drawFastHLine(36 - w / 2, 30, w, SSD1306_WHITE);
      display.drawFastHLine(92 - w / 2, 30, w, SSD1306_WHITE);
      display.display();
      delay(40);
    }
  }
}

void stopServices() {
  micStop();
  micEnabled = false;
  freeRec();
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  timeSynced = false;
  if (bmeReady) {
    bme.setSampling(Adafruit_BME280::MODE_SLEEP);
  }
  aiThinking = false;
  speaking = false;
  loudCount = 0;
  ringPos = 0;
  memset(ring, 0, sizeof(ring));
}

void enterSleep() {
  if (napping || poweredOff) return;
  stopServices();
  sensorDisplayMask = 0;
  sensorDisplayUntil = 0;
  if (fallAsleepAnimation()) { wakeJarvis(); return; }
  napping = true;
  mood = SLEEPY;
  sleepStarted = millis();
  Serial.println("[POWER] Sleeping. Hold button to wake.");
}

void updateSleeping() {
  if (poweredOff || screenOff) return;
  if (millis() - sleepStarted >= SLEEP_SCREEN_MS) {
    display.clearDisplay();
    display.display();
    display.ssd1306_command(SSD1306_DISPLAYOFF);
    screenOff = true;
    return;
  }
  static unsigned long lastFrame = 0;
  if (millis() - lastFrame < 60) return;
  lastFrame = millis();
  showZ = true;
  render(0, 4 + (int)((millis() / 1800) % 2), 3, NORMAL, -1, 0);
}

void deepNap() {
  if (poweredOff) return;
  stopServices();
  if (!screenOff) sleepAnimation(true);
  napping = false;
  showZ = false;
  mouthOpen = 0;
  poweredOff = true;
  screenOff = true;
  display.clearDisplay();
  display.display();
  display.ssd1306_command(SSD1306_DISPLAYOFF);
  Serial.println("[POWER] Shutdown. Hold button to wake.");
}

void wakeJarvis() {
  bool fullBoot = poweredOff;
  poweredOff = false;
  napping = false;
  screenOff = false;
  micEnabled = true;
  sensorDisplayMask = 0;
  mood = NORMAL;
  nextBlink = 0;
  blinkEnd = 0;
  display.ssd1306_command(SSD1306_DISPLAYON);
  display.dim(false);
  napping = true;
  wakeUpAnimation(fullBoot ? POWER_ON_ANIM_MS : WAKE_ANIM_MS);
  napping = false;
  nextEmotion = millis() + EMOTION_MIN_MS;
  initBME280();
  ensureWiFi();
  micInit();
  allocRec();
  lastActivity = millis();
  Serial.println("[POWER] Jarvis awake.");
}
