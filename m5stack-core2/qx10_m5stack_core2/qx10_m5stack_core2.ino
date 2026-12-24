// DSC-QX10 live view controller for M5Stack Core2
//
// - Connects to the QX10 Wi-Fi (normal WPA2 access point).
// - Shutter is screen touch only: tap image = touch AF + shutter
//   (still) / touch AF + record start, tap again = record stop (movie).
// - Bottom three touch buttons: A=MENU toggles the B/C assignments
//   between [zoom out / zoom in] and [still-movie / display size].
// - Status bar (top 20px) and labels (bottom 24px) never overlap the
//   live view area (y 20..216), so nothing flickers.
// - Display sizes: standard (261x196), full-width (320x196 crop),
//   wide (320x180 crop).
//
// v1.1: QX10 SSID/password are stored in NVS. At boot the saved
// credentials are used; hold button C during boot connection to enter
// phone setup mode (AP "QX10-Setup" / pass 12345678, open
// http://192.168.4.1 on the phone) and enter new credentials.
// The constants below are only the initial defaults.
//
// Setup: install the M5Unified library, select the M5Stack Core2
// board, upload. Turn the QX10 on first. Serial monitor: 115200 bps.
//
// Live view frame format (Sony Camera Remote API):
//   common header 8 bytes (starts 0xFF), payload header 128 bytes
//   (starts 24 35 68 79), JPEG size in payload bytes 4-6 (big endian),
//   padding size in payload byte 7, then JPEG data + padding.

#include <M5Unified.h>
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
static int zoomPosition = -1;  // 0-100 from getEvent
static uint32_t lastZoomPoll = 0;
static bool movieMode = false;
static bool recording = false;
static int displayMode = 0;  // 0 fit, 1 full, 2 wide
static int afX = -1, afY = -1;
static uint32_t afUntil = 0;
static const int BAR_Y = 216;
static int menuPage = 0;  // 0: zoom, 1: mode/size, 2: power/SSID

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

static void drawControlBar();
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
    // Live view stays within y 20..216, between status bar and labels.
    if (displayMode == 1) {          // full width 320x196, vertical crop
      M5.Display.drawJpg(jpgBuf, jpgSize, 0, 20, 320, 196, 0, 44, 0.5f, 0.5f);
    } else if (displayMode == 2) {   // wide 320x180, vertical crop
      M5.Display.drawJpg(jpgBuf, jpgSize, 0, 28, 320, 180, 0, 60, 0.5f, 0.5f);
    } else {                         // standard 261x196 (4:3 fit)
      M5.Display.drawJpg(jpgBuf, jpgSize, 29, 20, 261, 196, 0, 0, 0.408f, 0.408f);
    }
    drawVersion();
    if (afX >= 0 && millis() < afUntil) {
      M5.Display.drawRect(afX - 18, afY - 18, 36, 36, TFT_GREEN);
      M5.Display.drawRect(afX - 17, afY - 17, 34, 34, TFT_GREEN);
    }
    if (recording) {
      M5.Display.fillCircle(262, 10, 6, TFT_RED);
      M5.Display.setFont(&fonts::Font2);
      M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
      M5.Display.setCursor(272, 3);
      M5.Display.print("REC");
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

// Labels for the three touch buttons below the display:
// A = MENU, B = zoom out, C = zoom in.
static void drawControlBar() {
  M5.Display.fillRect(0, BAR_Y, 320, 240 - BAR_Y, TFT_DARKGREY);
  M5.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
  M5.Display.drawString("MENU", 53, BAR_Y + 12);
  if (menuPage == 0) {
    M5.Display.drawString("ズームアウト", 160, BAR_Y + 12);
    M5.Display.drawString("ズームイン", 267, BAR_Y + 12);
  } else if (menuPage == 2) {
    M5.Display.setTextColor(TFT_RED, TFT_DARKGREY);
    M5.Display.drawString("POWER OFF", 160, BAR_Y + 12);
    M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
    M5.Display.drawString("Change SSID", 267, BAR_Y + 12);
  } else {
    M5.Display.setTextColor(movieMode ? TFT_YELLOW : TFT_WHITE, TFT_DARKGREY);
    M5.Display.drawString(movieMode ? "動画" : "静止画", 160, BAR_Y + 12);
    M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREY);
    const char* sizeLabel = displayMode == 0 ? "標準" :
                            displayMode == 1 ? "全幅" : "ワイド";
    M5.Display.drawString(sizeLabel, 267, BAR_Y + 12);
  }
  M5.Display.setTextDatum(top_left);
}

