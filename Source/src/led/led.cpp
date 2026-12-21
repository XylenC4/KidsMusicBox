#include "led.h"
#include <audio_utils/audio_utils.h>
#include <media/storage.h>
#include <mutex>
#include <schedule/schedule.h>
#include <settings/settings_manager.h>

#define NUM_LEDS 30
#define LED_TYPE WS2812B
#define COLOR_ORDER GRB

CRGB leds[NUM_LEDS];

namespace led {

TaskHandle_t taskHandleLED;

static const char *SCHEME_FILE = ".lights"; // per folder, kept in flash
static const char *EFFECTS[] = {"solid", "gradient", "breathe", "flow", "rainbow", "sparkle"};
static constexpr uint8_t CAMERA_BRIGHTNESS = 50;
static constexpr uint32_t FRAME_MS = 33, IDLE_MS = 250;

static std::mutex g_lock;
static Scheme g_current, g_preview;
static uint32_t g_previewUntil = 0;
static volatile bool g_white = false, g_black = false, g_blink = false, g_blackShown = false;
static volatile bool g_starting = true; // dark from power-on until the box is ready
static volatile uint32_t g_readyAt = 0;
static constexpr uint32_t READY_FLASH_MS = 100;

void begin() {
  FastLED.addLeds<LED_TYPE, NEOPIXEL_GPIO, COLOR_ORDER>(leds, NUM_LEDS);
  fill_solid(leds, NUM_LEDS, CRGB::Black);
  FastLED.show();
}

static void wake() {
  if (taskHandleLED) xTaskNotifyGive(taskHandleLED);
}

void showWhite() {
  g_white = true;
  wake();
}
void endWhite() {
  g_white = false;
  wake();
}
// Blocks until the LED task has really sent black to the strip (used before deep sleep:
// WS2812 LEDs keep their last colour as long as they have power).
void off() {
  g_blackShown = false;
  g_black = true;
  wake();
  for (int i = 0; i < 100 && !g_blackShown; i++) delay(10);
  if (!g_blackShown) { // LED task stuck: write black ourselves
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    FastLED.show();
  }
}
void readyAt(uint32_t ms) {
  g_readyAt = ms ? ms : 1;
  if (taskHandleLED) xTaskNotifyGive(taskHandleLED);
}

void blink() {
  g_blink = true;
  wake();
}

void preview(const Scheme &scheme, uint32_t ms) {
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_preview = scheme;
    g_previewUntil = millis() + ms;
  }
  wake();
}

static void setCurrent(const Scheme &s) {
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_current = s;
  }
  wake();
}

void applyFolder(const String &folder, int paletteFallback) {
  Scheme s;
  if (loadScheme(folder, s)) {
    setCurrent(s);
  } else if (paletteFallback >= 0) {
    s.palette = paletteFallback;
    setCurrent(s);
  }
}

// ---- storage ---------------------------------------------------------------------------

static String hex(const CRGB &c) {
  char t[8];
  snprintf(t, sizeof(t), "#%02x%02x%02x", c.r, c.g, c.b);
  return t;
}

void toJson(const Scheme &s, JsonObject out) {
  out["effect"] = s.effect;
  JsonArray colors = out.createNestedArray("colors");
  for (auto &c : s.colors) colors.add(hex(c));
  out["brightness"] = s.brightness;
  out["speed"] = s.speed;
}

bool fromJson(JsonObjectConst in, Scheme &s) {
  String effect = in["effect"] | "";
  bool known = false;
  for (const char *e : EFFECTS) known |= effect == e;
  if (!known) return false;
  s.effect = effect;
  s.colors.clear();
  for (JsonVariantConst v : in["colors"].as<JsonArrayConst>()) {
    String h = v.as<String>();
    if (h.length() == 7 && h[0] == '#' && s.colors.size() < 4) s.colors.push_back(CRGB(strtoul(h.c_str() + 1, nullptr, 16)));
  }
  if (s.colors.empty()) s.colors.push_back(CRGB::White);
  s.brightness = constrain(in["brightness"] | 80, 5, 255);
  s.speed = constrain(in["speed"] | 5, 1, 10);
  return true;
}

bool loadScheme(const String &folder, Scheme &out) {
  File f = storage::config().open(storage::folderConfigPath(folder, SCHEME_FILE), "r");
  if (!f) return false;
  DynamicJsonDocument doc(1024);
  bool ok = !deserializeJson(doc, f) && fromJson(doc.as<JsonObjectConst>(), out);
  f.close();
  return ok;
}

bool saveScheme(const String &folder, const Scheme &s) {
  DynamicJsonDocument doc(1024);
  toJson(s, doc.to<JsonObject>());
  File f = storage::config().open(storage::folderConfigPath(folder, SCHEME_FILE), "w", true);
  if (!f) return false;
  serializeJson(doc, f);
  f.close();
  return true;
}

bool removeScheme(const String &folder) {
  String path = storage::folderConfigPath(folder, SCHEME_FILE);
  return !storage::config().exists(path) || storage::config().remove(path);
}

// ---- drawing ---------------------------------------------------------------------------

// FastLED's predefined palettes in the order of its documentation; numbers wrap.
static CRGBPalette16 paletteFor(int number) {
  switch (number % 8) {
  case 0: return CloudColors_p;
  case 1: return ForestColors_p;
  case 2: return HeatColors_p;
  case 3: return LavaColors_p;
  case 4: return OceanColors_p;
  case 5: return PartyColors_p;
  case 6: return RainbowColors_p;
  default: return RainbowStripeColors_p;
  }
}

