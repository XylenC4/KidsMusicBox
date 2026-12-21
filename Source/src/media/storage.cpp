#include "storage.h"
#include "sd_mmc_utils.h"
#include <LittleFS.h>
#include <SD_MMC.h>
#include <atomic>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <map>
#include <string>
#include <mutex>
#include <set>
#include <stdio.h>
#include <sys/stat.h>

namespace storage {

static bool g_useSd = false;
static std::atomic<bool> g_lent{false};
static std::mutex g_useLock;
static int g_users = 0;
static const char *SD_MOUNT = "/sdcard";
// The cache lives in PSRAM: internal RAM is the scarce kind on this box.
template <class T> struct PsramAlloc {
  using value_type = T;
  PsramAlloc() = default;
  template <class U> PsramAlloc(const PsramAlloc<U> &) {}
  T *allocate(size_t n) {
    void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(n * sizeof(T));
    return static_cast<T *>(p);
  }
  void deallocate(T *p, size_t) { heap_caps_free(p); }
  template <class U> bool operator==(const PsramAlloc<U> &) const { return true; }
  template <class U> bool operator!=(const PsramAlloc<U> &) const { return false; }
};
using PsString = std::basic_string<char, std::char_traits<char>, PsramAlloc<char>>;
static std::map<PsString, PsString, std::less<PsString>, PsramAlloc<std::pair<const PsString, PsString>>> g_settingCache;
static std::mutex g_settingLock;

static const char *FOLDER_CONFIG_DIR = "/folders";

bool begin() {
  bool flashOk = LittleFS.begin(true, "/config", 8, "config");
  if (!flashOk) Serial.println("[ERROR] Failed to mount the config flash partition");

  g_useSd = sd_mmc_utils::begin();
  if (g_useSd) Serial.printf("[INFO] Music on SD card (%u of %u MB used)\n", (unsigned)(usedBytes() >> 20), (unsigned)(totalBytes() >> 20));
  else Serial.println("[INFO] No SD card: no music available");
  return g_useSd && flashOk;
}

fs::FS &media() { return SD_MMC; }
fs::FS &config() { return LittleFS; }
bool hasCard() { return g_useSd && !g_lent; }

bool lentToComputer() { return g_lent; }

void lend() {
  std::lock_guard<std::mutex> guard(g_useLock);
  g_lent = true;
}

int cardUsers() {
  std::lock_guard<std::mutex> guard(g_useLock);
  return g_users;
}

bool acquire() {
  std::lock_guard<std::mutex> guard(g_useLock);
  if (!g_useSd || g_lent) return false;
  g_users++;
  return true;
}

void release() {
  std::lock_guard<std::mutex> guard(g_useLock);
  if (g_users > 0) g_users--;
}

void takeBack() {
  SD_MMC.end();
  g_useSd = sd_mmc_utils::begin();
  Serial.printf("[USB] SD card back on the box (%s)\n", g_useSd ? "mounted" : "NOT mounted");
  std::lock_guard<std::mutex> guard(g_useLock);
  g_lent = false;
}

const char *name() { return g_lent ? "computer" : g_useSd ? "SD" : "none"; }

uint64_t totalBytes() { return hasCard() ? SD_MMC.totalBytes() : 0; }
uint64_t usedBytes() { return hasCard() ? SD_MMC.usedBytes() : 0; }

String folderConfigPath(const String &folder, const char *file) {
  String f = folder;
  while (f.endsWith("/")) f.remove(f.length() - 1);
  return String(FOLDER_CONFIG_DIR) + f + "/" + file;
}

bool isAudio(const String &name) {
  String n = name;
  n.toLowerCase();
  if (n.startsWith(".")) return false;
  for (const char *ext : {".mp3", ".m4a", ".aac", ".ogg", ".oga", ".opus", ".flac", ".wav"})
    if (n.endsWith(ext)) return true;
  return false;
}

void list(const char *dirname, uint8_t levels) {
  File root = media().open(dirname);
  if (!root || !root.isDirectory()) {
    Serial.printf("[ERROR] Not a directory: %s\n", dirname);
    return;
  }
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    if (f.isDirectory()) {
      Serial.printf("DIR  %s\n", f.path());
      if (levels) list(f.path(), levels - 1);
    } else {
      Serial.printf("FILE %s  %u\n", f.path(), (unsigned)f.size());
    }
  }
}

