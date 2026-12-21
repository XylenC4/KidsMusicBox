#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

// The SD card as a USB drive (only the card: the flash with the settings is never shown).
// settings.usb.mode: "charge" (default, handover only from the web page), "drive" (handover by
// itself) or "debug": the USB socket stays the
// chip's serial/JTAG port (serial log, flashing), as in earlier versions. Changing it restarts.
//
// When a computer connects, the box stops playing, waits until nothing on the box is writing to
// the card and then hands it over. It gets the card back when the computer ejects it, the cable
// is unplugged (no more power from USB), or a parent presses the button on the web page.
namespace usb_drive {

void begin(); // after storage::begin() and the settings
void loop();  // main loop: the handovers happen here (SD mount/unmount needs an internal-RAM stack)

bool enabled();      // mass storage mode is running
bool withComputer(); // the computer has the card now (the box can't play)
bool offerOpen();    // charge mode, computer connected: the web page offers the handover

bool lendToComputerNow(String &why); // web button in charge mode
bool forceLendToComputer(String &why); // System tab: even when no computer was noticed
void setMode(const String &mode);    // charge <-> drive at once; debug needs a restart (caller)

// Web button. Refuses (and says why) when the computer wrote moments ago, unless forced:
// pulling the card away mid-copy can leave a broken file on it.
bool giveBackToBox(bool force, String &why);

void statusJson(JsonObject out);

} // namespace usb_drive
