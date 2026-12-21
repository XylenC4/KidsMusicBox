#include "camera_utils.h"
#include <cstring>
#include <driver/gpio.h>
#include "esp_rom_crc.h"
#include <atomic>

namespace camera_utils {

TaskHandle_t taskHandleQR;

static OV5640 ov5640;
static struct quirc *g_qr = nullptr;
static struct quirc_code *g_code = nullptr;
static struct quirc_data *g_data = nullptr;

static constexpr uint32_t SCAN_TIMEOUT_MS = 5000;
static constexpr uint32_t LED_SETTLE_MS = 400;

// Time spent per scan step, summed over the frames of one plate scan (microseconds).
struct ScanTiming {
  uint32_t grab = 0, copy = 0, identify = 0, decode = 0;
};
static ScanTiming g_timing;

static std::atomic<scan_log::Source> g_request{scan_log::Source::Tap};
static std::atomic<bool> g_busy{false};
static uint32_t g_scanCount = 0;

bool busy() { return g_busy; }

// ---- sensor standby ----------------------------------------------------------------------
// OV5640 SYSTEM CTRL0 (0x3008) bit 6 = software power down: streaming stops, registers and the
// autofocus firmware stay, so waking is quick (a full esp_camera_init takes seconds).
static constexpr uint32_t IDLE_SLEEP_MS = 3000, WAKE_LIMIT_MS = 500;
static std::atomic<bool> g_awake{true};
static uint32_t g_lastUse = 0, g_lastWakeMs = 0;

bool awake() { return g_awake; }
uint32_t lastWakeMs() { return g_lastWakeMs; }

static void standby(bool on) {
  sensor_t *s = esp_camera_sensor_get();
  if (s) s->set_reg(s, 0x3008, 0x40, on ? 0x40 : 0x00);
}

// Returns once a frame taken after waking is there; the ones from before standby are dropped.
static uint32_t wake() {
  g_lastUse = millis();
  if (g_awake) return 0;
  uint32_t t0 = millis();
  standby(false);
  g_awake = true;
  acceleration::quietFor(700); // the autofocus may move the lens again: not a knock
  for (int i = 0; i < 4 && millis() - t0 < 2000; i++) {
    uint32_t a = millis();
    camera_fb_t *fb = esp_camera_fb_get();
    uint32_t waited = millis() - a;
    if (!fb) break;
    esp_camera_fb_return(fb);
    if (waited >= 5) break; // had to wait for it: a new frame
  }
  g_lastWakeMs = millis() - t0;
  Serial.printf("[CAM] Sensor awake, first new frame after %lu ms%s\n", (unsigned long)g_lastWakeMs, g_lastWakeMs > WAKE_LIMIT_MS ? " (SLOW)" : "");
  return g_lastWakeMs;
}

static void sleepIfIdle() {
  if (!g_awake || g_busy || millis() - g_lastUse < IDLE_SLEEP_MS) return;
  standby(true);
  g_awake = false;
  Serial.println("[CAM] Sensor in standby");
}

// White LEDs on and the sensor awake; the wake-up overlaps the time the LEDs need to settle.
static void prepareCapture() {
  led::showWhite();
  uint32_t woke = wake();
  if (woke < LED_SETTLE_MS) vTaskDelay(pdMS_TO_TICKS(LED_SETTLE_MS - woke));
}

static volatile bool g_snapRequested = false;
void requestSnapshot() {
  g_snapRequested = true;
  if (taskHandleQR) xTaskNotifyGive(taskHandleQR);
}

void requestScan(scan_log::Source source) {
  g_request = source;
  if (taskHandleQR) xTaskNotifyGive(taskHandleQR);
}

// Sends one raw grayscale frame over USB serial for inspection on a PC.
static void sendSnapshot() {
  for (int i = 0; i < 8; i++) { // let exposure and focus settle
    camera_fb_t *old = esp_camera_fb_get();
    if (old) esp_camera_fb_return(old);
    vTaskDelay(pdMS_TO_TICKS(150));
  }
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("[ERROR] Snapshot capture failed");
    return;
  }
  uint32_t crc = esp_rom_crc32_le(0, fb->buf, fb->len);
  Serial.setTxTimeoutMs(2000);
  Serial.printf("\n@@SNAP %u %u %u %08lx\n", (unsigned)fb->width, (unsigned)fb->height, (unsigned)fb->len, (unsigned long)crc);
  Serial.flush();
  for (size_t off = 0; off < fb->len; off += 256) {
    Serial.write(fb->buf + off, min((size_t)256, fb->len - off));
  }
  Serial.flush();
  Serial.setTxTimeoutMs(0);
  esp_camera_fb_return(fb);
  Serial.println("\n@@END");
}

void powerDown() {
  esp_camera_deinit();
  pinMode(PWDN_GPIO_NUM, OUTPUT);
  digitalWrite(PWDN_GPIO_NUM, HIGH);
  gpio_hold_en((gpio_num_t)PWDN_GPIO_NUM);
  gpio_deep_sleep_hold_en();
}

