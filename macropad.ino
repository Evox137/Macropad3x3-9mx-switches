/*
 * ESP32-S3 9-key USB HID Macropad
 * ------------------------------------------------------------------
 *  - 9x MX switches on GPIO (INPUT_PULLUP, active LOW, debounced)
 *  - 0.96" I2C OLED 128x64 (SSD1315, SSD1306-compatible)
 *  - Native USB HID keyboard + consumer control (TinyUSB)
 *  - Phase 1: Wi-Fi AP "macropad" + captive portal for Wi-Fi setup
 *  - Phase 2: STA mode, web keybind configurator, OTA firmware update
 *  - Keymap and Wi-Fi credentials stored in NVS (Preferences)
 *
 * Arduino IDE Tools settings (ESP32 core 2.0.14+ or 3.x):
 *   Board:            ESP32S3 Dev Module
 *   USB Mode:         USB-OTG (TinyUSB)        <-- REQUIRED
 *   USB CDC On Boot:  Disabled (or Enabled if you want a Serial console)
 *   Upload Mode:      UART0 / Hardware CDC
 *   Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)
 *                     (needed with Bluetooth; "Default 4MB with spiffs" is only
 *                      enough if you set ENABLE_BLE to 0)
 *   Flash Size:       4MB (match your board)
 *
 * Libraries:
 *   - Adafruit SSD1306 + Adafruit GFX Library (+ Adafruit BusIO)
 *   - ESPAsyncWebServer by mathieucarbou (GitHub) + AsyncTCP by mathieucarbou
 *     (the Me-No-Dev versions do not work with ESP32 core 3.x)
 *   - NimBLE-Arduino by h2zero (Bluetooth LE HID; only if ENABLE_BLE is 1)
 *
 * Key numbering (numpad style):  [7][8][9] / [4][5][6] / [1][2][3]
 */

#include <Arduino.h>
#include "soc/soc_caps.h"

#if !defined(SOC_USB_OTG_SUPPORTED) || !SOC_USB_OTG_SUPPORTED
#error "Wrong board: select Tools > Board > 'ESP32S3 Dev Module' (the target chip must be ESP32-S3)"
#endif
#if !defined(ARDUINO_USB_MODE) || (ARDUINO_USB_MODE != 0)
#error "Set Tools > USB Mode to 'USB-OTG (TinyUSB)' (not 'Hardware CDC and JTAG')"
#endif

// Set to 0 to build without Bluetooth (smaller firmware, no NimBLE library needed)
#define ENABLE_BLE 1

#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Update.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "soc/rtc_cntl_reg.h"
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESPAsyncWebServer.h>
#include "USB.h"
#include "USBHIDKeyboard.h"
#include "USBHIDConsumerControl.h"

#if ENABLE_BLE
#include <NimBLEDevice.h>
#endif

// =====================================================================
//  USER CONFIGURATION  (edit pins to match your wiring)
// =====================================================================
// Numpad-style numbering: Key 1 = bottom-left ... Key 9 = top-right
//     [7] [8] [9]
//     [4] [5] [6]
//     [1] [2] [3]
static const uint8_t  KEY_PINS[9] = {10, 11, 12, 7, 6, 5, 1, 2, 4};  // GPIO of Key 1..9 (Key 4 and 6 swapped)
static const uint8_t  PIN_SDA     = 8;      // OLED SDA
static const uint8_t  PIN_SCL     = 9;      // OLED SCL
static const uint8_t  OLED_ADDR   = 0x3C;   // 7-bit I2C address

static const char*    AP_SSID     = "macropad";
static const char*    AP_PASS     = "macropad123";
static const char*    HOSTNAME    = "macropad";   // also http://macropad.local

static const uint32_t DEBOUNCE_MS     = 20;
static const uint32_t WIFI_TIMEOUT_MS = 15000;
static const size_t   MAX_TEXT        = 40;       // text macro length
#define FW_VERSION "1.1.1"
#define FW_BUILD   __DATE__ " " __TIME__

// =====================================================================
//  Types / globals
// =====================================================================
enum : uint8_t { T_NONE = 0, T_KEY = 1, T_MEDIA = 2, T_TEXT = 3 };
enum Screen : uint8_t { S_BOOT, S_AP, S_STA, S_CONNECTING, S_OTA };

struct Binding {
  uint8_t  type = T_NONE;   // T_*
  uint8_t  mods = 0;        // bit0 LCtrl,1 LShift,2 LAlt,3 LGUI,4 RCtrl,5 RShift,6 RAlt,7 RGUI
  uint16_t code = 0;        // HID keyboard usage (T_KEY) or consumer usage (T_MEDIA)
  String   text;            // T_TEXT
};

struct ActiveKey { uint8_t type; uint8_t mods; uint16_t code; uint8_t outs; };

Adafruit_SSD1306 oled(128, 64, &Wire, -1);
Preferences      prefs;
AsyncWebServer   server(80);
DNSServer        dns;
USBHIDKeyboard        keyboard;
USBHIDConsumerControl consumer;

static const char* NVS_NS = "macropad";

Binding   keymap[9];
ActiveKey activeKey[9];
String    lastDesc = "";
int       lastKey  = -1;
bool      lastDown = false;

SemaphoreHandle_t gLock;
struct Guard {
  Guard()  { xSemaphoreTake(gLock, portMAX_DELAY); }
  ~Guard() { xSemaphoreGive(gLock); }
};

volatile Screen   screen = S_BOOT;
volatile bool     dirty = true;
volatile uint32_t rebootAt = 0;
volatile int      otaPct = 0;
volatile bool     otaOk = false;
volatile uint8_t  outMode = 1;        // 1 = USB, 2 = Bluetooth, 3 = both
volatile bool     outChanged = false;
volatile bool     bleForget = false;
volatile uint8_t  otaState = 0;       // 0 idle, 1 running, 2 ok, 3 failed
volatile bool     urlUpdatePending = false;
volatile uint32_t flashModeAt = 0;
String            otaMsg = "";
String            otaUrlNow = "";
String            otaMd5Now = "";
String            fwUrl = "";         // saved firmware link (NVS)
bool              apMode = false;
bool              oledOk = false;
bool              shownWifiOk = false;
String            pendingSsid = "";
String            scanOptions = "";

struct KeyState { bool stable = false; bool last = false; uint32_t t = 0; } ks[9];

// =====================================================================
//  Helpers: key names / descriptions
// =====================================================================
struct NameEntry { uint8_t code; const char* name; };
static const NameEntry NAMES[] = {
  {0x28,"Enter"},{0x29,"Esc"},{0x2A,"Bksp"},{0x2B,"Tab"},{0x2C,"Space"},{0x2D,"-"},{0x2E,"="},
  {0x2F,"["},{0x30,"]"},{0x31,"\\"},{0x33,";"},{0x34,"'"},{0x35,"`"},{0x36,","},{0x37,"."},
  {0x38,"/"},{0x39,"Caps"},{0x46,"PrtSc"},{0x47,"ScrLk"},{0x48,"Pause"},{0x49,"Ins"},
  {0x4A,"Home"},{0x4B,"PgUp"},{0x4C,"Del"},{0x4D,"End"},{0x4E,"PgDn"},{0x4F,"Right"},
  {0x50,"Left"},{0x51,"Down"},{0x52,"Up"},{0x53,"NumLk"},{0x54,"KP/"},{0x55,"KP*"},
  {0x56,"KP-"},{0x57,"KP+"},{0x58,"KPEnt"},{0x63,"KP."},{0x64,"NUS\\"},{0x65,"Menu"}
};

