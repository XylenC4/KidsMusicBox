#include "AsyncWebServer.h"
#include "globals/globals.h"
#include <AsyncJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <mutex>
#include <time.h>
#include "web_assets.h"

namespace webserver {

static AsyncWebServer server(80);

using Req = AsyncWebServerRequest;

static constexpr uint32_t LOGIN_LOCK_MS = 1500;
static constexpr size_t MIN_FREE_AFTER_UPLOAD = 32 * 1024;
static constexpr size_t JSON_BODY_SIZE = 8192;

// ---- login -----------------------------------------------------------------------------

static String g_token;
static uint32_t g_lockUntil = 0;

static String newToken() {
  char t[33];
  for (int i = 0; i < 16; i++) sprintf(t + 2 * i, "%02x", (uint8_t)esp_random());
  return String(t);
}

static bool authed(Req *r) {
  const AsyncWebHeader *cookie = r->getHeader("Cookie");
  bool ok = cookie && cookie->value().indexOf("mbt=" + g_token) >= 0;
  if (ok) power::touch(); // an open page keeps the box awake
  return ok;
}

static void sendError(Req *r, int code, const char *message) {
  String json = String("{\"error\":\"") + message + "\"}";
  r->send(code, "application/json", json);
}

static void sendOk(Req *r) { r->send(200, "application/json", "{\"ok\":true}"); }

static void sendDoc(Req *r, DynamicJsonDocument &doc) {
  String json;
  serializeJson(doc, json);
  r->send(200, "application/json", json);
}

using Handler = std::function<void(Req *)>;
using BodyHandler = std::function<void(Req *, JsonObject)>;

static void get(const char *path, Handler f) {
  server.on(path, HTTP_GET, [f](Req *r) {
    if (!authed(r)) return sendError(r, 401, "login required");
    f(r);
  });
}

static void postJson(const char *path, BodyHandler f, bool needsLogin = true) {
  auto *h = new AsyncCallbackJsonWebHandler(
      path,
      [f, needsLogin](Req *r, JsonVariant &json) {
        if (needsLogin && !authed(r)) return sendError(r, 401, "login required");
        f(r, json.as<JsonObject>());
      });
  h->setMaxContentLength(JSON_BODY_SIZE);
  server.addHandler(h);
}

// ---- status and player -----------------------------------------------------------------

static void fillTime(JsonObject out) {
  out["known"] = schedule::timeKnown();
  if (schedule::timeKnown()) {
    time_t t = time(nullptr);
    tm now;
    localtime_r(&t, &now);
    char text[24];
    strftime(text, sizeof(text), "%a %H:%M", &now);
    out["local"] = text;
  }
}

static void handleStatus(Req *r) {
  DynamicJsonDocument doc(2048);
  auto a = audio_utils::status();
  JsonObject p = doc.createNestedObject("player");
  p["running"] = a.running;
  p["paused"] = a.paused;
  p["stream"] = a.stream;
  p["folder"] = a.folder;
  { // the folder's display name, read from flash only when the folder changes
    static String lastFolder, lastName;
    static uint32_t readAt = 0;
    if (a.folder != lastFolder || millis() - readAt > 10000) {
      lastFolder = a.folder;
      lastName = a.folder.length() ? storage::folderName(a.folder) : "";
      readAt = millis();
    }
    if (lastName.length()) p["folderName"] = lastName;
  }
  p["track"] = a.track;
  p["title"] = a.title;
  p["position"] = a.position;
  p["duration"] = a.duration;
  p["tracks"] = a.tracks;
  usb_drive::statusJson(doc["usb"].to<JsonObject>());

  JsonObject v = doc.createNestedObject("volume");
  v["value"] = settings::manager.audio.volume;
  v["min"] = settings::manager.audio.minVolume;
  v["max"] = settings::manager.audio.maxVolume;
  v["effective"] = a.volume;
  v["cap"] = schedule::volumeCap();
  doc["lightCap"] = schedule::lightCap();

  auto b = charger::status();
  JsonObject bat = doc.createNestedObject("battery");
  bat["present"] = b.present;
  bat["level"] = b.level;
  bat["charging"] = b.charging;
  bat["full"] = b.full;
  bat["lightLoad"] = b.lightLoad;
  bat["boostAlwaysOn"] = b.boostAlwaysOn;
  bat["powerOnLoad"] = b.powerOnLoad;
  bat["lowBatteryOff"] = b.lowBatteryOff;
  bat["chargerEnabled"] = b.chargerEnabled;
  bat["lightLoadOffSec"] = b.lightLoadOffSec;

  wifi_utils::statusJson(doc.createNestedObject("wifi"));
  fillTime(doc.createNestedObject("time"));
  doc["schedule"] = schedule::describe();
  doc["testMode"] = acceleration::testMode();
  JsonObject pw = doc.createNestedObject("power");
  pw["sleepIn"] = power::secondsUntilSleep();
  pw["wokeBy"] = power::wakeReason();
  doc["heap"] = ESP.getFreeHeap();
  doc["uptime"] = millis() / 1000;
  doc["version"] = FW_VERSION;
  sendDoc(r, doc);
}

static void handlePlayer(Req *r, JsonObject body) {
  String cmd = body["cmd"].as<String>();
  if (cmd == "play") {
    String folder = body["folder"].as<String>();
    if (!storage::validPath(folder)) return sendError(r, 400, "bad folder");
    audio_utils::playFromWeb(folder.c_str(), body["track"] | "");
  } else if (cmd == "pause") {
    audio_utils::togglePause();
  } else if (cmd == "next") {
    audio_utils::next();
  } else if (cmd == "prev") {
    audio_utils::previous();
  } else if (cmd == "stop") {
    audio_utils::stop();
  } else if (cmd == "seek") {
    audio_utils::seek(body["position"].as<uint32_t>());
  } else {
    return sendError(r, 400, "unknown command");
  }
  sendOk(r);
}

// ---- analysis -------------------------------------------------------------------------

static void heapJson(JsonObject o, uint32_t caps) {
  o["total"] = heap_caps_get_total_size(caps);
  o["free"] = heap_caps_get_free_size(caps);
  o["minFree"] = heap_caps_get_minimum_free_size(caps);
  o["largest"] = heap_caps_get_largest_free_block(caps);
}

static const char *resetReason() {
  switch (esp_reset_reason()) {
  case ESP_RST_POWERON: return "power on";
  case ESP_RST_SW: return "software restart";
  case ESP_RST_PANIC: return "crash";
  case ESP_RST_INT_WDT:
  case ESP_RST_TASK_WDT:
  case ESP_RST_WDT: return "watchdog";
  case ESP_RST_DEEPSLEEP: return "deep sleep";
  case ESP_RST_BROWNOUT: return "brownout";
  case ESP_RST_USB: return "USB";
  default: return "other";
  }
}

static void handleAnalyse(Req *r) {
  DynamicJsonDocument doc(8192);
  heapJson(doc.createNestedObject("ram"), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  heapJson(doc.createNestedObject("psram"), MALLOC_CAP_SPIRAM);
  doc["uptime"] = millis() / 1000;
  doc["version"] = FW_VERSION;
  doc["reset"] = strlen(power::restartNote()) ? power::restartNote() : resetReason();
  doc["lowMemoryRestarts"] = power::lowMemoryRestarts();
  doc["woke"] = power::wakeReason();
  doc["cpuMhz"] = ESP.getCpuFreqMHz();
  doc["sketch"] = ESP.getSketchSize();
  doc["sketchSpace"] = ESP.getFreeSketchSpace() + ESP.getSketchSize();
  doc["built"] = __DATE__ " " __TIME__;
  audio_utils::underrunJson(doc.createNestedObject("underruns"));
  doc["cameraAwake"] = camera_utils::awake();
  doc["cameraWakeMs"] = camera_utils::lastWakeMs();

  UBaseType_t count = uxTaskGetNumberOfTasks() + 4;
  TaskStatus_t *tasks = (TaskStatus_t *)heap_caps_malloc(count * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM);
  if (tasks) {
    uint32_t totalRun = 0;
    count = uxTaskGetSystemState(tasks, count, &totalRun);
    doc["runTotal"] = totalRun;
    static const char *STATES[] = {"running", "ready", "blocked", "suspended", "deleted", "invalid"};
    JsonArray list = doc.createNestedArray("tasks");
    for (UBaseType_t i = 0; i < count; i++) {
      TaskStatus_t &t = tasks[i];
      JsonObject o = list.createNestedObject();
      o["name"] = t.pcTaskName;
      o["state"] = STATES[min((int)t.eCurrentState, 5)];
      o["prio"] = t.uxCurrentPriority;
      o["core"] = t.xCoreID > 1 ? -1 : (int)t.xCoreID;
      o["stackFree"] = t.usStackHighWaterMark; // bytes on ESP-IDF
      o["psram"] = esp_ptr_external_ram(pxTaskGetStackStart(t.xHandle));
      o["run"] = t.ulRunTimeCounter;
    }
    heap_caps_free(tasks);
  }
  sendDoc(r, doc);
}

// ---- files -----------------------------------------------------------------------------

static bool validName(const String &name) {
  if (name.isEmpty() || name.length() > 200 || name[0] == '.') return false; // FAT allows 255
  return name.indexOf('/') < 0 && name.indexOf('\\') < 0 && name.indexOf("..") < 0;
}

static bool insideCurrentPlayback(const String &path) {
  auto a = audio_utils::status();
  return a.folder.length() && (a.folder == path || a.folder.startsWith(path + "/") || path.startsWith(a.folder + "/"));
}

static File g_upload;
static String g_uploadError, g_uploadPath, g_uploadTemp;
static int g_uploadCode = 200;
// The upload holds the card (storage::acquire) from opening the file until it is closed, so a
// computer on USB only gets the card between uploads.
static bool g_uploadHolds = false;
static uint32_t g_uploadChunkAt = 0;
static std::recursive_mutex g_uploadLock;
static constexpr uint32_t STALE_UPLOAD_MS = 15000;

static void uploadRelease() {
  if (g_uploadHolds) storage::release();
  g_uploadHolds = false;
}

static void uploadFail(int code, const String &message) {
  std::lock_guard<std::recursive_mutex> guard(g_uploadLock);
  g_uploadCode = code;
  g_uploadError = message;
  if (g_upload) g_upload.close();
  if (g_uploadTemp.length() && g_uploadHolds) storage::media().remove(g_uploadTemp);
  g_uploadTemp = "";
  uploadRelease();
}

void dropStaleUpload() {
  std::lock_guard<std::recursive_mutex> guard(g_uploadLock);
  if (g_uploadHolds && millis() - g_uploadChunkAt > STALE_UPLOAD_MS) {
    Serial.println("[FILES] Upload stalled, dropping it");
    uploadFail(408, "upload stalled");
  }
}

static void handleUploadChunk(Req *r, const String &filename, size_t index, uint8_t *data, size_t len, bool final) {
  std::lock_guard<std::recursive_mutex> guard(g_uploadLock);
  g_uploadChunkAt = millis();
  if (index == 0) {
    if (g_uploadHolds) uploadFail(409, "replaced by a new upload"); // the last one never finished
    g_uploadCode = 200;
    g_uploadError = "";
    g_uploadTemp = "";
    if (!authed(r)) return uploadFail(401, "login required");

    String dir = r->hasParam("dir") ? r->getParam("dir")->value() : "/";
    String lower = filename;
    lower.toLowerCase();
    if (!storage::validPath(dir) || !validName(filename)) return uploadFail(400, "bad file name");
    if (!storage::hasCard()) return uploadFail(503, storage::lentToComputer() ? "the SD card is with the computer (USB)" : "no SD card");
    if (!storage::isAudio(filename)) return uploadFail(415, "only audio files (MP3, M4A, AAC, OGG, OPUS, FLAC, WAV)");
    if (r->contentLength() + MIN_FREE_AFTER_UPLOAD > storage::freeBytes()) return uploadFail(507, "not enough free space");

    g_uploadPath = (dir == "/" ? "" : dir) + "/" + filename;
    g_uploadTemp = (dir == "/" ? "" : dir) + "/.upload.part";
    if (!storage::acquire()) return uploadFail(503, "the SD card is with the computer (USB)");
    g_uploadHolds = true;
    g_upload = storage::media().open(g_uploadTemp, "w");
    if (!g_upload) return uploadFail(500, "cannot create file");
  }
  if (g_uploadCode != 200) return;

  if (len && g_upload.write(data, len) != len) return uploadFail(507, "storage full");

  if (final) {
    g_upload.close();
    storage::media().remove(g_uploadPath);
    if (!storage::media().rename(g_uploadTemp, g_uploadPath)) return uploadFail(500, "cannot finish file");
    g_uploadTemp = "";
    uploadRelease();
    Serial.printf("[FILES] Uploaded %s\n", g_uploadPath.c_str());
  }
}

// ---- firmware update over Wi-Fi ---------------------------------------------------------

static String g_otaError;
static int g_otaCode = 200;

static void otaFail(int code, const String &message) {
  g_otaCode = code;
  g_otaError = message;
  if (Update.isRunning()) Update.abort();
  Serial.printf("[OTA] Failed: %s\n", message.c_str());
}

static void handleOtaChunk(Req *r, const String &filename, size_t index, uint8_t *data, size_t len, bool final) {
  if (index == 0) {
    g_otaCode = 200;
    g_otaError = "";
    if (!authed(r)) return otaFail(401, "login required");
    if (!filename.endsWith(".bin")) return otaFail(415, "choose the firmware.bin file");
    if (len < 1 || data[0] != 0xE9) return otaFail(415, "this is not an ESP32 firmware file");
    audio_utils::stop(); // less going on while the flash is written
    Serial.printf("[OTA] Receiving %s (%u bytes)\n", filename.c_str(), (unsigned)r->contentLength());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) return otaFail(500, Update.errorString());
  }
  if (g_otaCode != 200) return;
  power::touch();
  if (len && Update.write(data, len) != len) return otaFail(500, Update.errorString());
  if (final) {
    if (!Update.end(true)) return otaFail(500, Update.errorString());
    Serial.printf("[OTA] Done, %u bytes. Restarting into the new firmware\n", (unsigned)(index + len));
  }
}

static void restartSoon() {
  static esp_timer_handle_t timer = nullptr;
  if (!timer) {
    esp_timer_create_args_t args = {};
    args.callback = [](void *) { esp_restart(); };
    args.name = "ota_restart";
    esp_timer_create(&args, &timer);
  }
  esp_timer_start_once(timer, 1500 * 1000); // lets the answer reach the browser first
}

static void registerOtaRoutes() {
  server.on(
      "/api/ota", HTTP_POST,
      [](Req *r) {
        if (g_otaCode != 200) return sendError(r, g_otaCode, g_otaError.c_str());
        if (!Update.isFinished()) return sendError(r, 400, "upload incomplete");
        sendOk(r);
        restartSoon();
      },
      handleOtaChunk);

  get("/api/ota", [](Req *r) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    esp_ota_get_state_partition(running, &state);
    DynamicJsonDocument doc(512);
    doc["version"] = FW_VERSION;
    doc["built"] = __DATE__ " " __TIME__;
    doc["running"] = running ? running->label : "?";
    doc["next"] = next ? next->label : "?";
    doc["slotSize"] = next ? next->size : 0;
    doc["pendingVerify"] = state == ESP_OTA_IMG_PENDING_VERIFY;
    sendDoc(r, doc);
  });
}