bool begin() {
  // Deep sleep holds the power-down pin high; release it or the sensor stays off.
  gpio_hold_dis((gpio_num_t)PWDN_GPIO_NUM);
  gpio_deep_sleep_hold_dis();

  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;

  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;

  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;

  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_GRAYSCALE; // quirc takes 8-bit grayscale directly
  config.frame_size = FRAMESIZE_VGA;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;
  config.fb_count = 2;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[ERROR] Camera init failed: 0x%x\n", err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  ov5640.start(s);
  if (ov5640.focusInit() != 0 || ov5640.autoFocusMode() != 0) {
    Serial.println("[ERROR] OV5640 autofocus setup failed");
  } else {
    Serial.println("[INFO] OV5640 autofocus enabled (continuous)");
  }

  g_qr = quirc_new();
  // These two are several KB each, too large for the task stack.
  g_code = (struct quirc_code *)ps_malloc(sizeof(struct quirc_code));
  g_data = (struct quirc_data *)ps_malloc(sizeof(struct quirc_data));
  if (!g_qr || !g_code || !g_data) {
    Serial.println("[ERROR] QR decoder allocation failed");
    return false;
  }
  return true;
}

// The part of a w x h picture the decoder searches, from the settings (whole picture when off).
static scan_log::Rect searchArea(int w, int h, bool whole) {
  const settings::CameraSettings &c = settings::manager.camera;
  scan_log::Rect r{0, 0, (uint16_t)w, (uint16_t)h};
  if (whole || !c.roiEnabled) return r;
  int x0 = constrain((int)(c.x * w), 0, w - 1), y0 = constrain((int)(c.y * h), 0, h - 1);
  int x1 = constrain((int)((c.x + c.w) * w + 0.5f), x0 + 1, w), y1 = constrain((int)((c.y + c.h) * h + 0.5f), y0 + 1, h);
  if (x1 - x0 < 48 || y1 - y0 < 48) return r; // too small to hold a code
  return scan_log::Rect{(uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0)};
}

std::vector<std::string> scanQRCode(const ScanContext &ctx, uint32_t *entryId) {
  std::vector<std::string> decoded;
  scan_log::Entry e;
  e.scan = ctx.scan;
  e.frame = ctx.frame;
  e.source = ctx.source;
  e.scanStartMs = ctx.startedMs;

  uint32_t t0 = micros();
  camera_fb_t *fb = esp_camera_fb_get();
  uint32_t t1 = micros();
  g_timing.grab += t1 - t0;
  if (!fb) {
    Serial.println("[ERROR] Camera capture failed");
    return decoded;
  }
  e.ms = millis();
  e.width = fb->width;
  e.height = fb->height;
  e.area = searchArea(fb->width, fb->height, ctx.wholePicture);
  const scan_log::Rect &area = e.area;

  int w = 0, h = 0;
  uint8_t *buf = quirc_begin(g_qr, &w, &h);
  if (w != area.w || h != area.h) {
    if (quirc_resize(g_qr, area.w, area.h) != 0) {
      Serial.println("[ERROR] QR decoder resize failed");
      esp_camera_fb_return(fb);
      return decoded;
    }
    buf = quirc_begin(g_qr, nullptr, nullptr);
  }
  uint32_t sum = 0, samples = 0;
  for (int y = 0; y < area.h; y++) {
    const uint8_t *row = fb->buf + (size_t)(area.y + y) * fb->width + area.x;
    memcpy(buf + (size_t)y * area.w, row, area.w);
    if ((y & 3) == 0)
      for (int x = 0; x < area.w; x += 4, samples++) sum += row[x];
  }
  e.brightness = samples ? sum / samples : 0;
  uint32_t t2 = micros();
  e.grabUs = t1 - t0;
  e.copyUs = t2 - t1;
  // The log keeps its own copy for the JPEG, so the frame can go back to the camera right after.
  uint32_t id = scan_log::add(e, fb->buf); // e gets its id; codes are filled in below
  esp_camera_fb_return(fb);
  uint32_t t3 = micros();
  quirc_end(g_qr);
  uint32_t t4 = micros();
  g_timing.copy += t2 - t1;
  g_timing.identify += t4 - t3;

  std::vector<scan_log::Code> codes;
  int count = quirc_count(g_qr);
  for (int i = 0; i < count; i++) {
    quirc_extract(g_qr, i, g_code);
    quirc_decode_error_t err = quirc_decode(g_code, g_data);
    if (err == QUIRC_ERROR_DATA_ECC) { // the sensor image can be mirrored
      quirc_flip(g_code);
      err = quirc_decode(g_code, g_data);
    }
    scan_log::Code c;
    for (int k = 0; k < 4; k++) {
      c.corners[2 * k] = g_code->corners[k].x + area.x;
      c.corners[2 * k + 1] = g_code->corners[k].y + area.y;
    }
    if (err == QUIRC_SUCCESS) {
      decoded.emplace_back((const char *)g_data->payload, g_data->payload_len);
      c.ok = true;
      c.text = String(decoded.back().c_str());
    } else {
      c.text = quirc_strerror(err);
      Serial.printf("[QR] Code found but not decoded: %s\n", quirc_strerror(err));
    }
    codes.push_back(c);
  }
  uint32_t t5 = micros();
  g_timing.decode += t5 - t4;
  scan_log::complete(id, t4 - t3, t5 - t4, codes);
  if (entryId) *entryId = id;
  return decoded;
}

