#pragma once

#include "Arduino.h"
#include "ESP32_OV5640_AF.h"
#include "esp_camera.h"
#include "globals/globals.h"
#include "scan_log.h"
#include <string>
#include <vector>

extern "C" {
#include <quirc.h>
}

namespace camera_utils {
extern TaskHandle_t taskHandleQR;

struct ScanContext {
  uint32_t scan = 0, startedMs = 0;
  uint16_t frame = 0;
  scan_log::Source source = scan_log::Source::Tap;
  bool wholePicture = false; // ignore the search area
};

bool begin();
// Decoded payloads in the current frame; the frame is recorded in scan_log.
std::vector<std::string> scanQRCode(const ScanContext &ctx, uint32_t *entryId);
void requestSnapshot(); // send the next frame over USB serial
void powerDown();       // before deep sleep
// Read the plate (Picture: one settled full frame for the Camera page, nothing played).
void requestScan(scan_log::Source source = scan_log::Source::Tap);
bool busy();
// The sensor sleeps (OV5640 software standby) when not used for a few seconds: no frames, no DMA
// and no interrupts, which also makes the USB drive faster. Waking takes one or two frames.
bool awake();
uint32_t lastWakeMs(); // how long the last wake-up took until the first new frame
void taskQR(void *parameter);
} // namespace camera_utils
