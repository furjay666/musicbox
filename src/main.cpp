#include "AudioFileSourceBuffer.h"
#include "AudioFileSourceFS.h"
#include "AudioFileSourceHTTPStream.h"
#include "AudioFileSourceID3.h"
#include "AudioGeneratorFLAC.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>
#include <ESPmDNS.h>
#include <SD_MMC.h>
#include <U8g2lib.h>
#include <WebServer.h>
#include <WiFi.h>

#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <AnimatedGIF.h>
#include <SPI.h>

// ==========================================
// 1. 引脚定义
// ==========================================
#define NMOS_EN_PIN 13
#define SD_EN_PIN 9
#define ROT_A_PIN 10
#define ROT_B_PIN 11
#define ROT_SW_PIN 12
#define SD_MMC_CLK 6
#define SD_MMC_CMD 7
#define SD_MMC_D0 5
#define SD_MMC_D1 4
#define SD_MMC_D2 16
#define SD_MMC_D3 15
#define I2S_BCLK 18
#define I2S_LRC 8
#define I2S_DOUT 17
#define I2C_SCL 2
#define I2C_SDA 1
#define RGB_LED_PIN 48
#define NUM_LEDS 1

// TFT 专属安全引脚
#define TFT_MOSI 47
#define TFT_SCLK 21
#define TFT_CS 40
#define TFT_DC 39
#define TFT_RST -1
#define TFT_BL -1

// ==========================================
// 2. 动画渲染核心变量 (加入全景双缓冲画布)
// ==========================================
Adafruit_ST7789 tft = Adafruit_ST7789(&SPI, TFT_CS, TFT_DC, TFT_RST);
AnimatedGIF gif;
volatile bool gifLoadComplete = false;
uint8_t *gifBuffer = NULL;
size_t gifSize = 0;

// ★ 新增：全帧缓冲画布 (Canvas)
uint16_t *frameBuf = NULL;

// ★ 优化：后台安静地把数据画到缓冲画布上，绝不打扰屏幕
void GIFDraw(GIFDRAW *pDraw) {
  if (!frameBuf)
    return;
  int y = pDraw->iY + pDraw->y;
  int iWidth = pDraw->iWidth;
  if (iWidth > 240)
    iWidth = 240;
  if (y >= 240 || pDraw->iX >= 240 || iWidth < 1)
    return;

  uint8_t *s = pDraw->pPixels;
  uint16_t *pusPalette = pDraw->pPalette;
  uint16_t *dest = &frameBuf[y * 240 + pDraw->iX]; // 定位到画布的具体位置

  if (pDraw->ucHasTransparency) {
    uint8_t ucTrans = pDraw->ucTransparent;
    for (int x = 0; x < iWidth; x++) {
      if (s[x] != ucTrans)
        dest[x] = pusPalette[s[x]];
    }
  } else {
    for (int x = 0; x < iWidth; x++) {
      dest[x] = pusPalette[s[x]];
    }
  }
}

void gifTask(void *pvParameters) {
  if (gifBuffer == NULL) {
    vTaskDelete(NULL);
    return;
  }

  // 从 8MB 内存里划出画布
  frameBuf = (uint16_t *)ps_malloc(240 * 240 * 2);
  if (frameBuf)
    memset(frameBuf, 0, 240 * 240 * 2);

  // ★ 核心修复：把 BIG_ENDIAN_PIXELS 改为 LITTLE_ENDIAN_PIXELS 修复色彩错乱！
  gif.begin(LITTLE_ENDIAN_PIXELS);

  while (1) {
    if (gif.open(gifBuffer, gifSize, GIFDraw)) {
      int delayMs = 0;
      while (gif.playFrame(true, &delayMs)) {
        if (frameBuf)
          tft.drawRGBBitmap(0, 0, frameBuf, 240, 240);
        if (delayMs < 15)
          delayMs = 15;
        vTaskDelay(delayMs / portTICK_PERIOD_MS);
      }
      gif.close();
    } else {
      vTaskDelay(100 / portTICK_PERIOD_MS);
    }
  }
}

// ==========================================
// 3. Wi-Fi 与全局控制变量
// ==========================================
const char *ssid = "furjay";
const char *password = "Fu070311";

WebServer server(80);
bool wifiModeEnabled = false;
volatile bool isUploading = false;
volatile bool requestAudioStop = false;
volatile bool audioStoppedForSync = false;
volatile bool uploadFinished = false;

volatile int requestWebPlayIndex = -1;
volatile bool isAudioPaused = false;
volatile bool requestNext = false;
volatile bool requestPrev = false;

String uploadFilename = "";
uint32_t uploadTotalSize = 0;
volatile bool hasTriggeredPlay = false;

// ==========================================
// 4. 音频及 UI 变量
// ==========================================
Adafruit_NeoPixel pixels(NUM_LEDS, RGB_LED_PIN, NEO_GRB + NEO_KHZ800);
uint16_t rainbowHue = 0;
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE, I2C_SCL,
                                         I2C_SDA);

enum UIState { UI_PLAYING_VINYL, UI_PLAYING_WAVE, UI_MENU_LIST, UI_WIFI_MODE };
UIState currentState = UI_PLAYING_VINYL;
enum PlayMode { MODE_SEQ, MODE_SINGLE, MODE_RANDOM };
PlayMode currentMode = MODE_SEQ;

AudioGeneratorMP3 *mp3 = NULL;
AudioGeneratorFLAC *flac = NULL;
AudioFileSourceFS *file = NULL;
AudioFileSourceID3 *id3 = NULL;
AudioOutputI2S *out = NULL;

bool isLiveStreaming = false;

#define MAX_SONGS 200
String playlist[MAX_SONGS];
int songCount = 0;
int currentSongIndex = 0;
int menuScrollIndex = 0;
float currentVolume = 0.3;

