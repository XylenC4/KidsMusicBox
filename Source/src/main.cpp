#include "Arduino.h"
#include "globals/globals.h"
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <esp_ota_ops.h>
#include <esp_rom_crc.h>
#include <mbedtls/platform.h>

// After an update over Wi-Fi the new firmware is on probation: it only counts as good once it has
// run for a minute. If it crashes before that, the bootloader goes back to the previous firmware.
extern "C" bool verifyRollbackLater() { return true; }
static constexpr uint32_t CONFIRM_FIRMWARE_MS = 60000;

static void confirmFirmwareWhenStable() {
  static bool done = false;
  if (done || millis() < CONFIRM_FIRMWARE_MS) return;
  done = true;
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.println("[OTA] New firmware confirmed");
  }
}

// HTTPS needs far more contiguous memory than internal RAM has left once Wi-Fi, the
// camera and the audio task are running, so TLS buffers go to PSRAM instead.
static void *tlsCalloc(size_t count, size_t size) {
  void *p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static uint32_t internalFree() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

// Serial test commands; typing anything unknown prints the list.
static void handleCommand(String line) {
  line.trim();
  if (line.startsWith("play ")) {
    audio_utils::playFolder(line.substring(5).c_str());
  } else if (line == "stop") {
    audio_utils::stop();
  } else if (line.startsWith("sum ")) { // sum <path>: checksum and read speed of a music file
    String path = line.substring(4);
    File f = storage::media().open(path, "r");
    if (!f) {
      Serial.printf("[SUM] Cannot open %s\n", path.c_str());
      return;
    }
    const size_t size = 8192;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM); // only while it runs
    if (!buf) return;
    uint32_t crc = 0, total = 0, t0 = millis();
    for (size_t n; (n = f.read(buf, size)) > 0; total += n) crc = esp_rom_crc32_le(crc, buf, n);
    f.close();
    heap_caps_free(buf);
    uint32_t ms = max<uint32_t>(1, millis() - t0);
    Serial.printf("[SUM] %s crc=%08lx bytes=%lu %lu ms %lu KB/s\n", path.c_str(), (unsigned long)crc, (unsigned long)total, (unsigned long)ms, (unsigned long)(total / ms));
  } else if (line == "status") {
    audio_utils::printStatus();
    Serial.printf("[STATUS] heap=%u psram=%u\n", ESP.getFreeHeap(), ESP.getFreePsram());
  } else if (line == "ls") {
    storage::list("/", 3);
  } else if (line.startsWith("vol ")) {
    settings::manager.setVolume(line.substring(4).toInt());
  } else if (line.startsWith("pw ")) {
    settings::manager.setPassword(line.substring(3));
    Serial.println("Password changed");
  } else if (line.startsWith("wifi ")) { // wifi <ssid>;<password>
    int sep = line.indexOf(';');
    settings::manager.addNetwork(sep > 0 ? line.substring(5, sep) : line.substring(5), sep > 0 ? line.substring(sep + 1) : "");
    wifi_utils::connectFirstSaved();
  } else if (line == "blink") {
    led::blink();
  } else if (line == "scan") {
    camera_utils::requestScan(scan_log::Source::Serial);
  } else if (line == "next") {
    audio_utils::next();
  } else if (line == "prev") {
    audio_utils::previous();
  } else if (line == "lis") {
    acceleration::printDiagnostics();
  } else if (line == "snap") {
    camera_utils::requestSnapshot();
  } else if (line == "memtest") { // fills internal RAM to 16 KB free to trigger the safety net
    while (internalFree() > 16 * 1024) heap_caps_malloc(1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    Serial.printf("[MEM] holding memory, %u bytes free\n", internalFree());
  } else if (line == "sleep") {
    power::requestSleep();
  } else if (line == "ip") {
    Serial.println(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("WiFi not connected"));
  } else if (line.length()) {
    Serial.println("Commands: play <folder> | stop | next | prev | scan | snap | blink | lis | status | ls | vol <0-21> | sleep | memtest | pw <password> | wifi <ssid>;<password> | ip");
  }
}

// Tasks that never touch flash keep their stacks in PSRAM to leave internal RAM free.
static void startTask(TaskFunction_t fn, const char *name, uint32_t stack, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core, bool psram) {
  BaseType_t ok = psram ? xTaskCreatePinnedToCoreWithCaps(fn, name, stack, nullptr, prio, handle, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                        : xTaskCreatePinnedToCore(fn, name, stack, nullptr, prio, handle, core);
  if (ok != pdPASS) Serial.printf("[ERROR] Cannot start task %s\n", name);
}

void setup() {
  // Allocations of this size and larger go to PSRAM first; drivers that need internal RAM ask for it.
  heap_caps_malloc_extmem_enable(512);

  led::begin(); // dark at once; the strip flashes when the box is ready for taps
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0); // never stall when no USB host is reading (battery use)
  mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free);
  Serial.printf("[INFO] MusicBox firmware %s (%s)\n", FW_VERSION, esp_ota_get_running_partition()->label);

  power::begin();
  storage::begin();
  if (!settings::manager.load()) settings::manager.save();
  schedule::applyTimezone();
  audio_utils::begin();
  usb_drive::begin(); // in SD card drive mode, the serial log over USB ends here

  Wire.begin(I2C_SDA, I2C_SCL, 400000);
  acceleration::begin();
  charger::applySettings();

  startTask(led::taskLED, "taskLED", 8192, 2, &led::taskHandleLED, 1, true);
  startTask(audio_utils::taskAudio, "taskAudio", 12288, 5, &audio_utils::taskHandleAudio, 1, false); // reads files
  scan_log::begin();
  startTask(camera_utils::taskQR, "taskQR", 20480, 1, &camera_utils::taskHandleQR, 0, true);
  startTask(acceleration::taskTap, "taskTap", 4096, 3, &acceleration::taskHandleTap, 0, true);

  wifi_utils::begin();
  webserver::begin();
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    power::userAction();
    if (c == '\n' || c == '\r') {
      handleCommand(line);
      line = "";
    } else if (line.length() < 128) {
      line += c;
    }
  }
  charger::poll();
  power::loop();
  usb_drive::loop();
  settings::manager.saveIfDirty();
  confirmFirmwareWhenStable();
  delay(20);
}
