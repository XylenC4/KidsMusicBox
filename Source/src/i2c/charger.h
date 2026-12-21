#pragma once

#include "IP5306_ESP32.h"
#include <Arduino.h>
#include <Wire.h>

// IP5306 power chip. It has no voltage or current measurement: the charge level is
// the same coarse four-step value its LEDs would show.
namespace charger {

struct Status {
  bool present = false, charging = false, full = false, lightLoad = false;
  int level = 0; // 25, 50, 75 or 100: "at most this much", 0 when nearly empty
  bool boostAlwaysOn = false, powerOnLoad = false, lowBatteryOff = false, chargerEnabled = false;
  int lightLoadOffSec = 0;
};

void poll(); // refreshes the cached status, call regularly from one task
Status status();
void applySettings();
} // namespace charger
