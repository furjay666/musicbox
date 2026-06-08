#include "AudioFileSourceSD.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"
#include <Adafruit_GFX.h>
#include <Adafruit_NeoPixel.h>
#include <Adafruit_SSD1306.h>
#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <Wire.h>
#include <vector>


// ================= 1. 硬件引脚 =================
#define SD_SCK 15
#define SD_MISO 13
#define SD_MOSI 14
#define SD_CS 16

#define I2C_SDA 8
#define I2C_SCL 9
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64

#define I2S_BCLK 5
#define I2S_LRC 6
#define I2S_DOUT 7

#define LED_PIN 48
#define LED_COUNT 1

// 交互按键引脚（新增 GPIO 3）
#define BTN_PREV_PIN 3  // 切上一首
#define BTN_NEXT_PIN 10 // 切下一首
#define BTN_VOL_PIN 11  // 调声音
#define BTN_VIS_PIN 12  // 换声浪屏幕

// ================= 2. 全局状态 =================
std::vector<String> playlist;
int totalTracks = 0;
int currentTrackIndex = 0;

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
Adafruit_NeoPixel strip(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

AudioGeneratorMP3 *mp3;
AudioFileSourceSD *file = nullptr;
AudioOutputI2S *out;

volatile bool reqNextTrack = false;
volatile bool reqPrevTrack = false; // 新增上一首请求
float currentVolume = 0.05;
int displayMode = 0;

// ================= 3. 边缘检测按键状态机 =================
struct Button {
  uint8_t pin;
  bool lastState;
  bool isPressed;
  unsigned long lastDebounceTime;
};

Button btnPrev = {BTN_PREV_PIN, HIGH, false, 0};
Button btnNext = {BTN_NEXT_PIN, HIGH, false, 0};
Button btnVol = {BTN_VOL_PIN, HIGH, false, 0};
Button btnVis = {BTN_VIS_PIN, HIGH, false, 0};

bool checkButton(Button &btn) {
  bool reading = digitalRead(btn.pin);
  bool triggered = false;
  if (reading != btn.lastState)
    btn.lastDebounceTime = millis();
  if ((millis() - btn.lastDebounceTime) > 50) {
    if (reading == LOW && !btn.isPressed) {
      btn.isPressed = true;
      triggered = true;
    } else if (reading == HIGH) {
      btn.isPressed = false;
    }
  }
  btn.lastState = reading;
  return triggered;
}

String getCleanSongName(String path) {
  String name = path;
  int lastSlash = name.lastIndexOf('/');
  if (lastSlash != -1)
    name = name.substring(lastSlash + 1);
  if (name.endsWith(".mp3") || name.endsWith(".MP3")) {
    name = name.substring(0, name.length() - 4);
  }
  return name;
}

// ================= 4. SD卡与播放 =================
void scanAudioFiles() {
  playlist.clear();
  File root = SD.open("/");
  if (!root)
    return;
  File entry = root.openNextFile();
  while (entry) {
    if (!entry.isDirectory()) {
      String fileName = entry.name();
      String lower = fileName;
      lower.toLowerCase();
      if (lower.endsWith(".mp3") && !fileName.startsWith("._")) {
        if (!fileName.startsWith("/"))
          fileName = "/" + fileName;
        playlist.push_back(fileName);
      }
    }
    entry.close();
    entry = root.openNextFile();
  }
  root.close();
  totalTracks = playlist.size();
}

void playTrack(int index) {
  if (totalTracks == 0)
    return;
  if (mp3->isRunning())
    mp3->stop();
  if (file != nullptr) {
    delete file;
    file = nullptr;
  }

  file = new AudioFileSourceSD(playlist[index].c_str());
  out->SetGain(currentVolume);
  mp3->begin(file, out);
}

// ================= 5. Core 0 拟物化美化 UI 引擎 =================
void core0Task(void *parameter) {
  long firstPixelHue = 0;
  float barHeights[8] = {0};
  float recordAngle = 0;
  int textScrollX = 0;

  for (;;) {
    // --- 1. 按键扫描 ---
    if (checkButton(btnPrev))
      reqPrevTrack = true;
    if (checkButton(btnNext))
      reqNextTrack = true;
    if (checkButton(btnVol)) {
      currentVolume += 0.1;
      if (currentVolume > 0.46)
        currentVolume = 0.05;
      out->SetGain(currentVolume);
    }
    if (checkButton(btnVis))
      displayMode = (displayMode + 1) % 2;

    // --- 2. 刷新屏幕 ---
    display.clearDisplay();

    if (totalTracks == 0) {
      display.setTextColor(SSD1306_WHITE);
      display.setCursor(15, 25);
      display.setTextSize(1);
      display.println("No MP3! (Use English)");
    } else {
      // 【顶部：跑马灯歌名区】
      String songName = getCleanSongName(playlist[currentTrackIndex]);
      int textPixelWidth = songName.length() * 6;
      display.setTextSize(1);
      display.setTextColor(SSD1306_WHITE);

      if (textPixelWidth > 128) {
        textScrollX -= 1;
        if (textScrollX < -textPixelWidth)
          textScrollX = 128;
        display.setCursor(textScrollX, 2);
      } else {
        display.setCursor((128 - textPixelWidth) / 2, 2);
        textScrollX = 0;
      }
      display.print(songName);
      display.drawLine(0, 12, 128, 12, SSD1306_WHITE);

      // 【中部：UI 视觉美化区】
      if (displayMode == 0) {
        // 模式 0：高逼格拟物黑胶唱片机
        recordAngle += 0.2;
        int cx = 50, cy = 30, r = 15;
        // 画唱片主体纹理
        display.drawCircle(cx, cy, r, SSD1306_WHITE);     // 外圈
        display.drawCircle(cx, cy, r - 4, SSD1306_WHITE); // 轨道理线 1
        display.drawCircle(cx, cy, r - 8, SSD1306_WHITE); // 轨道理线 2
        display.fillCircle(cx, cy, 2, SSD1306_WHITE);     // 中心轴

        // 计算唱片转动标记点（体现动态感）
        int px = cx + cos(recordAngle) * (r - 2);
        int py = cy + sin(recordAngle) * (r - 2);
        display.drawLine(cx, cy, px, py, SSD1306_WHITE);

        // 【细节美化】：画出静态唱片机的唱臂（Tonearm）
        display.drawLine(85, 16, 75, 16, SSD1306_WHITE); // 唱臂底座
        display.drawLine(75, 16, 62, 26, SSD1306_WHITE); // 唱杆
        display.fillRect(60, 25, 3, 3,
                         SSD1306_WHITE); // 唱头（刚好搭在唱片边缘）
      } else {
        // 模式 1：带重力物理引擎的悬浮频谱
        for (int i = 0; i < 8; i++) {
          if (random(10) > 7)
            barHeights[i] = random(5, 30);
          barHeights[i] -= 1.5;
          if (barHeights[i] < 2)
            barHeights[i] = 2;
          display.fillRect(10 + i * 14, 45 - (int)barHeights[i], 8,
                           (int)barHeights[i], SSD1306_WHITE);
        }
      }

      // 【底部：完美映射音量条】
      display.drawLine(0, 48, 128, 48, SSD1306_WHITE);
      display.setCursor(2, 53);
      display.print("VOL");
      display.drawRect(24, 53, 40, 7, SSD1306_WHITE);

      // 完美映射公式：(currentVolume - 0.05) / 0.40 * 36像素
      int volWidth = (int)((currentVolume - 0.05) / 0.40 * 36.0);
      if (volWidth < 0)
        volWidth = 0;
      if (volWidth > 36)
        volWidth = 36;
      display.fillRect(26, 55, volWidth, 3, SSD1306_WHITE);

      display.setCursor(80, 53);
      display.printf("T:%02d/%02d", currentTrackIndex + 1, totalTracks);
    }
    display.display();

    // --- 3. 刷新自带彩灯（修复引脚为 48） ---
    strip.setPixelColor(0, strip.gamma32(strip.ColorHSV(firstPixelHue)));
    strip.show();
    firstPixelHue += 300;
    if (firstPixelHue >= 65536)
      firstPixelHue = 0;

    vTaskDelay(20 / portTICK_PERIOD_MS);
  }
}

// ================= 6. 系统初始化 =================
void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_OFF);
  btStop();
  delay(1000);

  // 初始化 4 个交互按键
  pinMode(BTN_PREV_PIN, INPUT_PULLUP);
  pinMode(BTN_NEXT_PIN, INPUT_PULLUP);
  pinMode(BTN_VOL_PIN, INPUT_PULLUP);
  pinMode(BTN_VIS_PIN, INPUT_PULLUP);

  Wire.begin(I2C_SDA, I2C_SCL);
  display.begin(SSD1306_SWITCHCAPVCC, 0x3C);

  strip.begin();
  strip.show();

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (SD.begin(SD_CS))
    scanAudioFiles();

  out = new AudioOutputI2S();
  out->SetPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  mp3 = new AudioGeneratorMP3();

  xTaskCreatePinnedToCore(core0Task, "Core0Task", 8192, NULL, 1, NULL, 0);
  if (totalTracks > 0)
    playTrack(0);
}

// ================= 7. Core 1 音频守护循环 =================
void loop() {
  if (totalTracks > 0) {
    // 处理上一首逻辑
    if (reqPrevTrack) {
      reqPrevTrack = false;
      currentTrackIndex = (currentTrackIndex - 1 + totalTracks) % totalTracks;
      playTrack(currentTrackIndex);
    }
    // 处理下一首逻辑
    if (reqNextTrack) {
      reqNextTrack = false;
      currentTrackIndex = (currentTrackIndex + 1) % totalTracks;
      playTrack(currentTrackIndex);
    }

    if (mp3->isRunning()) {
      if (!mp3->loop()) {
        mp3->stop();
        currentTrackIndex = (currentTrackIndex + 1) % totalTracks;
        playTrack(currentTrackIndex);
      }
    }
  }
}