static void registerFileRoutes() {
  get("/api/fs/list", [](Req *r) {
    String path = r->hasParam("path") ? r->getParam("path")->value() : "/";
    if (!storage::validPath(path)) return sendError(r, 400, "bad path");
    DynamicJsonDocument doc(8192);
    storage::listJson(path, doc.to<JsonObject>());
    sendDoc(r, doc);
  });

  postJson("/api/fs/mkdir", [](Req *r, JsonObject b) {
    String path = b["path"].as<String>();
    if (!storage::validPath(path) || path == "/") return sendError(r, 400, "bad folder name");
    storage::CardUse use;
    if (!use.ok) return sendError(r, 503, "the SD card is not available");
    if (storage::media().exists(path)) return sendError(r, 409, "already exists");
    if (!storage::media().mkdir(path)) return sendError(r, 500, "could not create folder");
    sendOk(r);
  });

  postJson("/api/fs/delete", [](Req *r, JsonObject b) {
    String path = b["path"].as<String>();
    if (!storage::validPath(path) || path == "/") return sendError(r, 400, "bad path");
    if (insideCurrentPlayback(path)) return sendError(r, 409, "music is playing from here");
    storage::CardUse use;
    if (!use.ok) return sendError(r, 503, "the SD card is not available");
    if (!storage::removeTree(path)) return sendError(r, 500, "could not delete");
    sendOk(r);
  });

  postJson("/api/fs/folder", [](Req *r, JsonObject b) {
    String path = b["path"].as<String>();
    if (!storage::validPath(path) || path == "/" || !storage::media().exists(path)) return sendError(r, 400, "bad folder");
    if (b["playCount"].is<int>() && !storage::setFolderPlayCount(path, b["playCount"].as<int>())) return sendError(r, 500, "could not save");
    if (b["name"].is<const char *>() && !storage::setFolderName(path, b["name"].as<String>())) return sendError(r, 500, "could not save the name");
    if (b["audiobook"].is<bool>() && !storage::setFolderAudiobook(path, b["audiobook"].as<bool>())) return sendError(r, 500, "could not save the mode");
    if (b["startOver"] == true) { // forget where the audio book stopped
      if (audio_utils::status().folder == path) return sendError(r, 409, "this book is playing, stop it first");
      if (!storage::saveBookmark(path, "", 0)) return sendError(r, 500, "could not save");
    }
    sendOk(r);
  });

  // ESPAsyncWebServer 3.12 also matches sub-paths, so the longer route must come first.
  postJson("/api/lights/preview", [](Req *r, JsonObject b) {
    led::Scheme s;
    if (!led::fromJson(b["scheme"].as<JsonObjectConst>(), s)) return sendError(r, 400, "unknown effect");
    led::preview(s, 20000);
    sendOk(r);
  });

  get("/api/lights", [](Req *r) {
    String path = r->hasParam("path") ? r->getParam("path")->value() : "";
    if (!storage::validPath(path) || path == "/") return sendError(r, 400, "bad folder");
    led::Scheme s;
    bool custom = led::loadScheme(path, s);
    if (!custom) { // a starting point for the editor
      s.effect = "gradient";
      s.colors = {CRGB(0xff8800), CRGB(0xff0066)};
      s.brightness = 80;
    }
    DynamicJsonDocument doc(1024);
    doc["custom"] = custom;
    led::toJson(s, doc.createNestedObject("scheme"));
    sendDoc(r, doc);
  });

  postJson("/api/lights", [](Req *r, JsonObject b) {
    String path = b["path"].as<String>();
    if (!storage::validPath(path) || path == "/" || !storage::media().exists(path)) return sendError(r, 400, "bad folder");
    if (b["remove"] | false) {
      if (!led::removeScheme(path)) return sendError(r, 500, "could not remove");
    } else {
      led::Scheme s;
      if (!led::fromJson(b["scheme"].as<JsonObjectConst>(), s)) return sendError(r, 400, "unknown effect");
      if (!led::saveScheme(path, s)) return sendError(r, 500, "could not save");
    }
    if (audio_utils::status().folder == path) led::applyFolder(path, -1);
    sendOk(r);
  });

  postJson("/api/fs/stream", [](Req *r, JsonObject b) {
    String path = b["path"].as<String>();
    String url = b["url"].as<String>();
    url.trim();
    if (!storage::validPath(path) || path == "/") return sendError(r, 400, "bad folder name");
    if (!url.startsWith("http://") && !url.startsWith("https://")) return sendError(r, 400, "the address must start with http:// or https://");
    storage::CardUse use;
    if (!use.ok) return sendError(r, 503, "the SD card is not available");
    if (!storage::media().exists(path) && !storage::media().mkdir(path)) return sendError(r, 500, "could not create folder");
    File f = storage::media().open(path + "/stream.url", "w");
    if (!f) return sendError(r, 500, "could not save");
    f.println(url);
    f.close();
    sendOk(r);
  });

  server.on(
      "/api/fs/upload", HTTP_POST,
      [](Req *r) {
        if (g_uploadCode != 200) return sendError(r, g_uploadCode, g_uploadError.c_str());
        sendOk(r);
      },
      handleUploadChunk);
}

