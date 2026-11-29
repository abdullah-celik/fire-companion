// fire-companion: M5Stack Fire as a pocket voice remote for the Jetson.
//
//   Hold A  -> record a voice note (filed on the Jetson as note/task/reminder)
//   Hold C  -> ask a question, the answer appears on screen
//   Press B -> show open tasks / dismiss a message
//
// The Fire sleeps between uses (buttons A and C wake it). Recordings are
// saved to flash first, compressed 4:1 (IMA ADPCM), and uploaded to the
// Jetson over Wi-Fi; a note is only deleted once the Jetson confirms it.
// Every 30 minutes it wakes briefly to sync: it fetches reminders (and sets
// its own wake-up timers for them), alerts and the task list.
// On USB power it stays awake and syncs every 2 minutes.
//
// Setup over USB serial (115200 baud), one command per line:
//   ssid <network name>   pass <password>   server http://<jetson>:8765
//   token <token>         show              sync      reboot
// tools/fire-setup.py sends these for you.

#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Adafruit_NeoPixel.h>
#include <driver/i2s.h>
#include <driver/adc.h>
#include <esp_sleep.h>
#include <sys/time.h>
#include "adpcm.h"

// ------------------------------------------------------------------ hardware
static const int PIN_BTN_A = 39, PIN_BTN_B = 38, PIN_BTN_C = 37;
static const int PIN_LEDS = 15, NUM_LEDS = 10;
static const adc1_channel_t MIC_CH = ADC1_CHANNEL_6;  // GPIO34, the Fire's analog mic
static const uint8_t IP5306_ADDR = 0x75;

static const uint32_t REQ_RATE = 16000;       // requested; the real rate is measured
static const uint32_t MAX_REC_SECS = 60;
static const uint32_t MIN_REC_MS = 600;
static const uint32_t SYNC_EVERY_S = 30 * 60;     // on battery
static const uint32_t SYNC_EVERY_USB_S = 2 * 60;  // on USB power
static const uint32_t AWAKE_IDLE_MS = 15000;      // stay awake this long after the last button
static const uint32_t SCREEN_IDLE_MS = 30000;     // on USB: screen off after this

Adafruit_NeoPixel leds(NUM_LEDS, PIN_LEDS, NEO_GRB + NEO_KHZ800);
Preferences prefs;

struct Config { String ssid, pass, server, token; } cfg;

// ------------------------------------------------------------------ state kept through deep sleep
struct Reminder { char id[40]; uint32_t at; char text[64]; uint8_t fired; };
RTC_DATA_ATTR Reminder rem[6];
RTC_DATA_ATTR uint8_t remCount = 0;
RTC_DATA_ATTR char tasks[6][48];
RTC_DATA_ATTR uint8_t taskCount = 0;
RTC_DATA_ATTR int32_t utcOffset = 0;
RTC_DATA_ATTR uint32_t lastSync = 0;
RTC_DATA_ATTR uint8_t apBssid[6];
RTC_DATA_ATTR int32_t apChannel = 0;
RTC_DATA_ATTR uint32_t bootCount = 0;

uint32_t lastActivity = 0;
bool screenOn = true;

// ------------------------------------------------------------------ small helpers
uint32_t nowEpoch() { return (uint32_t)time(nullptr); }
bool clockSet() { return nowEpoch() > 1600000000UL; }

bool onUsbPower() {
  uint8_t r = M5.In_I2C.readRegister8(IP5306_ADDR, 0x70, 400000);
  return r & 0x08;
}

void setLeds(uint32_t color, uint8_t n = NUM_LEDS) {
  leds.clear();
  for (uint8_t i = 0; i < n && i < NUM_LEDS; i++) leds.setPixelColor(i, color);
  leds.show();
}
void ledsOff() { leds.clear(); leds.show(); }
const uint32_t LED_RED = 0x300000, LED_BLUE = 0x000030, LED_GREEN = 0x003000, LED_AMBER = 0x301400,
               LED_PURPLE = 0x200030, LED_WHITE = 0x101010;

void screenWake() {
  if (!screenOn) { M5.Display.wakeup(); M5.Display.setBrightness(110); screenOn = true; }
}
void screenSleep() {
  if (screenOn) { M5.Display.setBrightness(0); M5.Display.sleep(); screenOn = false; }
}

