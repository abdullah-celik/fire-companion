// fire-companion: M5Stack Fire as a pocket voice remote for the Jetson.
//
//   Hold A  -> record a voice note (filed on the Jetson as note/task/reminder)
//   Hold C  -> ask a question, the answer appears on screen
//   Press B -> wake / show open tasks / dismiss a message
//
// Design (v2):
// - The UI runs in loop() and never waits on the network. All Wi-Fi work
//   (uploads, questions, syncs) runs in a background task on the other core
//   and reports back through a queue, so buttons respond instantly.
// - On battery the Fire light-sleeps between uses: RAM and the screen state
//   are kept, any button wakes it in milliseconds (no reboot), and a timer
//   wakes it for reminders and the 30-minute sync.
// - On USB it stays awake, syncs every 2 minutes in the background, and turns
//   the screen off after 30 s idle.
// - Recordings are saved to flash first (IMA ADPCM, 4:1) and deleted only
//   once the Jetson confirms them.
// - An event log in flash (/log.txt, serial "log") records boots with their
//   reset reason, battery level, Wi-Fi and upload failures.
//
// Serial commands (115200 baud): ssid <name> | pass <pw> | server <url> |
//   token <t> | show | sync | mic | log | clearlog | reboot
// tools/fire-setup.py sends the setup ones for you.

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
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <sys/time.h>
#include <deque>
#include <vector>
#include "adpcm.h"

// ------------------------------------------------------------------ hardware / tuning
static const gpio_num_t PIN_BTN_A = GPIO_NUM_39, PIN_BTN_B = GPIO_NUM_38, PIN_BTN_C = GPIO_NUM_37;
static const int PIN_LEDS = 15, NUM_LEDS = 10;
static const adc1_channel_t MIC_CH = ADC1_CHANNEL_6;  // GPIO34, the Fire's analog mic
static const uint8_t IP5306_ADDR = 0x75;

static const uint32_t MAX_REC_SECS = 60;
static const uint32_t MIN_REC_MS = 500;
static const int DECIM = 5;                       // I2S-ADC really runs ~88 kHz; /5 -> ~17.6 kHz
static const uint32_t SYNC_EVERY_S = 30 * 60;     // on battery
static const uint32_t SYNC_EVERY_USB_S = 2 * 60;  // on USB
static const uint32_t SLEEP_AFTER_MS = 12000;     // battery: light-sleep after this idle time
static const uint32_t SCREEN_OFF_MS = 30000;      // USB: screen off after this idle time

Adafruit_NeoPixel leds(NUM_LEDS, PIN_LEDS, NEO_GRB + NEO_KHZ800);

const uint32_t LED_RED = 0x300000, LED_BLUE = 0x000028, LED_GREEN = 0x002800,
               LED_AMBER = 0x301400, LED_PURPLE = 0x200030, LED_WHITE = 0x101010;

// ------------------------------------------------------------------ shared state
struct Config { String ssid, pass, server, token; } cfg;   // written only from the UI task

struct Reminder { String id, text; uint32_t at; bool fired; };
SemaphoreHandle_t stateMux;            // guards reminders, tasks, utcOffset, lastSync*
std::vector<Reminder> reminders;
std::vector<String> taskList;
int32_t utcOffset = 0;
uint32_t lastSyncOk = 0, lastSyncTry = 0;

enum JobType : uint8_t { J_UPLOAD, J_ASK, J_SYNC };
struct Job { JobType type; char path[40]; };
enum ResType : uint8_t { R_SENT, R_ANSWER, R_MESSAGE, R_SYNCED };
struct Result { ResType type; bool ok; char title[48]; char text[420]; };
QueueHandle_t jobQ, resQ;
volatile bool netBusy = false;

// ------------------------------------------------------------------ small helpers
uint32_t nowEpoch() { return (uint32_t)time(nullptr); }
bool clockSet() { return nowEpoch() > 1600000000UL; }

// Read on the UI task only (the I2C bus isn't shared); the network task uses usbPower.
bool onUsbPower() { return M5.In_I2C.readRegister8(IP5306_ADDR, 0x70, 400000) & 0x08; }
volatile bool usbPower = false;

String localTime(uint32_t epoch, bool withDay = false) {
  int32_t off; xSemaphoreTake(stateMux, portMAX_DELAY); off = utcOffset; xSemaphoreGive(stateMux);
  time_t t = epoch + off;
  struct tm tmv; gmtime_r(&t, &tmv);
  char b[24];
  strftime(b, sizeof b, withDay ? "%a %H:%M" : "%H:%M", &tmv);
  return b;
}

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "CRASH (panic)";
    case ESP_RST_INT_WDT: return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT: return "HANG (task watchdog)";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep-sleep wake";
    case ESP_RST_BROWNOUT: return "BROWNOUT (power dip)";
    case ESP_RST_EXT: return "reset button";
    default: return "unknown (power glitch?)";
  }
}