String keyName(uint16_t c) {
  if (c >= 0x04 && c <= 0x1D) return String((char)('A' + c - 0x04));
  if (c >= 0x1E && c <= 0x26) return String((char)('1' + c - 0x1E));
  if (c == 0x27) return String("0");
  if (c >= 0x3A && c <= 0x45) return String("F") + String(c - 0x39);
  if (c >= 0x68 && c <= 0x73) return String("F") + String(c - 0x68 + 13);
  if (c >= 0x59 && c <= 0x61) return String("KP") + String(c - 0x58);
  if (c == 0x62) return String("KP0");
  for (const auto& e : NAMES) if (e.code == c) return String(e.name);
  char b[10];
  snprintf(b, sizeof(b), "0x%02X", (unsigned)c);
  return String(b);
}

String mediaName(uint16_t c) {
  switch (c) {
    case 0xE9:  return "Vol+";
    case 0xEA:  return "Vol-";
    case 0xE2:  return "Mute";
    case 0xCD:  return "Play/Pause";
    case 0xB5:  return "Next";
    case 0xB6:  return "Prev";
    case 0xB7:  return "Stop";
    case 0x192: return "Calc";
    case 0x223: return "Browser";
    default: {
      char b[10];
      snprintf(b, sizeof(b), "0x%03X", (unsigned)c);
      return String(b);
    }
  }
}

String describe(const Binding& b) {
  static const char* MN[8] = {"Ctrl","Shift","Alt","Win","RCtrl","RShift","RAlt","RWin"};
  switch (b.type) {
    case T_KEY: {
      String s;
      for (int k = 0; k < 8; k++) {
        if (b.mods & (1 << k)) { if (s.length()) s += '+'; s += MN[k]; }
      }
      if (b.code) { if (s.length()) s += '+'; s += keyName(b.code); }
      if (!s.length()) s = "(none)";
      return s;
    }
    case T_MEDIA: return mediaName(b.code);
    case T_TEXT:  return String("\"") + b.text + "\"";
    default:      return String("(unassigned)");
  }
}

String fit(const String& s, size_t n) {
  if (s.length() <= n) return s;
  return s.substring(0, n);
}

String jsonEscape(const String& s) {
  String o;
  o.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c >= 32 && c < 127) o += c;
  }
  return o;
}

String htmlEscape(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else if (c == '\'') o += "&#39;";
    else o += c;
  }
  return o;
}

String sanitizeText(const String& s) {
  String o;
  for (size_t i = 0; i < s.length() && o.length() < MAX_TEXT; i++) {
    char c = s[i];
    if (c >= 32 && c < 127) o += c;
  }
  return o;
}

// =====================================================================
//  Persistence (NVS).  Callers hold the lock where concurrency matters.
// =====================================================================
String encodeBinding(const Binding& b) {
  return String(b.type) + "|" + String(b.mods) + "|" + String(b.code) + "|" + b.text;
}

bool validBinding(const Binding& b) {
  if (b.type > T_TEXT) return false;
  if (b.type == T_KEY && b.code > 0xA4) return false;
  if (b.type == T_MEDIA && (b.code == 0 || b.code > 0x3FF)) return false;
  return true;
}

bool decodeBinding(const String& s, Binding& b) {
  int p1 = s.indexOf('|');
  int p2 = (p1 < 0) ? -1 : s.indexOf('|', p1 + 1);
  int p3 = (p2 < 0) ? -1 : s.indexOf('|', p2 + 1);
  if (p1 < 0 || p2 < 0 || p3 < 0) return false;
  b.type = (uint8_t)s.substring(0, p1).toInt();
  b.mods = (uint8_t)s.substring(p1 + 1, p2).toInt();
  b.code = (uint16_t)s.substring(p2 + 1, p3).toInt();
  b.text = sanitizeText(s.substring(p3 + 1));
  return validBinding(b);
}

Binding defaultBinding(int i) {
  Binding b;
  b.type = T_KEY;
  b.code = 0x68 + i;   // F13..F21
  return b;
}

void loadKeymap() {
  prefs.begin(NVS_NS, false);
  for (int i = 0; i < 9; i++) {
    String s = prefs.getString((String("b") + i).c_str(), "");
    Binding b;
    if (s.length() && decodeBinding(s, b)) keymap[i] = b;
    else keymap[i] = defaultBinding(i);
  }
  prefs.end();
}

void saveBinding(int i) {
  prefs.begin(NVS_NS, false);
  prefs.putString((String("b") + i).c_str(), encodeBinding(keymap[i]));
  prefs.end();
}

void loadCreds(String& ssid, String& pass) {
  prefs.begin(NVS_NS, false);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  prefs.end();
}

