#pragma once

#include <Arduino.h>

// Deep sleep after a configurable idle time. The LIS3DHTR's movement interrupt on
// INT1 (GPIO2) wakes the box again.
namespace power {
void begin();
void loop();  // call from the main loop
void touch();      // something happened: music, a gesture, the web page, serial
void userAction(); // a tap or USB input: also delays the low-memory restart
void requestSleep();
int secondsUntilSleep(); // -1 when the box will not go to sleep
const char *wakeReason();
const char *restartNote(); // set when the low-memory safety net restarted the box
uint32_t lowMemoryRestarts();
} // namespace power
