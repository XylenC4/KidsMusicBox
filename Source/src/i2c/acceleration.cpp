#include "acceleration.h"
#include "globals/globals.h"
#include <mutex>

namespace acceleration {

TaskHandle_t taskHandleTap = nullptr;
static LIS3DHTR<TwoWire> LIS;
#define WIRE Wire
static constexpr uint8_t LIS_ADDR = 0x19;

static constexpr int TRACE_PRE = 8, TRACE_LEN = 56, ENERGY_WINDOW = 40;
static constexpr uint32_t ARM_DELAY_MS = 3000, MAX_KNOCK_MS = 1000;
static volatile uint32_t g_armedAt = 0; // 0 until start-up has finished

struct TapEvent {
  uint32_t seq = 0, at = 0;
  char gesture[16] = "";
  int taps = 0, gapMs = 0;
  float zShare = 0;
  int peak[3] = {0, 0, 0};
  bool acted = false;
};

static constexpr int LOG_SIZE = 40;
static TapEvent g_log[LOG_SIZE];
static uint32_t g_logSeq = 0;
static std::mutex g_logLock;
static volatile bool g_testMode = false;
static volatile bool g_paused = false;
static volatile uint32_t g_quietUntil = 0;

void pause(bool on) {
  if (on != g_paused) Serial.printf("[TAP] %s\n", on ? "Paused (SD card with the computer)" : "Resumed");
  g_paused = on;
}
void quietFor(uint32_t ms) { g_quietUntil = millis() + ms; }

void armGestures() {
  g_armedAt = millis() + ARM_DELAY_MS;
  led::readyAt(g_armedAt); // taps work from then on: the strip flashes 3 times
}

void setTestMode(bool on) { g_testMode = on; }
bool testMode() { return g_testMode; }

uint32_t logJson(JsonArray out, uint32_t since) {
  std::lock_guard<std::mutex> guard(g_logLock);
  for (uint32_t seq = max<int64_t>((int64_t)since + 1, (int64_t)g_logSeq - LOG_SIZE + 1); seq <= g_logSeq; seq++) {
    if (seq == 0) continue;
    const TapEvent &e = g_log[seq % LOG_SIZE];
    JsonObject o = out.createNestedObject();
    o["seq"] = e.seq;
    o["at"] = e.at;
    o["gesture"] = e.gesture;
    o["taps"] = e.taps;
    o["gap"] = e.gapMs;
    o["z"] = serialized(String(e.zShare, 2));
    JsonArray p = o.createNestedArray("peak");
    for (int v : e.peak) p.add(v);
    o["acted"] = e.acted;
  }
  return g_logSeq;
}

static uint8_t i2cRead(uint8_t reg) {
  WIRE.beginTransmission(LIS_ADDR);
  WIRE.write(reg);
  WIRE.endTransmission(false);
  WIRE.requestFrom((uint8_t)LIS_ADDR, (uint8_t)1);
  return WIRE.available() ? WIRE.read() : 0;
}

static void i2cWrite(uint8_t reg, uint8_t val) {
  WIRE.beginTransmission(LIS_ADDR);
  WIRE.write(reg);
  WIRE.write(val);
  WIRE.endTransmission();
}

// Wake-up interrupt: high-pass filtered (so gravity doesn't count), any axis, latched.
static constexpr int THRESHOLD_STEP_MG = 16; // at +-2 g

void prepareWake(int thresholdMg) {
  uint8_t threshold = constrain((thresholdMg + THRESHOLD_STEP_MG / 2) / THRESHOLD_STEP_MG, 1, 127);
  if (taskHandleTap) vTaskSuspend(taskHandleTap);
  i2cWrite(0x21, 0x01); // CTRL2: high-pass filter on interrupt 1
  i2cWrite(0x22, 0x40); // CTRL3: IA1 on INT1
  i2cWrite(0x24, 0x08); // CTRL5: latch INT1
  i2cWrite(0x25, 0x00); // CTRL6: active high
  i2cWrite(0x32, threshold);
  i2cWrite(0x33, 0x00); // no minimum duration
  i2cRead(0x26);        // REFERENCE: settle the high-pass filter on the current position
  i2cWrite(0x30, 0x2A); // INT1_CFG: X, Y or Z above threshold
  delay(50);
  i2cRead(0x31); // INT1_SRC: clear anything latched while setting up
  Serial.printf("[SLEEP] Wake threshold %d mg (sensor register %u)\n", i2cRead(0x32) * THRESHOLD_STEP_MG, i2cRead(0x32));
}

void begin() {
  // The sensor keeps its registers through a deep sleep, so undo the wake setup.
  i2cWrite(0x30, 0x00);
  i2cWrite(0x21, 0x00);
  i2cWrite(0x22, 0x00);
  i2cWrite(0x24, 0x00);
  i2cRead(0x31);
  LIS.begin(WIRE, LIS_ADDR);
  delay(100);
  LIS.setFullScaleRange(LIS3DHTR_RANGE_2G);
  LIS.setOutputDataRate(LIS3DHTR_DATARATE_400HZ);
  LIS.setHighSolution(true);
}

void printDiagnostics() {
  Serial.printf("[LIS] WHO_AM_I=0x%02X (expect 0x33) test mode=%d\n", i2cRead(0x0F), (int)g_testMode);
}

// Waveform of the current knock: a few samples before it, then its start.
static int16_t g_ring[TRACE_PRE][3];
static int g_ringPos = 0;
static int16_t g_trace[TRACE_LEN][3];
static int g_traceCount = 0;

static void traceStart() {
  g_traceCount = 0;
  for (int i = 0; i < TRACE_PRE; i++) memcpy(g_trace[g_traceCount++], g_ring[(g_ringPos + i) % TRACE_PRE], sizeof(g_ring[0]));
}

// One gesture is every knock within the double-tap window of the first.
static bool g_groupOpen = false;
static uint32_t g_groupStart = 0, g_groupLastTap = 0;
static int g_groupTaps = 0, g_groupGap = 0, g_sideAxis = 0, g_sideSign = 1, g_sidePeak = -1;
static int g_groupPeak[3];
static float g_groupEnergy[3];

static void onKnock(uint32_t start, const int peak[3]) {
  auto &tap = settings::manager.tap;
  if (g_armedAt == 0 || (int32_t)(millis() - g_armedAt) < 0 || (int32_t)(millis() - g_quietUntil) < 0 || max(max(abs(peak[0]), abs(peak[1])), abs(peak[2])) < tap.minPeakMg) return;

  if (!g_groupOpen) {
    g_groupOpen = true;
    g_groupStart = g_groupLastTap = start;
    g_groupTaps = 1;
    g_groupGap = 0;
    g_sidePeak = -1;
    for (int a = 0; a < 3; a++) {
      g_groupEnergy[a] = 0;
      g_groupPeak[a] = 0;
    }
  } else if (start - g_groupLastTap >= (uint32_t)tap.doubleMinMs) {
    if (g_groupTaps == 1) g_groupGap = start - g_groupLastTap;
    g_groupTaps++;
    g_groupLastTap = start;
  }

  int end = min(g_traceCount, TRACE_PRE + ENERGY_WINDOW);
  for (int i = TRACE_PRE; i < end; i++)
    for (int a = 0; a < 3; a++) g_groupEnergy[a] += (float)g_trace[i][a] * g_trace[i][a];

  for (int a = 0; a < 3; a++)
    if (abs(peak[a]) > abs(g_groupPeak[a])) g_groupPeak[a] = peak[a];

  for (int a = 0; a < 2; a++) {
    if (abs(peak[a]) > g_sidePeak) {
      g_sidePeak = abs(peak[a]);
      g_sideAxis = a;
      g_sideSign = peak[a] < 0 ? -1 : 1;
    }
  }
}

enum class Gesture { None, Read, Stop, Next, Previous, Louder, Quieter };

static const char *gestureName(Gesture g) {
  switch (g) {
  case Gesture::Read: return "top";
  case Gesture::Stop: return "top-double";
  case Gesture::Next: return "right-double";
  case Gesture::Previous: return "left-double";
  case Gesture::Louder: return "back-double";
  case Gesture::Quieter: return "front-double";
  default: return "ignored";
  }
}

static bool perform(Gesture g) {
  if (g == Gesture::None || g_testMode) return false;
  // Stopping is always possible; everything else waits for the allowed time.
  if (g != Gesture::Stop && !schedule::allowed()) {
    Serial.println("[GESTURE] blocked by schedule");
    return false;
  }
  switch (g) {
  case Gesture::Read: camera_utils::requestScan(); break;
  case Gesture::Stop: audio_utils::stop(); break;
  case Gesture::Next: audio_utils::next(); break;
  case Gesture::Previous: audio_utils::previous(); break;
  case Gesture::Louder: settings::manager.stepVolume(2); break;
  case Gesture::Quieter: settings::manager.stepVolume(-2); break;
  default: break;
  }
  return true;
}

static void finishGesture(bool knockInProgress) {
  auto &tap = settings::manager.tap;
  if (!g_groupOpen || knockInProgress || millis() - g_groupStart <= (uint32_t)tap.doubleMaxMs) return;
  g_groupOpen = false;

  float total = g_groupEnergy[0] + g_groupEnergy[1] + g_groupEnergy[2];
  float zShare = total > 0 ? g_groupEnergy[2] / total : 0;

  Gesture g = Gesture::None;
  if (zShare >= tap.topZShare) {
    g = g_groupTaps == 1 ? Gesture::Read : Gesture::Stop;
  } else if (g_groupTaps >= 2) {
    if (g_sideAxis == 0) g = g_sideSign < 0 ? Gesture::Previous : Gesture::Next;
    else g = g_sideSign < 0 ? Gesture::Quieter : Gesture::Louder;
  }

  power::userAction();
  bool acted = perform(g);
  Serial.printf("[GESTURE] %s taps=%d z=%.2f%s\n", gestureName(g), g_groupTaps, zShare, acted ? "" : " (no action)");

  std::lock_guard<std::mutex> guard(g_logLock);
  uint32_t seq = ++g_logSeq;
  TapEvent &e = g_log[seq % LOG_SIZE];
  e.seq = seq;
  e.at = g_groupStart;
  strlcpy(e.gesture, gestureName(g), sizeof(e.gesture));
  e.taps = g_groupTaps;
  e.gapMs = g_groupGap;
  e.zShare = zShare;
  memcpy(e.peak, g_groupPeak, sizeof(e.peak));
  e.acted = acted;
}

// Samples the sensor, splits the signal into knocks and feeds the gesture logic.
void taskTap(void *parameter) {
  (void)parameter;
  auto &tap = settings::manager.tap;
  float base[3] = {0, 0, 0};
  bool haveBase = false, active = false;
  int peak[3] = {0, 0, 0};
  uint32_t start = 0, lastLoud = 0;

  for (;;) {
    if (g_paused) {
      haveBase = active = false;
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    WIRE.beginTransmission(LIS_ADDR);
    WIRE.write(0x28 | 0x80); // auto-increment across the six output registers
    WIRE.endTransmission(false);
    if (WIRE.requestFrom((uint8_t)LIS_ADDR, (uint8_t)6) == 6) {
      int v[3], d[3];
      bool loud = false;
      for (int a = 0; a < 3; a++) {
        int16_t raw = WIRE.read();
        raw |= WIRE.read() << 8;
        v[a] = raw / 16;
      }
      if (!haveBase) {
        for (int a = 0; a < 3; a++) base[a] = v[a];
        haveBase = true;
      }
      for (int a = 0; a < 3; a++) {
        d[a] = v[a] - (int)base[a];
        if (abs(d[a]) > tap.startMg) loud = true;
      }
      if (loud) {
        if (!active) {
          active = true;
          start = millis();
          peak[0] = peak[1] = peak[2] = 0;
          traceStart();
        }
        lastLoud = millis();
      }
      if (active) {
        if (g_traceCount < TRACE_LEN) {
          for (int a = 0; a < 3; a++) g_trace[g_traceCount][a] = d[a];
          g_traceCount++;
        }
        for (int a = 0; a < 3; a++)
          if (abs(d[a]) > abs(peak[a])) peak[a] = d[a];
        if (millis() - start > MAX_KNOCK_MS) { // too long for a knock: the box moved
          active = false;
          for (int a = 0; a < 3; a++) base[a] = v[a];
        } else if (millis() - lastLoud > (uint32_t)tap.quietMs) {
          active = false;
          onKnock(start, peak);
        }
      } else {
        for (int a = 0; a < 3; a++) base[a] += (v[a] - base[a]) / 64.0f;
      }
      for (int a = 0; a < 3; a++) g_ring[g_ringPos][a] = d[a];
      g_ringPos = (g_ringPos + 1) % TRACE_PRE;
    }
    finishGesture(active);
    vTaskDelay(2);
  }
}

} // namespace acceleration