// Event log in flash, kept under ~12 KB. Safe to call from both tasks.
void logEvent(const char* fmt, ...) {
  char msg[160];
  va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
  char line[200];
  if (clockSet()) {
    time_t t = nowEpoch() + utcOffset; struct tm tmv; gmtime_r(&t, &tmv);
    char ts[20]; strftime(ts, sizeof ts, "%m-%d %H:%M:%S", &tmv);
    snprintf(line, sizeof line, "%s %s", ts, msg);
  } else {
    snprintf(line, sizeof line, "+%lus %s", (unsigned long)(millis() / 1000), msg);
  }
  Serial.println(line);
  File f = LittleFS.open("/log.txt", "a");
  if (!f) return;
  f.println(line);
  bool big = f.size() > 12000;
  f.close();
  if (big) {  // keep the newest half
    File in = LittleFS.open("/log.txt", "r");
    in.seek(in.size() - 6000);
    in.readStringUntil('\n');
    String rest = in.readString();
    in.close();
    File out = LittleFS.open("/log.txt", "w");
    out.print(rest);
    out.close();
  }
}

// ------------------------------------------------------------------ LEDs (UI task only)
void setLeds(uint32_t color, int n = NUM_LEDS) {
  leds.clear();
  for (int i = 0; i < n && i < NUM_LEDS; i++) leds.setPixelColor(i, color);
  leds.show();
}
void ledsOff() { leds.clear(); leds.show(); }

// ------------------------------------------------------------------ screen (UI task only)
bool screenOn = true;
void screenWake() {
  if (!screenOn) { M5.Display.wakeup(); M5.Display.setBrightness(110); screenOn = true; }
}
void screenSleep() {
  if (screenOn) { M5.Display.setBrightness(0); M5.Display.sleep(); screenOn = false; }
}

int drawWrapped(const String& text, int y, int size = 2, uint16_t color = TFT_WHITE) {
  auto& d = M5.Display;
  d.setTextSize(size); d.setTextColor(color, TFT_BLACK);
  const int w = d.width() - 16, lineH = 9 * size, bottom = d.height() - 16;
  String line, word;
  auto flush = [&]() { if (y <= bottom - lineH) d.drawString(line, 8, y); y += lineH; line = ""; };
  for (size_t i = 0; i <= text.length(); i++) {
    char c = i < text.length() ? text[i] : ' ';
    if (c == ' ' || c == '\n') {
      String trial = line.length() ? line + " " + word : word;
      if (d.textWidth(trial) > w && line.length()) { flush(); line = word; }
      else line = trial;
      word = "";
      if (c == '\n') flush();
    } else word += c;
  }
  if (line.length()) flush();
  return y;
}

void drawScreen(const String& title, const String& body, uint16_t titleColor, const String& hint) {
  screenWake();
  auto& d = M5.Display;
  d.startWrite();
  d.fillScreen(TFT_BLACK);
  d.setTextDatum(top_left);
  d.setTextSize(2); d.setTextColor(titleColor, TFT_BLACK);
  d.drawString(title, 8, 6);
  d.drawFastHLine(0, 28, d.width(), 0x39E7);
  drawWrapped(body, 38);
  d.setTextSize(1); d.setTextColor(0x8410, TFT_BLACK);
  d.drawString(hint, 8, d.height() - 12);
  d.endWrite();
}

// ------------------------------------------------------------------ config
void loadConfig() {
  Preferences p; p.begin("fire", true);
  cfg.ssid = p.getString("ssid", ""); cfg.pass = p.getString("pass", "");
  cfg.server = p.getString("server", ""); cfg.token = p.getString("token", "");
  p.end();
}
void saveConfig(const char* key, const String& v) {
  Preferences p; p.begin("fire", false); p.putString(key, v); p.end();
  loadConfig();
}

int queuedCount() {
  int n = 0;
  File dir = LittleFS.open("/q");
  if (!dir) return 0;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) n++;
  return n;
}

// ================================================================== NETWORK TASK
// Everything below until "UI" runs on core 0 in netTask(); it never touches
// the display or LEDs, only posts Results.

uint8_t apBssid[6]; int32_t apChannel = 0;

bool wifiUp() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!cfg.ssid.length()) return false;
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_11dBm);  // lower current spikes; plenty indoors
  for (int attempt = 0; attempt < 2; attempt++) {
    bool fast = attempt == 0 && apChannel > 0;
    if (fast) WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str(), apChannel, apBssid);
    else WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
    uint32_t t = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t < (fast ? 4000 : 10000)) delay(50);
    if (WiFi.status() == WL_CONNECTED) {
      apChannel = WiFi.channel(); memcpy(apBssid, WiFi.BSSID(), 6);
      return true;
    }
    WiFi.disconnect(true);
    if (!fast) break;
  }
  apChannel = 0;
  logEvent("wifi: can't connect to '%s'", cfg.ssid.c_str());
  return false;
}
void wifiDown() { WiFi.disconnect(true); WiFi.mode(WIFI_OFF); }

