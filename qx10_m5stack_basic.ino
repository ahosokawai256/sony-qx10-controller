// DSC-QX10 live view controller for M5Stack Basic
//
// - Connects to the QX10 Wi-Fi (normal WPA2 access point).
// - Shows live view JPEG frames scaled to the 320x240 display.
// - Button A: zoom out (hold)   Button B: shutter   Button C: zoom in (hold)
//
// Setup: fill in QX_PASSWORD below (inside the QX10 battery cover),
// install the M5Unified library, select the M5Stack Basic board, upload.
// Turn the QX10 on first. Serial monitor: 115200 bps.
//
// Live view frame format (Sony Camera Remote API):
//   common header 8 bytes (starts 0xFF), payload header 128 bytes
//   (starts 24 35 68 79), JPEG size in payload bytes 4-6 (big endian),
//   padding size in payload byte 7, then JPEG data + padding.

#include <M5Unified.h>
#include <WiFi.h>
#include <HTTPClient.h>

// ===== Fill in your camera's password =====
static const char* QX_SSID     = "DIRECT-XXXX:DSC-QX10";
static const char* QX_PASSWORD = "YOUR_QX10_PASSWORD";
// ==========================================

static const char* API_URL = "http://10.0.0.1:10000/sony/camera";
static int apiId = 0;
static WiFiClient stream;
static uint8_t* jpgBuf = nullptr;
static size_t jpgBufSize = 0;
static uint32_t frameCount = 0;
static uint32_t fpsWindowStart = 0;
static bool zooming = false;

static String cameraCall(const char* method, const char* params = "[]") {
  HTTPClient http;
  http.setTimeout(5000);
  http.begin(API_URL);
  http.addHeader("Content-Type", "text/plain");
  http.addHeader("X-Requested-With", "com.sony.playmemories.mobile");
  String body = String("{\"method\":\"") + method +
                "\",\"params\":" + params +
                ",\"id\":" + String(++apiId) + ",\"version\":\"1.0\"}";
  int code = http.POST(body);
  String resp = (code > 0) ? http.getString() : String("HTTP error ") + code;
  http.end();
  Serial.printf("%s -> %s\n", method, resp.c_str());
  return resp;
}

static bool readExact(uint8_t* buf, size_t len, uint32_t timeoutMs = 3000) {
  size_t got = 0;
  uint32_t start = millis();
  while (got < len) {
    if (!stream.connected()) return false;
    int avail = stream.available();
    if (avail > 0) {
      int r = stream.read(buf + got, min((size_t)avail, len - got));
      if (r > 0) { got += r; start = millis(); }
    } else {
      if (millis() - start > timeoutMs) return false;
      delay(1);
    }
  }
  return true;
}

static bool startStream() {
  String resp = cameraCall("startLiveview");
  // Response: {"result":["http://10.0.0.1:10000/liveview/liveviewstream?..."]}
  int p = resp.indexOf("http://");
  if (p < 0) { Serial.println("startLiveview: no URL"); return false; }
  int q = resp.indexOf('"', p);
  String url = resp.substring(p, q);
  Serial.println("Liveview URL: " + url);

  // Parse host:port/path (camera URL is plain http).
  String rest = url.substring(7);
  int slash = rest.indexOf('/');
  String hostport = rest.substring(0, slash);
  String path = rest.substring(slash);
  int colon = hostport.indexOf(':');
  String host = (colon >= 0) ? hostport.substring(0, colon) : hostport;
  int port = (colon >= 0) ? hostport.substring(colon + 1).toInt() : 80;

  stream.stop();
  if (!stream.connect(host.c_str(), port)) {
    Serial.println("stream connect failed");
    return false;
  }
  // HTTP/1.0 avoids chunked transfer encoding, which raw socket
  // reading would otherwise have to de-chunk (chunk sizes showed up
  // as "bad common header 38" = '8').
  stream.printf("GET %s HTTP/1.0\r\nHost: %s\r\n"
                "Accept: */*\r\n"
                "X-Requested-With: com.sony.playmemories.mobile\r\n"
                "\r\n", path.c_str(), hostport.c_str());

  // Skip HTTP response headers (echoed to serial for diagnosis).
  String line;
  uint32_t start = millis();
  while (millis() - start < 5000) {
    if (stream.available()) {
      line = stream.readStringUntil('\n');
      Serial.print("HDR: " + line);
      if (line == "\r" || line.length() == 0) break;
    } else {
      delay(1);
    }
  }
  Serial.println("stream started");
  return true;
}