// A plate's payload is "folder-name;palette-number", for example "14;14".
static bool parsePayload(const std::string &payload, std::string &folder, int &palette) {
  size_t sep = payload.find(';');
  if (sep == std::string::npos || sep == 0) return false;
  folder = payload.substr(0, sep);
  while (folder.size() > 1 && folder.back() == '/') folder.pop_back();
  if (folder[0] != '/') folder.insert(0, "/");
  if (folder.size() < 2 || folder.size() >= 96 || folder.find("..") != std::string::npos) return false;
  palette = atoi(payload.c_str() + sep + 1);
  return true;
}

static void discardFrames(int count) {
  for (int i = 0; i < count; i++) {
    camera_fb_t *old = esp_camera_fb_get();
    if (old) esp_camera_fb_return(old);
  }
}


static void scanPlate(scan_log::Source source) {
  uint32_t started = millis();
  ScanContext ctx;
  ctx.scan = ++g_scanCount;
  ctx.source = source;
  ctx.startedMs = started;
  bool play = source != scan_log::Source::WebTest;

  prepareCapture();
  discardFrames(2); // those were exposed before the LEDs changed

  g_timing = {};
  bool found = false;
  int frames = 0;
  while (!found && millis() - started < SCAN_TIMEOUT_MS) {
    frames++;
    ctx.frame = frames;
    uint32_t entry = 0;
    for (const std::string &payload : scanQRCode(ctx, &entry)) {
      std::string folder;
      int palette = 0;
      if (!parsePayload(payload, folder, palette)) {
        Serial.printf("[QR] Ignored payload: %s\n", payload.c_str());
        continue;
      }
      Serial.printf("[QR] %s -> folder %s, palette %d (%lu ms, %d frames)\n", payload.c_str(), folder.c_str(), palette, (unsigned long)(millis() - started), frames);
      if (play) {
        audio_utils::playFolder(folder.c_str(), palette);
        scan_log::markPlayed(entry);
      }
      found = true;
      break;
    }
  }
  scan_log::scanFinished(ctx.scan);
  if (!found) Serial.printf("[QR] No code read (%lu ms, %d frames)\n", (unsigned long)(millis() - started), frames);
  if (frames > 0) {
    Serial.printf("[QR] per frame: grab %lu ms, copy %lu ms, identify %lu ms, decode %lu ms\n", (unsigned long)(g_timing.grab / frames / 1000),
                  (unsigned long)(g_timing.copy / frames / 1000), (unsigned long)(g_timing.identify / frames / 1000), (unsigned long)(g_timing.decode / frames / 1000));
  }
  led::endWhite();
}

// One well-settled full picture for the Camera page, for drawing the search area. Nothing is played.
static void takePicture() {
  prepareCapture();
  for (int i = 0; i < 6; i++) { // let exposure and focus settle
    discardFrames(1);
    vTaskDelay(pdMS_TO_TICKS(150));
  }
  ScanContext ctx;
  ctx.scan = ++g_scanCount;
  ctx.frame = 1;
  ctx.source = scan_log::Source::Picture;
  ctx.startedMs = millis();
  ctx.wholePicture = true;
  g_timing = {};
  scanQRCode(ctx, nullptr);
  scan_log::scanFinished(ctx.scan);
  led::endWhite();
}

void taskQR(void *parameter) {
  (void)parameter;

  g_scanCount = scan_log::lastScan(); // scan numbers carry on from the log on the card
  bool cameraOk = begin();
  acceleration::armGestures();
  if (!cameraOk) {
    Serial.println("[ERROR] QR scanning disabled");
    vTaskDelete(nullptr);
    return;
  }

  g_lastUse = millis(); // the boot autofocus sweep runs first, then the sensor may sleep
  for (;;) {
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000))) {
      sleepIfIdle();
      continue;
    }
    g_busy = true;
    if (g_snapRequested) {
      g_snapRequested = false;
      prepareCapture();
      sendSnapshot();
      led::endWhite();
    } else if (g_request == scan_log::Source::Picture) {
      takePicture();
    } else {
      scanPlate(g_request);
    }
    g_request = scan_log::Source::Tap;
    g_lastUse = millis();
    g_busy = false;
  }
}

} // namespace camera_utils
