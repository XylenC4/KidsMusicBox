#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

// Joins a saved network. With none reachable it opens the MusicBox-Setup access point,
// where every web address leads to the setup page, and keeps retrying in the background.
namespace wifi_utils {
void begin();
bool accessPointActive();
String accessPointIp();
void statusJson(JsonObject out);

void requestScan();
void scanJson(JsonObject out);
void connectFirstSaved(); // after the user picked a network
} // namespace wifi_utils