void saveCreds(const String& ssid, const String& pass) {
  prefs.begin(NVS_NS, false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

void clearCreds() {
  prefs.begin(NVS_NS, false);
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.end();
}

// =====================================================================
//  Output routing + Bluetooth LE HID (NimBLE)
// =====================================================================
String loadFwUrl() {
  prefs.begin(NVS_NS, false);
  String u = prefs.getString("fwurl", "");
  prefs.end();
  return u;
}

void saveFwUrl(const String& u) {
  prefs.begin(NVS_NS, false);
  prefs.putString("fwurl", u);
  prefs.end();
}

enum : uint8_t { OUT_USB = 1, OUT_BLE = 2 };

uint8_t loadOutMode() {
  prefs.begin(NVS_NS, false);
  uint8_t m = prefs.getUChar("out", 1);
  prefs.end();
  if (m < 1 || m > 3) m = 1;
  if (!ENABLE_BLE) m = 1;
  return m;
}

void saveOutMode(uint8_t m) {
  prefs.begin(NVS_NS, false);
  prefs.putUChar("out", m);
  prefs.end();
}

#if ENABLE_BLE

#define U16(x) NimBLEUUID((uint16_t)(x))

// HID report map: keyboard (report ID 1, 8 bytes) + consumer control (report ID 2, 16-bit usage)
static const uint8_t HID_REPORT_MAP[] = {
  0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
  0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
  0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
  0x75, 0x08, 0x95, 0x06, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x81, 0x00,
  0xC0,
  0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,
  0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
  0xC0
};

NimBLEServer*         bleServer = nullptr;
NimBLECharacteristic* bleKbIn   = nullptr;
NimBLECharacteristic* bleConIn  = nullptr;
bool                  bleStarted = false;
uint8_t               bleKbReport[8] = {0};

bool bleConnected() {
  return bleStarted && bleServer && bleServer->getConnectedCount() > 0;
}

const char* bleStateStr() {
  if (!bleStarted) return "off";
  if (bleConnected()) return "conn";
  return (outMode & OUT_BLE) ? "adv" : "off";
}

void bleInit() {
  NimBLEDevice::init("Macropad");
  NimBLEDevice::setSecurityAuth(true, false, true);          // bonding, no MITM, secure connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT); // "Just Works" pairing
  bleServer = NimBLEDevice::createServer();

  // Device Information
  NimBLEService* dis = bleServer->createService(U16(0x180A));
  NimBLECharacteristic* c = dis->createCharacteristic(U16(0x2A29), NIMBLE_PROPERTY::READ);
  c->setValue((const uint8_t*)"DIY", 3);
  c = dis->createCharacteristic(U16(0x2A24), NIMBLE_PROPERTY::READ);
  c->setValue((const uint8_t*)"Macropad S3", 11);
  c = dis->createCharacteristic(U16(0x2A50), NIMBLE_PROPERTY::READ);
  const uint8_t pnp[7] = {0x02, 0xE5, 0x02, 0x01, 0x00, 0x10, 0x01};
  c->setValue(pnp, 7);
  dis->start();

  // Battery (fixed 100 %, some hosts expect the service)
  NimBLEService* bat = bleServer->createService(U16(0x180F));
  c = bat->createCharacteristic(U16(0x2A19), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  const uint8_t lvl = 100;
  c->setValue(&lvl, 1);
  bat->start();

  // HID service
  NimBLEService* hid = bleServer->createService(U16(0x1812));
  c = hid->createCharacteristic(U16(0x2A4A), NIMBLE_PROPERTY::READ);          // HID information
  const uint8_t info[4] = {0x11, 0x01, 0x00, 0x02};
  c->setValue(info, 4);
  hid->createCharacteristic(U16(0x2A4C), NIMBLE_PROPERTY::WRITE_NR);          // control point
  c = hid->createCharacteristic(U16(0x2A4B), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC); // report map
  c->setValue(HID_REPORT_MAP, sizeof(HID_REPORT_MAP));
  c = hid->createCharacteristic(U16(0x2A4E), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE_NR); // protocol mode
  const uint8_t proto = 0x01;
  c->setValue(&proto, 1);

  bleKbIn = hid->createCharacteristic(U16(0x2A4D),
              NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::NOTIFY);
  const uint8_t refKb[2] = {1, 1};     // report ID 1, input
  NimBLEDescriptor* d = bleKbIn->createDescriptor(U16(0x2908), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC);
  d->setValue(refKb, 2);

  bleConIn = hid->createCharacteristic(U16(0x2A4D),
               NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::NOTIFY);
  const uint8_t refCon[2] = {2, 1};    // report ID 2, input
  d = bleConIn->createDescriptor(U16(0x2908), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_ENC);
  d->setValue(refCon, 2);

  hid->start();
  bleServer->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setAppearance(0x03C1);          // keyboard
  adv->addServiceUUID(U16(0x1812));
  bleStarted = true;
}

void bleSendKb() {
  if (!bleConnected()) return;
  bleKbIn->setValue(bleKbReport, 8);
  bleKbIn->notify();
}

void bleKeyPress(uint8_t usage) {
  if (!bleStarted) return;
  if (usage >= 0xE0 && usage <= 0xE7) {
    bleKbReport[0] |= (uint8_t)(1 << (usage - 0xE0));
  } else {
    for (int i = 2; i < 8; i++) if (bleKbReport[i] == usage) { bleSendKb(); return; }
    for (int i = 2; i < 8; i++) if (bleKbReport[i] == 0) { bleKbReport[i] = usage; break; }
  }
  bleSendKb();
}

void bleKeyRelease(uint8_t usage) {
  if (!bleStarted) return;
  if (usage >= 0xE0 && usage <= 0xE7) {
    bleKbReport[0] &= (uint8_t)~(1 << (usage - 0xE0));
  } else {
    for (int i = 2; i < 8; i++) if (bleKbReport[i] == usage) bleKbReport[i] = 0;
  }
  bleSendKb();
}

void bleConsumer(uint16_t usage) {
  if (!bleConnected()) return;
  uint8_t b[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  bleConIn->setValue(b, 2);
  bleConIn->notify();
}

bool asciiToHid(char c, uint8_t& code, bool& shift) {
  shift = false;
  if (c >= 'a' && c <= 'z') { code = 0x04 + (c - 'a'); return true; }
  if (c >= 'A' && c <= 'Z') { code = 0x04 + (c - 'A'); shift = true; return true; }
  if (c >= '1' && c <= '9') { code = 0x1E + (c - '1'); return true; }
  if (c == '0') { code = 0x27; return true; }
  switch (c) {
    case ' ':  code = 0x2C; return true;
    case '!':  code = 0x1E; shift = true; return true;
    case '@':  code = 0x1F; shift = true; return true;
    case '#':  code = 0x20; shift = true; return true;
    case '$':  code = 0x21; shift = true; return true;
    case '%':  code = 0x22; shift = true; return true;
    case '^':  code = 0x23; shift = true; return true;
    case '&':  code = 0x24; shift = true; return true;
    case '*':  code = 0x25; shift = true; return true;
    case '(':  code = 0x26; shift = true; return true;
    case ')':  code = 0x27; shift = true; return true;
    case '-':  code = 0x2D; return true;
    case '_':  code = 0x2D; shift = true; return true;
    case '=':  code = 0x2E; return true;
    case '+':  code = 0x2E; shift = true; return true;
    case '[':  code = 0x2F; return true;
    case '{':  code = 0x2F; shift = true; return true;
    case ']':  code = 0x30; return true;
    case '}':  code = 0x30; shift = true; return true;
    case '\\': code = 0x31; return true;
    case '|':  code = 0x31; shift = true; return true;
    case ';':  code = 0x33; return true;
    case ':':  code = 0x33; shift = true; return true;
    case '\'': code = 0x34; return true;
    case '"':  code = 0x34; shift = true; return true;
    case '`':  code = 0x35; return true;
    case '~':  code = 0x35; shift = true; return true;
    case ',':  code = 0x36; return true;
    case '<':  code = 0x36; shift = true; return true;
    case '.':  code = 0x37; return true;
    case '>':  code = 0x37; shift = true; return true;
    case '/':  code = 0x38; return true;
    case '?':  code = 0x38; shift = true; return true;
    default:   return false;
  }
}

void bleTypeText(const String& t) {
  for (size_t i = 0; i < t.length(); i++) {
    uint8_t code; bool shift;
    if (!asciiToHid(t[i], code, shift)) continue;
    if (shift) bleKeyPress(0xE1);
    bleKeyPress(code);
    delay(12);
    bleKeyRelease(code);
    if (shift) bleKeyRelease(0xE1);
    delay(12);
  }
}

void applyOutMode() {
  if (outMode & OUT_BLE) {
    if (!bleStarted) bleInit();
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (!adv->isAdvertising() && bleServer->getConnectedCount() == 0) adv->start();
  } else if (bleStarted) {
    NimBLEDevice::getAdvertising()->stop();
  }
}

void bleMaintain() {
  if (bleForget) {
    bleForget = false;
    if (!bleStarted) bleInit();
    NimBLEDevice::deleteAllBonds();
  }
  static uint32_t t = 0;
  if (!bleStarted || (millis() - t) < 1000) return;
  t = millis();
  if ((outMode & OUT_BLE) && bleServer->getConnectedCount() == 0) {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (!adv->isAdvertising()) adv->start();
  }
}

#else  // ---------------- Bluetooth disabled: no-op stubs ----------------

bool bleConnected() { return false; }
const char* bleStateStr() { return "off"; }
void bleKeyPress(uint8_t) {}
void bleKeyRelease(uint8_t) {}
void bleConsumer(uint16_t) {}
void bleTypeText(const String&) {}
void applyOutMode() {}
void bleMaintain() { bleForget = false; }

#endif

String outLabel() {
  uint8_t m = outMode;
  bool c = bleConnected();
  if (m == OUT_USB) return String("USB");
  if (m == OUT_BLE) return String(c ? "BLE ok" : "BLE ..");
  return String(c ? "USB+BLE ok" : "USB+BLE ..");
}

// =====================================================================
//  OLED
// =====================================================================
void drawMessage(const String& a, const String& b = "", const String& c = "") {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0, 8);   oled.print(fit(a, 21));
  oled.setCursor(0, 24);  oled.print(fit(b, 21));
  oled.setCursor(0, 40);  oled.print(fit(c, 21));
  oled.display();
}

void drawScreen() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  switch (screen) {
    case S_AP: {
      oled.setCursor(0, 0);  oled.print("SETUP MODE (Wi-Fi AP)");
      oled.setCursor(0, 12); oled.print("1. Join Wi-Fi:");
      oled.setCursor(0, 22); oled.print(String(" ") + AP_SSID);
      oled.setCursor(0, 32); oled.print(String(" Pass: ") + AP_PASS);
      oled.setCursor(0, 44); oled.print("2. Open in browser:");
      oled.setCursor(0, 54); oled.print(String(" ") + WiFi.softAPIP().toString());
      break;
    }
    case S_STA: {
      bool ok = (WiFi.status() == WL_CONNECTED);
      oled.setCursor(0, 0);  oled.print("MACROPAD");
      String lbl = outLabel();
      oled.setCursor(128 - 6 * (int)lbl.length(), 0); oled.print(lbl);
      oled.setCursor(0, 11); oled.print(fit(WiFi.SSID(), 21));
      oled.setCursor(0, 21); oled.print(String("IP ") + (ok ? WiFi.localIP().toString() : String("--")));
      oled.drawFastHLine(0, 32, 128, SSD1306_WHITE);
      String desc, head;
      {
        Guard g;
        desc = lastDesc;
        if (lastKey < 0) head = "Last: none";
        else head = String("Key ") + (lastKey + 1) + (lastDown ? "  DOWN" : "  up");
      }
      oled.setCursor(0, 38); oled.print(head);
      oled.setCursor(0, 50); oled.print(fit(desc, 21));
      break;
    }
    case S_CONNECTING: {
      oled.setCursor(0, 16); oled.print("Connecting...");
      oled.setCursor(0, 32); oled.print(fit(pendingSsid, 21));
      oled.setCursor(0, 48); oled.print("Rebooting");
      break;
    }
    case S_OTA: {
      oled.setCursor(0, 8);  oled.print("Firmware update");
      oled.setCursor(0, 24); oled.print(String(otaPct) + "%");
      oled.drawRect(0, 40, 128, 12, SSD1306_WHITE);
      oled.fillRect(2, 42, (124 * (int)otaPct) / 100, 8, SSD1306_WHITE);
      break;
    }
    default: break;
  }
  oled.display();
}

void updateDisplay() {
  if (screen == S_STA) {
    bool ok = (WiFi.status() == WL_CONNECTED);
    if (ok != shownWifiOk) { shownWifiOk = ok; dirty = true; }
    static String shownOut;
    String lbl = outLabel();
    if (lbl != shownOut) { shownOut = lbl; dirty = true; }
  }
  if (dirty) {
    dirty = false;
    drawScreen();
  }
}

// =====================================================================
//  HID actions
// =====================================================================
void keyPressed(int i) {
  Binding b;
  {
    Guard g;
    b = keymap[i];
    lastKey = i;
    lastDown = true;
    lastDesc = describe(b);
  }
  dirty = true;

  uint8_t outs = outMode;
  if ((outs & OUT_BLE) && !bleConnected()) outs &= (uint8_t)~OUT_BLE;   // no host connected yet
  activeKey[i] = { b.type, b.mods, b.code, outs };

  if (outs & OUT_USB) {
    switch (b.type) {
      case T_KEY:
        for (int k = 0; k < 8; k++) if (b.mods & (1 << k)) keyboard.pressRaw(0xE0 + k);
        if (b.code) keyboard.pressRaw((uint8_t)b.code);
        break;
      case T_MEDIA:
        consumer.press(b.code);
        break;
      case T_TEXT:
        keyboard.print(b.text);
        break;
      default: break;
    }
  }
  if (outs & OUT_BLE) {
    switch (b.type) {
      case T_KEY:
        for (int k = 0; k < 8; k++) if (b.mods & (1 << k)) bleKeyPress(0xE0 + k);
        if (b.code) bleKeyPress((uint8_t)b.code);
        break;
      case T_MEDIA:
        bleConsumer(b.code);
        break;
      case T_TEXT:
        bleTypeText(b.text);
        break;
      default: break;
    }
  }
}

void keyReleased(int i) {
  ActiveKey a = activeKey[i];
  if (a.outs & OUT_USB) {
    switch (a.type) {
      case T_KEY:
        if (a.code) keyboard.releaseRaw((uint8_t)a.code);
        for (int k = 7; k >= 0; k--) if (a.mods & (1 << k)) keyboard.releaseRaw(0xE0 + k);
        break;
      case T_MEDIA:
        consumer.release();
        break;
      default: break;
    }
  }
  if (a.outs & OUT_BLE) {
    switch (a.type) {
      case T_KEY:
        if (a.code) bleKeyRelease((uint8_t)a.code);
        for (int k = 7; k >= 0; k--) if (a.mods & (1 << k)) bleKeyRelease(0xE0 + k);
        break;
      case T_MEDIA:
        bleConsumer(0);
        break;
      default: break;
    }
  }
  activeKey[i] = { T_NONE, 0, 0, 0 };
  {
    Guard g;
    if (lastKey == i) lastDown = false;
  }
  dirty = true;
}

void scanKeys() {
  uint32_t now = millis();
  for (int i = 0; i < 9; i++) {
    bool raw = (digitalRead(KEY_PINS[i]) == LOW);
    if (raw != ks[i].last) { ks[i].last = raw; ks[i].t = now; }
    if ((now - ks[i].t) >= DEBOUNCE_MS && raw != ks[i].stable) {
      ks[i].stable = raw;
      if (raw) keyPressed(i);
      else     keyReleased(i);
    }
  }
}

// =====================================================================
//  Web pages
// =====================================================================
// =====================================================================
//  Firmware update from a link (runs in loop(), not in the web task)
// =====================================================================
static void otaFail(const String& msg) {
  { Guard g; otaMsg = msg; }
  otaState = 3;
  screen = S_STA;
  dirty = true;
}

void doUrlUpdate() {
  String url, md5;
  { Guard g; url = otaUrlNow; md5 = otaMd5Now; }
  screen = S_OTA;
  otaPct = 0;
  dirty = true;

  if (WiFi.status() != WL_CONNECTED) { otaFail("Wi-Fi not connected"); return; }

  WiFiClientSecure secure;
  WiFiClient plain;
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  http.setUserAgent("macropad-esp32s3");

  bool began;
  if (url.startsWith("https://")) { secure.setInsecure(); began = http.begin(secure, url); }
  else                            { began = http.begin(plain, url); }
  if (!began) { otaFail("Bad URL"); return; }

  int code = http.GET();
  if (code != HTTP_CODE_OK) { http.end(); otaFail(String("HTTP ") + String(code)); return; }

  int len = http.getSize();   // -1 if unknown
  if (!Update.begin(len > 0 ? (size_t)len : (size_t)UPDATE_SIZE_UNKNOWN)) {
    http.end();
    otaFail("File too big for the update slot");
    return;
  }
  if (md5.length() == 32) Update.setMD5(md5.c_str());
  { Guard g; otaMsg = "Downloading"; }

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[1024];
  size_t written = 0;
  uint32_t lastData = millis();
  bool failed = false;

  while (true) {
    size_t avail = stream->available();
    if (avail) {
      size_t n = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
      if (Update.write(buf, n) != n) { failed = true; break; }
      written += n;
      lastData = millis();
      if (len > 0) {
        int pct = (int)(((uint64_t)written * 100) / (uint64_t)len);
        if (pct > 99) pct = 99;
        if (pct != otaPct) { otaPct = pct; dirty = true; }
      }
    } else if (len > 0 && written >= (size_t)len) {
      break;
    } else if (!http.connected()) {
      break;
    } else if (millis() - lastData > 20000) {
      failed = true;
      break;
    } else {
      delay(2);
    }
  }
  http.end();

  if (failed || (len > 0 && written != (size_t)len) || written == 0) {
    Update.abort();
    otaFail("Download interrupted");
    return;
  }
  if (!Update.end(true)) {
    otaFail(String("Rejected: ") + Update.errorString());
    return;
  }
  { Guard g; otaMsg = "Done"; }
  otaPct = 100;
  otaState = 2;
  dirty = true;
  rebootAt = millis() + 2000;
}

// Reboot into the ROM USB bootloader (no BOOT/RESET buttons needed)
void enterDownloadMode() {
  flashModeAt = 0;
  drawMessage("USB flashing mode", "COM port appears", "RESET to exit");
  delay(600);
  REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
  esp_restart();
}

const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Macropad Wi-Fi setup</title>
<style>
*{box-sizing:border-box}
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;background:#0f1115;color:#e8eaf0;font:16px system-ui,-apple-system,Segoe UI,Roboto,sans-serif;padding:16px}
.card{width:100%;max-width:400px;background:#181b22;border:1px solid #2a2f3a;border-radius:16px;padding:24px}
h1{margin:0 0 4px;font-size:22px}
p{color:#8b93a7;margin:0 0 18px;font-size:14px}
label{display:block;font-size:13px;color:#8b93a7;margin:14px 0 6px}
input[type=text],input[type=password]{width:100%;padding:12px;border-radius:10px;border:1px solid #2a2f3a;background:#0f1115;color:#e8eaf0;font-size:16px}
.chk{display:flex;gap:8px;align-items:center;margin-top:10px;font-size:13px;color:#8b93a7}
button{margin-top:20px;width:100%;padding:13px;border:0;border-radius:10px;background:#4f8cff;color:#fff;font-size:16px;font-weight:600}
</style></head><body>
<form class="card" method="POST" action="/save">
<h1>Macropad setup</h1>
<p>Enter your home Wi-Fi details. The macropad will save them and reboot.</p>
<label for="s">Wi-Fi name (SSID)</label>
<input id="s" name="ssid" type="text" list="nets" maxlength="32" autocapitalize="none" autocorrect="off" required>
<datalist id="nets">%OPTS%</datalist>
<label for="p">Password</label>
<input id="p" name="pass" type="password" maxlength="64">
<label class="chk"><input type="checkbox" onclick="document.getElementById('p').type=this.checked?'text':'password'"> Show password</label>
<button type="submit">Save &amp; connect</button>
</form></body></html>)rawliteral";

const char INDEX_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Macropad</title>
<style>
:root{--bg:#0f1115;--card:#181b22;--key:#20242e;--bd:#2a2f3a;--tx:#e8eaf0;--mu:#8b93a7;--ac:#4f8cff;--ok:#2ecc71;--er:#ff5d5d}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--tx);font:15px system-ui,-apple-system,Segoe UI,Roboto,sans-serif;padding:16px}
.wrap{max-width:560px;margin:0 auto;display:flex;flex-direction:column;gap:16px}
.card{background:var(--card);border:1px solid var(--bd);border-radius:16px;padding:18px}
h1{font-size:20px;margin:0}h2{font-size:15px;margin:0 0 12px;color:var(--mu);font-weight:600;text-transform:uppercase;letter-spacing:.05em}
.top{display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap}
.pill{font-size:12px;color:var(--mu);background:var(--key);border:1px solid var(--bd);border-radius:99px;padding:4px 10px}
.grid{display:grid;grid-template-columns:repeat(3,1fr);gap:10px}
.key{aspect-ratio:1;border-radius:14px;border:2px solid var(--bd);background:var(--key);color:var(--tx);padding:6px;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;cursor:pointer;font:inherit;overflow:hidden}
.key .n{font-size:12px;color:var(--mu)}
.key .d{font-size:14px;font-weight:600;word-break:break-word;text-align:center;line-height:1.2}
.key.sel{border-color:var(--ac)}
.key.hot{background:#26406e}
label{display:block;font-size:13px;color:var(--mu);margin:12px 0 6px}
select,input[type=text],input[type=file]{width:100%;padding:11px;border-radius:10px;border:1px solid var(--bd);background:var(--bg);color:var(--tx);font-size:15px}
.mods{display:grid;grid-template-columns:repeat(4,1fr);gap:8px}
.mods label{margin:0;display:flex;align-items:center;gap:6px;background:var(--key);border:1px solid var(--bd);border-radius:8px;padding:8px;font-size:13px;color:var(--tx)}
.row{display:flex;gap:10px;margin-top:16px}
button.b{flex:1;padding:12px;border:0;border-radius:10px;background:var(--ac);color:#fff;font-size:15px;font-weight:600;cursor:pointer}
button.b.sec{background:var(--key);border:1px solid var(--bd);color:var(--tx)}
button.b.dng{background:var(--er)}
.hint{font-size:12px;color:var(--mu);margin-top:6px}
.prog{height:8px;background:var(--key);border-radius:99px;overflow:hidden;margin-top:12px}
.prog>div{height:100%;width:0;background:var(--ok);transition:width .2s}
#toast{position:fixed;left:50%;bottom:20px;transform:translateX(-50%);background:var(--ok);color:#06210f;padding:10px 18px;border-radius:99px;font-weight:600;opacity:0;pointer-events:none;transition:opacity .25s}
#toast.show{opacity:1}#toast.err{background:var(--er);color:#fff}
.hide{display:none}
</style></head><body>
<div class="wrap">
  <div class="card top">
    <h1>Macropad</h1>
    <div><span class="pill" id="st">connecting...</span></div>
  </div>

  <div class="card">
    <h2>Keys</h2>
    <div class="grid" id="grid"></div>
    <div class="hint">Tap a key to edit its action. Last pressed key is highlighted.</div>
  </div>

  <div class="card hide" id="ed">
    <h2 id="edt">Key 1</h2>
    <label for="t">Action type</label>
    <select id="t">
      <option value="0">Unassigned</option>
      <option value="1">Keyboard key / shortcut</option>
      <option value="2">Media / consumer key</option>
      <option value="3">Text macro</option>
    </select>

    <div id="p1" class="hide">
      <label>Modifiers</label>
      <div class="mods" id="mods"></div>
      <label for="kc">Key</label>
      <select id="kc"></select>
    </div>
    <div id="p2" class="hide">
      <label for="mc">Media key</label>
      <select id="mc"></select>
    </div>
    <div id="p3" class="hide">
      <label for="tx">Text to type (max 40 chars, US layout)</label>
      <input id="tx" type="text" maxlength="40" autocomplete="off">
    </div>

    <div class="row">
      <button class="b sec" id="clr">Clear</button>
      <button class="b" id="sv">Save</button>
    </div>
  </div>

  <div class="card">
    <h2>Output</h2>
    <label for="om">Send keystrokes via</label>
    <select id="om">
      <option value="1">USB only</option>
      <option value="2">Bluetooth (BLE) only</option>
      <option value="3">USB + Bluetooth</option>
    </select>
    <div class="hint" id="bs"></div>
    <div class="hint">To pair: open Bluetooth settings on your PC/phone and add the device named "Macropad".</div>
    <div class="row">
      <button class="b sec" id="bf">Forget pairings</button>
      <button class="b" id="os">Apply</button>
    </div>
  </div>

  <div class="card">
    <h2>Firmware update</h2>
    <div class="hint" id="fi" style="margin:0 0 4px"></div>

    <label for="fu">A) Update over Wi-Fi from a link (no Arduino IDE needed)</label>
    <input type="text" id="fu" placeholder="https://github.com/USER/REPO/releases/download/latest/macropad-firmware.bin" autocomplete="off" autocapitalize="none">
    <input type="text" id="fm" placeholder="MD5 checksum (optional)" style="margin-top:8px" autocomplete="off" autocapitalize="none">
    <div class="row"><button class="b sec" id="fs">Save link</button><button class="b" id="fr">Update now</button></div>
    <div class="hint" id="um"></div>

    <label for="fw">B) Upload a .bin file from this device</label>
    <input type="file" id="fw" accept=".bin">
    <div class="prog"><div id="bar"></div></div>
    <div class="row"><button class="b" id="up">Upload &amp; flash</button></div>

    <label>C) USB cable flashing without BOOT / RESET buttons</label>
    <div class="row"><button class="b sec" id="fb">Restart in USB flashing mode</button></div>
    <div class="hint">The pad disconnects and a new COM port appears on your PC. Flash it, then press RESET or re-plug to return to normal.</div>
  </div>

  <div class="card">
    <h2>Backup &amp; restore</h2>
    <div class="hint" style="margin:0 0 12px">Save all key bindings and the output mode to a file, or load a config file.</div>
    <input type="file" id="cf" accept=".json">
    <div class="row"><button class="b sec" id="ce">Export</button><button class="b" id="ci">Import</button></div>
  </div>

  <div class="card">
    <h2>Wi-Fi</h2>
    <div class="hint" style="margin:0 0 12px" id="wf"></div>
    <button class="b dng" id="rw" style="width:100%">Reset Wi-Fi &amp; start setup AP</button>
  </div>
</div>
<div id="toast"></div>

<script>
const $=s=>document.querySelector(s);
const L=[...'ABCDEFGHIJKLMNOPQRSTUVWXYZ'].map((c,i)=>[c,4+i]);
const D=[...'1234567890'].map((c,i)=>[c,30+i]);
const F=[];for(let i=1;i<=12;i++)F.push(['F'+i,0x39+i]);for(let i=13;i<=24;i++)F.push(['F'+i,0x68+i-13]);
const N=[['Enter',0x28],['Escape',0x29],['Backspace',0x2A],['Tab',0x2B],['Space',0x2C],['Caps Lock',0x39],['Insert',0x49],['Delete',0x4C],['Home',0x4A],['End',0x4D],['Page Up',0x4B],['Page Down',0x4E],['Up Arrow',0x52],['Down Arrow',0x51],['Left Arrow',0x50],['Right Arrow',0x4F],['Print Screen',0x46],['Scroll Lock',0x47],['Pause',0x48],['Menu / App',0x65]];
const P=[['Num Lock',0x53],['Numpad /',0x54],['Numpad *',0x55],['Numpad -',0x56],['Numpad +',0x57],['Numpad Enter',0x58]];
for(let i=1;i<=9;i++)P.push(['Numpad '+i,0x58+i]);P.push(['Numpad 0',0x62],['Numpad .',0x63]);
const S=[['- _',0x2D],['= +',0x2E],['[ {',0x2F],['] }',0x30],['\\ |',0x31],['; :',0x33],["' \"",0x34],['` ~',0x35],[', <',0x36],['. >',0x37],['/ ?',0x38],['Non-US \\ |',0x64]];
const M=[['Volume Up',0xE9],['Volume Down',0xEA],['Mute',0xE2],['Play / Pause',0xCD],['Next Track',0xB5],['Previous Track',0xB6],['Stop',0xB7],['Calculator',0x192],['Browser Home',0x223]];
const GROUPS=[['Letters',L],['Digits',D],['Function keys',F],['Navigation & editing',N],['Numpad',P],['Symbols',S]];
const KN={},MD={};
GROUPS.forEach(g=>g[1].forEach(k=>KN[k[1]]=k[0]));M.forEach(k=>MD[k[1]]=k[0]);
const MN=['Ctrl','Shift','Alt','Win','RCtrl','RShift','RAlt','RWin'];
const MLABEL=['Left Ctrl','Left Shift','Left Alt','Left Win/Cmd','Right Ctrl','Right Shift','Right Alt','Right Win/Cmd'];

let km=[],sel=-1,hot=-1,down=false,omInit=false,fuInit=false,updating=false;
const ORDER=[6,7,8,3,4,5,0,1,2];

function toast(m,e){const t=$('#toast');t.textContent=m;t.className='show'+(e?' err':'');clearTimeout(toast.h);toast.h=setTimeout(()=>t.className='',2200);}
function hex(n){return '0x'+n.toString(16).toUpperCase();}
function desc(b){
  if(b.t==1){const p=MN.filter((_,i)=>(b.m>>i)&1);if(b.c)p.push(KN[b.c]||hex(b.c));return p.join(' + ')||'(none)';}
  if(b.t==2)return MD[b.c]||hex(b.c);
  if(b.t==3)return '"'+b.x+'"';
  return '—';
}
function render(){
  const g=$('#grid');g.innerHTML='';
  ORDER.forEach(i=>{const b=km[i];
    const el=document.createElement('button');
    el.className='key'+(i==sel?' sel':'')+((i==hot&&down)?' hot':'');
    const n=document.createElement('span');n.className='n';n.textContent='Key '+(i+1);
    const d=document.createElement('span');d.className='d';d.textContent=desc(b);
    el.append(n,d);
    el.onclick=()=>{sel=i;fillEditor();render();};
    g.append(el);
  });
}
function opts(sel,groups,flat){
  if(flat){flat.forEach(k=>{const o=document.createElement('option');o.value=k[1];o.textContent=k[0];sel.append(o);});return;}
  const none=document.createElement('option');none.value=0;none.textContent='— none (modifiers only) —';sel.append(none);
  groups.forEach(g=>{const og=document.createElement('optgroup');og.label=g[0];g[1].forEach(k=>{const o=document.createElement('option');o.value=k[1];o.textContent=k[0];og.append(o);});sel.append(og);});
}
function panels(){const t=+$('#t').value;$('#p1').classList.toggle('hide',t!=1);$('#p2').classList.toggle('hide',t!=2);$('#p3').classList.toggle('hide',t!=3);}
function fillEditor(){
  if(sel<0)return;
  const b=km[sel];
  $('#ed').classList.remove('hide');
  $('#edt').textContent='Edit Key '+(sel+1);
  $('#t').value=b.t;
  for(let i=0;i<8;i++)$('#m'+i).checked=((b.m>>i)&1)==1;
  $('#kc').value=b.t==1?b.c:0;
  $('#mc').value=b.t==2?b.c:M[0][1];
  $('#tx').value=b.t==3?b.x:'';
  panels();
}
async function save(clear){
  if(sel<0)return;
  const b={t:+$('#t').value,m:0,c:0,x:''};
  if(clear)b.t=0;
  if(b.t==1){for(let i=0;i<8;i++)if($('#m'+i).checked)b.m|=1<<i;b.c=+$('#kc').value;if(!b.m&&!b.c){toast('Pick a key or modifier',1);return;}}
  else if(b.t==2)b.c=+$('#mc').value;
  else if(b.t==3){b.x=$('#tx').value;if(!b.x){toast('Enter some text',1);return;}}
  try{
    const r=await fetch('/api/key',{method:'POST',body:new URLSearchParams({i:sel,t:b.t,m:b.m,c:b.c,x:b.x})});
    if(!r.ok)throw 0;
    km[sel]=b;render();fillEditor();toast('Key '+(sel+1)+' saved');
  }catch(e){toast('Save failed',1);}
}
async function load(){
  try{const r=await fetch('/api/keys');km=await r.json();render();}catch(e){toast('Cannot load keymap',1);}
}
async function status(){
  try{
    const s=await (await fetch('/api/status')).json();
    $('#st').textContent=s.ssid+' · '+s.ip+' · '+s.rssi+' dBm · v'+s.fw;
    $('#wf').textContent='Connected to "'+s.ssid+'" ('+s.ip+'). Also reachable at http://macropad.local';
    if(!omInit){omInit=true;$('#om').value=s.out;if(!s.blecap)[...$('#om').options].forEach(o=>{if(o.value!='1')o.disabled=true;});}
    $('#bs').textContent=!s.blecap?'Bluetooth is disabled in this firmware build.':(s.ble=='conn'?'Bluetooth: connected':(s.ble=='adv'?'Bluetooth: advertising as "Macropad", ready to pair':'Bluetooth: off'));
    $('#fi').textContent='Firmware v'+s.fw+' · built '+s.build+' · max update size '+Math.floor(s.free/1024)+' KB';
    if(!fuInit){fuInit=true;$('#fu').value=s.fwurl||'';}
    if(s.ota==1){updating=true;$('#um').textContent='Updating '+s.otapct+'% - '+s.otamsg;}
    else if(s.ota==2){$('#um').textContent='Update OK, rebooting...';if(updating){updating=false;setTimeout(()=>location.reload(),10000);}}
    else if(s.ota==3){$('#um').textContent='Failed: '+s.otamsg;updating=false;}
    const h=(s.last!=hot)||(s.down!=down);hot=s.last;down=s.down;if(h)render();
  }catch(e){$('#st').textContent='offline';}
}
(function init(){
  const mw=$('#mods');
  MLABEL.forEach((l,i)=>{const lb=document.createElement('label');const c=document.createElement('input');c.type='checkbox';c.id='m'+i;lb.append(c,document.createTextNode(l));mw.append(lb);});
  opts($('#kc'),GROUPS);
  opts($('#mc'),null,M);
  $('#t').onchange=panels;
  $('#sv').onclick=()=>save(false);
  $('#clr').onclick=()=>save(true);
  $('#up').onclick=()=>{
    const f=$('#fw').files[0];
    if(!f){toast('Choose a .bin file',1);return;}
    const fd=new FormData();fd.append('firmware',f,f.name);
    const x=new XMLHttpRequest();
    x.open('POST','/update');
    x.upload.onprogress=e=>{if(e.lengthComputable)$('#bar').style.width=(e.loaded*100/e.total)+'%';};
    x.onload=()=>{if(x.responseText==='OK'){toast('Update OK - rebooting...');setTimeout(()=>location.reload(),9000);}else toast('Update failed',1);};
    x.onerror=()=>toast('Upload error',1);
    x.send(fd);
  };
  $('#rw').onclick=async()=>{
    if(!confirm('Erase saved Wi-Fi and reboot into setup mode?'))return;
    try{await fetch('/api/resetwifi',{method:'POST'});}catch(e){}
    toast('Rebooting into setup mode...');
  };
  $('#os').onclick=async()=>{
    try{const r=await fetch('/api/output',{method:'POST',body:new URLSearchParams({m:$('#om').value})});if(!r.ok)throw 0;toast('Output saved');}
    catch(e){toast('Failed',1);}
  };
  $('#bf').onclick=async()=>{
    if(!confirm('Forget all Bluetooth pairings?'))return;
    try{await fetch('/api/blereset',{method:'POST'});toast('Pairings cleared. Also remove "Macropad" on your device.');}
    catch(e){toast('Failed',1);}
  };
  async function fwurl(run){
    try{
      const r=await fetch('/api/fwurl',{method:'POST',body:new URLSearchParams({url:$('#fu').value.trim(),md5:$('#fm').value.trim(),run:run})});
      if(!r.ok){toast(await r.text(),1);return;}
      toast(run?'Update started':'Link saved');
    }catch(e){toast('Failed',1);}
  }
  $('#fs').onclick=()=>fwurl(0);
  $('#fr').onclick=()=>{if(confirm('Download and flash this firmware now?'))fwurl(1);};
  $('#fb').onclick=async()=>{
    if(!confirm('Restart in USB flashing mode? The pad stops working as a keyboard until you press RESET or re-plug it.'))return;
    try{await fetch('/api/flashmode',{method:'POST'});}catch(e){}
    toast('Restarting in flashing mode...');
  };
  $('#ce').onclick=()=>{
    const cfg={app:'macropad',version:1,out:+$('#om').value,keys:km};
    const a=document.createElement('a');
    a.href=URL.createObjectURL(new Blob([JSON.stringify(cfg,null,1)],{type:'application/json'}));
    a.download='macropad-config.json';a.click();
  };
  $('#ci').onclick=async()=>{
    const f=$('#cf').files[0];
    if(!f){toast('Choose a .json file',1);return;}
    try{
      const cfg=JSON.parse(await f.text());
      if(!Array.isArray(cfg.keys)||cfg.keys.length!=9)throw 0;
      for(let i=0;i<9;i++){
        const b=cfg.keys[i];
        const r=await fetch('/api/key',{method:'POST',body:new URLSearchParams({i:i,t:b.t|0,m:b.m|0,c:b.c|0,x:b.x||''})});
        if(!r.ok)throw 0;
      }
      if(cfg.out>=1&&cfg.out<=3)await fetch('/api/output',{method:'POST',body:new URLSearchParams({m:cfg.out})});
      await load();toast('Config imported');
    }catch(e){toast('Invalid config file',1);}
  };
  load();status();setInterval(status,2000);
})();
</script></body></html>)rawliteral";

// =====================================================================
//  Web server setup
// =====================================================================
String keymapJson() {
  Guard g;
  String o = "[";
  for (int i = 0; i < 9; i++) {
    if (i) o += ',';
    o += "{\"t\":";  o += String(keymap[i].type);
    o += ",\"m\":";  o += String(keymap[i].mods);
    o += ",\"c\":";  o += String(keymap[i].code);
    o += ",\"x\":\""; o += jsonEscape(keymap[i].text); o += "\"}";
  }
  o += "]";
  return o;
}

String statusJson() {
  Guard g;
  String o = "{\"fw\":\"";
  o += FW_VERSION;
  o += "\",\"ssid\":\"";  o += jsonEscape(WiFi.SSID());
  o += "\",\"ip\":\"";    o += WiFi.localIP().toString();
  o += "\",\"rssi\":";    o += String(WiFi.RSSI());
  o += ",\"last\":";      o += String(lastKey);
  o += ",\"down\":";      o += (lastDown ? "true" : "false");
  o += ",\"desc\":\"";    o += jsonEscape(lastDesc);
  o += "\",\"out\":";     o += String((int)outMode);
  o += ",\"blecap\":";    o += (ENABLE_BLE ? "true" : "false");
  o += ",\"ble\":\"";     o += bleStateStr();
  o += "\",\"ota\":";     o += String((int)otaState);
  o += ",\"otapct\":";    o += String((int)otaPct);
  o += ",\"otamsg\":\"";  o += jsonEscape(otaMsg);
  o += "\",\"fwurl\":\""; o += jsonEscape(fwUrl);
  o += "\",\"build\":\""; o += FW_BUILD;
  o += "\",\"sketch\":";  o += String((uint32_t)ESP.getSketchSize());
  o += ",\"free\":";      o += String((uint32_t)ESP.getFreeSketchSpace());
  o += "}";
  return o;
}

String postParam(AsyncWebServerRequest* r, const char* name) {
  if (r->hasParam(name, true)) return r->getParam(name, true)->value();
  return String();
}

void setupStaRoutes() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* r) {
    r->send(200, "text/html", INDEX_HTML);
  });

  server.on("/api/keys", HTTP_GET, [](AsyncWebServerRequest* r) {
    r->send(200, "application/json", keymapJson());
  });

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest* r) {
    r->send(200, "application/json", statusJson());
  });

  server.on("/api/key", HTTP_POST, [](AsyncWebServerRequest* r) {
    if (!r->hasParam("i", true)) { r->send(400, "text/plain", "missing index"); return; }
    int i = postParam(r, "i").toInt();
    if (i < 0 || i > 8) { r->send(400, "text/plain", "bad index"); return; }
    Binding b;
    b.type = (uint8_t)postParam(r, "t").toInt();
    b.mods = (uint8_t)postParam(r, "m").toInt();
    b.code = (uint16_t)postParam(r, "c").toInt();
    b.text = sanitizeText(postParam(r, "x"));
    if (b.type == T_NONE) { b.mods = 0; b.code = 0; b.text = ""; }
    if (b.type != T_KEY)  { b.mods = 0; }
    if (b.type != T_TEXT) { b.text = ""; }
    if (b.type == T_TEXT && b.text.length() == 0) { r->send(400, "text/plain", "empty text"); return; }
    if (!validBinding(b)) { r->send(400, "text/plain", "invalid binding"); return; }
    {
      Guard g;
      keymap[i] = b;
      saveBinding(i);
    }
    dirty = true;
    r->send(200, "text/plain", "OK");
  });

  server.on("/api/output", HTTP_POST, [](AsyncWebServerRequest* r) {
    int m = postParam(r, "m").toInt();
    if (m < 1 || m > 3 || (!ENABLE_BLE && m != 1)) { r->send(400, "text/plain", "bad mode"); return; }
    {
      Guard g;
      outMode = (uint8_t)m;
      saveOutMode((uint8_t)m);
    }
    outChanged = true;
    dirty = true;
    r->send(200, "text/plain", "OK");
  });

  server.on("/api/blereset", HTTP_POST, [](AsyncWebServerRequest* r) {
    bleForget = true;
    r->send(200, "text/plain", "OK");
  });

  server.on("/api/fwurl", HTTP_POST, [](AsyncWebServerRequest* r) {
    String url = postParam(r, "url");
    String md5 = postParam(r, "md5");
    url.trim();
    md5.trim();
    bool run = (postParam(r, "run") == "1");
    if (url.length() > 250) { r->send(400, "text/plain", "Link too long"); return; }
    if (url.length() && !(url.startsWith("http://") || url.startsWith("https://"))) {
      r->send(400, "text/plain", "Link must start with http:// or https://");
      return;
    }
    if (md5.length() && md5.length() != 32) { r->send(400, "text/plain", "MD5 must be 32 characters"); return; }
    if (run && url.length() == 0) { r->send(400, "text/plain", "Enter a link first"); return; }
    if (run && otaState == 1) { r->send(409, "text/plain", "Update already running"); return; }
    {
      Guard g;
      fwUrl = url;
      saveFwUrl(url);
      if (run) {
        otaUrlNow = url;
        otaMd5Now = md5;
        otaMsg = "Starting";
        otaPct = 0;
        otaState = 1;
        urlUpdatePending = true;
      }
    }
    r->send(200, "text/plain", "OK");
  });

  server.on("/api/flashmode", HTTP_POST, [](AsyncWebServerRequest* r) {
    r->send(200, "text/plain", "OK");
    flashModeAt = millis() + 800;
  });

  server.on("/api/resetwifi", HTTP_POST, [](AsyncWebServerRequest* r) {
    {
      Guard g;
      clearCreds();
    }
    r->send(200, "text/plain", "OK");
    rebootAt = millis() + 1000;
  });

  // OTA firmware upload
  server.on("/update", HTTP_POST,
    [](AsyncWebServerRequest* r) {
      bool ok = otaOk && !Update.hasError();
      AsyncWebServerResponse* resp = r->beginResponse(200, "text/plain", ok ? "OK" : "FAIL");
      resp->addHeader("Connection", "close");
      r->send(resp);
      if (ok) rebootAt = millis() + 1500;
      else { screen = S_STA; dirty = true; }
    },
    [](AsyncWebServerRequest* r, String filename, size_t index, uint8_t* data, size_t len, bool final) {
      if (index == 0) {
        otaOk = false;
        otaPct = 0;
        screen = S_OTA;
        dirty = true;
        if (Update.isRunning()) Update.abort();
        Update.begin(UPDATE_SIZE_UNKNOWN);
      }
      if (!Update.hasError()) {
        if (Update.write(data, len) != len) {
          // write error; Update.hasError() will now be true
        }
      }
      size_t total = r->contentLength();
      if (total > 0) {
        int pct = (int)(((uint64_t)(index + len) * 100) / total);
        if (pct > 99) pct = 99;
        if (pct != otaPct) { otaPct = pct; dirty = true; }
      }
      if (final) {
        if (!Update.hasError() && Update.end(true)) {
          otaOk = true;
          otaPct = 100;
          dirty = true;
        }
      }
    });

  server.onNotFound([](AsyncWebServerRequest* r) {
    r->send(404, "text/plain", "Not found");
  });
}

void setupApRoutes() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* r) {
    String page(PORTAL_HTML);
    page.replace("%OPTS%", scanOptions);
    r->send(200, "text/html", page);
  });

  server.on("/save", HTTP_POST, [](AsyncWebServerRequest* r) {
    String ssid = postParam(r, "ssid");
    String pass = postParam(r, "pass");
    ssid.trim();
    if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 64) {
      r->send(400, "text/plain", "Invalid SSID or password");
      return;
    }
    {
      Guard g;
      saveCreds(ssid, pass);
    }
    pendingSsid = ssid;
    screen = S_CONNECTING;
    dirty = true;
    String page = "<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<style>body{font:16px system-ui,sans-serif;background:#0f1115;color:#e8eaf0;padding:24px;text-align:center}</style></head><body>"
                  "<h2>Saved</h2><p>The macropad is rebooting and will connect to <b>";
    page += htmlEscape(ssid);
    page += "</b>.</p><p>Reconnect your device to your normal Wi-Fi. The OLED shows the new IP address "
            "(also try http://macropad.local).</p></body></html>";
    r->send(200, "text/html", page);
    rebootAt = millis() + 2500;
  });

  // Captive portal: send everything else to the setup page
  server.onNotFound([](AsyncWebServerRequest* r) {
    r->redirect("http://192.168.4.1/");
  });
}