void printMemoryStatus(const char *triggerReason) {
  Serial.printf("\n=== 系统状态 [%s] ===\n", triggerReason);
  if (isLiveStreaming) {
    Serial.println("▶ 当前播放: [PC 实时推流]");
  } else if (songCount > 0 && currentSongIndex >= 0 &&
             currentSongIndex < songCount) {
    String name = playlist[currentSongIndex];
    if (name.startsWith("/"))
      name = name.substring(1);
    Serial.printf("▶ 当前播放: %s\n", name.c_str());
  } else {
    Serial.println("▶ 当前播放: [未播放或就绪状态]");
  }
  float heapKB = ESP.getFreeHeap() / 1024.0;
  Serial.printf("■ 空闲 SRAM: %.2f KB\n", heapKB);
  if (psramFound()) {
    float psramKB = ESP.getFreePsram() / 1024.0;
    Serial.printf("■ 空闲 PSRAM: %.2f KB (约 %.2f MB)\n", psramKB,
                  psramKB / 1024.0);
  }
  Serial.println("==================================");
}

// ==========================================
// 5. 内存自适应缓冲
// ==========================================
class PSRAMStreamBuffer {
public:
  uint8_t *buffer;
  volatile uint32_t head, tail;
  uint32_t size;
  volatile bool eof;
  volatile bool abort_flag;

  PSRAMStreamBuffer(uint32_t req_size) {
    head = 0;
    tail = 0;
    eof = false;
    abort_flag = false;
    buffer = NULL;
    size = 0;
    if (psramFound()) {
      buffer = (uint8_t *)ps_malloc(req_size);
      if (buffer)
        size = req_size;
      else {
        buffer = (uint8_t *)ps_malloc(128 * 1024);
        if (buffer)
          size = 128 * 1024;
      }
    }
    if (!buffer) {
      buffer = (uint8_t *)malloc(16 * 1024);
      if (buffer)
        size = 16 * 1024;
    }
  }
  ~PSRAMStreamBuffer() {
    if (buffer)
      free(buffer);
  }
  uint32_t available() { return head - tail; }
  uint32_t space() { return size - (head - tail); }

  void write(const uint8_t *data, uint32_t len) {
    if (!buffer || size == 0)
      return;
    uint32_t written = 0;
    while (written < len) {
      if (abort_flag)
        return;
      uint32_t sp = space();
      if (sp > 0) {
        uint32_t chunk = (len - written) > sp ? sp : (len - written);
        uint32_t h = head % size;
        uint32_t to_end = size - h;
        if (chunk > to_end) {
          memcpy(buffer + h, data + written, to_end);
          memcpy(buffer, data + written + to_end, chunk - to_end);
        } else
          memcpy(buffer + h, data + written, chunk);
        head += chunk;
        written += chunk;
      } else
        vTaskDelay(2 / portTICK_PERIOD_MS);
    }
  }

  uint32_t read(uint8_t *data, uint32_t len) {
    if (!buffer || size == 0)
      return 0;
    uint32_t r = 0;
    while (r < len) {
      if (abort_flag)
        return r;
      uint32_t av = available();
      if (av > 0) {
        uint32_t chunk = (len - r) > av ? av : (len - r);
        uint32_t t = tail % size;
        uint32_t to_end = size - t;
        if (chunk > to_end) {
          memcpy(data + r, buffer + t, to_end);
          memcpy(data + r + to_end, buffer, chunk - to_end);
        } else
          memcpy(data + r, buffer + t, chunk);
        tail += chunk;
        r += chunk;
      } else {
        if (eof)
          break;
        vTaskDelay(2 / portTICK_PERIOD_MS);
      }
    }
    return r;
  }
};

class AudioFileSourcePCStream : public AudioFileSource {
public:
  PSRAMStreamBuffer *ring;
  uint32_t position;
  AudioFileSourcePCStream(PSRAMStreamBuffer *r) {
    ring = r;
    position = 0;
  }
  virtual ~AudioFileSourcePCStream() {}
  virtual bool open(const char *url) override { return true; }
  virtual uint32_t read(void *data, uint32_t len) override {
    uint32_t r = ring->read((uint8_t *)data, len);
    position += r;
    return r;
  }
  virtual bool seek(int32_t pos, int dir) override {
    int32_t absolute_pos = (dir == SEEK_SET) ? pos : (position + pos);
    if (absolute_pos < position) {
      uint32_t oldest_valid =
          (ring->head > ring->size) ? (ring->head - ring->size) : 0;
      if (absolute_pos >= oldest_valid) {
        ring->tail = absolute_pos;
        position = absolute_pos;
        return true;
      }
      return false;
    }
    if (absolute_pos > position) {
      uint32_t skip = absolute_pos - position;
      uint8_t dump[128];
      while (skip > 0) {
        if (ring->abort_flag)
          return false;
        uint32_t toRead = skip > sizeof(dump) ? sizeof(dump) : skip;
        uint32_t r = ring->read(dump, toRead);
        if (r == 0 && ring->eof)
          return false;
        position += r;
        skip -= r;
      }
      return true;
    }
    return true;
  }
  virtual bool close() override { return true; }
  virtual bool isOpen() override { return true; }
  virtual uint32_t getSize() override { return 0; }
  virtual uint32_t getPos() override { return position; }
};

PSRAMStreamBuffer *pcStreamRing = NULL;
AudioFileSourcePCStream *pcStreamSource = NULL;
volatile bool requestPCStreamPlay = false;