bool validPath(const String &path) {
  if (path.length() < 1 || path.length() > 250 || path[0] != '/') return false;
  if (path.indexOf("..") >= 0 || path.indexOf("//") >= 0) return false;
  if (path == "/.config" || path.startsWith("/.config/")) return false;
  return true;
}

static bool removeTreeOn(fs::FS &fs, const String &path) {
  File f = fs.open(path);
  if (!f) return false;
  if (!f.isDirectory()) {
    f.close();
    return fs.remove(path);
  }

  std::vector<String> children;
  for (File c = f.openNextFile(); c; c = f.openNextFile()) children.emplace_back(c.path());
  f.close();
  bool ok = true;
  for (const String &child : children) ok = removeTreeOn(fs, child) && ok;
  return fs.rmdir(path) && ok;
}

bool removeTree(const String &path) {
  bool ok = removeTreeOn(media(), path);
  String settingsDir = folderConfigPath(path, "");
  settingsDir.remove(settingsDir.length() - 1);
  if (config().exists(settingsDir)) removeTreeOn(config(), settingsDir);
  std::lock_guard<std::mutex> guard(g_settingLock);
  g_settingCache.clear();
  return ok;
}

// Small per-folder setting files are kept in RAM after the first read, so listing 100 folders
// doesn't read flash 100 times. Writes go through writeSetting(), which updates the cache.

static bool readSetting(const String &path, String &out) {
  {
    std::lock_guard<std::mutex> guard(g_settingLock);
    auto it = g_settingCache.find(PsString(path.c_str()));
    if (it != g_settingCache.end()) {
      out = it->second.c_str();
      return out.length() > 0;
    }
  }
  String value;
  if (File f = config().open(path, "r")) {
    value = f.readString();
    f.close();
  }
  std::lock_guard<std::mutex> guard(g_settingLock);
  g_settingCache[PsString(path.c_str())] = PsString(value.c_str()); // "" also caches "no such file"
  out = value;
  return value.length() > 0;
}

static bool writeSetting(const String &path, const String &value) {
  bool ok;
  if (value.isEmpty()) {
    ok = !config().exists(path) || config().remove(path);
  } else {
    File f = config().open(path, "w", true);
    ok = f && f.print(value) == value.length();
    if (f) f.close();
  }
  std::lock_guard<std::mutex> guard(g_settingLock);
  if (ok) g_settingCache[PsString(path.c_str())] = PsString(value.c_str());
  else g_settingCache.erase(PsString(path.c_str()));
  return ok;
}

static const char *PLAY_COUNT_FILE = ".playcount";
static constexpr int DEFAULT_PLAY_COUNT = 1;

int folderPlayCount(const String &folder) {
  String v;
  if (!readSetting(folderConfigPath(folder, PLAY_COUNT_FILE), v)) return DEFAULT_PLAY_COUNT;
  return constrain((int)v.toInt(), 0, 99);
}

bool setFolderPlayCount(const String &folder, int count) {
  return writeSetting(folderConfigPath(folder, PLAY_COUNT_FILE), String(constrain(count, 0, 99)) + "\n");
}

// Reads the directory once with readdir() (the type comes with each entry), instead of opening
// every entry like File::openNextFile() does: about 15 ms less per folder on the SD card.
static const char *NAME_FILE = ".name";
static constexpr size_t MAX_NAME = 60;

String folderName(const String &folder) {
  String name;
  readSetting(folderConfigPath(folder, NAME_FILE), name);
  name.trim();
  return name;
}

bool setFolderName(const String &folder, const String &name) {
  String n = name;
  n.trim();
  if (n.length() > MAX_NAME) n = n.substring(0, MAX_NAME);
  return writeSetting(folderConfigPath(folder, NAME_FILE), n);
}

