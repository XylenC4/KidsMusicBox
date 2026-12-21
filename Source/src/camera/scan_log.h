#pragma once

// The most recent camera acquisitions (frames handed to the QR decoder) for the Camera page of
// the web UI: what was found, how long each step took and a JPEG of the frame. Kept in PSRAM and
// in the hidden /.camlog folder on the SD card, so the log survives a restart.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <functional>
#include <memory>
#include <vector>

namespace scan_log {

enum class Source : uint8_t { Tap, Serial, Web, WebTest, Picture };

struct Rect {
  uint16_t x = 0, y = 0, w = 0, h = 0;
};

struct Code {
  String text;     // payload, or the reason it could not be decoded
  bool ok = false; // decoded
  int16_t corners[8] = {}; // x0 y0 x1 y1 ... in full-picture pixels
};

struct Entry {
  uint32_t id = 0, scan = 0;
  uint16_t frame = 0; // 1 = first frame of its scan
  Source source = Source::Tap;
  uint32_t ms = 0;    // uptime when the frame was taken
  uint32_t epoch = 0; // clock time, 0 when the box does not know it yet
  uint32_t scanStartMs = 0;
  uint16_t width = 0, height = 0;
  Rect area; // where the decoder looked
  uint32_t grabUs = 0, copyUs = 0, identifyUs = 0, decodeUs = 0;
  uint8_t brightness = 0; // mean of the searched area, 0..255
  bool played = false;    // this frame started the music
  bool done = false;      // the decoder has finished with it
  bool earlier = false;   // loaded from the card, taken before the last restart
  std::vector<Code> codes;
};

// Loads the log of earlier runs from the SD card and starts the task that encodes and saves.
void begin();
uint32_t lastScan(); // highest scan number found on the card, so numbering carries on
void scanFinished(uint32_t scan); // saves that scan's frame details to the card

// Records one acquisition. `frame` is the full camera picture (8-bit grayscale); it is copied
// for JPEG encoding when an encoder slot is free, otherwise the entry has no picture.
uint32_t add(Entry &e, const uint8_t *frame);
// Adds what the decoder found once it is done with the frame.
void complete(uint32_t id, uint32_t identifyUs, uint32_t decodeUs, const std::vector<Code> &codes);
void markPlayed(uint32_t id);

// Newest first; only entries with id > since. Returns the id of the newest entry.
uint32_t toJson(JsonObject out, uint32_t since);

// A copy of the JPEG of one entry (empty when there is none).
std::shared_ptr<std::vector<uint8_t>> jpeg(uint32_t id);
// Path of the picture on the SD card, "" when it is not there.
String cardPicture(uint32_t id);

} // namespace scan_log