// ---- camera debugging -------------------------------------------------------------------

static void registerCameraRoutes() {
  // ESPAsyncWebServer matches sub-paths, so the longer routes come first.
  get("/api/camera/image", [](Req *r) {
    uint32_t id = r->hasParam("id") ? r->getParam("id")->value().toInt() : 0;
    auto jpg = scan_log::jpeg(id);
    if (!jpg) { // older pictures only live on the SD card
      String path = scan_log::cardPicture(id);
      if (path.isEmpty() || !storage::media().exists(path)) return sendError(r, 404, "no picture");
      AsyncWebServerResponse *res = r->beginResponse(storage::media(), path, "image/jpeg");
      res->addHeader("Cache-Control", "no-cache");
      return r->send(res);
    }
    // The log may drop the picture while it is sent; the shared copy keeps it alive until then.
    AsyncWebServerResponse *res = r->beginResponse("image/jpeg", jpg->size(), [jpg](uint8_t *buf, size_t max, size_t index) -> size_t {
      size_t n = std::min(max, jpg->size() - index);
      memcpy(buf, jpg->data() + index, n);
      return n;
    });
    res->addHeader("Cache-Control", "no-cache"); // ids start again at 1 on a new SD card
    r->send(res);
  });

  get("/api/camera/log", [](Req *r) {
    uint32_t since = r->hasParam("since") ? r->getParam("since")->value().toInt() : 0;
    DynamicJsonDocument doc(48 * 1024);
    JsonObject o = doc.to<JsonObject>();
    o["newest"] = scan_log::toJson(o, since);
    o["busy"] = camera_utils::busy();
    sendDoc(r, doc);
  });

  postJson("/api/camera/scan", [](Req *r, JsonObject b) {
    if (camera_utils::busy()) return sendError(r, 409, "the camera is busy");
    String mode = b["mode"] | "test";
    scan_log::Source source = mode == "picture" ? scan_log::Source::Picture : mode == "play" ? scan_log::Source::Web : scan_log::Source::WebTest;
    camera_utils::requestScan(source);
    sendOk(r);
  });
}