// Read one live view frame; draw it if draw=true. Returns false on
// stream error (caller should restart the stream).
static bool pumpFrame(bool draw) {
  uint8_t common[8];
  if (!readExact(common, 8)) return false;
  if (common[0] != 0xFF) {
    Serial.printf("bad common header %02X\n", common[0]);
    return false;
  }
  uint8_t payload[128];
  if (!readExact(payload, 128)) return false;
  if (!(payload[0] == 0x24 && payload[1] == 0x35 &&
        payload[2] == 0x68 && payload[3] == 0x79)) {
    Serial.println("bad payload header");
    return false;
  }
  size_t jpgSize = ((size_t)payload[4] << 16) |
                   ((size_t)payload[5] << 8) | payload[6];
  size_t padding = payload[7];
  if (jpgSize == 0 || jpgSize > jpgBufSize) {
    Serial.printf("jpeg size out of range: %u\n", (unsigned)jpgSize);
    return false;
  }
  if (!readExact(jpgBuf, jpgSize)) return false;
  if (padding > 0) {
    uint8_t sink[256];
    if (!readExact(sink, padding)) return false;
  }
  if (draw) {
    // Live view JPEG is typically 640x480. Scale 0.45 -> 288x216,
    // centered, leaving the bottom 24 px for the button labels.
    M5.Display.drawJpg(jpgBuf, jpgSize, 16, 0, 288, 216, 0, 0, 0.45f, 0.45f);
    frameCount++;
    uint32_t now = millis();
    if (now - fpsWindowStart >= 1000) {
      Serial.printf("fps: %u  jpeg: %u bytes  heap: %u\n",
                    (unsigned)frameCount, (unsigned)jpgSize,
                    (unsigned)ESP.getFreeHeap());
      frameCount = 0;
      fpsWindowStart = now;
    }
  }
  return true;
}

// Bottom label bar aligned with the physical A / B / C buttons.
static void drawButtonBar() {
  M5.Display.fillRect(0, 216, 320, 24, TFT_DARKGREY);
  M5.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
  M5.Display.setTextDatum(middle_center);
  M5.Display.drawString("ズームアウト", 53, 228);
  M5.Display.drawString("シャッター", 160, 228);
  M5.Display.drawString("ズームイン", 267, 228);
  M5.Display.setTextDatum(top_left);
}

static void connectWifi() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setCursor(0, 0);
  M5.Display.println("Connecting to QX10...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(QX_SSID, QX_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
    M5.Display.print(".");
  }
  M5.Display.println();
  if (WiFi.status() == WL_CONNECTED) {
    M5.Display.println("IP: " + WiFi.localIP().toString());
  } else {
    M5.Display.println("Wi-Fi FAILED. Check password / camera power.");
  }
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  M5.Display.setTextSize(2);
  // Basic has no PSRAM and contiguous heap is limited; take the
  // largest buffer that fits. Live view JPEGs are usually < 64 KB.
  const size_t sizes[] = {128 * 1024, 96 * 1024, 64 * 1024, 48 * 1024};
  for (size_t s : sizes) {
    jpgBuf = (uint8_t*)malloc(s);
    if (jpgBuf) { jpgBufSize = s; break; }
  }
  Serial.printf("free heap %u, largest block %u, jpg buffer %u\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap(),
                (unsigned)jpgBufSize);
  if (!jpgBuf) {
    M5.Display.printf("malloc failed\nfree %u max %u\n",
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)ESP.getMaxAllocHeap());
    while (true) delay(1000);
  }
  connectWifi();
  if (WiFi.status() == WL_CONNECTED) {
    cameraCall("getVersions");
    if (!startStream()) {
      M5.Display.println("liveview start FAILED");
    } else {
      M5.Display.fillScreen(TFT_BLACK);
      drawButtonBar();
    }
  }
  fpsWindowStart = millis();
}

void loop() {
  M5.update();

  if (WiFi.status() != WL_CONNECTED) {
    connectWifi();
    if (WiFi.status() == WL_CONNECTED && startStream()) {
      M5.Display.fillScreen(TFT_BLACK);
      drawButtonBar();
    }
    return;
  }
  if (!stream.connected()) {
    Serial.println("stream dropped, restarting");
    delay(500);
    startStream();
    return;
  }

  // Buttons: A zoom out, C zoom in (while held), B shutter.
  if (M5.BtnA.isPressed() && !zooming) {
    cameraCall("actZoom", "[\"out\",\"start\"]");
    zooming = true;
  }
  if (M5.BtnC.isPressed() && !zooming) {
    cameraCall("actZoom", "[\"in\",\"start\"]");
    zooming = true;
  }
  if (zooming && !M5.BtnA.isPressed() && !M5.BtnC.isPressed()) {
    cameraCall("actZoom", "[\"in\",\"stop\"]");
    zooming = false;
  }
  if (M5.BtnB.wasPressed()) {
    cameraCall("actTakePicture");
    // Drop buffered frames so the view catches up after the shot.
    for (int i = 0; i < 5; i++) {
      if (!pumpFrame(false)) break;
    }
  }

  if (!pumpFrame(true)) {
    Serial.println("frame error, restarting stream");
    stream.stop();
    delay(300);
    startStream();
  }
}
