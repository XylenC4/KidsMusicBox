#pragma once

#include "Arduino.h"
#include "Audio.h"
#include <ArduinoJson.h>
#include <settings/settings_manager.h>

namespace audio_utils {
extern TaskHandle_t taskHandleAudio;

struct Status {
  bool running = false, paused = false, stream = false;
  String folder, track, title;
  uint32_t position = 0, duration = 0;
  int volume = 0, tracks = 0;
};

void begin(); // call once before starting taskAudio
void taskAudio(void *parameter);

// Thread-safe requests, executed by taskAudio.
void playFolder(const char *folder, int palette = -1); // a plate: shuffled MP3s or the folder's web stream
void playFromWeb(const char *folder, const char *track); // from `track` on in name order; ignores the schedule
void stop();
void next();
void previous();
void togglePause();
void seek(uint32_t seconds);
void printStatus();
void releaseCard(); // stops playback and returns once no file is open (before USB gets the card)

Status status();
bool isPlaying(); // running and not paused, cheap enough to call every frame
void underrunJson(JsonObject out); // how often the audio output ran dry (heard as a hiccup)
} // namespace audio_utils