// ---- everything else -------------------------------------------------------------------

static void registerApi() {
  postJson(
      "/api/login",
      [](Req *r, JsonObject b) {
        if ((int32_t)(g_lockUntil - millis()) > 0) return sendError(r, 429, "wait a moment");
        if (!settings::manager.checkPassword(b["password"].as<String>())) {
          g_lockUntil = millis() + LOGIN_LOCK_MS;
          return sendError(r, 403, "wrong password");
        }
        AsyncWebServerResponse *res = r->beginResponse(200, "application/json", "{\"ok\":true}");
        res->addHeader("Set-Cookie", "mbt=" + g_token + "; Path=/; HttpOnly; SameSite=Lax");
        r->send(res);
      },
      false);

  server.on("/api/session", HTTP_GET, [](Req *r) { r->send(200, "application/json", String("{\"loggedIn\":") + (authed(r) ? "true" : "false") + "}"); });

  get("/api/status", handleStatus);
  get("/api/analyse", handleAnalyse);
  postJson("/api/player", handlePlayer);

  postJson("/api/volume", [](Req *r, JsonObject b) {
    settings::manager.setVolume(b["value"].as<int>());
    sendOk(r);
  });

  get("/api/usb", [](Req *r) {
    DynamicJsonDocument doc(512);
    usb_drive::statusJson(doc.to<JsonObject>());
    sendDoc(r, doc);
  });

  // {mode: "charge"|"drive"|"debug"} sets what the USB socket does (to or from debugging restarts);
  // {lend: true} hands the SD card to the connected computer (charge mode);
  // {giveBack: true[, force]} takes it back from the computer.
  postJson("/api/usb", [](Req *r, JsonObject b) {
    String why;
    if (b["giveBack"] == true) {
      if (!usb_drive::giveBackToBox(b["force"] == true, why)) return sendError(r, 409, why.c_str());
      return sendOk(r);
    }
    if (b["lend"] == true) {
      bool ok = b["force"] == true ? usb_drive::forceLendToComputer(why) : usb_drive::lendToComputerNow(why);
      if (!ok) return sendError(r, 409, why.c_str());
      return sendOk(r);
    }
    if (b["mode"].is<const char *>()) {
      String mode = b["mode"].as<String>(), old = settings::manager.usb.mode;
      if (!settings::UsbSettings::valid(mode)) return sendError(r, 400, "unknown mode");
      if (mode == old && b["force"] != true) return sendOk(r);
      bool restart = mode == "debug" || old == "debug";
      if (restart && usb_drive::withComputer() && b["force"] != true) return sendError(r, 409, "the computer has the SD card: eject it there first");
      usb_drive::setMode(mode);
      if (!settings::manager.save()) return sendError(r, 500, "could not save");
      Serial.printf("[USB] Mode changed to %s%s\n", mode.c_str(), restart ? ", restarting" : "");
      if (!restart) return sendOk(r);
      DynamicJsonDocument doc(64);
      doc["ok"] = true;
      doc["restarting"] = true;
      sendDoc(r, doc);
      restartSoon();
      return;
    }
    sendError(r, 400, "nothing to do");
  });

  get("/api/settings", [](Req *r) {
    DynamicJsonDocument doc(8192);
    settings::manager.toJson(doc.to<JsonObject>());
    sendDoc(r, doc);
  });

  postJson("/api/settings", [](Req *r, JsonObject b) {
    b.remove("passwordHash"); // only changed through /api/password
    b.remove("networks");     // only changed through /api/wifi/*
    b.remove("usb");          // only through /api/usb, which restarts
    settings::manager.applyJson(b);
    settings::manager.markDirty();
    if (b.containsKey("timezone")) schedule::applyTimezone();
    if (b.containsKey("battery")) charger::applySettings();
    sendOk(r);
  });

  postJson("/api/password", [](Req *r, JsonObject b) {
    String next = b["new"].as<String>();
    if (!settings::manager.checkPassword(b["old"].as<String>())) return sendError(r, 403, "wrong password");
    if (next.length() < 4) return sendError(r, 400, "at least 4 characters");
    settings::manager.setPassword(next);
    sendOk(r);
  });

  postJson("/api/sleep", [](Req *r, JsonObject) {
    power::requestSleep();
    sendOk(r);
  });

  postJson("/api/time", [](Req *r, JsonObject b) {
    schedule::setEpoch(b["epoch"].as<uint32_t>());
    sendOk(r);
  });

  get("/api/tap/log", [](Req *r) {
    uint32_t since = r->hasParam("since") ? r->getParam("since")->value().toInt() : 0;
    DynamicJsonDocument doc(8192);
    JsonArray events = doc.createNestedArray("events");
    doc["seq"] = acceleration::logJson(events, since);
    doc["test"] = acceleration::testMode();
    sendDoc(r, doc);
  });

  postJson("/api/tap/test", [](Req *r, JsonObject b) {
    acceleration::setTestMode(b["on"].as<bool>());
    sendOk(r);
  });

  get("/api/wifi/scan", [](Req *r) {
    DynamicJsonDocument doc(4096);
    wifi_utils::scanJson(doc.to<JsonObject>());
    sendDoc(r, doc);
  });

  postJson("/api/wifi/scan", [](Req *r, JsonObject) {
    wifi_utils::requestScan();
    sendOk(r);
  });

  postJson("/api/wifi/connect", [](Req *r, JsonObject b) {
    String ssid = b["ssid"].as<String>();
    if (ssid.isEmpty()) return sendError(r, 400, "pick a network");
    settings::manager.addNetwork(ssid, b["password"] | "");
    wifi_utils::connectFirstSaved();
    sendOk(r);
  });

  postJson("/api/wifi/forget", [](Req *r, JsonObject b) {
    settings::manager.removeNetwork(b["ssid"].as<String>());
    sendOk(r);
  });

  registerFileRoutes();
  registerOtaRoutes();
  registerCameraRoutes();
}

