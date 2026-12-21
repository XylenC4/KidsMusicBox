#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <LIS3DHTR.h>
#include <Wire.h>

namespace acceleration {
void begin();
void printDiagnostics();

// Top tap: read QR. Double tap top: stop. Double tap right/left: next/previous.
// Double tap back/front: louder/quieter.
void taskTap(void *parameter);

// Start-up shakes the sensor (camera autofocus), so gestures stay off until this is called.
void armGestures();

// Stops tap detection and makes INT1 go high on any knock or movement (deep sleep wake).
void prepareWake(int thresholdMg);
extern TaskHandle_t taskHandleTap;

// In test mode gestures are detected and logged, but nothing happens on the box.
void setTestMode(bool on);

// No sampling at all while paused (the SD card is with a computer over USB: nothing could play,
// and the I2C traffic only slows the USB transfer). Resumes with a fresh baseline.
void pause(bool on);
// Knocks are ignored for this long (camera autofocus moving after the sensor wakes).
void quietFor(uint32_t ms);
bool testMode();

// Appends every logged gesture newer than `since` and returns the newest sequence number.
uint32_t logJson(JsonArray out, uint32_t since);
} // namespace acceleration
