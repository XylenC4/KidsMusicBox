#include "scan_log.h"
#include "media/storage.h"
#include "schedule/schedule.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <img_converters.h>
#include <mutex>
#include <time.h>

namespace scan_log {

static constexpr size_t MAX_ENTRIES = 50;
static constexpr size_t MAX_JPEG_BYTES = 1024 * 1024; // in PSRAM; older pictures are read from the card
static constexpr uint8_t JPEG_QUALITY = 60;
static constexpr int SLOTS = 2; // frames waiting for the encoder
// Hidden folder on the SD card: <id>.jpg and <id>.json for the last MAX_ENTRIES acquisitions,
// so the log survives a restart. Hidden names never show up in the file list or as music.
static const char *CARD_DIR = "/.camlog";

using Bytes = std::shared_ptr<std::vector<uint8_t>>;

struct Stored {
  Entry e;
  Bytes jpg;
  bool onCard = false; // <id>.jpg is on the SD card
};

static std::deque<Stored> g_entries;
static std::mutex g_lock;
static uint32_t g_nextId = 1;
static size_t g_jpegBytes = 0;

// Encoding a frame takes longer than copying it, so it happens in a low-priority task and
// never holds up the scan. While both slots are busy, frames are recorded without a picture.
struct Slot {
  uint8_t *buf = nullptr;
  size_t size = 0;
  uint16_t w = 0, h = 0;
  uint32_t id = 0;
  std::atomic<bool> busy{false};
};
static Slot g_slots[SLOTS];
static QueueHandle_t g_queue = nullptr;

enum class JobKind : uint8_t { Encode, SaveScan };
struct Job {
  JobKind kind;
  uint32_t value; // slot index or scan number
};

static String cardPath(uint32_t id, const char *ext) { return String(CARD_DIR) + "/" + id + ext; }

static void removeFromCard(uint32_t id) {
  storage::CardUse use; // not while a computer has the card over USB
  if (!use.ok) return;
  storage::media().remove(cardPath(id, ".jpg"));
  storage::media().remove(cardPath(id, ".json"));
}

static bool writeCard(const String &path, const uint8_t *data, size_t len) {
  storage::CardUse use;
  if (!use.ok) return false;
  File f = storage::media().open(path, "w");
  if (!f) return false;
  bool ok = f.write(data, len) == len;
  f.close();
  if (!ok) storage::media().remove(path);
  return ok;
}

static void attachJpeg(uint32_t id, Bytes jpg) {
  std::lock_guard<std::mutex> guard(g_lock);
  for (auto &s : g_entries) {
    if (s.e.id != id) continue;
    s.jpg = jpg;
    g_jpegBytes += jpg->size();
    for (auto &old : g_entries) { // oldest first
      if (g_jpegBytes <= MAX_JPEG_BYTES) break;
      if (old.jpg && old.e.id != id) {
        g_jpegBytes -= old.jpg->size();
        old.jpg.reset();
      }
    }
    return;
  }
}

static void entryToCard(const Entry &e, JsonObject o);
static bool entryFromCard(JsonObjectConst o, Entry &e);

static void encode(Slot &s) {
  uint8_t *out = nullptr;
  size_t outLen = 0;
  uint32_t id = s.id;
  bool ok = fmt2jpg(s.buf, (size_t)s.w * s.h, s.w, s.h, PIXFORMAT_GRAYSCALE, JPEG_QUALITY, &out, &outLen) && out;
  s.busy = false; // the slot is free again, the JPEG is in `out`
  if (!ok) {
    free(out);
    return;
  }
  auto jpg = std::make_shared<std::vector<uint8_t>>(out, out + outLen);
  free(out);
  attachJpeg(id, jpg);
  if (!storage::hasCard()) return;
  if (writeCard(cardPath(id, ".jpg"), jpg->data(), jpg->size())) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (auto &st : g_entries)
      if (st.e.id == id) st.onCard = true;
  }
  if (id > MAX_ENTRIES) removeFromCard(id - MAX_ENTRIES);
}

// The frame details are written once the scan is over, when they no longer change.
static void saveScan(uint32_t scan) {
  if (!storage::hasCard()) return;
  std::vector<Entry> entries;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    for (auto &st : g_entries)
      if (st.e.scan == scan && st.e.done) entries.push_back(st.e);
  }
  for (const Entry &e : entries) {
    DynamicJsonDocument doc(2048);
    entryToCard(e, doc.to<JsonObject>());
    String text;
    serializeJson(doc, text);
    writeCard(cardPath(e.id, ".json"), (const uint8_t *)text.c_str(), text.length());
    if (e.id > MAX_ENTRIES) removeFromCard(e.id - MAX_ENTRIES);
  }
}

// Writes to the SD card, so its stack must be in internal RAM (see main.cpp).
static void taskWriter(void *) {
  for (;;) {
    Job job;
    if (xQueueReceive(g_queue, &job, portMAX_DELAY) != pdTRUE) continue;
    if (job.kind == JobKind::Encode) encode(g_slots[job.value]);
    else saveScan(job.value);
  }
}

