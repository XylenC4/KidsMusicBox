#include <Update.h>
#include "power.h"
#include "globals/globals.h"
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <esp_timer.h>

namespace power {

static volatile uint32_t g_lastActivity = 0;
static volatile uint32_t g_lastUserAction = 0; // web polling does not count here
static volatile bool g_sleepRequested = false;
static const char *g_wakeReason = "power on";

// Safety net: running low on internal RAM while idle, restart before anything fails.
static constexpr uint32_t LOW_MEMORY_BYTES = 20 * 1024, LOW_MEMORY_IDLE_MS = 60000;
static constexpr uint32_t NOTE_MAGIC = 0x4d454d4c; // survives a software restart, not a power cut
RTC_NOINIT_ATTR static uint32_t g_noteMagic;
RTC_NOINIT_ATTR static uint32_t g_lowMemoryRestarts;
static bool g_restartedForMemory = false;
static void startMemoryWatch();

void touch() { g_lastActivity = millis(); }
void userAction() {
  g_lastUserAction = millis();
  touch();
}
void requestSleep() { g_sleepRequested = true; }
const char *wakeReason() { return g_wakeReason; }

const char *restartNote() { return g_restartedForMemory ? "low memory" : ""; }
uint32_t lowMemoryRestarts() { return g_noteMagic == NOTE_MAGIC ? g_lowMemoryRestarts : 0; }

void begin() {
  if (g_noteMagic != NOTE_MAGIC) {
    g_noteMagic = NOTE_MAGIC;
    g_lowMemoryRestarts = 0;
  } else if (esp_reset_reason() == ESP_RST_SW && (g_lowMemoryRestarts & 0x80000000)) {
    g_restartedForMemory = true;
  }
  g_lowMemoryRestarts &= 0x7fffffff;
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) g_wakeReason = "tap or movement";
  Serial.printf("[SLEEP] Started after: %s\n", g_wakeReason);
  touch();
  startMemoryWatch();
}

static bool mayIdleSleep() {
  auto &p = settings::manager.power;
  if (p.sleepMinutes <= 0) return false;
  if (storage::lentToComputer()) return false; // the computer is using the SD card over USB
  auto battery = charger::status();
  return !(battery.present && battery.charging && !p.sleepWhileCharging);
}

int secondsUntilSleep() {
  if (!mayIdleSleep()) return -1;
  // touch() runs on other tasks (web server, tapping), so the activity time can be a little newer
  // than our "now". Unsigned, that difference wrapped to ~49 days of idle and the box fell asleep,
  // for example in the middle of a firmware upload.
  uint32_t last = g_lastActivity;
  uint32_t now = millis();
  uint32_t idleMs = (int32_t)(now - last) > 0 ? now - last : 0;
  int32_t left = (int32_t)settings::manager.power.sleepMinutes * 60 - (int32_t)(idleMs / 1000);
  return max<int32_t>(left, 0);
}

static void sleepNow() {
  Serial.println("[SLEEP] Going to deep sleep, wake by tapping the box");
  audio_utils::stop();
  settings::manager.save();
  delay(300);
  led::off();
  camera_utils::powerDown();
  // Under light load the power chip would switch 5 V off, and then nothing could wake us.
  IP5306_SetBoostOutputEnabled(1);
  acceleration::prepareWake(settings::manager.power.wakeThresholdMg);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_2, 1);
  Serial.flush();
  delay(100);
  esp_deep_sleep_start();
}

// Runs from a system timer, not the main loop: with internal RAM nearly gone the main loop
// can stall, so this must work without allocating anything or touching files.
static void checkMemory(void *) {
  if (audio_utils::isPlaying() || millis() - g_lastUserAction < LOW_MEMORY_IDLE_MS) return;
  size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (freeBytes >= LOW_MEMORY_BYTES) return;
  esp_rom_printf("[MEMORY] Only %u bytes of internal RAM left, restarting\n", (unsigned)freeBytes);
  g_lowMemoryRestarts = (g_lowMemoryRestarts + 1) | 0x80000000; // top bit: "this restart was me"
  esp_restart();
}

static void startMemoryWatch() {
  static esp_timer_handle_t timer = nullptr;
  esp_timer_create_args_t args = {};
  args.callback = checkMemory;
  args.name = "memwatch";
  if (esp_timer_create(&args, &timer) == ESP_OK) esp_timer_start_periodic(timer, 5 * 1000000ULL);
}

void loop() {
  auto a = audio_utils::status();
  if (a.running || a.paused) userAction();
  if (g_sleepRequested) sleepNow();
  if (Update.isRunning()) { // never in the middle of writing new firmware
    touch();
    return;
  }
  if (mayIdleSleep() && secondsUntilSleep() == 0) sleepNow();
}

} // namespace power