// =====================================================================
//  Wi-Fi modes
// =====================================================================
void startAccessPoint() {
  // Scan once so the portal can offer a list of nearby networks
  drawMessage("Scanning Wi-Fi...");
  WiFi.disconnect(true);
  WiFi.mode(WIFI_STA);
  delay(100);
  int n = WiFi.scanNetworks();
  scanOptions = "";
  for (int i = 0; i < n && i < 20; i++) {
    scanOptions += "<option value=\"" + htmlEscape(WiFi.SSID(i)) + "\">";
  }
  WiFi.scanDelete();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  delay(200);
  dns.start(53, "*", WiFi.softAPIP());

  setupApRoutes();
  server.begin();
  apMode = true;
  screen = S_AP;
  dirty = true;
}

bool connectStation(const String& ssid, const String& pass) {
  WiFi.disconnect(true);
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < WIFI_TIMEOUT_MS) {
    uint32_t secs = (millis() - start) / 1000;
    drawMessage("Connecting...", ssid, String(secs) + "s / " + String(WIFI_TIMEOUT_MS / 1000) + "s");
    delay(250);
  }
  return WiFi.status() == WL_CONNECTED;
}

void startStation() {
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
  setupStaRoutes();
  server.begin();
  apMode = false;
  shownWifiOk = true;
  screen = S_STA;
  dirty = true;
}