static uint32_t g_lastScan = 0;

// Reads the log of earlier runs back from the card and removes what is beyond the last MAX_ENTRIES.
static void loadCard() {
  if (!storage::hasCard()) return;
  fs::FS &fs = storage::media();
  if (!fs.exists(CARD_DIR)) {
    fs.mkdir(CARD_DIR);
    return;
  }
  std::vector<uint32_t> jsonIds, jpgIds;
  File dir = fs.open(CARD_DIR);
  if (!dir) return;
  for (String name = dir.getNextFileName(); name.length(); name = dir.getNextFileName()) {
    String base = name.substring(name.lastIndexOf('/') + 1);
    uint32_t id = strtoul(base.c_str(), nullptr, 10);
    if (!id) continue;
    if (base.endsWith(".json")) jsonIds.push_back(id);
    else if (base.endsWith(".jpg")) jpgIds.push_back(id);
  }
  dir.close();
  uint32_t newest = 0;
  for (uint32_t id : jsonIds) newest = std::max(newest, id);
  for (uint32_t id : jpgIds) newest = std::max(newest, id);
  uint32_t keepFrom = newest > MAX_ENTRIES ? newest - MAX_ENTRIES + 1 : 1;

  for (uint32_t id : jpgIds)
    if (id < keepFrom) fs.remove(cardPath(id, ".jpg"));
  std::sort(jsonIds.begin(), jsonIds.end());
  for (uint32_t id : jsonIds) {
    if (id < keepFrom) {
      fs.remove(cardPath(id, ".json"));
      continue;
    }
    File f = fs.open(cardPath(id, ".json"), "r");
    if (!f) continue;
    DynamicJsonDocument doc(2048);
    bool ok = !deserializeJson(doc, f);
    f.close();
    Stored st;
    if (!ok || !entryFromCard(doc.as<JsonObjectConst>(), st.e)) continue;
    st.e.id = id;
    st.e.earlier = true;
    st.onCard = std::find(jpgIds.begin(), jpgIds.end(), id) != jpgIds.end();
    g_lastScan = std::max(g_lastScan, st.e.scan);
    g_entries.push_back(st);
  }
  g_nextId = newest + 1;
  Serial.printf("[CAM] %u earlier acquisitions on the card, next id %lu\n", (unsigned)g_entries.size(), (unsigned long)g_nextId);
}

void begin() {
  loadCard();
  g_queue = xQueueCreate(SLOTS + 4, sizeof(Job));
  // Core 1, below audio and LEDs. Internal-RAM stack: it writes to the SD card.
  xTaskCreatePinnedToCore(taskWriter, "taskCamLog", 6144, nullptr, 1, nullptr, 1);
}

uint32_t lastScan() { return g_lastScan; }

void scanFinished(uint32_t scan) {
  Job job{JobKind::SaveScan, scan};
  if (g_queue) xQueueSend(g_queue, &job, 0);
}

static void queueFrame(uint32_t id, const uint8_t *frame, uint16_t w, uint16_t h) {
  if (!g_queue || !frame) return;
  size_t size = (size_t)w * h;
  for (int i = 0; i < SLOTS; i++) {
    Slot &s = g_slots[i];
    bool expected = false;
    if (!s.busy.compare_exchange_strong(expected, true)) continue;
    if (s.size < size) {
      heap_caps_free(s.buf);
      s.buf = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      s.size = s.buf ? size : 0;
      if (!s.buf) {
        s.busy = false;
        return;
      }
    }
    memcpy(s.buf, frame, size);
    s.w = w;
    s.h = h;
    s.id = id;
    Job job{JobKind::Encode, (uint32_t)i};
    if (xQueueSend(g_queue, &job, 0) != pdTRUE) s.busy = false;
    return;
  }
}

uint32_t add(Entry &e, const uint8_t *frame) {
  if (schedule::timeKnown()) e.epoch = (uint32_t)time(nullptr);
  {
    std::lock_guard<std::mutex> guard(g_lock);
    e.id = g_nextId++;
    while (g_entries.size() >= MAX_ENTRIES) {
      if (g_entries.front().jpg) g_jpegBytes -= g_entries.front().jpg->size();
      g_entries.pop_front();
    }
    g_entries.push_back(Stored{e, nullptr});
  }
  queueFrame(e.id, frame, e.width, e.height);
  return e.id;
}

void complete(uint32_t id, uint32_t identifyUs, uint32_t decodeUs, const std::vector<Code> &codes) {
  std::lock_guard<std::mutex> guard(g_lock);
  for (auto &s : g_entries) {
    if (s.e.id != id) continue;
    s.e.identifyUs = identifyUs;
    s.e.decodeUs = decodeUs;
    s.e.codes = codes;
    s.e.done = true;
  }
}

void markPlayed(uint32_t id) {
  std::lock_guard<std::mutex> guard(g_lock);
  for (auto &s : g_entries)
    if (s.e.id == id) s.e.played = true;
}

