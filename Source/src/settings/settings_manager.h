#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <mutex>
#include <vector>

namespace settings {

struct AudioSettings {
  int volume = 12;
  int minVolume = 0; // anything below this is silent
  int maxVolume = 21;
  int bass = 0, mid = 0, treble = 0; // equaliser gain in dB, -12 ... +12
  bool mono = false;                 // mix both channels (one speaker)
};

struct TapSettings {
  int startMg = 120;       // signal level that opens a knock
  int quietMs = 60;        // silence that closes a knock
  int minPeakMg = 200;     // knocks weaker than this are ignored
  float topZShare = 0.30f; // share of vibration energy on Z that makes a top tap
  int doubleMinMs = 150;   // closer knocks are the box ringing
  int doubleMaxMs = 500;   // longest gap inside a double tap
};

struct WifiNetwork {
  String ssid, password;
};

struct ScheduleWindow {
  int fromMin = 0, toMin = 0, maxVolume = 21; // minutes since midnight
  int maxLight = 100;                          // LED brightness limit in percent
};

struct ScheduleSettings {
  bool enabled = false;
  std::vector<ScheduleWindow> days[7]; // 0 = Sunday
};

struct BatterySettings {
  bool configured = false; // only touch the chip once the user has chosen something
  int lightLoadOffSec = 32;
  bool boostAlwaysOn = true;
  bool powerOnLoad = true;
  bool lowBatteryOff = true;
  bool chargerEnabled = true;
};

struct PowerSettings {
  int sleepMinutes = 10;          // 0 = never
  bool sleepWhileCharging = false; // plugged in there is nothing to save
  int wakeThresholdMg = 160;       // knock strength that wakes the box
};

struct LightSettings {
  int brightness = 100; // percent, scales every folder's own brightness; 0 = LEDs off
};

// Part of the camera picture QR codes are searched in, as fractions of the full picture.
// A smaller area is faster to search: the time grows with the number of pixels.
struct CameraSettings {
  bool roiEnabled = false;
  float x = 0, y = 0, w = 1, h = 1;
};

// What the USB socket is for:
//  "charge" (default): charging; when a computer is connected, the web page offers to hand it the SD card
//  "drive": a computer gets the SD card as a USB drive by itself (the box can't play meanwhile)
//  "debug": serial log and flashing over USB, as in versions before 0.29
struct UsbSettings {
  String mode = "charge";
  static bool valid(const String &m) { return m == "charge" || m == "drive" || m == "debug"; }
};

class SettingsManager {
public:
  AudioSettings audio;
  TapSettings tap;
  ScheduleSettings schedule;
  BatterySettings battery;
  PowerSettings power;
  LightSettings lights;
  CameraSettings camera;
  UsbSettings usb;
  String timezone = "CET-1CEST,M3.5.0,M10.5.0/3"; // Europe/Berlin

  bool load();
  bool save();
  void markDirty();
  void saveIfDirty();

  void toJson(JsonObject root);
  void applyJson(JsonObjectConst root);

  bool checkPassword(const String &password);
  void setPassword(const String &password);

  std::vector<WifiNetwork> networks();
  void addNetwork(const String &ssid, const String &password);
  void removeNetwork(const String &ssid);

  void setVolume(int volume);
  void stepVolume(int delta);
  int effectiveVolume(int cap) const; // what the amplifier should actually get

private:
  void writeJson(JsonObject root, bool secrets);
  std::vector<WifiNetwork> m_networks;
  String m_passwordHash;
  std::recursive_mutex m_lock;
  volatile bool m_dirty = false;
  uint32_t m_dirtySince = 0;
};

extern SettingsManager manager;

} // namespace settings