String localTime(uint32_t epoch, bool withDay = false) {
  time_t t = epoch + utcOffset;
  struct tm tmv; gmtime_r(&t, &tmv);
  char b[24];
  strftime(b, sizeof b, withDay ? "%a %H:%M" : "%H:%M", &tmv);
  return b;
}

// Word-wrapped text, starting at y. Returns the y after the last line.
int drawWrapped(const String& text, int y, int size = 2, uint16_t color = TFT_WHITE) {
  auto& d = M5.Display;
  d.setTextSize(size); d.setTextColor(color, TFT_BLACK);
  const int w = d.width() - 16, lineH = 9 * size;
  String line, word;
  auto flush = [&]() { d.drawString(line, 8, y); y += lineH; line = ""; };
  for (size_t i = 0; i <= text.length(); i++) {
    char c = i < text.length() ? text[i] : ' ';
    if (c == ' ' || c == '\n') {
      String trial = line.length() ? line + " " + word : word;
      if (d.textWidth(trial) > w && line.length()) { flush(); line = word; }
      else line = trial;
      word = "";
      if (c == '\n') flush();
      if (y > d.height() - lineH) return y;
    } else word += c;
  }
  if (line.length()) flush();
  return y;
}

void screen(const String& title, const String& body, uint16_t titleColor = TFT_CYAN) {
  screenWake();
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextDatum(top_left);
  d.setTextSize(2); d.setTextColor(titleColor, TFT_BLACK);
  d.drawString(title, 8, 6);
  d.drawFastHLine(0, 28, d.width(), 0x39E7);
  drawWrapped(body, 38);
}

void footer(const String& hint) {
  auto& d = M5.Display;
  d.setTextSize(1); d.setTextColor(0x8410, TFT_BLACK);
  d.fillRect(0, d.height() - 14, d.width(), 14, TFT_BLACK);
  d.drawString(hint, 8, d.height() - 12);
}

int queuedCount() {
  int n = 0;
  File dir = LittleFS.open("/q");
  if (!dir) return 0;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) n++;
  return n;
}

void statusScreen() {
  String t = clockSet() ? localTime(nowEpoch(), true) : String("--:--");
  int bat = M5.Power.getBatteryLevel();
  String body;
  body += "Battery " + String(bat) + "%" + (onUsbPower() ? " (USB)" : "") + "\n";
  int q = queuedCount();
  if (q) body += String(q) + " note(s) waiting to upload\n";
  body += String(taskCount) + " open task(s)\n";
  int pending = 0; uint32_t next = 0;
  for (int i = 0; i < remCount; i++) if (!rem[i].fired) { pending++; if (!next || rem[i].at < next) next = rem[i].at; }
  if (pending) body += "Next reminder " + localTime(next, true) + "\n";
  if (!cfg.ssid.length() || !cfg.token.length()) body += "\nNot set up yet: run tools/fire-setup.py";
  screen("Fire  " + t, body);
  footer("Hold A: note   B: tasks   Hold C: ask");
}

// ------------------------------------------------------------------ config
void loadConfig() {
  prefs.begin("fire", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.server = prefs.getString("server", "");
  cfg.token = prefs.getString("token", "");
  prefs.end();
}
void saveConfig(const char* key, const String& v) {
  prefs.begin("fire", false); prefs.putString(key, v); prefs.end();
  loadConfig();
}

// ------------------------------------------------------------------ recording
int16_t* recBuf = nullptr;
size_t recCap = 0;

bool micStart() {
  i2s_config_t c = {};
  c.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_ADC_BUILT_IN);
  c.sample_rate = REQ_RATE;
  c.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  c.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  c.communication_format = I2S_COMM_FORMAT_STAND_MSB;
  c.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  c.dma_buf_count = 8;
  c.dma_buf_len = 512;
  c.use_apll = false;
  if (i2s_driver_install(I2S_NUM_0, &c, 0, nullptr) != ESP_OK) return false;
  adc1_config_width(ADC_WIDTH_BIT_12);
  adc1_config_channel_atten(MIC_CH, ADC_ATTEN_DB_11);
  i2s_set_adc_mode(ADC_UNIT_1, MIC_CH);
  i2s_adc_enable(I2S_NUM_0);
  return true;
}
void micStop() {
  i2s_adc_disable(I2S_NUM_0);
  i2s_driver_uninstall(I2S_NUM_0);
}

