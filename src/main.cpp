// Weather clock for the HU-061 kit (ESP-01S + 0.96" SSD1306 OLED).
//
// 1 to 5 screens, each showing date, time and temperature for one city.
// The web app (http://<clock IP>/) adds, changes and deletes screens and picks what the
// display shows: one chosen screen, or all screens in turn. Dark or light theme.
//
//  - First start (or Wi-Fi not reachable): opens the "WeatherClock" hotspot,
//    configure Wi-Fi at http://192.168.4.1
//  - Side button: short press = next screen, hold 3 s (or at power-on) = Wi-Fi setup.
//  - Over-the-air updates via ArduinoOTA (password in include/secrets.h).

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <time.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include "secrets.h"
#include "webapp.h"
#include "ca_cert.h"

// ---------------------------------------------------------------- settings
static const char *TZ_SOFIA = "EET-2EEST,M3.5.0/3,M10.5.0/4"; // used until the first weather answer
static const char *AP_NAME = "WeatherClock";
static const char *HOSTNAME = "weather-clock";
static const uint8_t PIN_BTN = 3; // KEY1 on the RX pin of the ESP-01S
static const uint8_t MAX_SCREENS = 5;
static const unsigned long WEATHER_EVERY_MS = 10UL * 60 * 1000;
static const unsigned long WEATHER_RETRY_MS = 60UL * 1000;
static const unsigned long BUTTON_HOLD_MS = 3000;
static const unsigned long BUTTON_OVERRIDE_MS = 15000;

// ---------------------------------------------------------------- config (EEPROM)
struct City {
  char name[40];
  char country[32];
  float lat;
  float lon;
};

struct Config {
  uint32_t magic;
  uint8_t count;     // number of screens, 1..MAX_SCREENS
  uint8_t fixed;     // screen shown when not rotating
  uint8_t rotate;    // 1 = show all screens in turn
  uint8_t rotateSec;
  uint8_t nightDim;
  uint8_t light;     // 0 = dark theme (lit text), 1 = light theme (lit background)
  uint8_t h12;       // 0 = 24-hour clock, 1 = 12-hour clock with AM/PM
  uint8_t weatherMask; // bit i set = screen i shows the weather view instead of the clock view
  City city[MAX_SCREENS];
};

// older layouts, migrated on first start
struct ConfigV1 { uint32_t magic; char city[48]; float lat; float lon; };
struct ConfigV2 { uint32_t magic; City city[2]; uint8_t mode; uint8_t rotateSec; uint8_t nightDim; uint8_t light; };

static const uint32_t CFG_MAGIC_V1 = 0xC10C0001;
static const uint32_t CFG_MAGIC_V2 = 0xC10C0002;
static const uint32_t CFG_MAGIC = 0xC10C0003;
static Config cfg;

static void setCityFields(City &c, const char *name, const char *country, float lat, float lon) {
  strlcpy(c.name, name, sizeof c.name);
  strlcpy(c.country, country, sizeof c.country);
  c.lat = lat;
  c.lon = lon;
}

