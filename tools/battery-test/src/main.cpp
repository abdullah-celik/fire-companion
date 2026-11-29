// M5Stack Fire battery check + discharge-test logger.
//
// The Fire's IP5306 power chip only reports charge level in 25% steps and
// whether USB power is present / charging is finished. It has no voltage or
// capacity readout, so "health" is measured by a timed discharge:
//   1. Charge until "FULL".
//   2. Unplug USB. The sketch logs every minute to NVS (survives power loss)
//      while drawing a steady load (backlight on, Wi-Fi scanning).
//   3. When it dies, plug USB back in: it prints the log and total runtime.
//
// Serial commands: 'p' print log, 'c' clear log.

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <Preferences.h>

static const uint8_t IP5306 = 0x75;
static const int BACKLIGHT = 32;
Preferences prefs;

int rd(uint8_t reg) {
  Wire.beginTransmission(IP5306);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return -1;
  if (Wire.requestFrom(IP5306, (uint8_t)1) != 1) return -1;
  return Wire.read();
}
void wr(uint8_t reg, uint8_t v) {
  Wire.beginTransmission(IP5306);
  Wire.write(reg); Wire.write(v);
  Wire.endTransmission();
}

int level() {
  int v = rd(0x78);
  if (v < 0) return -1;
  switch (v & 0xF0) {
    case 0x00: return 100;
    case 0x80: return 75;
    case 0xC0: return 50;
    case 0xE0: return 25;
    default:   return 0;
  }
}
bool usbIn()  { int v = rd(0x70); return v >= 0 && (v & 0x08); }
bool full()   { int v = rd(0x71); return v >= 0 && (v & 0x08); }

void printLog() {
  uint32_t n = prefs.getUInt("n", 0);
  Serial.printf("LOG entries=%u (minute, level%%)\n", n);
  for (uint32_t i = 0; i < n; i++) {
    char k[8]; snprintf(k, sizeof k, "e%u", i);
    uint16_t e = prefs.getUShort(k, 0);
    Serial.printf("  %4u min  %3u%%\n", e >> 4, (e & 0xF) * 25);
  }
  if (n) Serial.printf("RUNTIME_MIN=%u\n", prefs.getUShort("last", 0));
}

bool onBattery = false;
uint32_t battStart = 0, lastLog = 0, lastPrint = 0;

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22, 100000);
  pinMode(BACKLIGHT, OUTPUT);
  digitalWrite(BACKLIGHT, HIGH);

  // Keep the boost converter on even at low load, so the board doesn't
  // switch itself off on battery.
  int c0 = rd(0x00);
  if (c0 >= 0) wr(0x00, c0 | 0x02);

  prefs.begin("batt", false);
  delay(500);
  Serial.println("\nFIRE BATTERY CHECK");
  Serial.printf("IP5306 regs: 00=%02X 70=%02X 71=%02X 78=%02X\n",
                rd(0x00), rd(0x70), rd(0x71), rd(0x78));
  printLog();

  WiFi.mode(WIFI_STA);  // steady realistic load during the test
}

void loop() {
  uint32_t now = millis();
  bool usb = usbIn();

  if (!usb && !onBattery) {          // just unplugged: start a new test
    onBattery = true; battStart = now; lastLog = now - 60000;
    prefs.putUInt("n", 0); prefs.putUShort("last", 0);
  } else if (usb && onBattery) {
    onBattery = false;
  }

  if (onBattery && now - lastLog >= 60000) {
    lastLog = now;
    uint32_t n = prefs.getUInt("n", 0);
    uint16_t mins = (now - battStart) / 60000;
    if (n < 400) {
      char k[8]; snprintf(k, sizeof k, "e%u", n);
      prefs.putUShort(k, (mins << 4) | (level() / 25));
      prefs.putUInt("n", n + 1);
    }
    prefs.putUShort("last", mins);
    WiFi.scanNetworks(true);         // async scan = radio load
  }

  if (now - lastPrint >= 2000) {
    lastPrint = now;
    Serial.printf("STATUS level=%d%% usb=%d full=%d raw70=%02X raw71=%02X raw78=%02X\n",
                  level(), usb, full(), rd(0x70), rd(0x71), rd(0x78));
  }

  if (Serial.available()) {
    char ch = Serial.read();
    if (ch == 'p') printLog();
    if (ch == 'c') { prefs.putUInt("n", 0); prefs.putUShort("last", 0); Serial.println("cleared"); }
  }
  delay(50);
}