// p in 0..1; a cyclic gradient wraps from the last colour back to the first.
static CRGB gradient(const std::vector<CRGB> &c, float p, bool cyclic) {
  size_t n = c.size();
  if (n == 1) return c[0];
  float x = cyclic ? p * n : p * (n - 1);
  size_t a = cyclic ? (size_t)x % n : min((size_t)x, n - 2);
  size_t b = cyclic ? (a + 1) % n : a + 1;
  return blend(c[a], c[b], (uint8_t)((x - floorf(x)) * 255));
}

static int brightnessPercent() {
  static int scheduleCap = 100;
  static uint32_t capCheckedAt = 0;
  if (!capCheckedAt || millis() - capCheckedAt > 1000) {
    capCheckedAt = millis() | 1;
    scheduleCap = schedule::lightCap();
  }
  return min(settings::manager.lights.brightness, scheduleCap);
}

// Three quick white flashes, as bright as the lights may be now (none when they are set to 0 %).
static void readyFlash() {
  int percent = brightnessPercent();
  Serial.println("[LED] Ready");
  if (percent <= 0) return;
  FastLED.setBrightness(max(1, CAMERA_BRIGHTNESS * percent / 100));
  for (int i = 0; i < 3 && !g_black; i++) {
    fill_solid(leds, NUM_LEDS, CRGB::White);
    FastLED.show();
    vTaskDelay(pdMS_TO_TICKS(READY_FLASH_MS));
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    FastLED.show();
    vTaskDelay(pdMS_TO_TICKS(READY_FLASH_MS));
  }
}

static bool animated(const Scheme &s) { return s.effect == "breathe" || s.effect == "flow" || s.effect == "rainbow" || s.effect == "sparkle"; }

// Same formulas as the preview on the web page.
static void render(const Scheme &s, uint32_t t, bool animate) {
  const auto &c = s.colors;
  float shift = animate ? t * s.speed / 10000.0f : 0;
  if (s.effect == "palette") {
    CRGBPalette16 pal = paletteFor(s.palette);
    for (int i = 0; i < NUM_LEDS; i++) leds[i] = ColorFromPalette(pal, i * 255 / (NUM_LEDS - 1));
  } else if (s.effect == "solid") {
    fill_solid(leds, NUM_LEDS, c[0]);
  } else if (s.effect == "gradient" || s.effect == "breathe") {
    float level = s.effect == "breathe" && animate ? 0.3f + 0.7f * (0.5f + 0.5f * sinf(2 * PI * t * s.speed / 8000.0f)) : 1;
    for (int i = 0; i < NUM_LEDS; i++) leds[i] = gradient(c, i / (float)(NUM_LEDS - 1), false).nscale8((uint8_t)(level * 255));
  } else if (s.effect == "flow") {
    for (int i = 0; i < NUM_LEDS; i++) leds[i] = gradient(c, fmodf(i / (float)NUM_LEDS + shift, 1), true);
  } else if (s.effect == "rainbow") {
    for (int i = 0; i < NUM_LEDS; i++) leds[i] = CHSV((uint8_t)((i / (float)NUM_LEDS + shift) * 256), 255, 255);
  } else if (s.effect == "sparkle") {
    static CRGB sparks[NUM_LEDS];
    CRGB base = c[0];
    base.nscale8(100);
    if (!animate) {
      for (auto &x : sparks) x = CRGB::Black;
    } else {
      for (auto &x : sparks) x.nscale8(220);
      if (random8(100) < s.speed * 3) sparks[random8(NUM_LEDS)] = c.size() > 1 ? c[1] : CRGB::White;
    }
    for (int i = 0; i < NUM_LEDS; i++) {
      leds[i] = base;
      leds[i] += sparks[i]; // saturating add
    }
  }
}

void taskLED(void *parameter) {
  (void)parameter;

  for (;;) {
    if (g_starting && g_readyAt && (int32_t)(millis() - g_readyAt) >= 0 && !g_white) {
      g_starting = false;
      readyFlash();
    }

    if (g_blink) {
      g_blink = false;
      FastLED.setBrightness(CAMERA_BRIGHTNESS);
      for (int i = 0; i < 6 && !g_black; i++) {
        fill_solid(leds, NUM_LEDS, CRGB::Black);
        FastLED.show();
        vTaskDelay(pdMS_TO_TICKS(400));
        fill_solid(leds, NUM_LEDS, CRGB::White);
        FastLED.show();
        vTaskDelay(pdMS_TO_TICKS(400));
      }
    }

    bool animate = false;
    if (g_black) {
      fill_solid(leds, NUM_LEDS, CRGB::Black);
    } else if (g_white) {
      FastLED.setBrightness(CAMERA_BRIGHTNESS);
      fill_solid(leds, NUM_LEDS, CRGB::White);
    } else if (g_starting) {
      fill_solid(leds, NUM_LEDS, CRGB::Black);
    } else {
      Scheme s;
      bool previewing;
      {
        std::lock_guard<std::mutex> guard(g_lock);
        previewing = g_previewUntil && (int32_t)(millis() - g_previewUntil) < 0;
        s = previewing ? g_preview : g_current;
      }
      animate = animated(s) && (previewing || audio_utils::isPlaying());
      // The overall brightness scales the folder's own; at 0 % the strip stays dark.
      // The schedule may limit it further, e.g. dim at night.
      int percent = brightnessPercent();
      FastLED.setBrightness(percent <= 0 ? 0 : max(1, s.brightness * percent / 100));
      render(s, millis(), animate);
    }
    FastLED.show();
    if (g_black) g_blackShown = true;
    uint32_t wait = animate ? FRAME_MS : IDLE_MS;
    if (g_starting && g_readyAt) wait = constrain((int32_t)(g_readyAt - millis()), 1, (int32_t)wait);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
  }
}

} // namespace led