static void saveConfig() {
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

static void loadConfig() {
  static_assert(sizeof(Config) <= 512, "Config must fit before the cloud settings");
  EEPROM.begin(1024); // Config at 0, cloud settings at 512
  uint32_t magic;
  EEPROM.get(0, magic);
  if (magic == CFG_MAGIC) {
    EEPROM.get(0, cfg);
  } else {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = CFG_MAGIC;
    cfg.count = 1;
    cfg.rotateSec = 10;
    cfg.nightDim = 1;
    setCityFields(cfg.city[0], "София", "България", 42.6977f, 23.3219f);
    if (magic == CFG_MAGIC_V2) { // two screens + display mode
      ConfigV2 old;
      EEPROM.get(0, old);
      cfg.count = 2;
      cfg.city[0] = old.city[0];
      cfg.city[1] = old.city[1];
      cfg.rotate = old.mode == 2;
      cfg.fixed = old.mode == 1 ? 1 : 0;
      cfg.rotateSec = old.rotateSec;
      cfg.nightDim = old.nightDim;
      cfg.light = old.light;
    } else if (magic == CFG_MAGIC_V1) { // one city
      ConfigV1 old;
      EEPROM.get(0, old);
      old.city[sizeof(old.city) - 1] = 0;
      setCityFields(cfg.city[0], old.city, "", old.lat, old.lon);
    }
    saveConfig();
  }
  cfg.count = constrain(cfg.count, 1, MAX_SCREENS);
  if (cfg.fixed >= cfg.count) cfg.fixed = 0;
  cfg.rotateSec = constrain(cfg.rotateSec, 3, 120);
  for (auto &c : cfg.city) { c.name[sizeof(c.name) - 1] = 0; c.country[sizeof(c.country) - 1] = 0; }
}

// ---------------------------------------------------------------- display
static U8G2 *oled = nullptr;

static bool probeI2C(uint8_t sda, uint8_t scl, uint8_t addr) {
  Wire.begin(sda, scl);
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

// The kit wires the OLED to GPIO0/GPIO2; detect which one is SDA so it works either way.
static void initDisplay() {
  const uint8_t pinPairs[2][2] = {{0, 2}, {2, 0}}; // {sda, scl}
  const uint8_t addrs[2] = {0x3C, 0x3D};
  uint8_t sda = 0, scl = 2, addr = 0x3C;
  bool found = false;
  for (auto &p : pinPairs) {
    for (uint8_t a : addrs) {
      if (!found && probeI2C(p[0], p[1], a)) {
        sda = p[0]; scl = p[1]; addr = a; found = true;
      }
    }
  }
  Serial.printf("OLED %s: SDA=GPIO%u SCL=GPIO%u addr=0x%02X\n", found ? "found" : "NOT found", sda, scl, addr);
  oled = new U8G2_SSD1306_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE, scl, sda);
  oled->setI2CAddress(addr * 2);
  oled->begin();
  oled->enableUTF8Print();
}

static void drawCenteredIn(const char *s, int y, int width) {
  int w = oled->getUTF8Width(s);
  oled->drawUTF8((width - w) / 2, y, s);
}

// ---- burn-in protection: the whole picture moves by a pixel or two every few minutes,
// so the same OLED pixels are not lit all the time.
static const unsigned long SHIFT_EVERY_MS = 3UL * 60 * 1000;
static const int8_t SHIFTS[][2] = {{0, 0}, {1, -1}, {-1, -1}, {-2, 0}, {1, 0}, {0, -2}, {-1, -2}, {-2, -1}}; // {dx, dy}
static const uint8_t SHIFT_COUNT = sizeof(SHIFTS) / sizeof(SHIFTS[0]);

// Moves the frame buffer contents by (dx, dy) pixels; uncovered edges are left blank.
static void shiftBuffer(int dx, int dy) {
  if (!dx && !dy) return;
  uint8_t *buf = oled->getBufferPtr();
  const int w = oled->getBufferTileWidth() * 8;  // 128
  const int pages = oled->getBufferTileHeight(); // 8 rows of 8 pixels
  static uint64_t cols[128];
  for (int x = 0; x < w; x++) {
    uint64_t c = 0;
    for (int p = 0; p < pages; p++) c |= (uint64_t)buf[p * w + x] << (p * 8);
    cols[x] = dy >= 0 ? c << dy : c >> -dy;
  }
  for (int x = 0; x < w; x++) {
    int src = x - dx;
    uint64_t c = (src >= 0 && src < w) ? cols[src] : 0;
    for (int p = 0; p < pages; p++) buf[p * w + x] = (c >> (p * 8)) & 0xFF;
  }
}

static void sendFrame() {
  uint8_t step = (millis() / SHIFT_EVERY_MS) % SHIFT_COUNT;
  shiftBuffer(SHIFTS[step][0], SHIFTS[step][1]);
  oled->sendBuffer();
}

static void showMessage(const char *l1, const char *l2 = "", const char *l3 = "", const char *l4 = "") {
  oled->clearBuffer();
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  const char *lines[4] = {l1, l2, l3, l4};
  for (int i = 0; i < 4; i++) drawCenteredIn(lines[i], 13 + i * 16, 128);
  sendFrame();
}

// ---------------------------------------------------------------- weather
struct CityState {
  float temp = NAN;
  int16_t code = -1; // WMO weather code from Open-Meteo, -1 = unknown
  bool isDay = true;
  int32_t utcOffset = 0;
  bool hasOffset = false;
  bool ok = false;
  unsigned long lastTry = 0;
};
static CityState cityState[MAX_SCREENS];

static String httpGet(const String &url) {
  WiFiClient client;
  HTTPClient http;
  String body;
  http.setTimeout(8000);
  if (http.begin(client, url)) {
    int code = http.GET();
    if (code == HTTP_CODE_OK) body = http.getString();
    else Serial.printf("HTTP %d for %s\n", code, url.c_str());
    http.end();
  }
  return body;
}

static bool fetchWeather(uint8_t i) {
  CityState &st = cityState[i];
  st.lastTry = millis();
  char url[200];
  snprintf(url, sizeof url,
           "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,weather_code,is_day&timezone=auto",
           cfg.city[i].lat, cfg.city[i].lon);
  String body = httpGet(url);
  JsonDocument doc;
  if (body.isEmpty() || deserializeJson(doc, body)) { st.ok = false; return false; }
  JsonVariant t = doc["current"]["temperature_2m"];
  JsonVariant off = doc["utc_offset_seconds"];
  if (!t.is<float>() || !off.is<long>()) { st.ok = false; return false; }
  st.temp = t.as<float>();
  st.code = doc["current"]["weather_code"] | -1;
  st.isDay = (doc["current"]["is_day"] | 1) != 0;
  st.utcOffset = off.as<long>();
  st.hasOffset = true;
  st.ok = true;
  Serial.printf("Weather %u %s: %.1f C, code %d, %s, UTC%+ld s\n", i, cfg.city[i].name, st.temp, st.code,
                st.isDay ? "day" : "night", (long)st.utcOffset);
  return true;
}

static String urlEncode(const String &s) {
  String out;
  const char *hex = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}

// Looks up a city name (Latin or Cyrillic) on the clock itself; used by the Wi-Fi setup page.
static bool geocodeCity(uint8_t slot, const String &name) {
  String q = name;
  q.trim();
  if (q.isEmpty()) return false;
  String body = httpGet("http://geocoding-api.open-meteo.com/v1/search?count=1&language=bg&format=json&name=" + urlEncode(q));
  if (body.isEmpty()) return false;
  JsonDocument filter;
  filter["results"][0]["name"] = true;
  filter["results"][0]["country"] = true;
  filter["results"][0]["latitude"] = true;
  filter["results"][0]["longitude"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return false;
  JsonVariant r = doc["results"][0];
  if (r.isNull()) return false;
  setCityFields(cfg.city[slot], r["name"] | q.c_str(), r["country"] | "", r["latitude"].as<float>(), r["longitude"].as<float>());
  saveConfig();
  cityState[slot] = CityState();
  fetchWeather(slot);
  return true;
}

// ---------------------------------------------------------------- local time per city
static bool cityTime(uint8_t i, struct tm &out) {
  time_t now = time(nullptr);
  if (now < 1700000000) return false; // NTP not synced yet
  if (cityState[i].hasOffset) {
    time_t t = now + cityState[i].utcOffset;
    gmtime_r(&t, &out);
    return true;
  }
  if (i == 0) { localtime_r(&now, &out); return true; } // first screen: Bulgarian time until the first answer
  return false;
}

// ---------------------------------------------------------------- screens
static const char *WEEKDAYS[7] = {"Неделя", "Понеделник", "Вторник", "Сряда", "Четвъртък", "Петък", "Събота"};
static const char *WEEKDAYS_SHORT[7] = {"Нд", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"};
static int lastContrast = -1;
static int lastInvert = -1;
static uint8_t shownScreen = 0;
static unsigned long screenSince = 0;
static unsigned long overrideUntil = 0;

// Page dots in the top-right corner (only with more than one screen).
// Returns the free width to the left of them.
static int drawPageDots(uint8_t i) {
  if (cfg.count <= 1) return 128;
  const int step = 6;
  int x0 = 126 - (cfg.count - 1) * step;
  for (uint8_t d = 0; d < cfg.count; d++) {
    if (d == i) oled->drawDisc(x0 + d * step, 4, 2);
    else oled->drawCircle(x0 + d * step, 4, 1);
  }
  return x0 - 4;
}

static void formatTime(const struct tm &t, char *out, size_t n) {
  if (cfg.h12) {
    int h = t.tm_hour % 12;
    snprintf(out, n, "%d:%02d %s", h ? h : 12, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
  } else {
    snprintf(out, n, "%02d:%02d", t.tm_hour, t.tm_min);
  }
}

// ---------------------------------------------------------------- weather view
enum WeatherKind { W_UNKNOWN, W_CLEAR, W_PARTLY, W_CLOUDY, W_FOG, W_DRIZZLE, W_RAIN, W_SNOW, W_THUNDER };

static WeatherKind weatherKind(int code) {
  if (code < 0) return W_UNKNOWN;
  if (code <= 1) return W_CLEAR;
  if (code == 2) return W_PARTLY;
  if (code == 3) return W_CLOUDY;
  if (code == 45 || code == 48) return W_FOG;
  if (code >= 51 && code <= 57) return W_DRIZZLE;
  if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return W_RAIN;
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return W_SNOW;
  if (code >= 95) return W_THUNDER;
  return W_CLOUDY;
}

static const char *weatherText(int code) {
  switch (code) {
    case 0: return "Ясно";
    case 1: return "Предимно ясно";
    case 2: return "Разкъсана облачност";
    case 3: return "Облачно";
    case 45: case 48: return "Мъгла";
    case 51: case 53: case 55: return "Ръми";
    case 56: case 57: return "Ледено ръмене";
    case 61: return "Слаб дъжд";
    case 63: return "Дъжд";
    case 65: return "Силен дъжд";
    case 66: case 67: return "Леден дъжд";
    case 71: return "Слаб сняг";
    case 73: return "Сняг";
    case 75: return "Силен сняг";
    case 77: return "Снежни зърна";
    case 80: case 81: return "Превалявания";
    case 82: return "Пороен дъжд";
    case 85: case 86: return "Снеговалеж";
    case 95: return "Гръмотевици";
    case 96: case 99: return "Буря с градушка";
    default: return code < 0 ? "Няма данни" : "";
  }
}

static void drawSun(int cx, int cy, int r, int rayLen) {
  oled->drawDisc(cx, cy, r);
  for (int k = 0; k < 8; k++) {
    float a = k * PI / 4;
    float c = cosf(a), s = sinf(a);
    oled->drawLine(cx + lroundf(c * (r + 3)), cy + lroundf(s * (r + 3)),
                   cx + lroundf(c * (r + 2 + rayLen)), cy + lroundf(s * (r + 2 + rayLen)));
  }
}

static void drawMoon(int cx, int cy, int r) {
  oled->drawDisc(cx, cy, r);
  oled->setDrawColor(0);
  oled->drawDisc(cx + r / 2 + 2, cy - r / 2, r - 1);
  oled->setDrawColor(1);
}

// Cloud in a 32x20 box at (x, y). With a gap, a 1-pixel blank outline separates it from what is behind.
static void drawCloud(int x, int y, bool gap) {
  for (int pass = gap ? 0 : 1; pass < 2; pass++) {
    int g = pass == 0 ? 1 : 0;
    oled->setDrawColor(pass == 0 ? 0 : 1);
    oled->drawDisc(x + 9, y + 12, 7 + g);
    oled->drawDisc(x + 18, y + 8, 8 + g);
    oled->drawDisc(x + 25, y + 13, 6 + g);
    oled->drawBox(x + 9 - g, y + 12 - g, 17 + 2 * g, 8 + 2 * g);
  }
  oled->setDrawColor(1);
}

static void drawFlake(int cx, int cy) {
  oled->drawHLine(cx - 2, cy, 5);
  oled->drawVLine(cx, cy - 2, 5);
  oled->drawPixel(cx - 1, cy - 1); oled->drawPixel(cx + 1, cy + 1);
  oled->drawPixel(cx + 1, cy - 1); oled->drawPixel(cx - 1, cy + 1);
}

// 32x32 weather icon with its top-left corner at (x, y)
static void drawWeatherIcon(int x, int y, int code, bool isDay) {
  switch (weatherKind(code)) {
    case W_CLEAR:
      if (isDay) drawSun(x + 16, y + 16, 7, 5);
      else drawMoon(x + 16, y + 16, 10);
      break;
    case W_PARTLY:
      if (isDay) drawSun(x + 11, y + 10, 5, 3);
      else drawMoon(x + 11, y + 10, 7);
      drawCloud(x, y + 12, true);
      break;
    case W_CLOUDY:
      drawCloud(x, y + 6, false);
      break;
    case W_FOG:
      for (int k = 0; k < 4; k++) {
        int off = (k % 2) ? 5 : 0;
        oled->drawHLine(x + 1 + off, y + 8 + k * 5, 26);
        oled->drawHLine(x + 1 + off, y + 9 + k * 5, 26);
      }
      break;
    case W_DRIZZLE:
      drawCloud(x, y + 2, false);
      for (int k = 0; k < 3; k++) { oled->drawDisc(x + 8 + k * 8, y + 26, 1); oled->drawDisc(x + 4 + k * 8, y + 30, 1); }
      break;
    case W_RAIN:
      drawCloud(x, y + 2, false);
      for (int k = 0; k < 4; k++) {
        oled->drawLine(x + 8 + k * 6, y + 24, x + 5 + k * 6, y + 31);
        oled->drawLine(x + 9 + k * 6, y + 24, x + 6 + k * 6, y + 31);
      }
      break;
    case W_SNOW:
      drawCloud(x, y + 2, false);
      drawFlake(x + 8, y + 27);
      drawFlake(x + 17, y + 29);
      drawFlake(x + 26, y + 26);
      break;
    case W_THUNDER:
      drawCloud(x, y + 2, false);
      oled->setDrawColor(0); // notch the cloud so the bolt stands out
      oled->drawTriangle(x + 17, y + 14, x + 11, y + 24, x + 21, y + 24);
      oled->setDrawColor(1);
      oled->drawTriangle(x + 18, y + 15, x + 11, y + 25, x + 17, y + 25);
      oled->drawTriangle(x + 15, y + 24, x + 21, y + 24, x + 12, y + 32);
      break;
    default: // unknown: a question mark in a circle
      oled->drawCircle(x + 16, y + 16, 12);
      oled->setFont(u8g2_font_9x15_tr);
      oled->drawStr(x + 12, y + 22, "?");
      break;
  }
}

// Cuts a UTF-8 string until it fits into maxW pixels (with the current font).
static void fitUTF8(char *s, int maxW) {
  while (*s && oled->getUTF8Width(s) > maxW) {
    size_t n = strlen(s);
    do { n--; } while (n > 0 && (s[n] & 0xC0) == 0x80); // step back one whole character
    s[n] = 0;
  }
}

// Weather as the main thing: icon + big temperature, time and city on top, description below.
static void drawWeatherScreen(uint8_t i, const struct tm &t) {
  const CityState &st = cityState[i];
  char buf[48];
  oled->clearBuffer();

  int freeW = drawPageDots(i);

  // top: time on the right (next to the dots), city on the left
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  formatTime(t, buf, sizeof buf);
  int wTime = oled->getUTF8Width(buf);
  oled->drawUTF8(freeW - wTime, 11, buf);
  char city[sizeof(cfg.city[i].name)];
  strlcpy(city, cfg.city[i].name, sizeof city);
  fitUTF8(city, freeW - wTime - 6);
  oled->drawUTF8(0, 11, city);

  // middle: icon on the left, big temperature on the right
  drawWeatherIcon(2, 15, st.code, st.isDay);
  oled->setFont(u8g2_font_logisoso32_tn);
  if (isnan(st.temp)) strcpy(buf, "--");
  else snprintf(buf, sizeof buf, "%d", (int)lroundf(st.temp));
  int wNum = oled->getStrWidth(buf);
  const int wDeg = 9;
  int x = 38 + (90 - (wNum + wDeg)) / 2;
  oled->drawStr(x, 48, buf);
  oled->drawCircle(x + wNum + 5, 19, 3);
  oled->drawCircle(x + wNum + 5, 19, 2);

  // bottom: description
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  strlcpy(buf, weatherText(st.code), sizeof buf);
  fitUTF8(buf, 128);
  drawCenteredIn(buf, 63, 128);

  sendFrame();
}

static void drawCityScreen(uint8_t i) {
  struct tm t;
  if (!cityTime(i, t)) {
    showMessage(cfg.city[i].name, "", i == 0 ? "Сверяване на часа..." : "Зареждане...");
    return;
  }
  if (cfg.weatherMask & (1 << i)) {
    drawWeatherScreen(i, t);
    return;
  }

  char buf[48];
  oled->clearBuffer();

  int dateWidth = drawPageDots(i);

  // date, shortened until it fits next to the dots
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  snprintf(buf, sizeof buf, "%s %02d.%02d.%d", WEEKDAYS[t.tm_wday], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
  if (oled->getUTF8Width(buf) > dateWidth)
    snprintf(buf, sizeof buf, "%s %02d.%02d", WEEKDAYS[t.tm_wday], t.tm_mday, t.tm_mon + 1);
  if (oled->getUTF8Width(buf) > dateWidth)
    snprintf(buf, sizeof buf, "%s %02d.%02d.%d", WEEKDAYS_SHORT[t.tm_wday], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
  drawCenteredIn(buf, 11, dateWidth);

  // time: big digits, blinking colon at a fixed position; 12-hour mode adds AM/PM on the right
  int hour = t.tm_hour;
  const char *ampm = nullptr;
  if (cfg.h12) {
    ampm = hour < 12 ? "AM" : "PM";
    hour = hour % 12;
    if (hour == 0) hour = 12;
  }
  oled->setFont(u8g2_font_6x13_tr);
  int wAmpm = ampm ? oled->getStrWidth("PM") + 3 : 0;
  oled->setFont(u8g2_font_logisoso32_tn);
  int wd = oled->getStrWidth("00");
  int wc = oled->getStrWidth(":");
  int x0 = (128 - (2 * wd + wc + wAmpm)) / 2;
  if (cfg.h12) snprintf(buf, sizeof buf, "%d", hour); // "9:05", right-aligned so nothing jumps
  else snprintf(buf, sizeof buf, "%02d", hour);
  oled->drawStr(x0 + wd - oled->getStrWidth(buf), 47, buf);
  if (t.tm_sec % 2 == 0) oled->drawStr(x0 + wd, 47, ":");
  snprintf(buf, sizeof buf, "%02d", t.tm_min);
  oled->drawStr(x0 + wd + wc, 47, buf);
  if (ampm) {
    oled->setFont(u8g2_font_6x13_tr);
    oled->drawStr(x0 + 2 * wd + wc + 3, 27, ampm);
  }

  // temperature + city: "-3°C  София"
  oled->setFont(u8g2_font_9x15_t_cyrillic);
  char num[12];
  if (isnan(cityState[i].temp)) strcpy(num, "--");
  else snprintf(num, sizeof num, "%d", (int)lroundf(cityState[i].temp));
  String rest = String("C  ") + cfg.city[i].name;
  int wNum = oled->getUTF8Width(num);
  const int wDeg = 6;
  int wRest = oled->getUTF8Width(rest.c_str());
  if (wNum + wDeg + wRest > 128) { // long name: smaller font
    oled->setFont(u8g2_font_6x13_t_cyrillic);
    wNum = oled->getUTF8Width(num);
    wRest = oled->getUTF8Width(rest.c_str());
    if (wNum + wDeg + wRest > 128) { rest = "C"; wRest = oled->getUTF8Width("C"); }
  }
  int x = (128 - (wNum + wDeg + wRest)) / 2;
  oled->drawUTF8(x, 63, num);
  oled->drawCircle(x + wNum + 2, 53, 2);
  oled->drawUTF8(x + wNum + wDeg, 63, rest.c_str());

  sendFrame();
}

// ---------------------------------------------------------------- stopwatch + timer
// Three modes for the whole display: the city clock (default after power-on), a stopwatch
// and a countdown timer. Both keep counting in the background when another mode is shown.
enum AppMode : uint8_t { M_CLOCK = 0, M_STOPWATCH = 1, M_TIMER = 2 };
static const char *MODE_NAMES[3] = {"clock", "stopwatch", "timer"};
static AppMode appMode = M_CLOCK;

static const uint8_t MAX_LAPS = 5;
static const unsigned long RING_MS = 60000;           // the finished timer flashes for a minute
static const uint32_t TIMER_MAX_MS = 24UL * 3600 * 1000;

struct Stopwatch {
  bool run = false;
  uint32_t startedAt = 0; // millis() when (re)started
  uint32_t acc = 0;       // time collected before the last start
  uint32_t laps[MAX_LAPS] = {0}; // last laps, as total elapsed time, newest last
  uint8_t lapCount = 0;   // all laps taken (the list keeps the last MAX_LAPS)
};
static Stopwatch sw;

struct Timer {
  uint32_t total = 5UL * 60 * 1000; // set duration
  uint32_t left = 5UL * 60 * 1000;  // remaining while paused/stopped
  bool run = false;
  uint32_t endAt = 0;               // millis() when it reaches zero
  bool ring = false;
  uint32_t ringSince = 0;
};
static Timer tmr;

static uint32_t swElapsed() { return sw.acc + (sw.run ? millis() - sw.startedAt : 0); }

static uint32_t timerLeft() {
  if (!tmr.run) return tmr.left;
  long d = (long)(tmr.endAt - millis());
  return d > 0 ? (uint32_t)d : 0;
}

static void swStartStop() {
  if (sw.run) { sw.acc = swElapsed(); sw.run = false; }
  else { sw.startedAt = millis(); sw.run = true; }
}

static void swLap() {
  if (!sw.run) return;
  if (sw.lapCount >= MAX_LAPS) memmove(sw.laps, sw.laps + 1, (MAX_LAPS - 1) * sizeof(uint32_t));
  sw.laps[min<uint8_t>(sw.lapCount, MAX_LAPS - 1)] = swElapsed();
  sw.lapCount++;
}

static void swReset() { sw = Stopwatch(); }

static void timerStartPause() {
  if (tmr.ring) { tmr.ring = false; return; }
  if (tmr.run) { tmr.left = timerLeft(); tmr.run = false; return; }
  if (tmr.left == 0) tmr.left = tmr.total; // finished -> start again from the full time
  tmr.endAt = millis() + tmr.left;
  tmr.run = true;
}

static void timerReset() {
  tmr.run = false;
  tmr.ring = false;
  tmr.left = tmr.total;
}

static void timerSet(uint32_t ms) {
  tmr.total = constrain(ms, 1000UL, TIMER_MAX_MS);
  timerReset();
}

// Called every loop: finish the timer, stop the flashing after a while.
// Returns true when something changed that the apps should hear about.
static bool timerTick() {
  if (tmr.run && timerLeft() == 0) {
    tmr.run = false;
    tmr.left = 0;
    tmr.ring = true;
    tmr.ringSince = millis();
    appMode = M_TIMER; // show it even if another mode was on screen
    Serial.println("Timer finished");
    return true;
  }
  if (tmr.ring && millis() - tmr.ringSince > RING_MS) { tmr.ring = false; return true; }
  return false;
}

// "12:34" / "1:02:03" and tenths separately
static void splitTime(uint32_t ms, char *main, size_t n, int &tenths, bool &hours) {
  uint32_t s = ms / 1000;
  tenths = (ms / 100) % 10;
  hours = s >= 3600;
  if (hours) snprintf(main, n, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
  else snprintf(main, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static void drawBigTime(uint32_t ms, bool showTenths, int baseline) {
  char buf[16];
  int tenths;
  bool hours;
  splitTime(ms, buf, sizeof buf, tenths, hours);
  oled->setFont(hours ? u8g2_font_logisoso24_tn : u8g2_font_logisoso32_tn);
  int w = oled->getStrWidth(buf);
  int wT = 0;
  char t[4];
  if (showTenths) {
    snprintf(t, sizeof t, ".%d", tenths);
    oled->setFont(u8g2_font_9x15_tr);
    wT = oled->getStrWidth(t) + 1;
    oled->setFont(hours ? u8g2_font_logisoso24_tn : u8g2_font_logisoso32_tn);
  }
  int x = (128 - (w + wT)) / 2;
  oled->drawStr(x, baseline, buf);
  if (showTenths) {
    oled->setFont(u8g2_font_9x15_tr);
    oled->drawStr(x + w + 1, baseline, t);
  }
}

static void drawStopwatch() {
  char buf[48];
  oled->clearBuffer();
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  oled->drawUTF8(0, 11, "Хронометър");
  if (sw.lapCount) {
    snprintf(buf, sizeof buf, "%u обик.", sw.lapCount);
    oled->drawUTF8(128 - oled->getUTF8Width(buf), 11, buf);
  }
  uint32_t ms = swElapsed();
  drawBigTime(ms, true, 48);

  oled->setFont(u8g2_font_6x13_t_cyrillic);
  if (sw.lapCount) { // last lap: its own time
    uint8_t last = min<uint8_t>(sw.lapCount, MAX_LAPS) - 1;
    uint32_t prev = last > 0 ? sw.laps[last - 1] : 0;
    uint32_t split = sw.laps[last] - prev;
    snprintf(buf, sizeof buf, "Обик. %u: %u:%02u.%u", sw.lapCount, (unsigned)(split / 60000),
             (unsigned)(split / 1000 % 60), (unsigned)(split / 100 % 10));
    drawCenteredIn(buf, 63, 128);
  } else if (!sw.run) {
    drawCenteredIn(ms ? "Пауза" : "Готов", 63, 128);
  }
  sendFrame();
}

static void drawTimer() {
  char buf[32];
  uint32_t left = timerLeft();
  oled->clearBuffer();
  oled->setFont(u8g2_font_6x13_t_cyrillic);
  oled->drawUTF8(0, 11, "Таймер");
  if (tmr.ring) {
    drawBigTime(0, false, 46);
    oled->setFont(u8g2_font_6x13_t_cyrillic);
    drawCenteredIn("Времето изтече!", 63, 128);
    sendFrame();
    return;
  }
  if (!tmr.run) {
    const char *st = left == tmr.total ? "Готов" : (left == 0 ? "Край" : "Пауза");
    oled->drawUTF8(128 - oled->getUTF8Width(st), 11, st);
  }
  drawBigTime(left + 999, false, 46); // round up: shows 00:01 until the very end
  // progress bar: how much is left
  oled->drawFrame(4, 55, 120, 7);
  uint32_t fill = tmr.total ? (uint64_t)116 * left / tmr.total : 0;
  oled->drawBox(6, 57, fill, 3);
  sendFrame();
}

// Brightness and theme. At night (with dimming on) the light theme falls back to dark,
// so a fully lit screen does not glow in the bedroom. A finished timer flashes the screen.
static void updateDisplayStyle() {
  struct tm t;
  bool night = cfg.nightDim && cityTime(0, t) && (t.tm_hour >= 23 || t.tm_hour < 7);
  int contrast = (night && !tmr.ring) ? 1 : 255;
  if (contrast != lastContrast) { oled->setContrast(contrast); lastContrast = contrast; }
  int invert = (cfg.light && !night) ? 1 : 0;
  if (tmr.ring && (millis() / 400) % 2) invert ^= 1;
  if (invert != lastInvert) {
    oled->sendF("c", invert ? 0xA7 : 0xA6); // SSD1306: inverse / normal display
    lastInvert = invert;
  }
}

static void pickScreen() {
  unsigned long now = millis();
  if (shownScreen >= cfg.count) shownScreen = 0;
  if (overrideUntil && (long)(now - overrideUntil) < 0) return; // button choice still active
  overrideUntil = 0;
  if (!cfg.rotate || cfg.count == 1) shownScreen = cfg.fixed;
  else if (now - screenSince >= cfg.rotateSec * 1000UL) {
    shownScreen = (shownScreen + 1) % cfg.count;
    screenSince = now;
  }
}

static void nextScreenByButton() {
  shownScreen = (shownScreen + 1) % cfg.count;
  screenSince = millis();
  if (!cfg.rotate) overrideUntil = millis() + BUTTON_OVERRIDE_MS;
}

// ---------------------------------------------------------------- Wi-Fi setup portal
static bool portalParamsSaved = false;

static void runWifiSetup(bool force) {
  WiFiManager wm;
  WiFiManagerParameter pCity("city", "Град за екран 1 (напр. Sofia, Пловдив)", cfg.city[0].name, 39);
  wm.addParameter(&pCity);
  wm.setTitle("Часовник");
  wm.setHostname(HOSTNAME);
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(force ? 600 : 300);
  wm.setSaveParamsCallback([]() { portalParamsSaved = true; });
  wm.setSaveConfigCallback([]() { portalParamsSaved = true; });
  wm.setAPCallback([](WiFiManager *) {
    showMessage("Настройка:", "Wi-Fi мрежа", AP_NAME, "отвори 192.168.4.1");
  });

  if (!force) showMessage("", "Свързване към", "Wi-Fi...");
  bool ok = force ? wm.startConfigPortal(AP_NAME) : wm.autoConnect(AP_NAME);
  if (!ok) {
    showMessage("Няма Wi-Fi.", "Рестартиране...");
    delay(2000);
    ESP.restart();
  }
  if (portalParamsSaved && strcmp(pCity.getValue(), cfg.city[0].name) != 0) {
    showMessage("", "Търсене на града...");
    if (!geocodeCity(0, pCity.getValue())) {
      showMessage("Градът не е", "намерен.", "Остава:", cfg.city[0].name);
      delay(3000);
    }
  }
}

// ---------------------------------------------------------------- state + commands
// Shared by the local web API (http://<clock IP>/api/...) and the cloud link (MQTT),
// so both apps can do exactly the same things.

static bool stateDirty = true; // something changed -> publish to the cloud soon

static void buildState(JsonDocument &doc);

static void markFetch(uint8_t slot) { // fetch weather for this screen on the next loop
  cityState[slot] = CityState();
  cityState[slot].lastTry = millis() - WEATHER_RETRY_MS - 1;
}

// Reads {name, country, lat, lon}.
static bool readCity(JsonDocument &doc, City &out) {
  const char *name = doc["name"] | "";
  if (!*name || !doc["lat"].is<float>() || !doc["lon"].is<float>()) return false;
  setCityFields(out, name, doc["country"] | "", doc["lat"].as<float>(), doc["lon"].as<float>());
  return true;
}

static void afterScreensChanged() {
  overrideUntil = 0;
  screenSince = millis();
  if (cfg.fixed >= cfg.count) cfg.fixed = cfg.count - 1;
  if (shownScreen >= cfg.count) shownScreen = 0;
  saveConfig();
  pickScreen();
}

// Runs one command. Returns 0 on success, otherwise an HTTP-style error code and sets err.
//   settings {rotate, rotateSec, fixed, dim, light, h12}   (any subset)
//   city     {slot, name, country, lat, lon}               change a screen's city
//   add      {name, country, lat, lon}                     new screen at the end
//   delete   {slot}
//   view     {slot, weather: true/false}                   clock or weather view
static int runCommand(const char *op, JsonDocument &doc, const char *&err) {
  err = "";
  if (!strcmp(op, "settings")) {
    if (doc["rotate"].is<bool>()) cfg.rotate = doc["rotate"] ? 1 : 0;
    if (doc["rotateSec"].is<int>()) cfg.rotateSec = constrain((int)doc["rotateSec"], 3, 120);
    if (doc["fixed"].is<int>()) {
      int f = doc["fixed"];
      if (f >= 0 && f < cfg.count) { cfg.fixed = f; shownScreen = f; }
    }
    if (doc["dim"].is<bool>()) cfg.nightDim = doc["dim"] ? 1 : 0;
    if (doc["light"].is<bool>()) cfg.light = doc["light"] ? 1 : 0;
    if (doc["h12"].is<bool>()) cfg.h12 = doc["h12"] ? 1 : 0;
    afterScreensChanged();

  } else if (!strcmp(op, "city")) {
    int slot = doc["slot"] | -1;
    if (slot < 0 || slot >= cfg.count || !readCity(doc, cfg.city[slot])) { err = "bad city"; return 400; }
    saveConfig();
    markFetch(slot);

  } else if (!strcmp(op, "add")) {
    if (cfg.count >= MAX_SCREENS) { err = "max screens"; return 409; }
    uint8_t slot = cfg.count;
    if (!readCity(doc, cfg.city[slot])) { err = "bad city"; return 400; }
    cfg.weatherMask &= ~(1 << slot); // new screens start as clock
    cfg.count++;
    afterScreensChanged();
    markFetch(slot);

  } else if (!strcmp(op, "delete")) {
    int slot = doc["slot"] | -1;
    if (cfg.count <= 1) { err = "min screens"; return 409; }
    if (slot < 0 || slot >= cfg.count) { err = "bad slot"; return 400; }
    for (uint8_t i = slot; i + 1 < cfg.count; i++) {
      cfg.city[i] = cfg.city[i + 1];
      cityState[i] = cityState[i + 1];
    }
    uint8_t below = cfg.weatherMask & ((1 << slot) - 1); // view flags move along with the screens
    uint8_t above = (cfg.weatherMask >> (slot + 1)) << slot;
    cfg.weatherMask = below | above;
    cfg.count--;
    memset(&cfg.city[cfg.count], 0, sizeof(City));
    cityState[cfg.count] = CityState();
    if (cfg.fixed > slot || cfg.fixed >= cfg.count) cfg.fixed = cfg.fixed > 0 ? cfg.fixed - 1 : 0;
    afterScreensChanged();

  } else if (!strcmp(op, "view")) {
    int slot = doc["slot"] | -1;
    if (slot < 0 || slot >= cfg.count || !doc["weather"].is<bool>()) { err = "bad view"; return 400; }
    if (doc["weather"]) cfg.weatherMask |= (1 << slot);
    else cfg.weatherMask &= ~(1 << slot);
    saveConfig();

  } else if (!strcmp(op, "mode")) { // {mode: "clock" | "stopwatch" | "timer"}
    const char *m = doc["mode"] | "";
    int found = -1;
    for (int k = 0; k < 3; k++) if (!strcmp(m, MODE_NAMES[k])) found = k;
    if (found < 0) { err = "bad mode"; return 400; }
    appMode = (AppMode)found;

  } else if (!strcmp(op, "sw")) { // {action: "start" | "stop" | "toggle" | "lap" | "reset"}
    const char *a = doc["action"] | "";
    if (!strcmp(a, "toggle") || (!strcmp(a, "start") && !sw.run) || (!strcmp(a, "stop") && sw.run)) swStartStop();
    else if (!strcmp(a, "lap")) swLap();
    else if (!strcmp(a, "reset")) swReset();
    else if (strcmp(a, "start") && strcmp(a, "stop")) { err = "bad action"; return 400; }
    appMode = M_STOPWATCH;

  } else if (!strcmp(op, "timer")) { // {action: "set" (sec) | "toggle" | "reset" | "dismiss"}
    const char *a = doc["action"] | "";
    if (!strcmp(a, "set")) {
      if (!doc["sec"].is<long>()) { err = "bad time"; return 400; }
      long sec = doc["sec"];
      if (sec < 1 || sec > (long)(TIMER_MAX_MS / 1000)) { err = "bad time"; return 400; }
      timerSet(sec * 1000UL);
    } else if (!strcmp(a, "toggle")) timerStartPause();
    else if (!strcmp(a, "reset")) timerReset();
    else if (!strcmp(a, "dismiss")) tmr.ring = false;
    else { err = "bad action"; return 400; }
    appMode = M_TIMER;

  } else {
    err = "unknown command";
    return 404;
  }
  stateDirty = true;
  return 0;
}

// ---------------------------------------------------------------- cloud link (MQTT over TLS)
// The clock keeps one encrypted connection to an MQTT broker (e.g. EMQX Cloud Serverless).
// The app on GitHub Pages talks to the same broker, so it works from anywhere.
//   weatherclock/state   clock -> app   full state (retained)
//   weatherclock/online  clock -> app   "1" / "0" (retained, "0" is the last will)
//   weatherclock/cmd     app -> clock   {"rid": "...", "op": "...", ...}
//   weatherclock/reply   clock -> app   {"rid": "...", "ok": true/false, "error": "..."}
static const char *T_STATE = "weatherclock/state";
static const char *T_ONLINE = "weatherclock/online";
static const char *T_CMD = "weatherclock/cmd";
static const char *T_REPLY = "weatherclock/reply";
static const uint16_t MQTT_PORT = 8883;
static const unsigned long STATE_EVERY_MS = 30000;

struct CloudConfig {
  uint32_t magic;
  uint8_t enabled;
  char host[64];
  char user[40];
  char pass[64];
};
static const uint32_t CLOUD_MAGIC = 0xC10D0001;
static const int CLOUD_OFFSET = 512; // in the EEPROM sector, after Config
static CloudConfig cloud;

static BearSSL::WiFiClientSecure tls;
static BearSSL::X509List *trustAnchors = nullptr;
static PubSubClient mqtt(tls);
static String cloudStatus = "off";
static unsigned long cloudNextTry = 0;
static unsigned long cloudBackoff = 5000;
static unsigned long lastStatePublish = 0;

static void loadCloud() {
  EEPROM.get(CLOUD_OFFSET, cloud);
  if (cloud.magic != CLOUD_MAGIC) {
    memset(&cloud, 0, sizeof cloud);
    cloud.magic = CLOUD_MAGIC;
  }
  cloud.host[sizeof(cloud.host) - 1] = 0;
  cloud.user[sizeof(cloud.user) - 1] = 0;
  cloud.pass[sizeof(cloud.pass) - 1] = 0;
}

static void saveCloud() {
  EEPROM.put(CLOUD_OFFSET, cloud);
  EEPROM.commit();
}

static void publishState() {
  if (!mqtt.connected()) return;
  JsonDocument doc;
  buildState(doc);
  String out;
  serializeJson(doc, out);
  mqtt.publish(T_STATE, (const uint8_t *)out.c_str(), out.length(), true);
  lastStatePublish = millis();
  stateDirty = false;
}

static void onCloudMessage(char *topic, uint8_t *payload, unsigned int len) {
  if (strcmp(topic, T_CMD) != 0) return;
  JsonDocument doc;
  JsonDocument reply;
  if (deserializeJson(doc, payload, len)) {
    reply["ok"] = false;
    reply["error"] = "bad json";
  } else {
    const char *err;
    int code = runCommand(doc["op"] | "", doc, err);
    reply["rid"] = doc["rid"] | "";
    reply["ok"] = code == 0;
    if (code) reply["error"] = err;
  }
  String out;
  serializeJson(reply, out);
  mqtt.publish(T_REPLY, out.c_str());
  publishState();
}

static void cloudDisconnect(const char *status) {
  if (mqtt.connected()) {
    mqtt.publish(T_ONLINE, "0", true);
    mqtt.disconnect();
  }
  tls.stop();
  cloudStatus = status;
}

static void cloudReconfigured() {
  cloudDisconnect(cloud.enabled ? "connecting" : "off");
  cloudNextTry = 0;
  cloudBackoff = 5000;
}

static void cloudConnect() {
  if (!trustAnchors) trustAnchors = new BearSSL::X509List(CLOUD_CA_PEM);
  tls.setTrustAnchors(trustAnchors);
  tls.setX509Time(time(nullptr));
  // smaller TLS buffers if the broker allows it (saves ~16 KB of RAM)
  bool mfln = tls.probeMaxFragmentLength(cloud.host, MQTT_PORT, 1024);
  if (mfln) tls.setBufferSizes(1024, 1024);
  else tls.setBufferSizes(16384, 512);
  Serial.printf("Cloud: connecting to %s (MFLN %s), free heap %u\n", cloud.host, mfln ? "yes" : "no", ESP.getFreeHeap());

  mqtt.setServer(cloud.host, MQTT_PORT);
  mqtt.setBufferSize(2048);
  mqtt.setKeepAlive(60);
  mqtt.setSocketTimeout(10);
  mqtt.setCallback(onCloudMessage);
  char clientId[32];
  snprintf(clientId, sizeof clientId, "weatherclock-%06x", ESP.getChipId());
  if (mqtt.connect(clientId, cloud.user, cloud.pass, T_ONLINE, 1, true, "0")) {
    mqtt.subscribe(T_CMD, 1);
    mqtt.publish(T_ONLINE, "1", true);
    cloudStatus = "connected";
    cloudBackoff = 5000;
    publishState();
    Serial.printf("Cloud: connected, free heap %u\n", ESP.getFreeHeap());
    return;
  }
  char buf[96];
  int sslErr = tls.getLastSSLError();
  if (sslErr) {
    char msg[48];
    tls.getLastSSLError(msg, sizeof msg);
    snprintf(buf, sizeof buf, "TLS error %d: %s", sslErr, msg);
  } else if (mqtt.state() == MQTT_CONNECT_BAD_CREDENTIALS || mqtt.state() == MQTT_CONNECT_UNAUTHORIZED) {
    snprintf(buf, sizeof buf, "wrong user or password");
  } else {
    snprintf(buf, sizeof buf, "connect failed (MQTT %d)", mqtt.state());
  }
  cloudStatus = buf;
  Serial.printf("Cloud: %s\n", buf);
  tls.stop();
  cloudNextTry = millis() + cloudBackoff;
  cloudBackoff = min(cloudBackoff * 2, 300000UL); // up to 5 min between tries
}

static void cloudLoop() {
  if (!cloud.enabled || !*cloud.host || !*cloud.user) {
    if (cloudStatus != "off") cloudDisconnect("off");
    return;
  }
  if (mqtt.connected()) {
    mqtt.loop();
    if (stateDirty || millis() - lastStatePublish > STATE_EVERY_MS) publishState();
    return;
  }
  if (cloudStatus == "connected") cloudStatus = "connection lost";
  if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) return; // need Wi-Fi and the time (for certificates)
  if ((long)(millis() - cloudNextTry) < 0) return;
  cloudConnect();
}

// ---------------------------------------------------------------- state
static void buildState(JsonDocument &doc) {
  doc["max"] = MAX_SCREENS;
  doc["rotate"] = cfg.rotate != 0;
  doc["rotateSec"] = cfg.rotateSec;
  doc["fixed"] = cfg.fixed;
  doc["dim"] = cfg.nightDim != 0;
  doc["light"] = cfg.light != 0;
  doc["h12"] = cfg.h12 != 0;
  doc["screen"] = shownScreen;
  doc["ip"] = WiFi.localIP().toString();
  doc["cloud"] = cloudStatus;
  doc["mode"] = MODE_NAMES[appMode];
  JsonObject s = doc["sw"].to<JsonObject>();
  s["run"] = sw.run;
  s["ms"] = swElapsed();
  s["count"] = sw.lapCount;
  JsonArray laps = s["laps"].to<JsonArray>();
  for (uint8_t k = 0; k < min<uint8_t>(sw.lapCount, MAX_LAPS); k++) laps.add(sw.laps[k]);
  JsonObject tm = doc["tm"].to<JsonObject>();
  tm["run"] = tmr.run;
  tm["total"] = tmr.total;
  tm["left"] = timerLeft();
  tm["ring"] = tmr.ring;
  JsonArray screens = doc["screens"].to<JsonArray>();
  for (uint8_t i = 0; i < cfg.count; i++) {
    JsonObject c = screens.add<JsonObject>();
    c["name"] = cfg.city[i].name;
    c["country"] = cfg.city[i].country;
    if (!isnan(cityState[i].temp)) c["temp"] = serialized(String(cityState[i].temp, 1));
    c["weather"] = (cfg.weatherMask >> i) & 1;
    c["code"] = cityState[i].code;
    c["day"] = cityState[i].isDay;
    c["desc"] = weatherText(cityState[i].code);
    struct tm t;
    if (cityTime(i, t)) {
      char b[48]; // Cyrillic is 2 bytes per letter
      formatTime(t, b, sizeof b);
      c["time"] = b;
      snprintf(b, sizeof b, "%s %02d.%02d", WEEKDAYS[t.tm_wday], t.tm_mday, t.tm_mon + 1);
      c["date"] = b;
    }
  }
}

// ---------------------------------------------------------------- local web app + JSON API
static ESP8266WebServer server(80);

static void sendJson(int code, JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", out);
}

static void sendState() {
  JsonDocument doc;
  buildState(doc);
  sendJson(200, doc);
}

static void sendError(int code, const char *msg) {
  JsonDocument doc;
  doc["error"] = msg;
  sendJson(code, doc);
}

// POST /api/<path> with a JSON body -> runCommand(op)
static void addCommandRoute(const char *path, const char *op) {
  server.on(path, HTTP_POST, [op]() {
    JsonDocument doc;
    if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain"))) return sendError(400, "bad json");
    const char *err;
    int code = runCommand(op, doc, err);
    if (code) return sendError(code, err);
    sendState();
  });
}

static void sendCloud() {
  JsonDocument doc;
  doc["enabled"] = cloud.enabled != 0;
  doc["host"] = cloud.host;
  doc["user"] = cloud.user;
  doc["hasPass"] = cloud.pass[0] != 0; // the password itself never leaves the clock
  doc["status"] = cloudStatus;
  sendJson(200, doc);
}

static void setupWeb() {
  server.on("/", HTTP_GET, []() {
    server.sendHeader("Cache-Control", "no-store");
    server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, "text/html; charset=utf-8", (PGM_P)WEBAPP_GZ, WEBAPP_GZ_LEN);
  });

  server.on("/api/state", HTTP_GET, sendState);
  addCommandRoute("/api/settings", "settings");
  addCommandRoute("/api/city", "city");
  addCommandRoute("/api/screen/add", "add");
  addCommandRoute("/api/screen/delete", "delete");
  addCommandRoute("/api/screen/view", "view");
  addCommandRoute("/api/mode", "mode");
  addCommandRoute("/api/sw", "sw");
  addCommandRoute("/api/timer", "timer");

  // cloud link settings (local network only): {enabled, host, user, pass}; empty pass keeps the old one
  server.on("/api/cloud", HTTP_GET, sendCloud);
  server.on("/api/cloud", HTTP_POST, []() {
    JsonDocument doc;
    if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain"))) return sendError(400, "bad json");
    if (doc["enabled"].is<bool>()) cloud.enabled = doc["enabled"] ? 1 : 0;
    if (doc["host"].is<const char *>()) {
      String h = doc["host"].as<String>();
      h.trim();
      h.replace("mqtts://", "");
      h.replace("https://", "");
      int colon = h.indexOf(':');
      if (colon >= 0) h = h.substring(0, colon);
      strlcpy(cloud.host, h.c_str(), sizeof cloud.host);
    }
    if (doc["user"].is<const char *>()) strlcpy(cloud.user, doc["user"], sizeof cloud.user);
    const char *pass = doc["pass"] | "";
    if (*pass) strlcpy(cloud.pass, pass, sizeof cloud.pass);
    saveCloud();
    cloudReconfigured();
    sendCloud();
  });

  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

// ---------------------------------------------------------------- OTA
static void setupOta() {
  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    cloudDisconnect("updating");
    showMessage("", "Обновяване", "на софтуера...");
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static int last = -1;
    int pct = done * 100 / total;
    if (pct != last && pct % 5 == 0) {
      last = pct;
      char b[16];
      snprintf(b, sizeof b, "%d%%", pct);
      showMessage("", "Обновяване", b);
    }
  });
  ArduinoOTA.onEnd([]() { showMessage("", "Готово!", "Рестартиране..."); });
  ArduinoOTA.begin(); // also starts mDNS (weather-clock.local)
  MDNS.addService("http", "tcp", 80);
}

// ---------------------------------------------------------------- main
static unsigned long btnDownSince = 0;
static bool btnLongHandled = false;

static void handleButton() {
  bool down = digitalRead(PIN_BTN) == LOW;
  unsigned long now = millis();
  if (down) {
    if (!btnDownSince) { btnDownSince = now; btnLongHandled = false; }
    else if (!btnLongHandled && now - btnDownSince > BUTTON_HOLD_MS) {
      btnLongHandled = true;
      cloudDisconnect("off");
      runWifiSetup(true);
      ESP.restart();
    }
  } else if (btnDownSince) {
    if (!btnLongHandled && now - btnDownSince > 50) { // short press: depends on the mode
      if (tmr.ring) tmr.ring = false;
      else if (appMode == M_STOPWATCH) swStartStop();
      else if (appMode == M_TIMER) timerStartPause();
      else nextScreenByButton();
      stateDirty = true;
    }
    btnDownSince = 0;
  }
}

void setup() {
  Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY); // RX pin is used by the button
  pinMode(PIN_BTN, INPUT_PULLUP);
  Serial.println("\n\nWeather clock starting");

  loadConfig();
  loadCloud();
  initDisplay();
  showMessage("", "Часовник", "стартира...");
  delay(300);
  bool forceSetup = digitalRead(PIN_BTN) == LOW;

  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME);
  runWifiSetup(forceSetup);
  Serial.printf("Wi-Fi connected: %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());

  configTime(TZ_SOFIA, "pool.ntp.org", "time.google.com");
  setupOta();
  setupWeb();

  char ip[24];
  strlcpy(ip, WiFi.localIP().toString().c_str(), sizeof ip);
  showMessage("Свързан!", "Приложение:", ip);
  delay(3000);

  for (uint8_t i = 0; i < cfg.count; i++) fetchWeather(i);
  shownScreen = cfg.fixed;
  screenSince = millis();
  if (cloud.enabled) cloudStatus = "connecting";
}

void loop() {
  ArduinoOTA.handle();
  server.handleClient();
  MDNS.update();
  handleButton();

  if (WiFi.status() == WL_CONNECTED) {
    for (uint8_t i = 0; i < cfg.count; i++) {
      unsigned long interval = cityState[i].ok ? WEATHER_EVERY_MS : WEATHER_RETRY_MS;
      if (millis() - cityState[i].lastTry > interval) {
        if (fetchWeather(i)) stateDirty = true;
        break; // one request per loop
      }
    }
  }
  if (timerTick()) stateDirty = true;
  cloudLoop();

  static unsigned long lastDraw = 0;
  static uint8_t lastShown = 255;
  unsigned long drawEvery = appMode == M_STOPWATCH && sw.run ? 100 : 200; // tenths need 10 frames/s
  if (millis() - lastDraw >= drawEvery) {
    lastDraw = millis();
    updateDisplayStyle();
    if (appMode == M_STOPWATCH) drawStopwatch();
    else if (appMode == M_TIMER) drawTimer();
    else {
      pickScreen();
      if (shownScreen != lastShown) { lastShown = shownScreen; stateDirty = true; }
      drawCityScreen(shownScreen);
    }
  }
}
