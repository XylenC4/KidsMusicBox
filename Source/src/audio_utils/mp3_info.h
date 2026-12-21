#pragma once

#include <Arduino.h>
#include <FS.h>

// Reads an MP3 file's real length from its headers. The audio library estimates it
// from how fast it reads the file, which comes out far too short for local files.
namespace mp3_info {

struct Info {
  uint32_t durationMs = 0; // 0 when unknown
  uint32_t dataStart = 0;  // first audio frame, after any ID3v2 tag
  uint32_t dataEnd = 0;    // end of audio, before any ID3v1 tag
};

Info read(fs::FS &fs, const char *path);

} // namespace mp3_info