// The page files are compiled into the firmware (see extra_scripts/embed_webfiles.py).
static const WebAsset *findAsset(const String &path) {
  for (auto &a : WEB_ASSETS)
    if (path == a.path) return &a;
  return nullptr;
}

static void serveAsset(Req *r, const WebAsset &a) {
  AsyncWebServerResponse *res = r->beginResponse(200, a.type, a.data, a.size);
  res->addHeader("Content-Encoding", "gzip");
  res->addHeader("Cache-Control", "no-cache");
  r->send(res);
}

void begin() {
  g_token = newToken();
  registerApi();

  server.onNotFound([](Req *r) {
    // On the setup network, every foreign address leads to the setup page.
    if (wifi_utils::accessPointActive() && r->host() != wifi_utils::accessPointIp()) {
      r->redirect("http://" + wifi_utils::accessPointIp() + "/");
      return;
    }
    String path = r->url();
    if (path.endsWith("/")) path += "index.html";
    if (const WebAsset *a = findAsset(path)) return serveAsset(r, *a);
    if (r->url().startsWith("/api/")) return sendError(r, 404, "not found");
    if (wifi_utils::accessPointActive()) {
      r->redirect("http://" + wifi_utils::accessPointIp() + "/");
      return;
    }
    r->send(404, "text/plain", "404 Not Found");
  });

  server.begin();
}

} // namespace webserver
