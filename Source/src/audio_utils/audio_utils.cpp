#include "audio_utils.h"
#include "mp3_info.h"
#include <algorithm>
#include <led/led.h>
#include <media/storage.h>
#include <mutex>
#include <schedule/schedule.h>
#include <vector>

namespace audio_utils {

TaskHandle_t taskHandleAudio;

static Audio audio;

enum class CmdType : uint8_t { Play, PlayWeb, Stop, Next, Previous, Pause, Seek, Status, ReleaseCard };
struct Cmd {
  CmdType type;
  uint32_t value;
  char folder[128];
  char track[256]; // SD card file names can be long (FAT allows 255)
};
static QueueHandle_t g_cmds = nullptr;
static SemaphoreHandle_t g_released = nullptr;

static std::vector<String> g_playlist;
static size_t g_next = 0;
static String g_folder, g_current, g_streamUrl, g_title;
static bool g_paused = false;
static bool g_webStarted = false; // started by a parent on the web page, so the schedule can't end it
static bool g_shuffle = true;
static uint32_t g_streamRetryAt = 0;
static mp3_info::Info g_info;  // real length of the current file
static uint32_t g_playedMs = 0; // counted while audio is actually running
static int g_songLimit = 0; // songs a plate may play, 0 = no limit
static int g_songsLeft = 0; // still to come after the current one

// Audio book: name order, no song limit, and the position is kept in flash (every 15 s, and on
// stop, pause and skip), because the box can simply be switched off.
static bool g_book = false;
static uint32_t g_resumeMs = 0;     // seek to this once the decoder knows the file (0 = none)
static uint32_t g_resumeUntil = 0;  // give up seeking after this
static String g_savedTrack;         // last bookmark written, to skip writes that change nothing
static uint32_t g_savedSec = UINT32_MAX;
static constexpr uint32_t BOOKMARK_PERIOD_MS = 15000;
static uint32_t g_seekAt = 0; // the output buffers run empty right after a seek: not an underrun

// What played last, kept after it stops (song limit, stop gesture, schedule), so next/previous
// can carry on in that folder when nothing is playing. Lost on restart and deep sleep.
struct LastSession {
  String folder, streamUrl;
  std::vector<String> playlist;
  size_t next = 0;
  bool shuffle = true, web = false, book = false;
  int songLimit = 0;
};
static LastSession g_last;

static volatile uint32_t g_underruns = 0, g_underrunAt = 0; // audio output ran dry (a hiccup)
static String g_underrunTrack;

static volatile bool g_isPlaying = false;
static std::mutex g_statusLock;
static Status g_status;

static constexpr uint32_t STREAM_RETRY_MS = 10000, STATUS_PERIOD_MS = 250, SCHEDULE_PERIOD_MS = 1000;

static void send(CmdType type, const char *folder = nullptr, const char *track = nullptr, uint32_t value = 0) {
  Cmd c{};
  c.type = type;
  c.value = value;
  if (folder) strlcpy(c.folder, folder, sizeof(c.folder));
  if (track) strlcpy(c.track, track, sizeof(c.track));
  if (g_cmds) xQueueSend(g_cmds, &c, pdMS_TO_TICKS(100));
}

void playFolder(const char *folder, int palette) { send(CmdType::Play, folder, nullptr, palette + 1); }
void playFromWeb(const char *folder, const char *track) { send(CmdType::PlayWeb, folder, track); }
void stop() { send(CmdType::Stop); }
void next() { send(CmdType::Next); }
void previous() { send(CmdType::Previous); }
void togglePause() { send(CmdType::Pause); }
void seek(uint32_t seconds) { send(CmdType::Seek, nullptr, nullptr, seconds); }
void printStatus() { send(CmdType::Status); }

void releaseCard() {
  xSemaphoreTake(g_released, 0); // drop a stale signal
  send(CmdType::ReleaseCard);
  if (xSemaphoreTake(g_released, pdMS_TO_TICKS(3000)) != pdTRUE) Serial.println("[ERROR] Audio task did not release the card in time");
}

bool isPlaying() { return g_isPlaying; }

void underrunJson(JsonObject out) {
  out["count"] = g_underruns;
  if (g_underruns) {
    out["secondsAgo"] = (millis() - g_underrunAt) / 1000;
    out["track"] = g_underrunTrack;
  }
}

Status status() {
  std::lock_guard<std::mutex> guard(g_statusLock);
  return g_status;
}

static void shuffle() {
  for (size_t i = g_playlist.size(); i > 1; i--) {
    std::swap(g_playlist[i - 1], g_playlist[esp_random() % i]);
  }
}

static void clearPlaylist() {
  if (g_folder.length() && (!g_playlist.empty() || g_streamUrl.length())) {
    g_last.folder = g_folder;
    g_last.streamUrl = g_streamUrl;
    g_last.playlist = g_playlist;
    g_last.next = g_next;
    g_last.shuffle = g_shuffle;
    g_last.web = g_webStarted;
    g_last.songLimit = g_songLimit;
    g_last.book = g_book;
  }
  g_playlist.clear();
  g_next = 0;
  g_folder = "";
  g_current = "";
  g_streamUrl = "";
  g_title = "";
  g_paused = false;
  g_webStarted = false;
  g_songLimit = g_songsLeft = 0;
  g_book = false;
  g_resumeMs = 0;
}

static String fileName(const String &path) { return path.substring(path.lastIndexOf('/') + 1); }

// Writes the audio book position to flash when it changed.
static void saveBookmark() {
  if (!g_book || g_current.isEmpty() || g_folder.isEmpty()) return;
  // While the resume seek is pending, the counter still says 0: keep the stored position.
  uint32_t sec = g_resumeMs ? g_resumeMs / 1000 : g_playedMs / 1000;
  if (g_info.durationMs) sec = min(sec, g_info.durationMs / 1000);
  String track = fileName(g_current);
  if (track == g_savedTrack && sec == g_savedSec) return;
  if (storage::saveBookmark(g_folder, track, sec)) {
    g_savedTrack = track;
    g_savedSec = sec;
    Serial.printf("[BOOK] %s: %s at %lus\n", g_folder.c_str(), track.c_str(), (unsigned long)sec);
  } else {
    Serial.println("[ERROR] Could not save the audio book position");
  }
}

static void stopAll() {
  saveBookmark();
  audio.stopSong();
  clearPlaylist();
}

static void playNext() {
  if (!g_webStarted && !schedule::allowed()) {
    Serial.println("[PLAY] Outside the allowed time, stopping");
    stopAll();
    return;
  }
  for (size_t attempts = 0; attempts < g_playlist.size(); attempts++) {
    if (g_next >= g_playlist.size()) {
      String last = g_current;
      if (g_shuffle) {
        shuffle();
        // Don't repeat the track that just finished when the list reshuffles.
        if (g_playlist.size() > 1 && g_playlist[0] == last) std::swap(g_playlist[0], g_playlist[1]);
      }
      g_next = 0;
    }
    g_current = g_playlist[g_next++];
    g_paused = false;
    Serial.printf("[PLAY] %s\n", g_current.c_str());
    if (audio.connecttoFS(storage::media(), g_current.c_str())) {
      // Only MP3 headers are parsed here; for other formats the decoder reports the length.
      String lower = g_current;
      lower.toLowerCase();
      g_info = lower.endsWith(".mp3") ? mp3_info::read(storage::media(), g_current.c_str()) : mp3_info::Info{};
      g_playedMs = 0;
      if (g_resumeMs) g_resumeUntil = millis() + 5000;
      saveBookmark();
      return;
    }
    Serial.printf("[ERROR] Cannot play %s\n", g_current.c_str());
    g_resumeMs = 0; // the bookmark was for this file
  }
  Serial.println("[ERROR] No playable file in folder, stopping");
  clearPlaylist();
}

static String readStreamUrl(const String &folder) {
  File f = storage::media().open(folder + "/stream.url", "r");
  if (!f) return "";
  String url = f.readStringUntil('\n');
  f.close();
  url.trim();
  return url;
}

static void connectStream() {
  Serial.printf("[PLAY] Stream %s\n", g_streamUrl.c_str());
  g_paused = false;
  g_info = mp3_info::Info();
  g_playedMs = 0;
  if (!audio.connecttohost(g_streamUrl.c_str())) {
    Serial.printf("[ERROR] Stream connection failed, will retry (heap %u, largest block %u)\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    g_streamRetryAt = millis() + STREAM_RETRY_MS;
  }
}

static void startFolder(const char *folder, const char *track, bool web, int palette) {
  // A plate read again must not interrupt what it already started.
  if (!web && g_folder == folder && (!g_playlist.empty() || g_streamUrl.length())) {
    Serial.printf("[PLAY] Already playing %s\n", folder);
    return;
  }

  if (!storage::hasCard() && storage::lentToComputer()) {
    Serial.printf("[PLAY] The SD card is with the computer, can't play %s\n", folder);
    return;
  }
  stopAll();
  // Lights load here and not in the QR task: that task's stack is in PSRAM, which must not touch flash.
  led::applyFolder(folder, palette);

  String url = readStreamUrl(folder);
  if (url.length()) {
    g_folder = folder;
    g_streamUrl = url;
    g_webStarted = web;
    connectStream();
    return;
  }

  File dir = storage::media().open(folder);
  if (!dir || !dir.isDirectory()) {
    Serial.printf("[ERROR] Folder not found: %s\n", folder);
    return;
  }
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    if (!f.isDirectory() && storage::isAudio(f.name())) g_playlist.emplace_back(f.path());
  }
  dir.close();
  if (g_playlist.empty()) {
    Serial.printf("[ERROR] No playable audio files in %s\n", folder);
    return;
  }

  g_folder = folder;
  g_webStarted = web;
  g_book = storage::folderAudiobook(folder);
  g_shuffle = !web && !g_book;
  g_songLimit = g_book ? 0 : storage::folderPlayCount(folder); // same rule for plates and the web page
  g_songsLeft = g_songLimit > 0 ? g_songLimit - 1 : 0;
  Serial.printf("[PLAY] Folder %s: %u tracks%s\n", folder, (unsigned)g_playlist.size(), g_book ? " (audio book)" : "");
  if (g_book) {
    std::sort(g_playlist.begin(), g_playlist.end());
    g_savedTrack = "";
    g_savedSec = UINT32_MAX;
    String mark;
    uint32_t sec = 0;
    if (web && track[0]) { // a chapter picked on the web page starts from its beginning
      mark = track;
    } else if (storage::readBookmark(folder, mark, sec)) {
      g_savedTrack = mark;
      g_savedSec = sec;
    }
    String wanted = String(folder) + "/" + mark;
    for (size_t i = 0; mark.length() && i < g_playlist.size(); i++) {
      if (g_playlist[i] == wanted) {
        g_next = i;
        g_resumeMs = sec * 1000;
        Serial.printf("[BOOK] Continuing at %s, %lus\n", mark.c_str(), (unsigned long)sec);
      }
    }
  } else if (web) {
    std::sort(g_playlist.begin(), g_playlist.end());
    String wanted = String(folder) + "/" + track;
    for (size_t i = 0; i < g_playlist.size(); i++)
      if (g_playlist[i] == wanted) g_next = i;
  } else {
    shuffle();
  }
  playNext();
}

// After a song ends by itself. Skipping with next/previous doesn't use up the count.
static void advanceAfterSong() {
  if (g_book && g_next >= g_playlist.size()) {
    Serial.printf("[BOOK] %s finished, next time it starts from the beginning\n", g_folder.c_str());
    storage::saveBookmark(g_folder, "", 0);
    g_book = false; // so stopAll() doesn't write the end position back
    stopAll();
    return;
  }
  if (g_songLimit > 0) {
    if (g_songsLeft == 0) {
      Serial.printf("[PLAY] Played %d song(s), stopping\n", g_songLimit);
      stopAll();
      return;
    }
    g_songsLeft--;
  }
  playNext();
}

// Next/previous while nothing plays: pick up the last folder where it stopped.
static bool resumeLast() {
  if (g_last.folder.isEmpty()) {
    Serial.println("[PLAY] Nothing played yet, no folder to continue");
    return false;
  }
  Serial.printf("[PLAY] Continuing %s\n", g_last.folder.c_str());
  g_folder = g_last.folder;
  g_webStarted = g_last.web;
  g_paused = false;
  if (g_last.streamUrl.length()) { // a stream has no next song: start it again
    g_streamUrl = g_last.streamUrl;
    connectStream();
    return false;
  }
  g_playlist = g_last.playlist;
  g_next = g_last.next;
  g_shuffle = g_last.shuffle;
  g_songLimit = g_last.songLimit;
  g_book = g_last.book;
  g_savedTrack = "";
  g_savedSec = UINT32_MAX;
  g_songsLeft = 0; // one more song, then the folder's limit applies again
  return true;
}

static void stepPlaylist(bool forward) {
  if (g_streamUrl.length()) return;
  if (g_playlist.empty() && !resumeLast()) return;
  g_resumeMs = 0;
  // g_next is one past the current track, so going back means stepping two.
  if (!forward && g_book) g_next = g_next >= 2 ? g_next - 2 : 0; // a book doesn't wrap to its end
  else if (!forward) g_next = (g_next + g_playlist.size() * 2 - 2) % g_playlist.size();
  playNext();
}

// MP3: by byte position from the real length (also right for VBR). Other formats: the library's
// own seek from the bit rate. false while the decoder doesn't know the file yet.
static bool seekTo(uint32_t ms) {
  if (!audio.isRunning() || !audio.getBitRate()) return false;
  if (g_info.durationMs) {
    ms = min(ms, g_info.durationMs);
    uint32_t bytes = g_info.dataEnd - g_info.dataStart;
    if (!audio.setAudioFilePosition(g_info.dataStart + (uint64_t)bytes * ms / g_info.durationMs)) return false;
  } else {
    uint32_t dur = audio.getAudioFileDuration();
    if (dur && ms / 1000 >= dur) return true; // past the end: just play from the start
    if (!audio.setAudioPlayTime(ms / 1000)) return false;
  }
  g_playedMs = ms;
  g_seekAt = millis();
  return true;
}

static void handle(const Cmd &c) {
  switch (c.type) {
  case CmdType::Play:
    startFolder(c.folder, "", false, (int)c.value - 1);
    break;
  case CmdType::PlayWeb:
    startFolder(c.folder, c.track, true, -1);
    break;
  case CmdType::Stop:
    stopAll();
    Serial.println("[PLAY] Stopped");
    break;
  case CmdType::ReleaseCard:
    // The audio book position is in flash, so it survives. The last folder can't be continued
    // with next/previous: the computer may change it.
    if (!g_playlist.empty() || g_streamUrl.length()) Serial.println("[PLAY] Stopped: the SD card goes to the computer");
    if (g_streamUrl.length()) { // a web stream doesn't need the card
      xSemaphoreGive(g_released);
      break;
    }
    stopAll();
    g_last = LastSession();
    xSemaphoreGive(g_released);
    break;
  case CmdType::Next:
    stepPlaylist(true);
    break;
  case CmdType::Previous:
    stepPlaylist(false);
    break;
  case CmdType::Pause:
    if (!g_playlist.empty() || g_streamUrl.length()) {
      if (audio.pauseResume()) g_paused = !g_paused;
      if (g_paused) saveBookmark();
    }
    break;
  case CmdType::Seek:
    if (!g_playlist.empty()) {
      g_resumeMs = 0;
      seekTo(c.value * 1000);
    }
    break;
  case CmdType::Status:
    Serial.printf("[STATUS] storage=%s volume=%d running=%d paused=%d folder='%s' track='%s' pos=%lus/%lus\n", storage::name(), settings::manager.audio.volume, audio.isRunning(), g_paused,
                  g_folder.c_str(), g_current.c_str(), (unsigned long)(g_playedMs / 1000), (unsigned long)(g_info.durationMs / 1000));
    break;
  }
}

static void publishStatus(int volume) {
  bool running = audio.isRunning();
  g_isPlaying = running && !g_paused;
  bool active = running || g_paused;
  uint32_t duration = 0;
  if (active) duration = g_info.durationMs ? g_info.durationMs / 1000 : (g_streamUrl.length() ? 0 : audio.getAudioFileDuration());
  uint32_t position = active ? g_playedMs / 1000 : 0;
  if (duration) position = min(position, duration);
  std::lock_guard<std::mutex> guard(g_statusLock);
  g_status.running = running;
  g_status.paused = g_paused;
  g_status.stream = g_streamUrl.length() > 0;
  g_status.folder = g_folder;
  g_status.track = g_streamUrl.length() ? g_streamUrl : g_current;
  g_status.title = g_title;
  g_status.position = position;
  g_status.duration = duration;
  g_status.volume = volume;
  g_status.tracks = g_playlist.size();
}

void begin() {
  g_cmds = xQueueCreate(6, sizeof(Cmd));
  g_released = xSemaphoreCreateBinary();
}

void taskAudio(void *parameter) {
  (void)parameter;

  Audio::audio_info_callback = [](Audio::msg_t m) {
    if (m.e == Audio::evt_eof) {
      // Only logged: the library queues this event and delivers it on a later audio.loop(), when
      // the next song may already be playing. Acting on it stopped every other plate read.
      Serial.printf("[PLAY] End of %s\n", m.msg ? m.msg : "file");
    } else if (m.e == Audio::evt_streamtitle && m.msg) {
      g_title = m.msg;
    } else if (m.e == Audio::evt_log && m.msg) {
      Serial.printf("[AUDIO] %s\n", m.msg);
    }
  };

  audio.setPinout(BCLK_GPIO, LRCLK_GPIO, DIN_GPIO);
  // Since 4.x the library fades the volume in at every song start, step by step per decoded chunk,
  // while it fills the DMA buffers in a burst. That made the first part of a song nearly silent,
  // which swallowed most of a 1-second clip. 1.0 = jump straight to the volume (as before v0.22).
  audio.settings.VOL_FADING_SPEED = 1.0f;
  audio.setConnectionTimeout(5000, 12000); // TLS handshakes are slow on this chip

  int lastVolume = -1, lastSound = INT32_MIN;
  uint32_t lastStatus = 0, lastSchedule = 0, lastBookmark = 0;
  int cap = 21;
  uint32_t lastTick = millis();
  Cmd cmd;
  for (;;) {
    audio.loop();

    uint32_t tick = millis();
    if (audio.isRunning() && !g_paused) g_playedMs += tick - lastTick;
    lastTick = tick;

    uint32_t now = millis();
    if (now - lastSchedule >= SCHEDULE_PERIOD_MS) {
      lastSchedule = now;
      cap = schedule::volumeCap();
      // A song may finish when time runs out, but a stream never ends by itself.
      if (g_streamUrl.length() && !g_webStarted && !schedule::allowed()) {
        Serial.println("[PLAY] Outside the allowed time, stopping stream");
        stopAll();
      }
    }

    // Silent until an audio book has jumped to where it stopped, so its first words aren't heard.
    int volume = g_resumeMs ? 0 : settings::manager.effectiveVolume(cap);
    if (volume != lastVolume) {
      lastVolume = volume;
      audio.setVolume(volume);
    }

    auto &as = settings::manager.audio;
    int sound = ((as.bass + 12) << 16) | ((as.mid + 12) << 8) | ((as.treble + 12) << 1) | as.mono;
    if (sound != lastSound) {
      lastSound = sound;
      audio.setTone(as.bass, as.mid, as.treble);
      audio.forceMono(as.mono);
    }

    if (xQueueReceive(g_cmds, &cmd, 0) == pdTRUE) handle(cmd);

    if (g_resumeMs && !g_playlist.empty()) { // audio book: jump to where it stopped
      if (seekTo(g_resumeMs)) {
        Serial.printf("[BOOK] Resumed at %lus\n", (unsigned long)(g_resumeMs / 1000));
        g_resumeMs = 0;
      } else if ((int32_t)(millis() - g_resumeUntil) >= 0) {
        Serial.println("[BOOK] Could not seek, starting the file from the beginning");
        g_resumeMs = 0;
      }
    }
    if (g_book && millis() - lastBookmark >= BOOKMARK_PERIOD_MS) {
      lastBookmark = millis();
      if (audio.isRunning() && !g_paused) saveBookmark();
    }

    // Underrun watch: when every I2S DMA buffer has played without being refilled, the amplifier
    // gets silence (a hiccup). Song starts and ends are skipped, the buffers are empty there anyway.
    {
      static bool empty = false;
      bool steady = audio.isRunning() && !g_paused && g_streamUrl.isEmpty() && g_playedMs > 1500 && millis() - g_seekAt > 1500 &&
                    (!g_info.durationMs || g_playedMs + 1500 < g_info.durationMs);
      bool nowEmpty = steady && audio.m_dmaFreeDesc.load() >= audio.settings.DMA_DESC_NUM;
      if (nowEmpty && !empty) {
        g_underrunAt = millis();
        g_underrunTrack = g_current;
        Serial.printf("[AUDIO] underrun #%lu at %lu.%lus, input buffer %lu bytes, uptime %lu ms\n", (unsigned long)++g_underruns, (unsigned long)(g_playedMs / 1000),
                      (unsigned long)(g_playedMs % 1000 / 100), (unsigned long)audio.inBufferFilled(), (unsigned long)millis());
      }
      empty = nowEmpty;
    }

    if (g_paused) {
      // A paused decoder reports "not running", which must not advance the list.
    } else if (g_streamUrl.length()) {
      if (!audio.isRunning() && (int32_t)(millis() - g_streamRetryAt) >= 0) {
        g_streamRetryAt = millis() + STREAM_RETRY_MS;
        connectStream();
      }
    } else if (!g_playlist.empty() && !audio.isRunning()) {
      // The decoder stops itself at the end of a file (and when a track aborts).
      advanceAfterSong();
    }

    if (millis() - lastStatus >= STATUS_PERIOD_MS) {
      lastStatus = millis();
      publishStatus(settings::manager.effectiveVolume(cap)); // not the muted 0 during a resume
    }

    vTaskDelay(1);
  }
}

} // namespace audio_utils
