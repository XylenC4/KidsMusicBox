#include "settings_manager.h"
#include <LittleFS.h>
#include <mbedtls/sha256.h>

namespace settings {

SettingsManager manager;

static const char *CONFIG_DIR = "/.config";
static const char *CONFIG_PATH = "/.config/settings.json";
static const char *DEFAULT_PASSWORD = "musicbox";
static constexpr size_t JSON_SIZE = 16384;
static constexpr uint32_t SAVE_SETTLE_MS = 8000;

static String sha256Hex(const String &text) {
  uint8_t digest[32];
  mbedtls_sha256((const uint8_t *)text.c_str(), text.length(), digest, 0);
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", digest[i]);
  return String(hex);
}

void SettingsManager::writeJson(JsonObject root, bool secrets) {
  std::lock_guard<std::recursive_mutex> guard(m_lock);
  JsonObject a = root.createNestedObject("audio");
  a["volume"] = audio.volume;
  a["minVolume"] = audio.minVolume;
  a["maxVolume"] = audio.maxVolume;
  a["bass"] = audio.bass;
  a["mid"] = audio.mid;
  a["treble"] = audio.treble;
  a["mono"] = audio.mono;

  JsonObject t = root.createNestedObject("tap");
  t["startMg"] = tap.startMg;
  t["quietMs"] = tap.quietMs;
  t["minPeakMg"] = tap.minPeakMg;
  t["topZShare"] = tap.topZShare;
  t["doubleMinMs"] = tap.doubleMinMs;
  t["doubleMaxMs"] = tap.doubleMaxMs;

  JsonObject s = root.createNestedObject("schedule");
  s["enabled"] = schedule.enabled;
  JsonArray days = s.createNestedArray("days");
  for (auto &day : schedule.days) {
    JsonArray windows = days.createNestedArray();
    for (auto &w : day) {
      JsonObject o = windows.createNestedObject();
      o["from"] = w.fromMin;
      o["to"] = w.toMin;
      o["max"] = w.maxVolume;
      o["light"] = w.maxLight;
    }
  }

  JsonObject b = root.createNestedObject("battery");
  b["configured"] = battery.configured;
  b["lightLoadOffSec"] = battery.lightLoadOffSec;
  b["boostAlwaysOn"] = battery.boostAlwaysOn;
  b["powerOnLoad"] = battery.powerOnLoad;
  b["lowBatteryOff"] = battery.lowBatteryOff;
  b["chargerEnabled"] = battery.chargerEnabled;

  JsonObject pw = root.createNestedObject("power");
  pw["sleepMinutes"] = power.sleepMinutes;
  pw["sleepWhileCharging"] = power.sleepWhileCharging;
  pw["wakeThresholdMg"] = power.wakeThresholdMg;

  root.createNestedObject("lights")["brightness"] = lights.brightness;

  JsonObject cam = root.createNestedObject("camera");
  cam["roiEnabled"] = camera.roiEnabled;
  JsonObject roi = cam.createNestedObject("roi");
  roi["x"] = camera.x;
  roi["y"] = camera.y;
  roi["w"] = camera.w;
  roi["h"] = camera.h;

  root.createNestedObject("usb")["mode"] = usb.mode;

  root["timezone"] = timezone;

  JsonArray nets = root.createNestedArray("networks");
  for (auto &n : m_networks) {
    JsonObject o = nets.createNestedObject();
    o["ssid"] = n.ssid;
    if (secrets) o["password"] = n.password;
  }
  if (secrets) root["passwordHash"] = m_passwordHash;
}

void SettingsManager::toJson(JsonObject root) { writeJson(root, false); }

template <typename T> static void take(JsonObjectConst o, const char *key, T &out) {
  if (o.containsKey(key)) out = o[key].as<T>();
}

void SettingsManager::applyJson(JsonObjectConst root) {
  std::lock_guard<std::recursive_mutex> guard(m_lock);

  if (root.containsKey("audio")) {
    JsonObjectConst a = root["audio"];
    take(a, "minVolume", audio.minVolume);
    take(a, "maxVolume", audio.maxVolume);
    audio.maxVolume = constrain(audio.maxVolume, 1, 21);
    audio.minVolume = constrain(audio.minVolume, 0, audio.maxVolume);
    int volume = a.containsKey("volume") ? a["volume"].as<int>() : audio.volume;
    audio.volume = constrain(volume, 0, audio.maxVolume);
    take(a, "bass", audio.bass);
    take(a, "mid", audio.mid);
    take(a, "treble", audio.treble);
    take(a, "mono", audio.mono);
    audio.bass = constrain(audio.bass, -12, 12);
    audio.mid = constrain(audio.mid, -12, 12);
    audio.treble = constrain(audio.treble, -12, 12);
  }

  if (root.containsKey("tap")) {
    JsonObjectConst t = root["tap"];
    take(t, "startMg", tap.startMg);
    take(t, "quietMs", tap.quietMs);
    take(t, "minPeakMg", tap.minPeakMg);
    take(t, "topZShare", tap.topZShare);
    take(t, "doubleMinMs", tap.doubleMinMs);
    take(t, "doubleMaxMs", tap.doubleMaxMs);
    tap.startMg = constrain(tap.startMg, 40, 1500);
    tap.quietMs = constrain(tap.quietMs, 20, 200);
    tap.minPeakMg = constrain(tap.minPeakMg, 40, 1900);
    tap.topZShare = constrain(tap.topZShare, 0.05f, 0.95f);
    tap.doubleMinMs = constrain(tap.doubleMinMs, 50, 400);
    tap.doubleMaxMs = constrain(tap.doubleMaxMs, tap.doubleMinMs + 50, 1000);
  }

  if (root.containsKey("schedule")) {
    JsonObjectConst s = root["schedule"];
    take(s, "enabled", schedule.enabled);
    if (s.containsKey("days")) {
      JsonArrayConst days = s["days"];
      for (int d = 0; d < 7 && d < (int)days.size(); d++) {
        schedule.days[d].clear();
        for (JsonObjectConst o : days[d].as<JsonArrayConst>()) {
          ScheduleWindow w;
          w.fromMin = constrain(o["from"].as<int>(), 0, 1440);
          w.toMin = constrain(o["to"].as<int>(), 0, 1440);
          w.maxVolume = constrain(o["max"].as<int>(), 0, 21);
          w.maxLight = constrain(o["light"] | 100, 0, 100);
          if (w.toMin > w.fromMin && schedule.days[d].size() < 4) schedule.days[d].push_back(w);
        }
      }
    }
  }

  if (root.containsKey("battery")) {
    JsonObjectConst b = root["battery"];
    take(b, "configured", battery.configured);
    take(b, "lightLoadOffSec", battery.lightLoadOffSec);
    take(b, "boostAlwaysOn", battery.boostAlwaysOn);
    take(b, "powerOnLoad", battery.powerOnLoad);
    take(b, "lowBatteryOff", battery.lowBatteryOff);
    take(b, "chargerEnabled", battery.chargerEnabled);
  }

  if (root.containsKey("power")) {
    JsonObjectConst pw = root["power"];
    take(pw, "sleepMinutes", power.sleepMinutes);
    take(pw, "sleepWhileCharging", power.sleepWhileCharging);
    take(pw, "wakeThresholdMg", power.wakeThresholdMg);
    power.sleepMinutes = constrain(power.sleepMinutes, 0, 240);
    power.wakeThresholdMg = constrain(power.wakeThresholdMg, 32, 1000);
  }

  if (root.containsKey("lights")) {
    take(root["lights"].as<JsonObjectConst>(), "brightness", lights.brightness);
    lights.brightness = constrain(lights.brightness, 0, 100);
  }

  if (root.containsKey("camera")) {
    JsonObjectConst cam = root["camera"];
    take(cam, "roiEnabled", camera.roiEnabled);
    if (cam.containsKey("roi")) {
      JsonObjectConst roi = cam["roi"];
      float x = constrain(roi["x"] | 0.0f, 0.0f, 0.95f), y = constrain(roi["y"] | 0.0f, 0.0f, 0.95f);
      camera.x = x;
      camera.y = y;
      camera.w = constrain(roi["w"] | 1.0f, 0.05f, 1.0f - x);
      camera.h = constrain(roi["h"] | 1.0f, 0.05f, 1.0f - y);
    }
  }

  if (root.containsKey("usb")) {
    JsonObjectConst u = root["usb"];
    String mode = u["mode"] | "";
    if (UsbSettings::valid(mode)) usb.mode = mode;
    else if (u["massStorage"].is<bool>()) usb.mode = u["massStorage"] ? "charge" : "debug"; // v0.29 settings
  }

  if (root.containsKey("timezone")) timezone = root["timezone"].as<String>();

  // Only the saved file carries these two, the web API never sends them.
  if (root.containsKey("passwordHash")) m_passwordHash = root["passwordHash"].as<String>();
  if (root.containsKey("networks")) {
    JsonArrayConst nets = root["networks"];
    std::vector<WifiNetwork> updated;
    for (JsonObjectConst o : nets) {
      WifiNetwork n;
      n.ssid = o["ssid"].as<String>();
      if (o.containsKey("password")) {
        n.password = o["password"].as<String>();
      } else {
        for (auto &old : m_networks)
          if (old.ssid == n.ssid) n.password = old.password;
      }
      if (n.ssid.length()) updated.push_back(n);
    }
    m_networks = updated;
  }
}

bool SettingsManager::load() {
  {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    if (m_passwordHash.isEmpty()) m_passwordHash = sha256Hex(DEFAULT_PASSWORD);
  }
  File f = LittleFS.open(CONFIG_PATH, "r");
  if (!f) return false;
  DynamicJsonDocument doc(JSON_SIZE);
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[ERROR] Settings file damaged: %s\n", err.c_str());
    return false;
  }
  applyJson(doc.as<JsonObjectConst>());
  return true;
}