// Records while `pin` is held. Returns sample count; rate gets the measured rate.
size_t record(int pin, uint32_t color, const char* label, uint32_t& rate) {
  if (!recBuf) {
    recCap = (size_t)20000 * MAX_REC_SECS;  // ~17.6 kHz after decimation, with headroom
    recBuf = (int16_t*)ps_malloc(recCap * sizeof(int16_t));
    if (!recBuf) { screen("Error", "No memory for recording", TFT_RED); return 0; }
  }
  setLeds(color);
  screen(label, "Speak now, release the button when you're done.", TFT_RED);
  if (!micStart()) { screen("Error", "Microphone failed to start", TFT_RED); return 0; }

  static uint16_t raw[512];
  size_t n = 0;
  float dc = 2048;
  bool dcPrimed = false;
  uint32_t t0 = 0, lastDraw = 0;
  uint32_t startMs = millis();
  uint16_t rawMin = 0xFFFF, rawMax = 0; uint8_t chanSeen = 0xFF;
  const int DECIM = 5;
  float acc = 0; int accN = 0; uint32_t rawCount = 0;
  // pin < 0: timed test recording of -pin milliseconds (serial "mic" command)
  auto keepGoing = [&]() { return pin >= 0 ? digitalRead(pin) == LOW : millis() - startMs < (uint32_t)(-pin); };
  while (keepGoing() && n < recCap) {
    size_t bytes = 0;
    i2s_read(I2S_NUM_0, raw, sizeof raw, &bytes, pdMS_TO_TICKS(100));
    size_t cnt = bytes / 2;
    if (!cnt) continue;
    if (!t0) t0 = micros();
    for (size_t i = 0; i < cnt; i++) {
      uint16_t v = raw[i] & 0x0FFF;
      if (v < rawMin) rawMin = v;
      if (v > rawMax) rawMax = v;
      chanSeen = raw[i] >> 12;
    }
    if (!dcPrimed) {  // start the DC estimate from the first block, avoids a thump
      uint32_t s = 0; for (size_t i = 0; i < cnt; i++) s += raw[i] & 0x0FFF;
      dc = (float)s / cnt; dcPrimed = true;
    }
    // In I2S-ADC mode the ESP32 really samples at ~88 kHz, whatever rate is
    // requested. Average every DECIM samples (a cheap low-pass that also cuts
    // noise) to get ~17.6 kHz; the Jetson resamples to exactly 16 kHz.
    for (size_t i = 0; i < cnt && n < recCap; i++) {
      float x = (float)(raw[i] & 0x0FFF);
      dc += (x - dc) * (1.0f / 8192.0f);
      acc += x - dc;
      rawCount++;
      if (++accN == DECIM) {
        float y = acc * (16.0f / DECIM);
        if (y > 32767) y = 32767; else if (y < -32768) y = -32768;
        recBuf[n++] = (int16_t)y;
        acc = 0; accN = 0;
      }
    }
    uint32_t el = millis() - startMs;
    if (el - lastDraw > 500) {
      lastDraw = el;
      M5.Display.fillRect(8, 200, 200, 20, TFT_BLACK);
      M5.Display.setTextSize(2); M5.Display.setTextColor(TFT_RED, TFT_BLACK);
      M5.Display.drawString(String(el / 1000) + " s", 8, 200);
      setLeds(color, 1 + (el / 1000) % NUM_LEDS);
    }
  }
  uint32_t us = micros() - t0;
  micStop();
  ledsOff();
  rate = (us > 100000) ? (uint32_t)((uint64_t)n * 1000000ULL / us) : REQ_RATE;
  Serial.printf("REC held=%lums raw=%lu (%lu Hz) out=%u (%lu Hz) range=%u..%u dc=%.0f chan=%u\n",
                (unsigned long)(millis() - startMs), (unsigned long)rawCount,
                (unsigned long)(us ? (uint64_t)rawCount * 1000000ULL / us : 0), (unsigned)n,
                (unsigned long)rate, rawMin, rawMax, dc, chanSeen);
  if (millis() - startMs < MIN_REC_MS) return 0;
  // drop the last 80 ms: that's usually the button click
  size_t trim = rate * 80 / 1000;
  return n > trim ? n - trim : 0;
}