// ==========================================
// 6. 前端网页 UI
// ==========================================
const char *index_html = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <title>C.H. Postal - Audio Terminal</title>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <style>
    body { margin: 0; font-family: 'Palatino Linotype', 'Georgia', serif; color: #f0e6d2; background: linear-gradient(-45deg, #0d0612, #140d18, #0a0d1a, #110e14); background-size: 400% 400%; animation: gradientBG 20s ease infinite; min-height: 100vh; padding: 40px 15px; display: flex; justify-content: flex-start; position: relative; }
    body::before { content: ""; position: fixed; top: 0; left: 0; width: 100vw; height: 100vh; background: url('/bg.jpg') center/cover no-repeat; opacity: 0.75; z-index: 0; pointer-events: none; }
    @keyframes gradientBG { 0% { background-position: 0% 50%; } 50% { background-position: 100% 50%; } 100% { background-position: 0% 50%; } }
    .container { max-width: 520px; width: 100%; position: relative; z-index: 1; margin-left: 12vw; }
    @media (max-width: 850px) { body { justify-content: center; } .container { margin-left: 0; } }
    h1 { font-size: 1.8rem; letter-spacing: 4px; margin-bottom: 5px; text-align: center; background: linear-gradient(90deg, #e6c875 0%, #fff0a8 50%, #e6c875 100%); -webkit-background-clip: text; -webkit-text-fill-color: transparent; text-shadow: 0px 2px 10px rgba(0, 0, 0, 0.8); font-weight: normal; }
    .subtitle { text-align: center; font-size: 0.85rem; color: #d8c3a5; letter-spacing: 2px; margin-bottom: 30px; border-bottom: 1px solid rgba(212, 175, 55, 0.3); padding-bottom: 15px; text-shadow: 0px 1px 5px rgba(0, 0, 0, 0.8); }
    .card { background: rgba(30, 20, 40, 0.15); backdrop-filter: blur(6px); -webkit-backdrop-filter: blur(6px); border: 1px solid rgba(212, 175, 55, 0.25); border-radius: 8px; padding: 25px; margin-bottom: 25px; box-shadow: 0 8px 32px 0 rgba(0, 0, 0, 0.4), inset 0 0 15px rgba(212, 175, 55, 0.05); text-align: left; transition: transform 0.4s cubic-bezier(0.25, 0.8, 0.25, 1); }
    .card:hover { transform: translateY(-2px); box-shadow: 0 12px 40px 0 rgba(0, 0, 0, 0.5), inset 0 0 20px rgba(212, 175, 55, 0.1); }
    h2 { margin-top: 0; font-size: 1.1rem; color: #e6c875; font-weight: normal; letter-spacing: 1px; display: flex; align-items: center; justify-content: center; gap: 8px; text-shadow: 0px 1px 5px rgba(0, 0, 0, 0.8); }
    input[type=file] { width: 100%; box-sizing: border-box; padding: 10px; margin: 12px 0; background: rgba(0, 0, 0, 0.15); border: 1px solid rgba(212, 175, 55, 0.2); border-radius: 4px; color: #f0e6d2; outline: none; font-family: inherit; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8); }
    input[type=file]::file-selector-button { background: rgba(212, 175, 55, 0.15); border: 1px solid rgba(212, 175, 55, 0.4); color: #e6c875; padding: 6px 12px; border-radius: 4px; cursor: pointer; transition: 0.3s; margin-right: 10px; font-family: inherit; }
    input[type=file]::file-selector-button:hover { background: rgba(212, 175, 55, 0.3); }
    button { font-family: inherit; color: #fff; border: 1px solid rgba(212, 175, 55, 0.4); padding: 12px; border-radius: 4px; letter-spacing: 1px; cursor: pointer; width: 100%; background: rgba(212, 175, 55, 0.1); transition: all 0.3s ease; text-shadow: 0 1px 3px rgba(0,0,0,0.8); }
    button:hover { background: rgba(212, 175, 55, 0.25); box-shadow: 0 0 15px rgba(212, 175, 55, 0.3); }
    button:active { transform: scale(0.98); }
    .btn-emerald { background: linear-gradient(135deg, rgba(13, 92, 62, 0.85), rgba(24, 138, 94, 0.85)); border: 1px solid rgba(39, 174, 96, 0.6); color: #e8f5e9; }
    .btn-emerald:hover { background: linear-gradient(135deg, rgba(18, 122, 83, 0.95), rgba(31, 173, 118, 0.95)); box-shadow: 0 0 20px rgba(39, 174, 96, 0.4); }
    .btn-crimson { background: rgba(139, 0, 0, 0.2); border: 1px solid rgba(139, 0, 0, 0.5); color: #ff9e9e; margin-top: 12px; }
    .btn-crimson:hover { background: rgba(139, 0, 0, 0.35); box-shadow: 0 0 15px rgba(139, 0, 0, 0.4); }
    .ctrl-btn { width: 31%; margin: 0; padding: 10px 0; background: rgba(0, 0, 0, 0.15); border-color: rgba(212, 175, 55, 0.2); color: #e6c875; }
    .ctrl-btn:hover { background: rgba(212, 175, 55, 0.2); }
    .progress-bg { background: rgba(0,0,0,0.4); border-radius: 4px; height: 8px; overflow: hidden; margin-top: 15px; display: none; border: 1px solid rgba(212, 175, 55, 0.2); }
    .progress-bar { background: linear-gradient(90deg, #d4af37, #ffdf73); width: 0%; height: 100%; transition: width 0.3s ease; box-shadow: 0 0 10px rgba(212, 175, 55, 0.5); }
    .status { margin-top: 12px; font-size: 12px; color: #d8c3a5; text-align: center; font-style: italic; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8);}
    .song-list { max-height: 250px; overflow-y: auto; background: rgba(0, 0, 0, 0.15); border-radius: 4px; padding: 10px; margin-top: 12px; border: 1px solid rgba(212, 175, 55, 0.15); }
    .song-list::-webkit-scrollbar { width: 4px; }
    .song-list::-webkit-scrollbar-thumb { background: rgba(212, 175, 55, 0.3); border-radius: 2px; }
    .song-list::-webkit-scrollbar-track { background: transparent; }
    .song-item { display: flex; justify-content: space-between; align-items: center; padding: 10px; border-bottom: 1px dashed rgba(212, 175, 55, 0.2); transition: background 0.3s; }
    .song-item:hover { background: rgba(212, 175, 55, 0.15); }
    .song-item:last-child { border-bottom: none; }
    .song-name { font-size: 13px; color: #e0d5c1; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; max-width: 70%; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8);}
    .song-item button { width: auto; padding: 5px 12px; font-size: 12px; margin: 0; background: transparent; border: 1px solid #d4af37; color: #d4af37; }
    .song-item button:hover { background: rgba(212, 175, 55, 0.8); color: #1c0d22; }
  </style>
</head>
<body onload="loadPlaylist()">
  <div class="container">
    <h1>Furjay's Audio</h1>
    <div class="subtitle">C.H. Postal Company - Audio Terminal</div>

    <div class="card" style="text-align: center;">
      <h2>✑ 远端留声控制</h2>
      <div style="display: flex; justify-content: space-between; margin-top: 18px;">
        <button class="ctrl-btn" onclick="sendCmd('prev')">上溯</button>
        <button class="ctrl-btn" onclick="sendCmd('pause')">起 / 止</button>
        <button class="ctrl-btn" onclick="sendCmd('next')">下寻</button>
      </div>
    </div>

    <div class="card">
      <h2>✦ 虚空电波投递</h2>
      <input type="file" id="pcStreamFile" accept=".mp3,.flac">
      <button class="btn-emerald" onclick="streamPC()">传递思念</button>
      <button class="btn-crimson" onclick="stopStreamPC()">折断信笺</button>
      <div id="pcStreamStatus" class="status">"无论客人在哪里，我们都会为您送达"</div>
    </div>

    <div class="card">
      <h2>✉ 记忆封存</h2>
      <input type="file" id="files" accept=".mp3,.flac" multiple>
      <button onclick="uploadQueue()">开始静默篆刻</button>
      <div class="progress-bg" id="progressBg"><div class="progress-bar" id="progressBar"></div></div>
      <div id="uploadStatus" class="status">篆刻于底层的物理印记，不染岁月</div>
    </div>

    <div class="card">
      <h2>⚜ 馆藏回音</h2>
      <button onclick="loadPlaylist()" style="margin-bottom:15px;">翻阅目录</button>
      <div class="song-list" id="playlist">
        <div style="text-align: center; color: #d8c3a5; padding: 20px; font-style: italic; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8);">正在查阅档案...</div>
      </div>
    </div>
  </div>

  <script>
    function sendCmd(cmd) { fetch('/api/control?cmd=' + cmd); }
    let streamXHR = null; 
    function streamPC() {
      var file = document.getElementById("pcStreamFile").files[0];
      if(!file) return alert("请先选择承载思念的音轨！");
      if(streamXHR) { streamXHR.abort(); streamXHR = null; }
      document.getElementById("pcStreamStatus").innerText = "⏳ 正在构建跨越星海的电波...";
      var fd = new FormData(); fd.append("data", file);
      streamXHR = new XMLHttpRequest();
      streamXHR.upload.addEventListener("progress", e => {
        document.getElementById("pcStreamStatus").innerText = "🌊 思念传输中... [底层背压稳定运作]";
        document.getElementById("pcStreamStatus").style.color = "#d4af37";
      });
      streamXHR.addEventListener("load", () => {
        document.getElementById("pcStreamStatus").innerText = "✔ 投递完毕";
        document.getElementById("pcStreamStatus").style.color = "#27ae60";
        streamXHR = null;
      });
      streamXHR.open("POST", "/play_pc"); streamXHR.send(fd);
    }
    function stopStreamPC() {
      if(streamXHR) { streamXHR.abort(); streamXHR = null; }
      sendCmd('stop'); 
      document.getElementById("pcStreamStatus").innerText = "⏹ 羁绊已切断，留声终端已重置";
      document.getElementById("pcStreamStatus").style.color = "#d8c3a5";
    }
    async function uploadQueue() {
      const files = document.getElementById("files").files;
      if(!files.length) return alert("信纸为空，请先选择文件！");
      document.getElementById("progressBg").style.display = "block";
      for(let i=0; i<files.length; i++) {
        document.getElementById("uploadStatus").innerText = `正在篆刻 [${i+1}/${files.length}]: ${files[i].name}`;
        await new Promise((resolve) => {
          let fd = new FormData(); fd.append("data", files[i]);
          let xhr = new XMLHttpRequest();
          xhr.upload.addEventListener("progress", e => {
            if(e.lengthComputable) document.getElementById("progressBar").style.width = Math.round((e.loaded / e.total) * 100) + "%";
          });
          xhr.addEventListener("load", () => resolve());
          xhr.open("POST", "/upload"); xhr.send(fd);
        });
      }
      document.getElementById("uploadStatus").innerText = "✔ 记忆封存完毕！";
      document.getElementById("uploadStatus").style.color = "#27ae60";
      setTimeout(() => { document.getElementById("progressBg").style.display = "none"; document.getElementById("progressBar").style.width = "0%"; loadPlaylist(); }, 2000);
    }
    function loadPlaylist() {
      fetch('/api/playlist').then(r=>r.json()).then(data=>{
        let html = '';
        if (data.length === 0) {
          html = '<div style="text-align: center; color: #d8c3a5; padding: 20px; font-style: italic; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8);">暂无馆藏档案</div>';
        } else {
          data.forEach(song => {
            html += `<div class="song-item"><span class="song-name" title="${song.name}">${song.name}</span><button onclick="playLocal(${song.id})">倾 听</button></div>`;
          });
        }
        document.getElementById('playlist').innerHTML = html;
      }).catch(e => {
        document.getElementById('playlist').innerHTML = '<div style="text-align: center; color: #ff9e9e; padding: 20px; text-shadow: 0px 1px 3px rgba(0, 0, 0, 0.8);">档案库失去连接，请检查终端</div>';
      });
    }
    function playLocal(id) { fetch('/api/play?id='+id); }
  </script>
</body>
</html>
)rawliteral";

// ==========================================
// 7. 音频控制与任务
// ==========================================
volatile int encoderRaw = 0;
int lastEncoderRaw = 0;
int encoderAccum = 0;
unsigned long buttonPressTime = 0;
unsigned long lastClickTime = 0;
int clickCount = 0;
bool isButtonPressed = false;
int longPressStage = 0;

#define PULSES_PER_CLICK 2
static uint8_t enc_state = 0;
static const int8_t enc_table[] = {0, 1, -1, 0,  -1, 0,  0, 1,
                                   1, 0, 0,  -1, 0,  -1, 1, 0};

void IRAM_ATTR encoderISR() {
  uint8_t curr = (digitalRead(ROT_A_PIN) << 1) | digitalRead(ROT_B_PIN);
  int8_t dir = enc_table[(enc_state << 2) | curr];
  if (dir != 0)
    encoderRaw += dir;
  enc_state = curr;
}

void stopAudio() {
  if (mp3) {
    if (mp3->isRunning())
      mp3->stop();
    delete mp3;
    mp3 = NULL;
  }
  if (flac) {
    if (flac->isRunning())
      flac->stop();
    delete flac;
    flac = NULL;
  }
  if (id3) {
    id3->close();
    delete id3;
    id3 = NULL;
  }
  if (file) {
    file->close();
    delete file;
    file = NULL;
  }
  if (pcStreamSource) {
    pcStreamSource->close();
    delete pcStreamSource;
    pcStreamSource = NULL;
  }
  if (pcStreamRing) {
    PSRAMStreamBuffer *tempRing = pcStreamRing;
    pcStreamRing = NULL;
    tempRing->abort_flag = true;
    vTaskDelay(20 / portTICK_PERIOD_MS);
    delete tempRing;
  }
  isLiveStreaming = false;
  isAudioPaused = false;
}

void playSong(int index) {
  if (index < 0 || index >= songCount || songCount == 0)
    return;
  stopAudio();
  String filePath = playlist[index];
  if (!filePath.startsWith("/"))
    filePath = "/" + filePath;
  file = new AudioFileSourceFS(SD_MMC, filePath.c_str());
  id3 = new AudioFileSourceID3(file);
  String lowerPath = filePath;
  lowerPath.toLowerCase();
  if (lowerPath.endsWith(".mp3")) {
    mp3 = new AudioGeneratorMP3();
    mp3->begin(id3, out);
  } else if (lowerPath.endsWith(".flac")) {
    flac = new AudioGeneratorFLAC();
    flac->begin(id3, out);
  }
  currentSongIndex = index;
  if (currentState == UI_WIFI_MODE)
    currentState = UI_PLAYING_WAVE;
  printMemoryStatus("本地切歌加载完毕");
}

void scanSDCard() {
  songCount = 0;
  File dir = SD_MMC.open("/");
  if (!dir)
    return;
  File entry = dir.openNextFile();
  while (entry && songCount < MAX_SONGS) {
    if (!entry.isDirectory()) {
      String fileName = String(entry.name());
      String lowerName = fileName;
      lowerName.toLowerCase();
      if (lowerName.endsWith(".mp3") || lowerName.endsWith(".flac")) {
        playlist[songCount] = fileName;
        songCount++;
      }
    }
    entry = dir.openNextFile();
  }
  dir.close();
}

// ==========================================
// 8. UI 绘制函数
// ==========================================
void drawPlayModeIcon() {
  u8g2.setFont(u8g2_font_5x7_tr);
  if (currentMode == MODE_SEQ)
    u8g2.drawStr(0, 7, "SEQ");
  else if (currentMode == MODE_SINGLE)
    u8g2.drawStr(0, 7, "ONE");
  else if (currentMode == MODE_RANDOM)
    u8g2.drawStr(0, 7, "RND");
}

String getPlayingTitle() {
  if (isLiveStreaming && pcStreamSource) {
    String name = uploadFilename;
    if (name.startsWith("/"))
      name = name.substring(1);
    return name;
  }
  if (isLiveStreaming)
    return "LIVE STREAM";
  if (currentSongIndex < 0 || currentSongIndex >= songCount)
    return "Unknown";
  return playlist[currentSongIndex];
}

void drawVolumeBar(int x, int y, int h, float vol) {
  u8g2.drawFrame(x, y, 6, h);
  int fillH = vol * (h - 2);
  if (fillH > 0)
    u8g2.drawBox(x + 1, y + h - 1 - fillH, 4, fillH);
  u8g2.drawLine(x + 3, y + h + 2, x + 3, y + h + 6);
  u8g2.drawLine(x + 1, y + h + 4, x + 5, y + h + 4);
  u8g2.drawLine(x + 1, y + h + 6, x + 5, y + h + 6);
}

void drawProgressBar(int y) {
  int barX = 10, barW = 108, barH = 4;
  u8g2.drawFrame(barX, y, barW, barH);
  if (isLiveStreaming) {
    u8g2.drawBox(barX + 1 + ((millis() / 20) % barW), y + 1, 4, barH - 2);
    return;
  }
  bool isPlaying = (mp3 && mp3->isRunning()) || (flac && flac->isRunning());
  if (isPlaying && id3) {
    uint32_t currentPos = id3->getPos();
    uint32_t totalSize = id3->getSize();
    float progress = totalSize > 0 ? (float)currentPos / totalSize : 0.0;
    if (progress > 1.0)
      progress = 1.0;
    int filledW = progress * (barW - 2);
    if (filledW > 0)
      u8g2.drawBox(barX + 1, y + 1, filledW, barH - 2);
  }
}

void drawUI() {
  if (isUploading) {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(10, 20, "Writing to SD...");
    String shortName = uploadFilename;
    if (shortName.length() > 18)
      shortName = shortName.substring(0, 18) + "..";
    u8g2.drawStr(10, 38, shortName.c_str());
    char sizeStr[32];
    sprintf(sizeStr, "Written: %.2f MB", uploadTotalSize / 1024.0 / 1024.0);
    u8g2.drawStr(10, 56, sizeStr);
    u8g2.sendBuffer();
    return;
  }
  if (!isAudioPaused) {
    for (int i = 0; i < 5; i++) {
      if (mp3 && mp3->isRunning())
        mp3->loop();
      if (flac && flac->isRunning())
        flac->loop();
    }
  }
  u8g2.clearBuffer();
  unsigned long t = millis();
  String playingTitle = getPlayingTitle();
  if (isAudioPaused)
    playingTitle = "[PAUSED] " + playingTitle;
  if (playingTitle.length() > 18)
    playingTitle = playingTitle.substring(0, 16) + "..";
  int titleW = u8g2.getStrWidth(playingTitle.c_str());

  if (currentState == UI_MENU_LIST) {
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr((128 - u8g2.getStrWidth("PLAYLIST")) / 2, 9, "PLAYLIST");
    u8g2.drawLine(0, 11, 128, 11);
    int startIdx = menuScrollIndex - 2;
    if (startIdx < 0)
      startIdx = 0;
    if (songCount > 4 && startIdx > songCount - 4)
      startIdx = songCount - 4;
    for (int i = 0; i < 4; i++) {
      int listIdx = startIdx + i;
      if (listIdx >= songCount)
        break;
      int yPos = 24 + i * 12;
      String cleanName = playlist[listIdx];
      if (cleanName.startsWith("/"))
        cleanName = cleanName.substring(1);
      if (cleanName.length() > 18)
        cleanName = cleanName.substring(0, 16) + "..";
      if (listIdx == menuScrollIndex) {
        u8g2.drawBox(0, yPos - 9, 128, 11);
        u8g2.setDrawColor(0);
        u8g2.drawStr(2, yPos, ("> " + cleanName).c_str());
        u8g2.setDrawColor(1);
      } else
        u8g2.drawStr(12, yPos, cleanName.c_str());
    }
  } else if (currentState == UI_WIFI_MODE) {
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(0, 10, "Wi-Fi Mode (Active)");
    u8g2.drawLine(0, 12, 128, 12);
    if (WiFi.status() == WL_CONNECTED) {
      u8g2.drawStr(10, 25, "URL:");
      u8g2.drawStr(10, 38, "furjay.local");
      u8g2.drawStr(10, 50, WiFi.localIP().toString().c_str());
      u8g2.drawStr(10, 62, "Click -> Hide IP");
    } else
      u8g2.drawStr(10, 35, "Connecting AP...");
  } else if (currentState == UI_PLAYING_VINYL) {
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr((128 - titleW) / 2, 9, playingTitle.c_str());
    drawPlayModeIcon();
    int cx = 48, cy = 34;
    u8g2.drawCircle(cx, cy, 21);
    u8g2.drawCircle(cx, cy, 20);
    u8g2.drawCircle(cx, cy, 15);
    u8g2.drawDisc(cx, cy, 6);
    for (int angle = 0; angle < 360; angle += 45) {
      float rad = angle * PI / 180.0;
      u8g2.drawLine(cx + 8 * cos(rad), cy + 8 * sin(rad), cx + 19 * cos(rad),
                    cy + 19 * sin(rad));
    }
    float spinAngle = isAudioPaused ? 0 : t * 0.003;
    u8g2.drawLine(cx, cy, cx + 17 * cos(spinAngle), cy + 17 * sin(spinAngle));
    u8g2.drawLine(96, 16, cx + 6, cy - 10);
    u8g2.drawCircle(96, 16, 3);
    drawVolumeBar(118, 15, 36, currentVolume);
    drawProgressBar(58);
  } else if (currentState == UI_PLAYING_WAVE) {
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr((128 - titleW) / 2, 9, playingTitle.c_str());
    drawPlayModeIcon();
    int baseY = 54;
    float t_slow = t * 0.005, t_fast = t * 0.015;
    int points[65];
    for (int i = 0; i <= 64; i++) {
      int x = i * 2;
      float y =
          isAudioPaused
              ? 0
              : (sin(t_slow + x * 0.04) * 7.0 + sin(t_fast + x * 0.08) * 3.0);
      points[i] = baseY - (int)(y + 7);
    }
    for (int i = 0; i < 64; i++) {
      int px = i * 2;
      u8g2.drawLine(px, points[i], px + 2, points[i + 1]);
      if (i % 2 == 0)
        u8g2.drawLine(px, points[i], px, baseY);
    }
    drawProgressBar(58);
    drawVolumeBar(122, 10, 32, currentVolume);
  }
  u8g2.sendBuffer();
}

void handleInput() {
  int diff = encoderRaw - lastEncoderRaw;
  if (diff != 0) {
    lastEncoderRaw = encoderRaw;
    encoderAccum += diff;
    int steps = encoderAccum / PULSES_PER_CLICK;
    if (steps != 0) {
      encoderAccum %= PULSES_PER_CLICK;
      int dir = (steps > 0) ? 1 : -1;
      for (int i = 0; i < abs(steps); i++) {
        if (currentState == UI_MENU_LIST) {
          menuScrollIndex += dir;
          if (menuScrollIndex < 0)
            menuScrollIndex = songCount - 1;
          if (menuScrollIndex >= songCount)
            menuScrollIndex = 0;
        } else {
          currentVolume += dir * 0.02;
          if (currentVolume < 0.0)
            currentVolume = 0.0;
          if (currentVolume > 1.0)
            currentVolume = 1.0;
          if (out)
            out->SetGain(currentVolume);
        }
      }
    }
  }

  bool btnState = (digitalRead(ROT_SW_PIN) == LOW);
  unsigned long now = millis();
  if (btnState && !isButtonPressed) {
    isButtonPressed = true;
    buttonPressTime = now;
    longPressStage = 0;
  }
  if (isButtonPressed) {
    unsigned long holdTime = now - buttonPressTime;
    if (holdTime > 6000 && longPressStage == 2) {
      longPressStage = 3;
      stopAudio();
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_6x10_tr);
      u8g2.drawStr(25, 36, "Powering Off...");
      u8g2.sendBuffer();
      delay(500);
      digitalWrite(NMOS_EN_PIN, LOW);
      while (1)
        ;
    } else if (holdTime > 4000 && longPressStage == 1) {
      longPressStage = 2;
      wifiModeEnabled = !wifiModeEnabled;
      currentState = wifiModeEnabled ? UI_WIFI_MODE : UI_PLAYING_VINYL;
    } else if (holdTime > 2000 && longPressStage == 0) {
      longPressStage = 1;
      currentState = UI_MENU_LIST;
    }
  }
  if (!btnState && isButtonPressed) {
    isButtonPressed = false;
    if (longPressStage == 0) {
      clickCount++;
      lastClickTime = now;
    }
  }
  if (clickCount > 0 && (now - lastClickTime > 350)) {
    if (clickCount == 1) {
      if (currentState == UI_WIFI_MODE)
        currentState = UI_PLAYING_VINYL;
      else if (currentState == UI_MENU_LIST) {
        currentState = UI_PLAYING_VINYL;
        playSong(menuScrollIndex);
      } else
        currentState = (currentState == UI_PLAYING_VINYL) ? UI_PLAYING_WAVE
                                                          : UI_PLAYING_VINYL;
    } else if (clickCount == 2) {
      if (!isLiveStreaming && currentState != UI_WIFI_MODE)
        requestNext = true;
    } else if (clickCount == 3) {
      if (!isLiveStreaming && currentState != UI_WIFI_MODE)
        requestPrev = true;
    } else if (clickCount == 4) {
      currentMode = (PlayMode)((currentMode + 1) % 3);
    }
    clickCount = 0;
  }
}

// ==========================================
// 9. 网络服务
// ==========================================
File uploadFile;
void initWebServerRoutes() {
  server.on("/", HTTP_GET, []() { server.send(200, "text/html", index_html); });
  server.on("/bg.jpg", HTTP_GET, []() {
    File bgFile = SD_MMC.open("/bg.jpg", FILE_READ);
    if (bgFile) {
      server.streamFile(bgFile, "image/jpeg");
      bgFile.close();
    } else
      server.send(404, "text/plain", "Background Image Not Found");
  });
  server.on("/api/control", HTTP_GET, []() {
    if (server.hasArg("cmd")) {
      String cmd = server.arg("cmd");
      if (cmd == "next")
        requestNext = true;
      else if (cmd == "prev")
        requestPrev = true;
      else if (cmd == "pause")
        isAudioPaused = !isAudioPaused;
      else if (cmd == "stop")
        requestAudioStop = true;
    }
    server.send(200, "text/plain", "OK");
  });
  server.on("/api/playlist", HTTP_GET, []() {
    String json = "[";
    for (int i = 0; i < songCount; i++) {
      json += "{\"id\":" + String(i) + ",\"name\":\"" + playlist[i] + "\"}";
      if (i < songCount - 1)
        json += ",";
    }
    json += "]";
    server.send(200, "application/json", json);
  });
  server.on("/api/play", HTTP_GET, []() {
    if (server.hasArg("id")) {
      requestWebPlayIndex = server.arg("id").toInt();
      server.send(200, "text/plain", "Playing");
    } else
      server.send(400, "text/plain", "Error");
  });
  server.on(
      "/play_pc", HTTP_POST,
      []() {
        server.send(200, "text/plain", "Stream Ended");
        if (pcStreamRing)
          pcStreamRing->eof = true;
        if (!hasTriggeredPlay) {
          hasTriggeredPlay = true;
          requestPCStreamPlay = true;
        }
      },
      []() {
        HTTPUpload &upload = server.upload();
        if (upload.status == UPLOAD_FILE_START) {
          PSRAMStreamBuffer *tempRing = pcStreamRing;
          pcStreamRing = NULL;
          if (tempRing)
            tempRing->abort_flag = true;
          requestAudioStop = true;
          while (!audioStoppedForSync)
            vTaskDelay(10 / portTICK_PERIOD_MS);
          if (tempRing)
            delete tempRing;
          pcStreamRing = new PSRAMStreamBuffer(2 * 1024 * 1024);
          uploadFilename = upload.filename;
          uploadTotalSize = 0;
          hasTriggeredPlay = false;
        } else if (upload.status == UPLOAD_FILE_WRITE) {
          if (pcStreamRing) {
            pcStreamRing->write(upload.buf, upload.currentSize);
            uploadTotalSize += upload.currentSize;
            if (uploadTotalSize > 128 * 1024 && !hasTriggeredPlay) {
              hasTriggeredPlay = true;
              requestPCStreamPlay = true;
            }
          }
        } else if (upload.status == UPLOAD_FILE_END) {
          if (pcStreamRing)
            pcStreamRing->eof = true;
          if (!hasTriggeredPlay) {
            hasTriggeredPlay = true;
            requestPCStreamPlay = true;
          }
        }
      });
  server.on(
      "/upload", HTTP_POST,
      []() {
        server.send(200, "text/plain", "Uploaded");
        isUploading = false;
        uploadFinished = true;
      },
      []() {
        HTTPUpload &upload = server.upload();
        if (upload.status == UPLOAD_FILE_START) {
          isUploading = true;
          uploadTotalSize = 0;
          uploadFilename = upload.filename;
          if (!uploadFilename.startsWith("/"))
            uploadFilename = "/" + uploadFilename;
          if (pcStreamRing)
            pcStreamRing->abort_flag = true;
          requestAudioStop = true;
          while (!audioStoppedForSync)
            vTaskDelay(10 / portTICK_PERIOD_MS);
          uploadFile = SD_MMC.open(uploadFilename, FILE_WRITE);
        } else if (upload.status == UPLOAD_FILE_WRITE) {
          if (uploadFile) {
            uploadFile.write(upload.buf, upload.currentSize);
            uploadTotalSize += upload.currentSize;
          }
        } else if (upload.status == UPLOAD_FILE_END) {
          if (uploadFile)
            uploadFile.close();
        }
      });
}

void networkTask(void *pvParameters) {
  bool isServerRunning = false;
  initWebServerRoutes();
  WiFi.setHostname("furjay");
  while (1) {
    if (wifiModeEnabled) {
      if (WiFi.status() != WL_CONNECTED) {
        WiFi.begin(ssid, password);
        while (WiFi.status() != WL_CONNECTED && wifiModeEnabled)
          vTaskDelay(500 / portTICK_PERIOD_MS);
      }
      if (WiFi.status() == WL_CONNECTED && !isServerRunning) {
        server.begin();
        isServerRunning = true;
        if (MDNS.begin("furjay")) {
          Serial.println("mDNS started: furjay.local");
          MDNS.addService("http", "tcp", 80);
        }
      }
      if (isServerRunning)
        server.handleClient();
    } else {
      if (isServerRunning) {
        server.stop();
        WiFi.disconnect();
        isServerRunning = false;
      }
    }
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// ==========================================
// 10. 初始化
// ==========================================
void setup() {
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, LOW);

  Serial.begin(115200);
  delay(500);

  // ★ 掌握底层的命脉
  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);

  u8g2.setI2CAddress(0x78);
  u8g2.begin();
  u8g2.setBusClock(1000000);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB08_tr);
  u8g2.drawStr(10, 30, "Furjay's Player");
  u8g2.sendBuffer();

  pixels.begin();
  pixels.setPixelColor(0, pixels.Color(100, 100, 0));
  pixels.show();

  pinMode(NMOS_EN_PIN, OUTPUT);
  digitalWrite(NMOS_EN_PIN, HIGH);
  pinMode(SD_EN_PIN, OUTPUT);
  digitalWrite(SD_EN_PIN, HIGH);
  delay(150);

  SD_MMC.setPins(SD_MMC_CLK, SD_MMC_CMD, SD_MMC_D0, SD_MMC_D1, SD_MMC_D2,
                 SD_MMC_D3);
  if (!SD_MMC.begin("/sdcard", false)) {
    Serial.println("❌ SD卡挂载失败！");
    while (1)
      ;
  }
  scanSDCard();

  File gifFile = SD_MMC.open("/violet.gif", FILE_READ);
  if (gifFile) {
    gifSize = gifFile.size();
    gifBuffer = (uint8_t *)ps_malloc(gifSize);
    if (gifBuffer) {
      Serial.printf("⏳ 正在装载 GIF 到 PSRAM (%.2f MB)...\n",
                    gifSize / 1024.0 / 1024.0);
      size_t chunk = 4096;
      uint8_t *tempChunk = (uint8_t *)malloc(chunk);
      if (tempChunk) {
        size_t bytesRead = 0;
        while (bytesRead < gifSize) {
          size_t toRead =
              (gifSize - bytesRead) > chunk ? chunk : (gifSize - bytesRead);
          gifFile.read(tempChunk, toRead);
          memcpy(gifBuffer + bytesRead, tempChunk, toRead);
          bytesRead += toRead;
        }
        free(tempChunk);
        Serial.println("✅ GIF 装载完毕！");
      }
    }
    gifFile.close();
  }

  if (gifBuffer != NULL) {
    tft.init(240, 240);

    // ★ 核心修复：强制开启（或关闭）屏幕色彩反转，干掉过曝的底片光斑！
    tft.invertDisplay(true);

    tft.setSPISpeed(40000000);
    tft.setRotation(2);
    tft.fillScreen(ST77XX_BLACK);

    xTaskCreatePinnedToCore(gifTask, "GifTask", 8192, NULL, 1, NULL, 0);
  }

  pinMode(ROT_A_PIN, INPUT_PULLUP);
  pinMode(ROT_B_PIN, INPUT_PULLUP);
  pinMode(ROT_SW_PIN, INPUT_PULLUP);
  enc_state = (digitalRead(ROT_A_PIN) << 1) | digitalRead(ROT_B_PIN);
  attachInterrupt(digitalPinToInterrupt(ROT_A_PIN), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ROT_B_PIN), encoderISR, CHANGE);

  out = new AudioOutputI2S();
  out->SetPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  out->SetGain(currentVolume);

  xTaskCreatePinnedToCore(networkTask, "NetworkTask", 8192, NULL, 1, NULL, 0);

  digitalWrite(TFT_BL, HIGH);

  if (songCount > 0) {
    int startIndex = 0;
    String targetSong = "Sincerely.mp3";
    for (int i = 0; i < songCount; i++) {
      String cleanName = playlist[i];
      if (cleanName.startsWith("/"))
        cleanName = cleanName.substring(1);
      if (cleanName.equalsIgnoreCase(targetSong)) {
        startIndex = i;
        break;
      }
    }
    playSong(startIndex);
  }
}

void loop() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == 'f' || c == 'F')
      printMemoryStatus("串口手动发 f 查询触发");
  }

  if (requestNext) {
    requestNext = false;
    if (!isLiveStreaming && currentState != UI_WIFI_MODE) {
      int nextSong = (currentSongIndex + 1) % songCount;
      if (currentMode == MODE_RANDOM && songCount > 1)
        nextSong = random(songCount);
      playSong(nextSong);
    }
  }
  if (requestPrev) {
    requestPrev = false;
    if (!isLiveStreaming && currentState != UI_WIFI_MODE) {
      int prevSong = (currentSongIndex - 1 + songCount) % songCount;
      if (currentMode == MODE_RANDOM && songCount > 1)
        prevSong = random(songCount);
      playSong(prevSong);
    }
  }

  if (requestWebPlayIndex >= 0) {
    playSong(requestWebPlayIndex);
    requestWebPlayIndex = -1;
  }
  if (requestAudioStop) {
    stopAudio();
    audioStoppedForSync = true;
    requestAudioStop = false;
  }

  if (requestPCStreamPlay) {
    requestPCStreamPlay = false;
    pcStreamSource = new AudioFileSourcePCStream(pcStreamRing);
    id3 = new AudioFileSourceID3(pcStreamSource);
    String lowerUrl = uploadFilename;
    lowerUrl.toLowerCase();
    bool success = false;
    if (lowerUrl.endsWith(".flac")) {
      flac = new AudioGeneratorFLAC();
      success = flac->begin(id3, out);
    } else {
      mp3 = new AudioGeneratorMP3();
      success = mp3->begin(id3, out);
    }
    if (success) {
      isLiveStreaming = true;
      currentState = UI_PLAYING_WAVE;
      printMemoryStatus("PC 推流解码成功启动");
    } else {
      Serial.println("❌ PC 推流解码失败，将自动释放所有占用内存");
      stopAudio();
    }
  }

  if (uploadFinished) {
    scanSDCard();
    if (!isLiveStreaming)
      playSong(currentSongIndex);
    uploadFinished = false;
    audioStoppedForSync = false;
  }
  if (isUploading) {
    static unsigned long lastDraw = 0;
    if (millis() - lastDraw > 100) {
      lastDraw = millis();
      drawUI();
    }
    return;
  }

  bool isFinished = false;
  if (!isAudioPaused) {
    if (mp3 && mp3->isRunning()) {
      if (!mp3->loop())
        isFinished = true;
    } else if (flac && flac->isRunning()) {
      if (!flac->loop())
        isFinished = true;
    }
  }

  if (isFinished) {
    if (isLiveStreaming) {
      stopAudio();
      printMemoryStatus("PC 实时推流正常播毕");
    } else {
      // ★ 修复：加入严谨的播放模式判断状态机
      int targetIndex = currentSongIndex;

      if (currentMode == MODE_SEQ) {
        // 列表循环：正常 +1
        targetIndex = (currentSongIndex + 1) % songCount;
      } else if (currentMode == MODE_RANDOM && songCount > 1) {
        // 随机播放：取随机数
        targetIndex = random(songCount);
      } else if (currentMode == MODE_SINGLE) {
        // ★ 单曲循环：死死锁住当前索引，不变！
        targetIndex = currentSongIndex;
      }

      playSong(targetIndex);
    }
  }

  handleInput();
  static unsigned long lastDraw = 0;
  if (millis() - lastDraw > 100) {
    lastDraw = millis();
    drawUI();
  }
  static unsigned long lastRainbowUpdate = 0;
  if (millis() - lastRainbowUpdate > 40) {
    lastRainbowUpdate = millis();
    pixels.setPixelColor(0, pixels.ColorHSV(rainbowHue, 255, 255));
    pixels.show();
    rainbowHue += 100;
  }
}