// Software version just above the button label bar, bottom right.
// Redrawn after each frame because live view covers that area.
static void drawVersion() {
  M5.Display.setFont(&fonts::Font0);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextDatum(bottom_right);
  M5.Display.drawString("Core2.1.2", 318, BAR_Y - 2);
  M5.Display.setTextDatum(top_left);
}

// Top-left status: shoot mode + display size (+ REC handled in pump).
static void drawStatus() {
  M5.Display.fillRect(0, 0, 170, 20, TFT_BLACK);
  M5.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(movieMode ? TFT_YELLOW : TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(4, 2);
  const char* sizeLabel = displayMode == 0 ? "標準" :
                          displayMode == 1 ? "全幅" : "ワイド";
  M5.Display.printf("%s / %s", movieMode ? "動画" : "静止画", sizeLabel);
  // Zoom focal length (25-250mm equivalent), center of status bar.
  M5.Display.fillRect(170, 0, 90, 20, TFT_BLACK);
  if (zoomPosition >= 0) {
    int mm = (int)(25.0f * powf(10.0f, zoomPosition / 100.0f) + 0.5f);
    M5.Display.setFont(&fonts::Font2);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
    M5.Display.setTextDatum(top_center);
    M5.Display.drawString(String(mm) + "mm", 215, 2);
    M5.Display.setTextDatum(top_left);
  }
}

static void refreshScreen() {
  M5.Display.fillScreen(TFT_BLACK);
  drawStatus();
  drawControlBar();
}

static void takePicture() {
  // Shooting indicator, shown until live view frames resume.
  M5.Display.fillRoundRect(85, 98, 150, 40, 8, TFT_BLACK);
  M5.Display.drawRoundRect(85, 98, 150, 40, 8, TFT_WHITE);
  M5.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextDatum(middle_center);
  M5.Display.drawString("撮影中...", 160, 118);
  M5.Display.setTextDatum(top_left);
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

// Map a touch point on the displayed image to camera percentages.
static bool touchToPercent(int x, int y, int& px, int& py) {
  int ix, iy, iw, ih;
  if (displayMode == 1)      { ix = 0;  iy = 20; iw = 320; ih = 196; }
  else if (displayMode == 2) { ix = 0;  iy = 28; iw = 320; ih = 180; }
  else                       { ix = 29; iy = 20; iw = 261; ih = 196; }
  if (x < ix || x >= ix + iw || y < iy || y >= iy + ih) return false;
  px = (x - ix) * 100 / iw;
  py = (y - iy) * 100 / ih;
  if (displayMode == 1) py = 9 + py * 82 / 100;   // cropped vertically
  if (displayMode == 2) py = 12 + py * 75 / 100;
  return true;
}

static void touchShutter(int x, int y) {
  int px, py;
  if (!touchToPercent(x, y, px, py)) return;
  afX = x; afY = y; afUntil = millis() + 1500;
  String params = "[" + String(px) + "," + String(py) + "]";
  if (movieMode && recording) { toggleRecord(); return; }
  cameraCall("setTouchAFPosition", params.c_str());
  if (!movieMode) takePicture();
  else toggleRecord();  // tap = AF + record start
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

// Phone setup mode: this device becomes an access point; enter the
// QX10 SSID/password from a phone browser. Never returns (restarts).
static void runSetupMode() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP("QX10-Setup", "12345678");
  IPAddress apIp = WiFi.softAPIP();

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::lgfxJapanGothic_16);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(8, 8);
  M5.Display.println("スマホ接続モード");
  M5.Display.println();
  M5.Display.println("スマホのWi-Fiで接続:");
  M5.Display.println("  SSID: QX10-Setup");
  M5.Display.println("  Pass: 12345678");
  M5.Display.println();
  M5.Display.println("ブラウザで開く:");
  M5.Display.println("  http://" + apIp.toString());
  M5.Display.println();
  M5.Display.println("Aボタン: 中止して再起動");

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
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setCursor(8, 8);
    M5.Display.println("保存しました。再起動します。");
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
    M5.update();
    if (M5.BtnA.wasPressed()) ESP.restart();
    delay(2);
  }
}

