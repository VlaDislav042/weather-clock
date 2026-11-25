// Update loader: a tiny firmware used as a stepping stone for Wi-Fi updates.
//
// An over-the-air update needs room for the running program AND the new one in the 1 MB flash.
// The full clock firmware is too big for that, so update.py first sends this small program,
// then the full one. It only connects to the saved Wi-Fi and waits for the next update.

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ArduinoOTA.h>
#include <Wire.h>
#include <U8x8lib.h>
#include "secrets.h"

static U8X8 *oled = nullptr;

static void show(const char *l1, const char *l2 = "") {
  if (!oled) return;
  oled->clearDisplay();
  oled->drawString(0, 2, l1);
  oled->drawString(0, 4, l2);
}

static bool probe(uint8_t sda, uint8_t scl, uint8_t addr) {
  Wire.begin(sda, scl);
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

void setup() {
  Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY);
  Serial.println("\n\nUpdate loader");

  // same OLED detection as the clock firmware
  const uint8_t pins[2][2] = {{0, 2}, {2, 0}};
  for (auto &p : pins) {
    if (probe(p[0], p[1], 0x3C)) {
      oled = new U8X8_SSD1306_128X64_NONAME_HW_I2C(U8X8_PIN_NONE, p[1], p[0]);
      oled->begin();
      oled->setFont(u8x8_font_chroma48medium8_r);
      break;
    }
  }
  show("Updating...", "step 1 of 2");

  WiFi.mode(WIFI_STA);
  WiFi.hostname("weather-clock");
  WiFi.begin(); // Wi-Fi saved by the clock firmware
  ArduinoOTA.setHostname("weather-clock");
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() { show("Updating...", "step 2 of 2"); });
  ArduinoOTA.begin();
}

void loop() {
  static bool announced = false;
  if (!announced && WiFi.status() == WL_CONNECTED) {
    announced = true;
    Serial.printf("Loader ready at %s\n", WiFi.localIP().toString().c_str());
    show("Updating...", "waiting");
  }
  ArduinoOTA.handle();
}