bool SettingsManager::save() {
  DynamicJsonDocument doc(JSON_SIZE);
  writeJson(doc.to<JsonObject>(), true);
  if (!LittleFS.exists(CONFIG_DIR)) LittleFS.mkdir(CONFIG_DIR);

  // Write-then-rename so a power cut can never leave half a settings file.
  const char *temp = "/.config/settings.tmp";
  File f = LittleFS.open(temp, "w");
  if (!f) {
    Serial.println("[ERROR] Cannot write settings");
    return false;
  }
  serializeJson(doc, f);
  f.close();
  LittleFS.remove(CONFIG_PATH);
  bool ok = LittleFS.rename(temp, CONFIG_PATH);
  m_dirty = false;
  return ok;
}

void SettingsManager::markDirty() {
  m_dirtySince = millis();
  m_dirty = true;
}

void SettingsManager::saveIfDirty() {
  if (m_dirty && millis() - m_dirtySince >= SAVE_SETTLE_MS) save();
}

bool SettingsManager::checkPassword(const String &password) {
  std::lock_guard<std::recursive_mutex> guard(m_lock);
  return sha256Hex(password) == m_passwordHash;
}

void SettingsManager::setPassword(const String &password) {
  {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    m_passwordHash = sha256Hex(password);
  }
  save();
}

