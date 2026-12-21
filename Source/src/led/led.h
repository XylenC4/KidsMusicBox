#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <FastLED.h>
#include <vector>

namespace led {

// How a folder lights the strip. "palette" is the plate's FastLED palette number.
struct Scheme {
  String effect = "palette"; // palette, solid, gradient, breathe, flow, rainbow, sparkle
  std::vector<CRGB> colors;
  uint8_t brightness = 50;
  uint8_t speed = 5; // 1..10
  int palette = 6;
};

extern TaskHandle_t taskHandleLED;
void begin(); // first thing at start-up: strip dark (WS2812 keep their colour over a reset)
void taskLED(void *parameter);
void readyAt(uint32_t ms); // stays dark until then, then flashes 3 times fast: the box is ready

void showWhite(); // camera illumination, until endWhite()
void endWhite();
void off(); // dark, before deep sleep
void blink();

// Uses the folder's saved lights, otherwise the plate palette (when >= 0).
void applyFolder(const String &folder, int paletteFallback);
void preview(const Scheme &scheme, uint32_t ms);

bool loadScheme(const String &folder, Scheme &out);
bool saveScheme(const String &folder, const Scheme &scheme);
bool removeScheme(const String &folder);
void toJson(const Scheme &scheme, JsonObject out);
bool fromJson(JsonObjectConst in, Scheme &out);

} // namespace led