void post(ResType t, bool ok, const String& title, const String& text) {
  Result r; r.type = t; r.ok = ok;
  strlcpy(r.title, title.c_str(), sizeof r.title);
  strlcpy(r.text, text.c_str(), sizeof r.text);
  xQueueSend(resQ, &r, pdMS_TO_TICKS(1000));
}

// Uploads one queued file; deletes it once the Jetson accepts it.
bool uploadOne(const String& path, bool asNote, String* q, String* a) {
  File f = LittleFS.open(path, "r");
  if (!f || f.size() < 16) { if (f) f.close(); LittleFS.remove(path); return false; }
  uint8_t hdr[16]; f.read(hdr, 16);
  if (memcmp(hdr, "FQ1", 3) != 0) { f.close(); LittleFS.remove(path); return false; }
  bool ask = hdr[3] == 'a' && !asNote;
  uint32_t rec, rate; memcpy(&rec, hdr + 4, 4); memcpy(&rate, hdr + 8, 4);
  String id = path.substring(3, path.length() - 4);
  HTTPClient http;
  http.begin(cfg.server + "/api/notes?kind=" + (ask ? "ask" : "note") + "&id=" + id + "&recorded=" + String(rec));
  http.setTimeout(ask ? 65000 : 20000);
  http.addHeader("X-Token", cfg.token);
  http.addHeader("Content-Type", "audio/x-ima-adpcm");
  http.addHeader("X-Sample-Rate", String(rate));
  int code = http.sendRequest("POST", &f, f.size() - 16);
  String resp = code > 0 ? http.getString() : "";
  http.end();
  f.close();
  if (code == 200 || code == 202) {
    if (q || a) {
      JsonDocument doc;
      if (!deserializeJson(doc, resp)) {
        if (q) *q = doc["question"] | "";
        if (a) *a = doc["answer"] | "";
      }
    }
    LittleFS.remove(path);
    return true;
  }
  logEvent("upload %s failed: HTTP %d", id.c_str(), code);
  return false;
}

void uploadBacklog() {
  std::vector<String> paths;
  File dir = LittleFS.open("/q");
  if (!dir) return;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) paths.push_back(String("/q/") + f.name());
  dir.close();
  for (auto& p : paths) if (!uploadOne(p, true, nullptr, nullptr)) break;  // stale questions go in as notes
}

bool doSync() {
  if (!cfg.server.length() || !cfg.token.length()) return false;
  xSemaphoreTake(stateMux, portMAX_DELAY); lastSyncTry = nowEpoch(); xSemaphoreGive(stateMux);
  if (!wifiUp()) return false;
  uploadBacklog();

  HTTPClient http;
  http.begin(cfg.server + "/api/sync");
  http.setTimeout(10000);
  http.addHeader("X-Token", cfg.token);
  int code = http.GET();
  String body = code == 200 ? http.getString() : "";
  http.end();
  if (code != 200) { logEvent("sync failed: HTTP %d", code); return false; }
  JsonDocument doc;
  if (deserializeJson(doc, body)) { logEvent("sync: bad JSON"); return false; }

  uint32_t now = doc["now"] | 0;
  if (now > 1600000000UL) { struct timeval tv = {(time_t)now, 0}; settimeofday(&tv, nullptr); }

  JsonDocument ack;
  JsonArray ackRem = ack["reminders"].to<JsonArray>();
  JsonArray ackMsg = ack["messages"].to<JsonArray>();

  xSemaphoreTake(stateMux, portMAX_DELAY);
  utcOffset = doc["utc_offset"] | 0;
  for (auto& r : reminders) if (r.fired) ackRem.add(r.id);
  std::vector<Reminder> fresh;
  for (JsonObject r : doc["reminders"].as<JsonArray>()) {
    Reminder x{String(r["id"] | ""), String(r["text"] | ""), r["at"] | 0u, false};
    for (auto& old : reminders) if (old.id == x.id && old.fired) x.fired = true;
    fresh.push_back(x);
  }
  reminders.swap(fresh);
  taskList.clear();
  for (JsonObject t : doc["tasks"].as<JsonArray>()) taskList.push_back(String(t["text"] | ""));
  xSemaphoreGive(stateMux);

  std::vector<String> msgs;
  for (JsonObject m : doc["messages"].as<JsonArray>()) { msgs.push_back(String(m["text"] | "")); ackMsg.add(m["id"].as<int>()); }

  if (ackRem.size() || ackMsg.size()) {
    String a; serializeJson(ack, a);
    HTTPClient h; h.begin(cfg.server + "/api/ack"); h.setTimeout(10000);
    h.addHeader("X-Token", cfg.token); h.addHeader("Content-Type", "application/json");
    if (h.POST(a) == 200) {
      xSemaphoreTake(stateMux, portMAX_DELAY);
      std::vector<Reminder> keep;
      for (auto& r : reminders) if (!r.fired) keep.push_back(r);
      reminders.swap(keep);
      xSemaphoreGive(stateMux);
    }
    h.end();
  }
  xSemaphoreTake(stateMux, portMAX_DELAY); lastSyncOk = nowEpoch(); xSemaphoreGive(stateMux);
  for (auto& m : msgs) post(R_MESSAGE, true, "Message", m);
  return true;
}

