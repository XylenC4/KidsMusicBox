#include "schedule.h"
#include <settings/settings_manager.h>
#include <sys/time.h>
#include <time.h>

namespace schedule {

static constexpr time_t EARLIEST_VALID = 1700000000; // the clock starts at 1970 until it's set
static constexpr int NO_LIMIT = 21;

void applyTimezone() {
  setenv("TZ", settings::manager.timezone.c_str(), 1);
  tzset();
}

void setEpoch(time_t epoch) {
  timeval tv{epoch, 0};
  settimeofday(&tv, nullptr);
}

bool timeKnown() { return time(nullptr) > EARLIEST_VALID; }

static int lowestLimit() {
  int lowest = NO_LIMIT;
  for (auto &day : settings::manager.schedule.days)
    for (auto &w : day) lowest = min(lowest, w.maxVolume);
  return lowest;
}

static const settings::ScheduleWindow *currentWindow() {
  time_t t = time(nullptr);
  tm now;
  localtime_r(&t, &now);
  int minute = now.tm_hour * 60 + now.tm_min;
  for (auto &w : settings::manager.schedule.days[now.tm_wday])
    if (minute >= w.fromMin && minute < w.toMin) return &w;
  return nullptr;
}

bool allowed() {
  if (!settings::manager.schedule.enabled || !timeKnown()) return true;
  return currentWindow() != nullptr;
}

int volumeCap() {
  if (!settings::manager.schedule.enabled) return NO_LIMIT;
  if (!timeKnown()) return lowestLimit();
  const settings::ScheduleWindow *w = currentWindow();
  return w ? w->maxVolume : lowestLimit();
}

// Like the volume: outside every window the lowest light limit of all windows applies.
static int lowestLight() {
  int lowest = 100;
  for (auto &day : settings::manager.schedule.days)
    for (auto &w : day) lowest = min(lowest, w.maxLight);
  return lowest;
}

int lightCap() {
  if (!settings::manager.schedule.enabled || !timeKnown()) return 100;
  const settings::ScheduleWindow *w = currentWindow();
  return w ? w->maxLight : lowestLight();
}

String describe() {
  if (!settings::manager.schedule.enabled) return "off";
  if (!timeKnown()) return "time unknown, limited volume";
  return allowed() ? "allowed" : "outside allowed time";
}

} // namespace schedule
