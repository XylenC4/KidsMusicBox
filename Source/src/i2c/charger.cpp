#include "charger.h"
#include <mutex>
#include <settings/settings_manager.h>

namespace charger {

static constexpr uint32_t POLL_MS = 3000;
static std::mutex g_lock;
static Status g_status;
static volatile bool g_applyRequested = false;

static int lightLoadSeconds(uint8_t code) {
  static const int seconds[4] = {8, 32, 16, 64};
  return seconds[code & 3];
}

static uint8_t lightLoadCode(int seconds) {
  switch (seconds) {
  case 8: return 0;
  case 16: return 2;
  case 64: return 3;
  default: return 1;
  }
}

static void writeSettings() {
  auto &b = settings::manager.battery;
  if (!b.configured) return;
  IP5306_SetLightLoadShutdownTime(lightLoadCode(b.lightLoadOffSec));
  IP5306_SetBoostOutputEnabled(b.boostAlwaysOn);
  IP5306_SetPowerOnLoadEnabled(b.powerOnLoad);
  IP5306_SetLowBatShutdownEnable(b.lowBatteryOff);
  IP5306_SetChargerEnabled(b.chargerEnabled);
}

void applySettings() { g_applyRequested = true; }

void poll() {
  static uint32_t last = 0;
  if (!g_applyRequested && last != 0 && millis() - last < POLL_MS) return;
  last = millis();
  if (g_applyRequested) {
    g_applyRequested = false;
    writeSettings();
  }

  Status s;
  s.present = ip5306_get_reg(IP5306_REG_READ_0) >= 0;
  if (s.present) {
    s.charging = IP5306_GetPowerSource();
    s.full = IP5306_GetBatteryFull();
    s.lightLoad = IP5306_GetOutputLoad();
    s.level = IP5306_LEDS2PCT(IP5306_GetLevelLeds());
    s.boostAlwaysOn = IP5306_GetBoostOutputEnabled();
    s.powerOnLoad = IP5306_GetPowerOnLoadEnabled();
    s.lowBatteryOff = IP5306_GetLowBatShutdownEnable();
    s.chargerEnabled = IP5306_GetChargerEnabled();
    s.lightLoadOffSec = lightLoadSeconds(IP5306_GetLightLoadShutdownTime());
  }
  std::lock_guard<std::mutex> guard(g_lock);
  g_status = s;
}

Status status() {
  std::lock_guard<std::mutex> guard(g_lock);
  return g_status;
}

} // namespace charger
