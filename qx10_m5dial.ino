// DSC-QX10 live view controller for M5Dial (round 240x240 LCD)
//
// - Live view fills the round screen (center square crop of 640x480,
//   corners cut off by the circular display).
// - Center button: short press = shutter (still) / record start-stop
//   (movie), long press (0.8s) = still/movie switch.
// - Dial rotation: right = zoom in, left = zoom out (while turning).
// - SSID/password stored in NVS; hold center button at boot for phone
//   setup mode (AP "QX10-Setup" / 12345678, http://192.168.4.1).
//
// Setup: install M5Unified + M5Dial libraries, select board M5Dial,
// upload. Turn the QX10 on first. Serial monitor: 115200 bps.
//
// Live view frame format (Sony Camera Remote API):
//   common header 8 bytes (starts 0xFF), payload header 128 bytes
//   (starts 24 35 68 79), JPEG size in payload bytes 4-6 (big endian),
//   padding size in payload byte 7, then JPEG data + padding.

#include <M5Dial.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>

// ===== Initial defaults (overwritten by phone setup mode) =====
static const char* DEFAULT_SSID     = "DIRECT-XXXX:DSC-QX10";
static const char* DEFAULT_PASSWORD = "YOUR_QX10_PASSWORD";
// ==============================================================
static String qxSsid;
static String qxPassword;

static const char* API_URL = "http://10.0.0.1:10000/sony/camera";
static int apiId = 0;
static WiFiClient stream;
static uint8_t* jpgBuf = nullptr;
static size_t jpgBufSize = 0;
static uint32_t frameCount = 0;
static uint32_t fpsWindowStart = 0;
static bool zooming = false;
static bool movieMode = false;
static bool recording = false;
static int afX = -1, afY = -1;
static uint32_t afUntil = 0;
static long lastEncoder = 0;
static uint32_t lastZoomMove = 0;
static int zoomDir = 0;  // 1 in, -1 out
static long zoomPending = 0;  // accumulated encoder counts
static volatile long encCount = 0;
static int zoomPosition = -1;  // 0-100 from getEvent
static uint32_t lastZoomPoll = 0;
static int zoomSteps = 0;  // queued 1shot steps, signed
static uint32_t lastZoomStep = 0;
// The M5Dial encoder is polling-based: counts are lost while the main
// loop is busy drawing frames, so poll it from a task on core 0.
static void encoderTask(void*) {
  while (true) {
    encCount = M5Dial.Encoder.read();
    vTaskDelay(1);
  }
}
static uint32_t btnPressStart = 0;
static bool btnLongHandled = false;