static void beginWifiConnect() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(0, 0);
  M5.Display.println("Connecting to QX10...");
  M5.Display.setTextSize(1);
  M5.Display.println(qxSsid);
  M5.Display.println("(hold C: phone setup)");
  WiFi.mode(WIFI_STA);
  WiFi.begin(qxSsid.c_str(), qxPassword.c_str());
}

static void waitWifiConnect() {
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
    M5.Display.println("Reboot holding C for phone setup.");
  }
}

static void connectWifi() {
  beginWifiConnect();
  waitWifiConnect();
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  M5.Display.setTextSize(2);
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
    M5.Display.printf("malloc failed\nfree %u max %u\n",
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)ESP.getMaxAllocHeap());
    while (true) delay(1000);
  }
  loadCredentials();
  // Change SSID from MENU: restart straight into phone setup mode.
  {
    Preferences prefs;
    prefs.begin("qx10", false);
    bool setupOnBoot = prefs.getBool("setup", false);
    if (setupOnBoot) prefs.putBool("setup", false);
    prefs.end();
    if (setupOnBoot) runSetupMode();
  }
  beginWifiConnect();
  // Hold button C while the boot connection starts -> phone setup.
  {
    uint32_t t0 = millis();
    while (millis() - t0 < 2000) {
      M5.update();
      if (M5.BtnC.isPressed()) runSetupMode();
      if (WiFi.status() == WL_CONNECTED) break;
      delay(10);
    }
  }
  waitWifiConnect();
  if (WiFi.status() == WL_CONNECTED) {
    cameraCall("getVersions");
    if (!startStream()) {
      M5.Display.println("liveview start FAILED");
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
    if (v >= 0 && v <= 100 && v != zoomPosition) {
      zoomPosition = v;
      drawStatus();
    }
  }
}

void loop() {
  M5.update();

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

  // Screen touch = shutter only (label strip excluded).
  auto t = M5.Touch.getDetail();
  if (t.wasPressed() && t.y >= 20 && t.y < BAR_Y) touchShutter(t.x, t.y);

  // Bottom three touch buttons. A=MENU toggles B/C assignments:
  // page 0: B=zoom out (hold), C=zoom in (hold)
  // page 1: B=still/movie switch, C=display size switch
  // page 2: B=POWER OFF, C=Change SSID (restart into setup mode)
  if (M5.BtnA.wasPressed()) {
    menuPage = (menuPage + 1) % 3;
    drawControlBar();
  }
  if (menuPage == 2) {
    if (M5.BtnB.wasPressed()) {
      M5.Display.fillScreen(TFT_BLACK);
      M5.Power.powerOff();
    }
    if (M5.BtnC.wasPressed()) {
      Preferences prefs;
      prefs.begin("qx10", false);
      prefs.putBool("setup", true);
      prefs.end();
      ESP.restart();
    }
  }
  if (menuPage == 1) {
    if (M5.BtnB.wasPressed()) switchShootMode();
    if (M5.BtnC.wasPressed()) {
      displayMode = (displayMode + 1) % 3;
      refreshScreen();
    }
  }
  bool wantOut = (menuPage == 0) && M5.BtnB.isPressed();
  bool wantIn  = (menuPage == 0) && M5.BtnC.isPressed();
  if (wantOut && !zooming) { cameraCall("actZoom", "[\"out\",\"start\"]"); zooming = true; }
  if (wantIn && !zooming)  { cameraCall("actZoom", "[\"in\",\"start\"]");  zooming = true; }
  if (zooming && !wantOut && !wantIn) {
    cameraCall("actZoom", "[\"in\",\"stop\"]");
    zooming = false;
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