// Saves a recording to /q/<id>.ima: 16-byte header + ADPCM data. Returns the id.
String saveRecording(size_t n, uint32_t rate, char kind) {
  char id[20];
  snprintf(id, sizeof id, "f%08lx%04lx", (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xFFFF));
  String path = String("/q/") + id + ".ima";
  File f = LittleFS.open(path, "w", true);
  if (!f) return "";
  uint8_t hdr[16] = {'F', 'Q', '1', (uint8_t)kind};
  uint32_t rec = clockSet() ? nowEpoch() : 0;
  memcpy(hdr + 4, &rec, 4); memcpy(hdr + 8, &rate, 4); memcpy(hdr + 12, &n, 4);
  f.write(hdr, 16);
  adpcm::Encoder enc;
  static uint8_t out[1025];
  for (size_t i = 0; i < n; i += 2048) {
    size_t m = (n - i) < 2048 ? (n - i) : 2048;
    size_t w = enc.encode(recBuf + i, m, out);
    if (f.write(out, w) != w) { f.close(); LittleFS.remove(path); return ""; }
  }
  size_t w = enc.finish(out); if (w) f.write(out, w);
  f.close();
  return id;
}

// ------------------------------------------------------------------ network
bool wifiUp() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!cfg.ssid.length()) return false;
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  for (int attempt = 0; attempt < 2; attempt++) {
    bool fast = attempt == 0 && apChannel > 0;  // reuse the last AP's channel/BSSID: ~1 s instead of 3-5
    if (fast) WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str(), apChannel, apBssid);
    else WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
    uint32_t t = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t < (fast ? 5000 : 10000)) delay(50);
    if (WiFi.status() == WL_CONNECTED) {
      apChannel = WiFi.channel();
      memcpy(apBssid, WiFi.BSSID(), 6);
      return true;
    }
    WiFi.disconnect(true);
    if (!fast) break;
  }
  apChannel = 0;
  return false;
}
void wifiDown() {
  if (onUsbPower()) return;  // on USB keep it up; reconnecting costs more than staying on
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

// Uploads one queued file. For a question, answer receives the reply text.
// Returns true when the Jetson accepted it (the file is then deleted).
bool uploadOne(const String& path, String* question, String* answer, bool asNote = false) {
  File f = LittleFS.open(path, "r");
  if (!f || f.size() < 16) { if (f) f.close(); LittleFS.remove(path); return false; }
  uint8_t hdr[16]; f.read(hdr, 16);
  if (memcmp(hdr, "FQ1", 3) != 0) { f.close(); LittleFS.remove(path); return false; }
  char kind = hdr[3];
  uint32_t rec, rate; memcpy(&rec, hdr + 4, 4); memcpy(&rate, hdr + 8, 4);
  String id = path.substring(3, path.length() - 4);
  String url = cfg.server + "/api/notes?kind=" + ((kind == 'a' && !asNote) ? "ask" : "note") +
               "&id=" + id + "&recorded=" + String(rec);
  HTTPClient http;
  http.begin(url);
  http.setTimeout((kind == 'a' && !asNote) ? 65000 : 20000);
  http.addHeader("X-Token", cfg.token);
  http.addHeader("Content-Type", "audio/x-ima-adpcm");
  http.addHeader("X-Sample-Rate", String(rate));
  int code = http.sendRequest("POST", &f, f.size() - 16);
  String resp = code > 0 ? http.getString() : "";
  http.end();
  f.close();
  if (code == 200 || code == 202) {
    if (answer || question) {
      JsonDocument doc;
      if (!deserializeJson(doc, resp)) {
        if (question) *question = doc["question"] | "";
        if (answer) *answer = doc["answer"] | "";
      }
    }
    LittleFS.remove(path);
    return true;
  }
  Serial.printf("upload %s failed: %d %s\n", id.c_str(), code, resp.c_str());
  return false;
}

int uploadQueue() {
  int ok = 0;
  File dir = LittleFS.open("/q");
  if (!dir) return 0;
  std::vector<String> paths;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) paths.push_back(String("/q/") + f.name());
  dir.close();
  for (auto& p : paths) {
    // questions left over from a failed upload are filed as notes (the moment has passed)
    if (uploadOne(p, nullptr, nullptr, true)) ok++;
    else break;
  }
  return ok;
}