static String cameraCall(const char* method, const char* params = "[]",
                         bool quiet = false) {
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
  if (!quiet) Serial.printf("%s -> %s\n", method, resp.c_str());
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

static void drawStatus();
static void drawVersion();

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
    // Live view JPEG is typically 640x480.
    // 640x480 -> scale 0.5, center square crop (source x offset 80)
    // fills the round 240x240 screen; corners are cut by the circle.
    M5Dial.Display.drawJpg(jpgBuf, jpgSize, 0, 0, 240, 240, 80, 0, 0.5f, 0.5f);
    drawStatus();
    drawVersion();
    if (zoomPosition >= 0) {
      // QX10 lens is 25-250mm equivalent (10x); position is 0-100%.
      int mm = (int)(25.0f * powf(10.0f, zoomPosition / 100.0f) + 0.5f);
      M5Dial.Display.setFont(&fonts::Font2);
      M5Dial.Display.setTextSize(1);
      M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
      M5Dial.Display.fillRect(78, 186, 84, 16, TFT_BLACK);
      M5Dial.Display.setTextDatum(bottom_center);
      M5Dial.Display.drawString(String(mm) + "mm", 120, 202);
      M5Dial.Display.setTextDatum(top_left);
    }
    if (false) {
      M5Dial.Display.drawRect(afX - 18, afY - 18, 36, 36, TFT_GREEN);
      M5Dial.Display.drawRect(afX - 17, afY - 17, 34, 34, TFT_GREEN);
    }
    if (recording) {
      M5Dial.Display.fillCircle(88, 34, 6, TFT_RED);
      M5Dial.Display.setFont(&fonts::Font2);
      M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
      M5Dial.Display.setCursor(98, 27);
      M5Dial.Display.print("REC");
    }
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

// Version at bottom center, inside the circle.
static void drawVersion() {
  M5Dial.Display.setFont(&fonts::Font0);
  M5Dial.Display.setTextSize(1);
  M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5Dial.Display.setTextDatum(bottom_center);
  M5Dial.Display.drawString("Dial1.0", 120, 232);
  M5Dial.Display.setTextDatum(top_left);
}

// Shoot mode just above the version, bottom center.
static void drawStatus() {
  M5Dial.Display.setFont(&fonts::Font2);
  M5Dial.Display.setTextSize(1);
  M5Dial.Display.setTextColor(movieMode ? TFT_YELLOW : TFT_WHITE, TFT_BLACK);
  M5Dial.Display.fillRect(78, 202, 84, 16, TFT_BLACK);
  M5Dial.Display.setTextDatum(bottom_center);
  M5Dial.Display.drawString(movieMode ? "Movie" : "Still", 120, 218);
  M5Dial.Display.setTextDatum(top_left);
}

static void refreshScreen() {
  M5Dial.Display.fillScreen(TFT_BLACK);
  drawStatus();
  drawVersion();
}

static void takePicture() {
  // Shooting indicator, shown until live view frames resume.
  M5Dial.Display.fillRoundRect(45, 100, 150, 40, 8, TFT_BLACK);
  M5Dial.Display.drawRoundRect(45, 100, 150, 40, 8, TFT_WHITE);
  M5Dial.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5Dial.Display.setTextSize(1);
  M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5Dial.Display.setTextDatum(middle_center);
  M5Dial.Display.drawString("撮影中...", 120, 120);
  M5Dial.Display.setTextDatum(top_left);
  cameraCall("actTakePicture");
  for (int i = 0; i < 5; i++) {
    if (!pumpFrame(false)) break;
  }
}

static void toggleRecord() {
  if (!movieMode) return;
  cameraCall(recording ? "stopMovieRec" : "startMovieRec");
  recording = !recording;
  refreshScreen();  // clears REC indicator when stopping
}

static void switchShootMode() {
  if (recording) return;
  movieMode = !movieMode;
  stream.stop();
  cameraCall("stopLiveview");
  cameraCall("setShootMode", movieMode ? "[\"movie\"]" : "[\"still\"]");
  delay(300);
  startStream();
  refreshScreen();
}

static void loadCredentials() {
  Preferences prefs;
  prefs.begin("qx10", true);
  qxSsid = prefs.getString("ssid", DEFAULT_SSID);
  qxPassword = prefs.getString("pass", DEFAULT_PASSWORD);
  prefs.end();
  Serial.println("SSID: " + qxSsid);
}

static String htmlEscape(const String& v) {
  String out;
  for (char c : v) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// Centered line inside the circle (boot / setup screens).
static void centerLine(const String& text, int y) {
  M5Dial.Display.setTextDatum(middle_center);
  M5Dial.Display.drawString(text, 120, y);
  M5Dial.Display.setTextDatum(top_left);
}

// Phone setup mode: this device becomes an access point; enter the
// QX10 SSID/password from a phone browser. Never returns (restarts).
static void runSetupMode() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP("QX10-Setup", "12345678");
  IPAddress apIp = WiFi.softAPIP();

  M5Dial.Display.fillScreen(TFT_BLACK);
  M5Dial.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5Dial.Display.setTextSize(1);
  M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  centerLine("スマホ接続モード", 42);
  centerLine("スマホのWi-Fiで接続", 74);
  centerLine("SSID: QX10-Setup", 96);
  centerLine("Pass: 12345678", 118);
  centerLine("ブラウザで開く", 150);
  centerLine("http://" + apIp.toString(), 172);
  centerLine("センターボタン: 中止", 204);

  DNSServer dns;
  dns.start(53, "*", apIp);
  WebServer server(80);
  server.on("/", HTTP_GET, [&]() {
    String html =
      "<!DOCTYPE html><html lang='ja'><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>QX10 Wi-Fi設定</title></head>"
      "<body style='font-family:sans-serif;margin:24px'>"
      "<h2>QX10 Wi-Fi設定</h2>"
      "<form method='POST' action='/save'>"
      "<p>SSID<br><input name='ssid' size='32' value='" +
      htmlEscape(qxSsid) + "'></p>"
      "<p>パスワード<br><input name='pass' size='32' type='password' "
      "placeholder='バッテリーカバー内側の表記'></p>"
      "<p><button type='submit' style='font-size:18px;padding:10px 24px'>"
      "保存して再起動</button></p></form></body></html>";
    server.send(200, "text/html; charset=utf-8", html);
  });
  server.on("/save", HTTP_POST, [&]() {
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    ssid.trim();
    if (ssid.length() == 0 || ssid.length() > 32 ||
        pass.length() < 8 || pass.length() > 63) {
      server.send(400, "text/html; charset=utf-8",
                  "<p>SSIDは1〜32文字、パスワードは8〜63文字で"
                  "入力してください。</p><p><a href='/'>戻る</a></p>");
      return;
    }
    Preferences prefs;
    prefs.begin("qx10", false);
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();
    server.send(200, "text/html; charset=utf-8",
                "<p>保存しました。再起動します。</p>");
    M5Dial.Display.fillScreen(TFT_BLACK);
    M5Dial.Display.setFont(&fonts::lgfxJapanGothic_16);
    centerLine("保存しました", 110);
    centerLine("再起動します", 134);
    delay(1500);
    ESP.restart();
  });
  server.onNotFound([&]() {
    server.sendHeader("Location", "http://" + apIp.toString() + "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
  Serial.println("setup mode: AP QX10-Setup, http://" + apIp.toString());
  while (true) {
    dns.processNextRequest();
    server.handleClient();
    M5Dial.update();
    if (M5Dial.BtnA.wasPressed()) ESP.restart();
    delay(2);
  }
}

static void beginWifiConnect() {
  M5Dial.Display.fillScreen(TFT_BLACK);
  M5Dial.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5Dial.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5Dial.Display.setTextSize(1);
  centerLine("QX10に接続中...", 92);
  M5Dial.Display.setFont(&fonts::Font2);
  centerLine(qxSsid, 120);
  centerLine("(hold button: setup)", 144);
  WiFi.mode(WIFI_STA);
  WiFi.begin(qxSsid.c_str(), qxPassword.c_str());
}

static void waitWifiConnect() {
  uint32_t start = millis();
  String dots;
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
    if (dots.length() < 12) dots += ".";
    M5Dial.Display.setFont(&fonts::Font2);
    centerLine(dots, 168);
  }
  if (WiFi.status() == WL_CONNECTED) {
    centerLine("IP: " + WiFi.localIP().toString(), 168);
  } else {
    M5Dial.Display.fillScreen(TFT_BLACK);
    M5Dial.Display.setFont(&fonts::lgfxJapanGothic_16);
    centerLine("接続できません", 92);
    centerLine("パスワード／電源を確認", 118);
    centerLine("ボタン長押しで再起動し", 150);
    centerLine("スマホ設定へ", 174);
  }
}

static void connectWifi() {
  beginWifiConnect();
  waitWifiConnect();
}

void setup() {
  auto cfg = M5.config();
  M5Dial.begin(cfg, true, false);  // encoder on, RFID off
  xTaskCreatePinnedToCore(encoderTask, "encoder", 2048, nullptr, 1,
                          nullptr, 0);
  Serial.begin(115200);
  M5Dial.Display.setTextSize(2);
  // Core2 has PSRAM; use it for a generous frame buffer.
  jpgBuf = (uint8_t*)ps_malloc(256 * 1024);
  if (jpgBuf) jpgBufSize = 256 * 1024;
  if (!jpgBuf) {
    const size_t sizes[] = {128 * 1024, 96 * 1024, 64 * 1024};
    for (size_t s : sizes) {
      jpgBuf = (uint8_t*)malloc(s);
      if (jpgBuf) { jpgBufSize = s; break; }
    }
  }
  Serial.printf("free heap %u, largest block %u, jpg buffer %u\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap(),
                (unsigned)jpgBufSize);
  if (!jpgBuf) {
    M5Dial.Display.printf("malloc failed\nfree %u max %u\n",
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)ESP.getMaxAllocHeap());
    while (true) delay(1000);
  }
  loadCredentials();
  beginWifiConnect();
  // Hold center button while the boot connection starts -> phone setup.
  {
    uint32_t t0 = millis();
    while (millis() - t0 < 2000) {
      M5Dial.update();
      if (M5Dial.BtnA.isPressed()) runSetupMode();
      if (WiFi.status() == WL_CONNECTED) break;
      delay(10);
    }
  }
  waitWifiConnect();
  if (WiFi.status() == WL_CONNECTED) {
    cameraCall("getVersions");
    if (!startStream()) {
      M5Dial.Display.println("liveview start FAILED");
    } else {
      refreshScreen();  // status bar + labels
    }
  }
  fpsWindowStart = millis();
}

static void pollZoomPosition() {
  String resp = cameraCall("getEvent", "[false]", true);
  int i = resp.indexOf("\"zoomPosition\":");
  if (i >= 0) {
    int v = resp.substring(i + 15).toInt();
    if (v >= 0 && v <= 100) zoomPosition = v;
  }
}

void loop() {
  M5Dial.update();

  if (WiFi.status() != WL_CONNECTED) {
    connectWifi();
    if (WiFi.status() == WL_CONNECTED && startStream()) {
      refreshScreen();  // status bar + labels
    }
    return;
  }
  if (!stream.connected()) {
    Serial.println("stream dropped, restarting");
    delay(500);
    startStream();
    return;
  }

  // Dial rotation = zoom steps. Each detent (4 counts) queues one
  // actZoom "1shot", so every click moves the same small amount.
  long enc = encCount;
  long delta = enc - lastEncoder;
  if (delta != 0) {
    lastEncoder = enc;
    lastZoomMove = millis();
    zoomPending += delta;
    while (zoomPending >= 4) { zoomSteps++; zoomPending -= 4; }
    while (zoomPending <= -4) { zoomSteps--; zoomPending += 4; }
  }
  if (zoomSteps != 0 && millis() - lastZoomStep > 300) {
    lastZoomStep = millis();
    int dir = (zoomSteps > 0) ? 1 : -1;
    zoomSteps -= dir;
    cameraCall("actZoom", dir > 0 ? "[\"in\",\"1shot\"]"
                                  : "[\"out\",\"1shot\"]");
    zooming = true;  // faster zoomPosition polling for a while
  }
  if (zooming && zoomSteps == 0 && millis() - lastZoomStep > 1500) {
    zooming = false;
  }
  if (millis() - lastZoomMove > 1500) zoomPending = 0;

  // Center button: short = shutter / record, long = still/movie.
  if (M5Dial.BtnA.wasPressed()) {
    btnPressStart = millis();
    btnLongHandled = false;
  }
  if (M5Dial.BtnA.isPressed() && !btnLongHandled &&
      millis() - btnPressStart > 800) {
    btnLongHandled = true;
    switchShootMode();
  }
  if (M5Dial.BtnA.wasReleased() && !btnLongHandled) {
    if (movieMode) toggleRecord(); else takePicture();
  }

  uint32_t pollInterval = zooming ? 400 : 2000;
  if (millis() - lastZoomPoll > pollInterval) {
    lastZoomPoll = millis();
    pollZoomPosition();
  }

  if (!pumpFrame(true)) {
    Serial.println("frame error, restarting stream");
    stream.stop();
    delay(300);
    startStream();
  }
}