// =====================================================================
//  Arduino entry points
// =====================================================================
void setup() {
  gLock = xSemaphoreCreateMutex();

  for (int i = 0; i < 9; i++) pinMode(KEY_PINS[i], INPUT_PULLUP);

  // USB HID first so the host enumerates us quickly
  keyboard.begin();
  consumer.begin();
  USB.productName("ESP32-S3 Macropad");
  USB.manufacturerName("DIY");
  USB.begin();

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  oledOk = oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR, true, false);
  drawMessage("MACROPAD", "Booting...", String("fw ") + FW_VERSION);

  loadKeymap();
  outMode = loadOutMode();
  fwUrl = loadFwUrl();

  // Reset combo: hold Key 1 + Key 9 during boot
  delay(50);
  bool resetCombo = (digitalRead(KEY_PINS[0]) == LOW) && (digitalRead(KEY_PINS[8]) == LOW);
  if (resetCombo) {
    clearCreds();
    drawMessage("Wi-Fi reset!", "Starting setup AP");
    delay(1500);
  }

  String ssid, pass;
  loadCreds(ssid, pass);

  if (ssid.length() == 0) {
    startAccessPoint();
  } else if (connectStation(ssid, pass)) {
    startStation();
  } else {
    drawMessage("Wi-Fi failed", "Starting setup AP");
    delay(1000);
    startAccessPoint();
  }

  applyOutMode();   // starts Bluetooth advertising if enabled

  // Ignore keys that are still held from boot (e.g. the reset combo)
  for (int i = 0; i < 9; i++) {
    bool raw = (digitalRead(KEY_PINS[i]) == LOW);
    ks[i].stable = raw;
    ks[i].last = raw;
    ks[i].t = millis();
  }
  dirty = true;
}

void loop() {
  if (apMode) dns.processNextRequest();
  scanKeys();
  if (outChanged) { outChanged = false; applyOutMode(); }
  bleMaintain();
  if (urlUpdatePending) { urlUpdatePending = false; doUrlUpdate(); }
  if (flashModeAt && (int32_t)(millis() - flashModeAt) >= 0) enterDownloadMode();
  updateDisplay();

  if (rebootAt && (int32_t)(millis() - rebootAt) >= 0) {
    drawScreen();
    delay(300);
    ESP.restart();
  }
  delay(1);
}