void showMessage(const String& title, const String& text, uint32_t color, uint32_t maxMs);

bool sync(bool showResult) {
  if (!cfg.server.length() || !cfg.token.length()) return false;
  setLeds(LED_BLUE, 2);
  if (!wifiUp()) { ledsOff(); if (showResult) showMessage("Offline", "Couldn't connect to Wi-Fi \"" + cfg.ssid + "\".", LED_AMBER, 4000); return false; }
  uploadQueue();

  HTTPClient http;
  http.begin(cfg.server + "/api/sync");
  http.setTimeout(10000);
  http.addHeader("X-Token", cfg.token);
  int code = http.GET();
  String body = code == 200 ? http.getString() : "";
  http.end();
  if (code != 200) { ledsOff(); wifiDown(); if (showResult) showMessage("Sync failed", "Jetson answered " + String(code), LED_AMBER, 4000); return false; }

  JsonDocument doc;
  if (deserializeJson(doc, body)) { ledsOff(); wifiDown(); return false; }
  uint32_t now = doc["now"] | 0;
  if (now > 1600000000UL) { struct timeval tv = {(time_t)now, 0}; settimeofday(&tv, nullptr); }
  utcOffset = doc["utc_offset"] | 0;

  // Acknowledge reminders that already went off on the device.
  JsonDocument ack;
  JsonArray ackRem = ack["reminders"].to<JsonArray>();
  for (int i = 0; i < remCount; i++) if (rem[i].fired) ackRem.add(rem[i].id);

  // Replace the reminder list with the server's, keeping local "fired" marks.
  Reminder fresh[6]; uint8_t fc = 0;
  for (JsonObject r : doc["reminders"].as<JsonArray>()) {
    if (fc >= 6) break;
    Reminder& x = fresh[fc]; memset(&x, 0, sizeof x);
    strlcpy(x.id, r["id"] | "", sizeof x.id);
    strlcpy(x.text, r["text"] | "", sizeof x.text);
    x.at = r["at"] | 0;
    for (int i = 0; i < remCount; i++) if (!strcmp(rem[i].id, x.id) && rem[i].fired) x.fired = 1;
    fc++;
  }
  memcpy(rem, fresh, sizeof fresh); remCount = fc;

  taskCount = 0;
  for (JsonObject t : doc["tasks"].as<JsonArray>()) {
    if (taskCount >= 6) break;
    strlcpy(tasks[taskCount++], t["text"] | "", 48);
  }

  JsonArray ackMsg = ack["messages"].to<JsonArray>();
  std::vector<String> msgs;
  for (JsonObject m : doc["messages"].as<JsonArray>()) { msgs.push_back(m["text"] | ""); ackMsg.add(m["id"].as<int>()); }

  if (ackRem.size() || ackMsg.size()) {
    String a; serializeJson(ack, a);
    HTTPClient h2; h2.begin(cfg.server + "/api/ack"); h2.setTimeout(10000);
    h2.addHeader("X-Token", cfg.token); h2.addHeader("Content-Type", "application/json");
    if (h2.POST(a) == 200) {  // forget fired reminders the server now knows about
      uint8_t k = 0;
      for (int i = 0; i < remCount; i++) if (!rem[i].fired) rem[k++] = rem[i];
      remCount = k;
    }
    h2.end();
  }
  lastSync = nowEpoch();
  ledsOff();
  wifiDown();
  for (auto& m : msgs) showMessage("Message", m, LED_WHITE, 30000);
  return true;
}

// ------------------------------------------------------------------ screens that wait for B
void showMessage(const String& title, const String& text, uint32_t color, uint32_t maxMs) {
  screen(title, text, TFT_YELLOW);
  footer("B: dismiss");
  uint32_t t = millis();
  bool on = false;
  while (millis() - t < maxMs) {
    M5.update();
    if (M5.BtnB.wasPressed()) break;
    on = !on; if (color == LED_AMBER) setLeds(on ? LED_AMBER : 0); else setLeds(color, 2);
    delay(250);
  }
  ledsOff();
  lastActivity = millis();
}

void checkReminders() {
  if (!clockSet()) return;
  uint32_t now = nowEpoch();
  for (int i = 0; i < remCount; i++) {
    if (!rem[i].fired && rem[i].at <= now + 5) {
      rem[i].fired = 1;
      showMessage("Reminder " + localTime(rem[i].at), rem[i].text, LED_AMBER, 60000);
    }
  }
}