void netTask(void*) {
  Job job;
  for (;;) {
    if (xQueueReceive(jobQ, &job, pdMS_TO_TICKS(5000)) != pdTRUE) {
      // idle: on battery, drop Wi-Fi so it doesn't drain the battery
      if (WiFi.getMode() != WIFI_OFF && !usbPower) wifiDown();
      continue;
    }
    netBusy = true;
    if (job.type == J_UPLOAD) {
      bool ok = wifiUp() && uploadOne(job.path, false, nullptr, nullptr);
      post(R_SENT, ok, "", "");
    } else if (job.type == J_ASK) {
      String q, a;
      bool ok = wifiUp() && uploadOne(job.path, false, &q, &a);
      post(R_ANSWER, ok, q, ok ? a : String("Couldn't reach the Jetson. Kept as a note for later."));
    } else if (job.type == J_SYNC) {
      bool ok = doSync();
      post(R_SYNCED, ok, "", "");
    }
    if (uxQueueMessagesWaiting(jobQ) == 0 && !usbPower) wifiDown();
    netBusy = false;
  }
}

bool enqueue(JobType t, const String& path = "") {
  Job j; j.type = t; strlcpy(j.path, path.c_str(), sizeof j.path);
  if (t == J_SYNC && (netBusy || uxQueueMessagesWaiting(jobQ))) return false;  // don't pile up syncs
  return xQueueSend(jobQ, &j, 0) == pdTRUE;
}

// ================================================================== RECORDING (UI task)
int16_t* recBuf = nullptr;
size_t recCap = 0;

bool micStart() {
  i2s_config_t c = {};
  c.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_ADC_BUILT_IN);
  c.sample_rate = 16000;
  c.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  c.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  c.communication_format = I2S_COMM_FORMAT_STAND_MSB;
  c.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  c.dma_buf_count = 8;
  c.dma_buf_len = 512;
  if (i2s_driver_install(I2S_NUM_0, &c, 0, nullptr) != ESP_OK) return false;
  adc1_config_width(ADC_WIDTH_BIT_12);
  adc1_config_channel_atten(MIC_CH, ADC_ATTEN_DB_11);
  i2s_set_adc_mode(ADC_UNIT_1, MIC_CH);
  i2s_adc_enable(I2S_NUM_0);
  return true;
}
void micStop() { i2s_adc_disable(I2S_NUM_0); i2s_driver_uninstall(I2S_NUM_0); }

