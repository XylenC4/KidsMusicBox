#pragma once

#include <Arduino.h>

namespace webserver {
void begin();
void dropStaleUpload(); // an upload that stalled must not keep the SD card from a USB computer
}