void showTasks() {
  String body;
  if (!taskCount) body = "No open tasks.";
  for (int i = 0; i < taskCount; i++) body += "- " + String(tasks[i]) + "\n";
  screen("Tasks", body);
  footer("B: back");
  uint32_t t = millis();
  while (millis() - t < 20000) { M5.update(); if (M5.BtnB.wasPressed()) break; delay(20); }
  lastActivity = millis();
  statusScreen();
}

// ------------------------------------------------------------------ the two flows
void noteFlow() {
  uint32_t rate;
  size_t n = record(PIN_BTN_A, LED_RED, "Recording note", rate);
  if (!n) { statusScreen(); return; }
  String id = saveRecording(n, rate, 'n');
  if (!id.length()) { showMessage("Error", "Couldn't save the note (flash full?)", LED_AMBER, 5000); return; }
  screen("Saved", String(n / (rate ? rate : 1)) + " s note. Uploading...", TFT_GREEN);
  setLeds(LED_BLUE, 3);
  bool sent = wifiUp() && uploadOne(String("/q/") + id + ".ima", nullptr, nullptr);
  wifiDown();
  if (sent) { setLeds(LED_GREEN); screen("Sent", "The Jetson is filing it.", TFT_GREEN); delay(900); }
  else { setLeds(LED_AMBER, 3); screen("Saved", "Offline: it will upload at the next sync.", TFT_YELLOW); delay(1500); }
  ledsOff();
  lastActivity = millis();
  statusScreen();
}

void askFlow() {
  uint32_t rate;
  size_t n = record(PIN_BTN_C, LED_PURPLE, "Ask a question", rate);
  if (!n) { statusScreen(); return; }
  String id = saveRecording(n, rate, 'a');
  if (!id.length()) { showMessage("Error", "Couldn't save the recording", LED_AMBER, 5000); return; }
  screen("Thinking...", "Sent to the Jetson.", TFT_MAGENTA);
  setLeds(LED_PURPLE, 4);
  String q, a;
  bool ok = wifiUp() && uploadOne(String("/q/") + id + ".ima", &q, &a);
  wifiDown();
  ledsOff();
  if (!ok) { showMessage("Offline", "Couldn't reach the Jetson. Kept as a note for later.", LED_AMBER, 5000); return; }
  showMessage(q.length() ? q.substring(0, 24) : String("Answer"), a.length() ? a : String("(no answer)"), LED_PURPLE, 60000);
  statusScreen();
}

// ------------------------------------------------------------------ serial setup
void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') { if (line.length() < 200) line += c; continue; }
    String cmd = line; line = "";
    cmd.trim();
    int sp = cmd.indexOf(' ');
    String key = sp < 0 ? cmd : cmd.substring(0, sp);
    String val = sp < 0 ? "" : cmd.substring(sp + 1);
    if (key == "ssid" || key == "pass" || key == "server" || key == "token") {
      if (key == "server") { val.trim(); while (val.endsWith("/")) val.remove(val.length() - 1); }
      saveConfig(key.c_str(), val);
      Serial.printf("OK %s set\n", key.c_str());
      apChannel = 0;
    } else if (key == "show") {
      Serial.printf("ssid=%s pass=%s server=%s token=%s queued=%d battery=%d usb=%d\n",
                    cfg.ssid.c_str(), cfg.pass.length() ? "(set)" : "(empty)", cfg.server.c_str(),
                    cfg.token.length() ? "(set)" : "(empty)", queuedCount(), M5.Power.getBatteryLevel(), onUsbPower());
    } else if (key == "sync") {
      Serial.println(sync(true) ? "OK synced" : "ERR sync failed");
      statusScreen();
    } else if (key == "mic") {  // 4 s test recording, uploaded as a note
      uint32_t rate;
      size_t n = record(-4000, LED_RED, "Mic test (4 s)", rate);
      String id = n ? saveRecording(n, rate, 'n') : String("");
      bool sent = id.length() && wifiUp() && uploadOne(String("/q/") + id + ".ima", nullptr, nullptr);
      Serial.printf("MIC id=%s sent=%d\n", id.c_str(), sent);
      statusScreen();
    } else if (key == "reboot") {
      ESP.restart();
    } else if (cmd.length()) {
      Serial.println("ERR commands: ssid, pass, server, token, show, sync, reboot");
    }
    lastActivity = millis();
  }
}