std::vector<WifiNetwork> SettingsManager::networks() {
  std::lock_guard<std::recursive_mutex> guard(m_lock);
  return m_networks;
}

void SettingsManager::addNetwork(const String &ssid, const String &password) {
  {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    for (auto it = m_networks.begin(); it != m_networks.end(); ++it) {
      if (it->ssid == ssid) {
        m_networks.erase(it);
        break;
      }
    }
    m_networks.insert(m_networks.begin(), WifiNetwork{ssid, password});
  }
  save();
}

void SettingsManager::removeNetwork(const String &ssid) {
  {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    for (auto it = m_networks.begin(); it != m_networks.end(); ++it) {
      if (it->ssid == ssid) {
        m_networks.erase(it);
        break;
      }
    }
  }
  save();
}

void SettingsManager::setVolume(int volume) {
  audio.volume = constrain(volume, 0, audio.maxVolume);
  markDirty();
}

void SettingsManager::stepVolume(int delta) {
  int v = audio.volume;
  if (delta > 0 && v < audio.minVolume) v = audio.minVolume;
  else if (delta < 0 && v <= audio.minVolume) v = 0;
  else v += delta;
  setVolume(v);
}

int SettingsManager::effectiveVolume(int cap) const {
  if (audio.volume <= 0 || audio.volume < audio.minVolume) return 0;
  return constrain(min(audio.volume, min(audio.maxVolume, cap)), 0, 21);
}

} // namespace settings