static const char *sourceName(Source s) {
  switch (s) {
  case Source::Tap: return "tap";
  case Source::Serial: return "serial";
  case Source::Web: return "web";
  case Source::WebTest: return "test";
  case Source::Picture: return "picture";
  }
  return "?";
}

uint32_t toJson(JsonObject out, uint32_t since) {
  std::lock_guard<std::mutex> guard(g_lock);
  out["uptimeMs"] = millis();
  out["oldest"] = g_entries.empty() ? 0 : g_entries.front().e.id;
  JsonArray list = out.createNestedArray("entries");
  for (auto it = g_entries.rbegin(); it != g_entries.rend(); ++it) {
    const Entry &e = it->e;
    if (e.id <= since) break;
    JsonObject o = list.createNestedObject();
    o["id"] = e.id;
    o["scan"] = e.scan;
    o["frame"] = e.frame;
    o["source"] = sourceName(e.source);
    o["ms"] = e.ms;
    if (e.epoch) o["epoch"] = e.epoch;
    o["scanMs"] = e.ms - e.scanStartMs;
    o["w"] = e.width;
    o["h"] = e.height;
    JsonArray a = o.createNestedArray("area");
    a.add(e.area.x);
    a.add(e.area.y);
    a.add(e.area.w);
    a.add(e.area.h);
    o["grab"] = e.grabUs / 100 / 10.0; // ms with one decimal
    o["copy"] = e.copyUs / 100 / 10.0;
    o["identify"] = e.identifyUs / 100 / 10.0;
    o["decode"] = e.decodeUs / 100 / 10.0;
    o["brightness"] = e.brightness;
    o["played"] = e.played;
    o["done"] = e.done;
    if (e.earlier) o["earlier"] = true; // before the last restart: `ms` is from that run
    o["picture"] = it->jpg || it->onCard;
    JsonArray codes = o.createNestedArray("codes");
    for (const Code &c : e.codes) {
      JsonObject co = codes.createNestedObject();
      co["text"] = c.text;
      co["ok"] = c.ok;
      JsonArray pts = co.createNestedArray("corners");
      for (int16_t v : c.corners) pts.add(v);
    }
  }
  return g_entries.empty() ? 0 : g_entries.back().e.id;
}

Bytes jpeg(uint32_t id) {
  std::lock_guard<std::mutex> guard(g_lock);
  for (auto &s : g_entries)
    if (s.e.id == id) return s.jpg;
  return nullptr;
}

String cardPicture(uint32_t id) {
  std::lock_guard<std::mutex> guard(g_lock);
  for (auto &s : g_entries)
    if (s.e.id == id && s.onCard) return cardPath(id, ".jpg");
  return "";
}

static void entryToCard(const Entry &e, JsonObject o) {
  o["scan"] = e.scan;
  o["frame"] = e.frame;
  o["source"] = (int)e.source;
  o["ms"] = e.ms;
  o["epoch"] = e.epoch;
  o["start"] = e.scanStartMs;
  o["w"] = e.width;
  o["h"] = e.height;
  JsonArray a = o.createNestedArray("area");
  for (uint16_t v : {e.area.x, e.area.y, e.area.w, e.area.h}) a.add(v);
  JsonArray t = o.createNestedArray("us");
  for (uint32_t v : {e.grabUs, e.copyUs, e.identifyUs, e.decodeUs}) t.add(v);
  o["brightness"] = e.brightness;
  o["played"] = e.played;
  JsonArray codes = o.createNestedArray("codes");
  for (const Code &c : e.codes) {
    JsonObject co = codes.createNestedObject();
    co["text"] = c.text;
    co["ok"] = c.ok;
    JsonArray pts = co.createNestedArray("corners");
    for (int16_t v : c.corners) pts.add(v);
  }
}

static bool entryFromCard(JsonObjectConst o, Entry &e) {
  JsonArrayConst a = o["area"], t = o["us"];
  if (a.size() != 4 || t.size() != 4) return false;
  e.scan = o["scan"];
  e.frame = o["frame"];
  e.source = (Source)constrain(o["source"].as<int>(), 0, (int)Source::Picture);
  e.ms = o["ms"];
  e.epoch = o["epoch"];
  e.scanStartMs = o["start"];
  e.width = o["w"];
  e.height = o["h"];
  e.area = Rect{a[0], a[1], a[2], a[3]};
  e.grabUs = t[0];
  e.copyUs = t[1];
  e.identifyUs = t[2];
  e.decodeUs = t[3];
  e.brightness = o["brightness"];
  e.played = o["played"];
  e.done = true;
  for (JsonObjectConst co : o["codes"].as<JsonArrayConst>()) {
    Code c;
    c.text = co["text"].as<String>();
    c.ok = co["ok"];
    JsonArrayConst pts = co["corners"];
    for (int i = 0; i < 8 && i < (int)pts.size(); i++) c.corners[i] = pts[i];
    e.codes.push_back(c);
  }
  return true;
}

} // namespace scan_log