// Records while `pin` is held (or for -holdMs ms if pin is GPIO_NUM_NC).
size_t record(gpio_num_t pin, int32_t timedMs, uint32_t color, const char* label, uint32_t& rate) {
  if (!recBuf) {
    recCap = (size_t)20000 * MAX_REC_SECS;
    recBuf = (int16_t*)ps_malloc(recCap * sizeof(int16_t));
    if (!recBuf) { logEvent("rec: no PSRAM buffer"); return 0; }
  }
  setLeds(color, 1);
  drawScreen(label, "Speak now. Release the button when you're done.", TFT_RED, "");
  if (!micStart()) { logEvent("rec: mic failed to start"); return 0; }

  static uint16_t raw[512];
  size_t n = 0;
  float dc = 2048, acc = 0; int accN = 0; bool primed = false;
  uint32_t t0 = 0, lastDraw = 0, startMs = millis();
  auto held = [&]() { return pin != GPIO_NUM_NC ? gpio_get_level(pin) == 0 : millis() - startMs < (uint32_t)timedMs; };
  while (held() && n < recCap) {
    feedLoopWDT();
    size_t bytes = 0;
    i2s_read(I2S_NUM_0, raw, sizeof raw, &bytes, pdMS_TO_TICKS(100));
    size_t cnt = bytes / 2;
    if (!cnt) continue;
    if (!t0) t0 = micros();
    if (!primed) { uint32_t s = 0; for (size_t i = 0; i < cnt; i++) s += raw[i] & 0x0FFF; dc = (float)s / cnt; primed = true; }
    for (size_t i = 0; i < cnt && n < recCap; i++) {
      float x = (float)(raw[i] & 0x0FFF);
      dc += (x - dc) * (1.0f / 8192.0f);
      acc += x - dc;
      if (++accN == DECIM) {
        float y = acc * (16.0f / DECIM);
        recBuf[n++] = (int16_t)(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
        acc = 0; accN = 0;
      }
    }
    uint32_t el = millis() - startMs;
    if (el - lastDraw >= 250) {
      lastDraw = el;
      auto& d = M5.Display;
      d.fillRect(8, 190, 220, 24, TFT_BLACK);
      d.setTextSize(3); d.setTextColor(TFT_RED, TFT_BLACK);
      d.drawString(String(el / 1000) + "." + String((el / 100) % 10) + " s", 8, 190);
      setLeds(color, 1 + (el / 500) % NUM_LEDS);
    }
  }
  uint32_t us = micros() - t0;
  micStop();
  ledsOff();
  rate = us > 100000 ? (uint32_t)((uint64_t)n * 1000000ULL / us) : 17600;
  if (millis() - startMs < MIN_REC_MS) return 0;
  size_t trim = rate * 80 / 1000;  // the button click at the end
  return n > trim ? n - trim : 0;
}

String saveRecording(size_t n, uint32_t rate, char kind) {
  char id[20];
  snprintf(id, sizeof id, "f%08lx%04lx", (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xFFFF));
  String path = String("/q/") + id + ".ima";
  File f = LittleFS.open(path, "w", true);
  if (!f) { logEvent("save: can't open %s", path.c_str()); return ""; }
  uint8_t hdr[16] = {'F', 'Q', '1', (uint8_t)kind};
  uint32_t rec = clockSet() ? nowEpoch() : 0;
  memcpy(hdr + 4, &rec, 4); memcpy(hdr + 8, &rate, 4); memcpy(hdr + 12, &n, 4);
  f.write(hdr, 16);
  adpcm::Encoder enc;
  static uint8_t out[1025];
  for (size_t i = 0; i < n; i += 2048) {
    feedLoopWDT();
    size_t m = (n - i) < 2048 ? (n - i) : 2048;
    size_t w = enc.encode(recBuf + i, m, out);
    if (f.write(out, w) != w) { f.close(); LittleFS.remove(path); logEvent("save: flash full?"); return ""; }
  }
  size_t w = enc.finish(out); if (w) f.write(out, w);
  f.close();
  return path;
}

// ================================================================== UI
enum Mode { M_HOME, M_SHOW, M_WAIT_ANSWER, M_TASKS };
Mode mode = M_HOME;
uint32_t modeUntil = 0;           // auto-return to home after this (millis), 0 = never
uint32_t lastActivity = 0;
bool homeDirty = true;
String homeMinute;
struct Msg { String title, text; uint32_t color; uint32_t ms; };
std::deque<Msg> inbox;
uint32_t ledFlashUntil = 0; uint32_t ledFlashColor = 0;
uint32_t followSyncAt = 0;   // sync shortly after a note upload, to pick up a new reminder
bool blinkAmber = false;

void touch() { lastActivity = millis(); }

void flashLeds(uint32_t color, uint32_t ms) { ledFlashColor = color; ledFlashUntil = millis() + ms; setLeds(color); }

void drawHome() {
  String t = clockSet() ? localTime(nowEpoch(), true) : String("--:--");
  homeMinute = t;
  int bat = M5.Power.getBatteryLevel();
  bool usb = onUsbPower();
  String body = "Battery " + String(bat) + "%" + (usb ? " (charging)" : "") + "\n";
  int q = queuedCount();
  if (q) body += String(q) + " recording(s) waiting to upload\n";
  xSemaphoreTake(stateMux, portMAX_DELAY);
  body += String(taskList.size()) + " open task(s)\n";
  uint32_t next = 0;
  for (auto& r : reminders) if (!r.fired && (!next || r.at < next)) next = r.at;
  uint32_t ok = lastSyncOk;
  xSemaphoreGive(stateMux);
  if (next) body += "Next reminder " + localTime(next, true) + "\n";
  if (!cfg.ssid.length() || !cfg.token.length()) body += "\nNot set up: run tools/fire-setup.py";
  else if (!ok) body += "\nNot synced yet";
  if (netBusy) body += "\nSyncing...";
  drawScreen("Fire  " + t, body, TFT_CYAN, "Hold A: note    B: tasks    Hold C: ask");
  homeDirty = false;
}

void goHome() { mode = M_HOME; modeUntil = 0; homeDirty = true; }

void showNextMessage() {
  if (inbox.empty()) { goHome(); return; }
  Msg m = inbox.front(); inbox.pop_front();
  drawScreen(m.title, m.text, TFT_YELLOW, inbox.empty() ? "B: dismiss" : "B: next");
  blinkAmber = m.color == LED_AMBER;
  if (!blinkAmber) setLeds(m.color, 2);
  mode = M_SHOW; modeUntil = millis() + m.ms;
}

void pushMessage(const String& title, const String& text, uint32_t color, uint32_t ms) {
  inbox.push_back({title, text, color, ms});
  if (mode == M_HOME || mode == M_TASKS) showNextMessage();
}

void showTasks() {
  String body;
  xSemaphoreTake(stateMux, portMAX_DELAY);
  if (taskList.empty()) body = "No open tasks.";
  for (auto& t : taskList) body += "- " + t + "\n";
  xSemaphoreGive(stateMux);
  drawScreen("Tasks", body, TFT_CYAN, "B: back");
  mode = M_TASKS; modeUntil = millis() + 20000;
}

void noteFlow() {
  uint32_t rate;
  size_t n = record(PIN_BTN_A, 0, LED_RED, "Recording note", rate);
  touch();
  if (!n) { goHome(); return; }
  String path = saveRecording(n, rate, 'n');
  if (!path.length()) { pushMessage("Error", "Couldn't save the note. Flash full?", LED_AMBER, 6000); return; }
  drawScreen("Saved", String(n / rate) + " s note. Sending to the Jetson...", TFT_GREEN, "");
  setLeds(LED_BLUE, 3);
  enqueue(J_UPLOAD, path);
  mode = M_HOME; modeUntil = 0;   // home redraws when the upload result arrives
}

void askFlow() {
  uint32_t rate;
  size_t n = record(PIN_BTN_C, 0, LED_PURPLE, "Ask a question", rate);
  touch();
  if (!n) { goHome(); return; }
  String path = saveRecording(n, rate, 'a');
  if (!path.length()) { pushMessage("Error", "Couldn't save the recording.", LED_AMBER, 6000); return; }
  drawScreen("Thinking...", "Sent to the Jetson. The answer will appear here.", TFT_MAGENTA, "B: cancel");
  setLeds(LED_PURPLE, 4);
  enqueue(J_ASK, path);
  mode = M_WAIT_ANSWER; modeUntil = millis() + 90000;
}

void handleResult(const Result& r) {
  if (r.type == R_SENT) {
    flashLeds(r.ok ? LED_GREEN : LED_AMBER, r.ok ? 700 : 1500);
    // The Jetson files the note (and creates any reminder) 5-20 s after the
    // upload; sync then so a "remind me in 2 minutes" isn't missed on battery.
    if (r.ok) followSyncAt = millis() + 25000;
    if (!r.ok) pushMessage("Saved offline", "Couldn't reach the Jetson. The note will upload at the next sync.", LED_AMBER, 5000);
    homeDirty = true;
  } else if (r.type == R_ANSWER) {
    ledsOff();
    if (mode == M_WAIT_ANSWER) { mode = M_HOME; }
    String title = strlen(r.title) ? String(r.title) : String("Answer");
    if (title.length() > 22) title = title.substring(0, 21) + "...";
    pushMessage(title, r.text, r.ok ? LED_PURPLE : LED_AMBER, 60000);
    touch();
  } else if (r.type == R_MESSAGE) {
    pushMessage(r.title, r.text, LED_WHITE, 30000);
    touch();
  } else if (r.type == R_SYNCED) {
    homeDirty = true;
  }
}

void checkReminders() {
  if (!clockSet()) return;
  uint32_t now = nowEpoch();
  std::vector<std::pair<uint32_t, String>> due;
  xSemaphoreTake(stateMux, portMAX_DELAY);
  for (auto& r : reminders) if (!r.fired && r.at <= now + 2) { r.fired = true; due.push_back({r.at, r.text}); }
  xSemaphoreGive(stateMux);
  for (auto& d : due) {
    logEvent("reminder: %s", d.second.c_str());
    pushMessage("Reminder " + localTime(d.first), d.second, LED_AMBER, 60000);
    touch();
  }
}

// ------------------------------------------------------------------ serial
void lightSleepUntilNeeded(uint32_t maxSecs);
void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') { if (line.length() < 200) line += c; continue; }
    String cmd = line; line = ""; cmd.trim();
    int sp = cmd.indexOf(' ');
    String key = sp < 0 ? cmd : cmd.substring(0, sp);
    String val = sp < 0 ? "" : cmd.substring(sp + 1);
    if (key == "ssid" || key == "pass" || key == "server" || key == "token") {
      if (key == "server") { val.trim(); while (val.endsWith("/")) val.remove(val.length() - 1); }
      saveConfig(key.c_str(), val);
      apChannel = 0;
      Serial.printf("OK %s set\n", key.c_str());
      homeDirty = true;
    } else if (key == "show") {
      Serial.printf("ssid=%s pass=%s server=%s token=%s queued=%d battery=%d usb=%d heap=%u psram=%u\n",
                    cfg.ssid.c_str(), cfg.pass.length() ? "(set)" : "(empty)", cfg.server.c_str(),
                    cfg.token.length() ? "(set)" : "(empty)", queuedCount(), (int)M5.Power.getBatteryLevel(),
                    onUsbPower(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    } else if (key == "sync") {
      enqueue(J_SYNC);
      uint32_t t = millis();
      while (millis() - t < 1000 && !netBusy) delay(10);
      while (netBusy && millis() - t < 110000) { feedLoopWDT(); delay(50); }
      xSemaphoreTake(stateMux, portMAX_DELAY); bool ok = lastSyncOk && lastSyncOk >= lastSyncTry; xSemaphoreGive(stateMux);
      Serial.println(ok ? "OK synced" : "ERR sync failed (see 'log')");
    } else if (key == "mic") {
      uint32_t rate;
      size_t n = record(GPIO_NUM_NC, 4000, LED_RED, "Mic test (4 s)", rate);
      String path = n ? saveRecording(n, rate, 'n') : String("");
      Serial.printf("MIC samples=%u rate=%lu path=%s\n", (unsigned)n, (unsigned long)rate, path.c_str());
      if (path.length()) enqueue(J_UPLOAD, path);
      goHome();
    } else if (key == "log") {
      File f = LittleFS.open("/log.txt", "r");
      Serial.println("---- log ----");
      if (f) { while (f.available()) Serial.write(f.read()); f.close(); }
      Serial.println("---- end ----");
    } else if (key == "clearlog") {
      LittleFS.remove("/log.txt"); Serial.println("OK log cleared");
    } else if (key == "nap") {  // test: light-sleep now, wake after <secs> or on a button
      uint32_t secs = val.toInt(); if (!secs) secs = 20;
      Serial.printf("OK napping up to %lu s\n", (unsigned long)secs);
      lightSleepUntilNeeded(secs);
      Serial.println("OK awake");
    } else if (key == "reboot") {
      logEvent("reboot requested"); delay(100); ESP.restart();
    } else if (cmd.length()) {
      Serial.println("ERR commands: ssid pass server token show sync mic nap log clearlog reboot");
    }
    touch();
  }
}

// ------------------------------------------------------------------ sleep (battery only)
void lightSleepUntilNeeded(uint32_t maxSecs) {
  uint32_t now = nowEpoch();
  xSemaphoreTake(stateMux, portMAX_DELAY);
  uint32_t next = (lastSyncTry ? lastSyncTry : now) + SYNC_EVERY_S;
  for (auto& r : reminders) if (!r.fired && r.at < next) next = r.at;
  xSemaphoreGive(stateMux);
  uint32_t secs = clockSet() && next > now ? next - now : SYNC_EVERY_S;
  if (secs < 2) secs = 2;
  if (maxSecs && secs > maxSecs) secs = maxSecs;
  logEvent("sleep %lu s", (unsigned long)secs);

  ledsOff();
  screenSleep();
  Serial.flush();
  // Wait for buttons to be released, otherwise the level wake-up fires at once.
  uint32_t t = millis();
  while ((gpio_get_level(PIN_BTN_A) == 0 || gpio_get_level(PIN_BTN_B) == 0 || gpio_get_level(PIN_BTN_C) == 0) && millis() - t < 3000) delay(10);

  gpio_wakeup_enable(PIN_BTN_A, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable(PIN_BTN_B, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable(PIN_BTN_C, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup((uint64_t)secs * 1000000ULL);
  disableLoopWDT();
  esp_light_sleep_start();
  enableLoopWDT();
  esp_sleep_wakeup_cause_t why = esp_sleep_get_wakeup_cause();
  gpio_wakeup_disable(PIN_BTN_A); gpio_wakeup_disable(PIN_BTN_B); gpio_wakeup_disable(PIN_BTN_C);
  // the level-triggered GPIO wake leaves the pins in wake mode; restore inputs
  pinMode(PIN_BTN_A, INPUT); pinMode(PIN_BTN_B, INPUT); pinMode(PIN_BTN_C, INPUT);

  touch();
  logEvent("wake: %s", why == ESP_SLEEP_WAKEUP_GPIO ? "button" : "timer");
  if (why == ESP_SLEEP_WAKEUP_GPIO) {
    screenWake();
    goHome();
  } else {  // timer: reminder or sync, screen stays off unless something shows
    if (nowEpoch() + 30 >= (lastSyncTry ? lastSyncTry : 0) + SYNC_EVERY_S) enqueue(J_SYNC);
    lastActivity = millis() - SLEEP_AFTER_MS + 3000;  // back to sleep soon if nothing happens
  }
}

// ------------------------------------------------------------------ setup / loop
void setup() {
  pinMode(PIN_BTN_A, INPUT); pinMode(PIN_BTN_B, INPUT); pinMode(PIN_BTN_C, INPUT);
  leds.begin(); leds.setBrightness(60); ledsOff();

  auto mc = M5.config();
  mc.internal_spk = false;  // the speaker shares I2S0 with the mic ADC
  mc.internal_mic = false;
  M5.begin(mc);
  M5.Display.setRotation(1);
  M5.Display.setBrightness(110);
  pinMode(25, OUTPUT); digitalWrite(25, LOW);  // keep the speaker amp quiet
  // IP5306: keep the boost converter on at light load, or the Fire powers
  // itself off while it sleeps.
  M5.In_I2C.bitOn(IP5306_ADDR, 0x00, 0x02, 400000);

  Serial.begin(115200);
  setCpuFrequencyMhz(80);
  LittleFS.begin(true);
  LittleFS.mkdir("/q");
  loadConfig();
  stateMux = xSemaphoreCreateMutex();
  jobQ = xQueueCreate(8, sizeof(Job));
  resQ = xQueueCreate(8, sizeof(Result));

  esp_reset_reason_t rr = esp_reset_reason();
  logEvent("boot: %s, battery %d%%, usb %d, queued %d, heap %u",
           resetReasonName(rr), (int)M5.Power.getBatteryLevel(), onUsbPower(), queuedCount(),
           (unsigned)ESP.getFreeHeap());

  usbPower = onUsbPower();
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, nullptr, 0);
  enableLoopWDT();
  touch();
  drawHome();
  if (rr == ESP_RST_BROWNOUT || rr == ESP_RST_PANIC || rr == ESP_RST_TASK_WDT || rr == ESP_RST_INT_WDT)
    pushMessage("Restarted", String("Last restart: ") + resetReasonName(rr) +
                (rr == ESP_RST_BROWNOUT ? ". The battery may be too weak." : ""), LED_AMBER, 8000);
  enqueue(J_SYNC);
}

void loop() {
  M5.update();
  handleSerial();

  Result r;
  while (xQueueReceive(resQ, &r, 0) == pdTRUE) handleResult(r);
  checkReminders();
  if (followSyncAt && millis() > followSyncAt && enqueue(J_SYNC)) followSyncAt = 0;

  // buttons
  if (M5.BtnA.isPressed() && mode != M_WAIT_ANSWER) { screenWake(); noteFlow(); }
  else if (M5.BtnC.isPressed() && mode != M_WAIT_ANSWER) { screenWake(); askFlow(); }
  else if (M5.BtnB.wasPressed()) {
    touch();
    if (!screenOn) { screenWake(); goHome(); }
    else if (mode == M_SHOW) { ledsOff(); blinkAmber = false; showNextMessage(); }
    else if (mode == M_WAIT_ANSWER) { ledsOff(); goHome(); }
    else if (mode == M_TASKS) goHome();
    else showTasks();
  }

  // timeouts
  if (modeUntil && millis() > modeUntil) {
    if (mode == M_SHOW) { ledsOff(); blinkAmber = false; showNextMessage(); }
    else goHome();
  }

  // LEDs
  if (blinkAmber && mode == M_SHOW) setLeds((millis() / 300) % 2 ? LED_AMBER : 0);
  else if (ledFlashUntil && millis() > ledFlashUntil) { ledFlashUntil = 0; ledsOff(); }
  else if (!ledFlashUntil && mode == M_HOME) {
    static bool busyLed = false;
    bool want = netBusy && screenOn;
    if (want != busyLed) { busyLed = want; if (want) setLeds(LED_BLUE, 1); else ledsOff(); }
  }

  // home screen: redraw only when something changed
  if (mode == M_HOME && screenOn) {
    static bool wasBusy = false;
    if (netBusy != wasBusy) { wasBusy = netBusy; homeDirty = true; }
    if (homeDirty || (clockSet() && localTime(nowEpoch(), true) != homeMinute)) drawHome();
  }

  // power
  bool usb = onUsbPower();
  usbPower = usb;
  static bool lastUsb = usb;
  if (usb != lastUsb) { logEvent(usb ? "usb plugged in" : "usb unplugged, battery %d%%", (int)M5.Power.getBatteryLevel()); lastUsb = usb; homeDirty = true; touch(); }
  if (usb) {
    uint32_t last; xSemaphoreTake(stateMux, portMAX_DELAY); last = lastSyncTry; xSemaphoreGive(stateMux);
    if (!netBusy && clockSet() && nowEpoch() >= last + SYNC_EVERY_USB_S) enqueue(J_SYNC);
    else if (!clockSet() && !netBusy && millis() - lastActivity > 60000 && uxQueueMessagesWaiting(jobQ) == 0) { enqueue(J_SYNC); touch(); }
    if (screenOn && mode == M_HOME && millis() - lastActivity > SCREEN_OFF_MS) screenSleep();
  } else {
    bool idle = (mode == M_HOME || mode == M_TASKS) && inbox.empty() && !netBusy && !followSyncAt &&
                uxQueueMessagesWaiting(jobQ) == 0 && uxQueueMessagesWaiting(resQ) == 0;
    if (idle && millis() - lastActivity > SLEEP_AFTER_MS) lightSleepUntilNeeded(0);
  }
  delay(10);
}