static const char *AUDIOBOOK_FILE = ".audiobook";
static const char *BOOKMARK_FILE = ".bookmark";

bool folderAudiobook(const String &folder) {
  String v;
  return readSetting(folderConfigPath(folder, AUDIOBOOK_FILE), v) && v.toInt() == 1;
}

bool setFolderAudiobook(const String &folder, bool on) {
  if (!on) saveBookmark(folder, "", 0);
  return writeSetting(folderConfigPath(folder, AUDIOBOOK_FILE), on ? "1\n" : "");
}

// Two lines: file name, seconds. Small enough to live inline in LittleFS metadata, so the
// save every 15 s is a short program and only now and then a block erase.
bool readBookmark(const String &folder, String &track, uint32_t &seconds) {
  String v;
  if (!readSetting(folderConfigPath(folder, BOOKMARK_FILE), v)) return false;
  int nl = v.indexOf('\n');
  if (nl <= 0) return false;
  track = v.substring(0, nl);
  seconds = (uint32_t)v.substring(nl + 1).toInt();
  return true;
}

bool saveBookmark(const String &folder, const String &track, uint32_t seconds) {
  return writeSetting(folderConfigPath(folder, BOOKMARK_FILE), track.isEmpty() ? String() : track + "\n" + String(seconds) + "\n");
}

static void bookJson(const String &folder, JsonObject e) {
  if (!folderAudiobook(folder)) return;
  e["audiobook"] = true;
  String track;
  uint32_t sec = 0;
  if (readBookmark(folder, track, sec)) {
    JsonObject b = e["bookmark"].to<JsonObject>();
    b["track"] = track;
    b["position"] = sec;
  }
}

void listJson(const String &path, JsonObject out) {
  out["path"] = path;
  out["playCount"] = folderPlayCount(path);
  out["label"] = folderName(path);
  if (path != "/") bookJson(path, out);
  out["storage"] = name();
  out["card"] = hasCard();
  if (g_lent) out["computer"] = true;
  out["total"] = totalBytes();
  out["used"] = usedBytes();
  JsonArray entries = out.createNestedArray("entries");

  String base = String(SD_MOUNT) + (path == "/" ? "" : path);
  DIR *dir = hasCard() ? opendir(base.c_str()) : nullptr;
  if (!dir) {
    out["error"] = "not a directory";
    return;
  }

  // Folders that have settings in flash: one directory read instead of a lookup per folder.
  std::set<String> configured;
  String cfg = String("/config") + folderConfigPath(path, "");
  cfg.remove(cfg.length() - 1);
  if (DIR *c = opendir(cfg.c_str())) {
    while (dirent *d = readdir(c)) configured.insert(d->d_name);
    closedir(c);
  }

  struct stat st;
  while (dirent *d = readdir(dir)) {
    String name = d->d_name;
    if (name.startsWith(".") || name == "System Volume Information") continue; // OS junk
    bool isDir = d->d_type == DT_DIR;
    String full = base + "/" + name;
    JsonObject e = entries.add<JsonObject>();
    e["name"] = name;
    e["dir"] = isDir;
    if (!isDir) {
      e["size"] = stat(full.c_str(), &st) == 0 ? (uint32_t)st.st_size : 0;
      continue;
    }
    e["size"] = 0;
    // A stream folder holds stream.url; reading it directly is one lookup, and fails fast otherwise.
    if (FILE *u = fopen((full + "/stream.url").c_str(), "r")) {
      char line[300] = "";
      fgets(line, sizeof(line), u);
      fclose(u);
      String url = line;
      url.trim();
      e["stream"] = url;
    } else {
      e["playCount"] = DEFAULT_PLAY_COUNT;
    }
    // Only folders with settings in flash need their play count and name read.
    if (configured.count(name)) {
      String sub = (path == "/" ? "" : path) + "/" + name;
      if (!e["stream"].is<const char *>()) e["playCount"] = folderPlayCount(sub);
      String label = folderName(sub);
      if (label.length()) e["label"] = label;
      if (!e["stream"].is<const char *>()) bookJson(sub, e);
    }
  }
  closedir(dir);
}

} // namespace storage