// ------------------------------------------------------------------ sleep
void goToSleep() {
  uint32_t now = nowEpoch();
  uint32_t next = lastSync + SYNC_EVERY_S;
  for (int i = 0; i < remCount; i++) if (!rem[i].fired && rem[i].at < next) next = rem[i].at;
  uint32_t secs = clockSet() && next > now ? next - now : SYNC_EVERY_S;
  if (secs < 5) secs = 5;
  ledsOff();
  screenSleep();
  WiFi.disconnect(true); WiFi.mode(WIFI_OFF);
  Serial.printf("sleeping %u s\n", secs); Serial.flush();
  // wait for the buttons to be released, or they'd wake us straight away
  while (digitalRead(PIN_BTN_A) == LOW || digitalRead(PIN_BTN_C) == LOW) delay(10);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN_A, 0);
  esp_sleep_enable_ext1_wakeup(1ULL << PIN_BTN_C, ESP_EXT1_WAKEUP_ALL_LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)secs * 1000000ULL);
  esp_deep_sleep_start();
}

// ------------------------------------------------------------------ main
void setup() {
  pinMode(PIN_BTN_A, INPUT); pinMode(PIN_BTN_B, INPUT); pinMode(PIN_BTN_C, INPUT);
  bool holdA = digitalRead(PIN_BTN_A) == LOW, holdC = digitalRead(PIN_BTN_C) == LOW;
  leds.begin(); leds.setBrightness(60);
  if (holdA) setLeds(LED_RED, 1); else if (holdC) setLeds(LED_PURPLE, 1);  // instant feedback while booting

  auto mc = M5.config();
  mc.internal_spk = false;  // the speaker shares I2S0 with the mic ADC
  mc.internal_mic = false;
  mc.clear_display = true;
  M5.begin(mc);
  M5.Display.setBrightness(110);
  M5.Display.setRotation(1);
  pinMode(25, OUTPUT); digitalWrite(25, LOW);  // keep the speaker amp quiet
  // IP5306: keep the boost converter on at light load, or the Fire powers
  // itself off when it goes to sleep and the buttons can't wake it.
  M5.In_I2C.bitOn(IP5306_ADDR, 0x00, 0x02, 400000);

  Serial.begin(115200);
  bootCount++;
  setCpuFrequencyMhz(80);
  LittleFS.begin(true);
  LittleFS.mkdir("/q");
  loadConfig();
  lastActivity = millis();

  esp_sleep_wakeup_cause_t why = esp_sleep_get_wakeup_cause();
  if (why == ESP_SLEEP_WAKEUP_EXT0 || holdA) { noteFlow(); }
  else if (why == ESP_SLEEP_WAKEUP_EXT1 || holdC) { askFlow(); }
  else if (why == ESP_SLEEP_WAKEUP_TIMER) {
    checkReminders();
    if (nowEpoch() >= lastSync + SYNC_EVERY_S - 30 || !clockSet()) sync(false);
    checkReminders();
    goToSleep();
  } else {  // power on / reset
    statusScreen();
    sync(false);
    checkReminders();
    statusScreen();
  }
}

void loop() {
  M5.update();
  handleSerial();
  if (M5.BtnA.isPressed()) { screenWake(); noteFlow(); }
  else if (M5.BtnC.isPressed()) { screenWake(); askFlow(); }
  else if (M5.BtnB.wasPressed()) {
    if (!screenOn) { screenWake(); statusScreen(); } else showTasks();
    lastActivity = millis();
  }
  checkReminders();

  bool usb = onUsbPower();
  if (usb) {  // desk mode: stay awake, sync often, dim the screen when idle
    static uint32_t lastClock = 0;
    if (nowEpoch() >= lastSync + SYNC_EVERY_USB_S) { sync(false); if (screenOn) statusScreen(); }
    if (screenOn && millis() - lastActivity > SCREEN_IDLE_MS) screenSleep();
    if (screenOn && millis() - lastClock > 30000) { lastClock = millis(); statusScreen(); }
  } else if (millis() - lastActivity > AWAKE_IDLE_MS) {
    goToSleep();
  }
  delay(20);
}
