#pragma once

#include <Arduino.h>

// Daily windows in which the box may be used, each with its own volume limit.
namespace schedule {
void applyTimezone();
void setEpoch(time_t epoch);
bool timeKnown();
bool allowed();
int volumeCap();
int lightCap(); // LED brightness limit in percent, 100 = none
String describe();
} // namespace schedule
