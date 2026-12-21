#include "usb_drive.h"
#include <SD_MMC.h>
#include <sdmmc_cmd.h>
#include "tusb.h"
#include <soc/rtc_cntl_reg.h>
#include <soc/usb_serial_jtag_reg.h>
#include <USB.h>
#include <USBMSC.h>
#include <atomic>
#include <audio_utils/audio_utils.h>
#include <i2c/acceleration.h>
#include <i2c/charger.h>
#include <media/storage.h>
#include <mutex>
#include <settings/settings_manager.h>
#include <webserver/AsyncWebServer.h>

namespace usb_drive {

static USBMSC g_msc;
static bool g_enabled = false;
static sdmmc_card_t *g_card = nullptr;
static std::mutex g_ioLock; // a USB transfer and taking the card back never overlap

static std::atomic<bool> g_withComputer{false};
static std::atomic<bool> g_hostMounted{false};  // a computer has set the box up as a USB device
static std::atomic<bool> g_wantHandover{false}; // set on every new connection
static std::atomic<bool> g_ejected{false};      // the computer ejected the drive
static std::atomic<bool> g_giveBack{false};     // web button
static std::atomic<uint32_t> g_lastWrite{0}, g_lastIo{0};
static std::atomic<uint32_t> g_bytesRead{0}, g_bytesWritten{0};
// Time spent in the SD card itself, to tell card speed from USB speed on the Analyse data.
static std::atomic<uint32_t> g_sdReadUs{0}, g_sdWriteUs{0}, g_firstIo{0};
static uint32_t g_waitSince = 0, g_lentAt = 0;
// After the handover the box drops off the bus and comes back, so the computer meets a drive
// that already holds the card. Asked for "no medium" first, Linux stops looking ("Media removed,
// stopped polling") and Windows reports a problem with the drive.
static uint32_t g_reconnectAt = 0, g_reconnectUntil = 0;
static constexpr uint32_t RECONNECT_GAP_MS = 300, RECONNECT_WAIT_MS = 8000;
static const char *g_lastReturn = ""; // why the box got the card back last time

// Charge mode: the box only shows itself to a computer long enough to notice it, then leaves the
// bus ("hidden"), so no empty drive appears. The web page offers the handover while g_computer.
static std::atomic<bool> g_started{false}; // a computer set the box up (event, handled in loop)
static bool g_computer = false;           // a computer is (still) connected, as far as we know
static bool g_hidden = false;             // dropped off the bus on purpose
static bool g_drive = false;              // drive mode: hand the card over by itself
// Web "force" button: hand the card over even when no computer was noticed, and keep it there
// even if the power chip says USB power is gone (only eject, the web button or a USB disconnect
// take it back).
static std::atomic<bool> g_force{false};
static bool g_forceLent = false;

static bool vinGone(); // USB power gone for a few seconds

static constexpr uint32_t QUIET_BEFORE_GIVE_BACK_MS = 3000; // web button: no writes this long
static constexpr uint32_t NO_POWER_MS = 3000;               // unplugged: USB power gone this long

// SD_MMC keeps the card handle protected; a member pointer through a derived class reaches it
// without touching the object layout.
struct CardAccess : SDMMCFS {
  static sdmmc_card_t *get() { return SD_MMC.*(&CardAccess::_card); }
};

static int32_t onRead(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
  std::lock_guard<std::mutex> guard(g_ioLock);
  if (!g_withComputer || !g_card) return -1;
  uint32_t first = lba + offset / 512, count = bufsize / 512;
  uint32_t t0 = micros();
  if (sdmmc_read_sectors(g_card, buffer, first, count) != ESP_OK) return -1;
  g_sdReadUs += micros() - t0;
  if (!g_firstIo) g_firstIo = millis() | 1;
  g_lastIo = millis();
  g_bytesRead += bufsize;
  return bufsize;
}

static int32_t onWrite(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
  std::lock_guard<std::mutex> guard(g_ioLock);
  if (!g_withComputer || !g_card) return -1;
  uint32_t first = lba + offset / 512, count = bufsize / 512;
  uint32_t t0 = micros();
  if (sdmmc_write_sectors(g_card, buffer, first, count) != ESP_OK) return -1;
  g_sdWriteUs += micros() - t0;
  if (!g_firstIo) g_firstIo = millis() | 1;
  g_lastWrite = g_lastIo = millis();
  g_bytesWritten += bufsize;
  return bufsize;
}

static bool onStartStop(uint8_t powerCondition, bool start, bool loadEject) {
  (void)powerCondition;
  if (loadEject && !start) g_ejected = true; // "Eject" / "Safely remove" on the computer
  return true;
}

static void onUsbEvent(void *, esp_event_base_t base, int32_t id, void *) {
  if (base != ARDUINO_USB_EVENTS) return;
  if (id == ARDUINO_USB_STARTED_EVENT) {
    g_hostMounted = true;
    g_started = true;
  } else if (id == ARDUINO_USB_STOPPED_EVENT) {
    g_hostMounted = false;
  }
}

void begin() {
  if (settings::manager.usb.mode == "debug") {
    // The PHY choice lives in an RTC register that a software restart keeps: after running as a
    // drive, the socket would stay dead. Hand it back to the serial/JTAG unit.
    if (READ_PERI_REG(RTC_CNTL_USB_CONF_REG) & RTC_CNTL_SW_HW_USB_PHY_SEL) {
      CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
      CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
      SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    }
    Serial.println("[USB] Debugging mode: USB stays the serial/JTAG port");
    return;
  }
  g_drive = settings::manager.usb.mode == "drive";
  Serial.printf("[USB] %s mode: the serial log over USB ends here (switch to debugging on the web page)\n", g_drive ? "SD card drive" : "Charge");
  Serial.flush();
  uint32_t sectors = 0;
  if (storage::hasCard()) {
    g_card = CardAccess::get();
    sectors = g_card ? g_card->csd.capacity : 0; // the whole card (SD_MMC.numSectors() is only the FAT size)
  }
  g_msc.vendorID("MusicBox");
  g_msc.productID("SD card");
  g_msc.productRevision(FW_VERSION);
  g_msc.onRead(onRead);
  g_msc.onWrite(onWrite);
  g_msc.onStartStop(onStartStop);
  g_msc.mediaPresent(false); // only once the box has let go of the card
  g_msc.begin(sectors, 512);
  USB.onEvent(onUsbEvent);
  USB.productName("MusicBox");
  USB.manufacturerName("MusicBox");
  USB.begin();
  g_enabled = true;
}

bool enabled() { return g_enabled; }
bool withComputer() { return g_withComputer; }

bool offerOpen() { return !g_withComputer && !storage::lentToComputer() && g_computer && !g_drive; }

bool lendToComputerNow(String &why) {
  if (!g_enabled) {
    why = "the USB socket is in debugging mode";
    return false;
  }
  if (g_withComputer || storage::lentToComputer()) {
    why = "the computer already has the card";
    return false;
  }
  if (!g_computer) {
    why = "no computer is connected";
    return false;
  }
  if (!storage::hasCard()) {
    why = "there is no SD card in the box";
    return false;
  }
  g_wantHandover = true;
  return true;
}

bool forceLendToComputer(String &why) {
  if (!g_enabled) {
    why = "the USB socket is in debugging mode";
    return false;
  }
  if (g_withComputer) {
    why = "the computer already has the card";
    return false;
  }
  if (!storage::hasCard() && !storage::lentToComputer()) {
    why = "there is no SD card in the box";
    return false;
  }
  Serial.println("[USB] Forced: handing the SD card to the computer");
  g_force = true;
  g_wantHandover = true;
  return true;
}

void setMode(const String &mode) {
  settings::manager.usb.mode = mode;
  bool drive = mode == "drive";
  if (drive == g_drive || !g_enabled) return;
  g_drive = drive;
  Serial.printf("[USB] Now in %s mode\n", drive ? "SD card drive" : "charge");
  if (drive && g_computer && !g_withComputer) g_wantHandover = true; // what a new connection would do
}

bool giveBackToBox(bool force, String &why) {
  if (!g_withComputer) {
    why = "the box already has the card";
    return false;
  }
  uint32_t quiet = millis() - g_lastWrite;
  if (!force && g_lastWrite && quiet < QUIET_BEFORE_GIVE_BACK_MS) {
    why = "the computer is writing to the card right now";
    return false;
  }
  g_giveBack = true;
  return true;
}

static void lendToComputer() {
  if (!storage::lentToComputer()) {
    storage::lend(); // nothing new starts on the card
    audio_utils::releaseCard(); // stops playing and closes the file (waits for the audio task)
    g_waitSince = millis();
  }
  webserver::dropStaleUpload();
  if (storage::cardUsers() > 0) { // a camera log write or a web upload is still running
    static uint32_t loggedAt = 0;
    if (millis() - loggedAt > 5000) {
      loggedAt = millis();
      Serial.printf("[USB] Waiting for %d card job(s) before the computer gets the card\n", storage::cardUsers());
    }
    return;
  }
  g_card = CardAccess::get();
  g_ejected = false;
  g_giveBack = false;
  g_lastWrite = 0;
  g_withComputer = true;
  g_wantHandover = false;
  g_lentAt = millis();
  acceleration::pause(true);
  g_forceLent = g_force.exchange(false);
  g_msc.mediaPresent(true);
  g_hostMounted = false; // until the computer has set the box up again
  g_hidden = false;
  tud_disconnect();
  g_reconnectAt = millis() | 1;
  g_reconnectUntil = millis() + RECONNECT_WAIT_MS;
  Serial.println("[USB] SD card handed to the computer, reconnecting");
}

static void takeBack(const char *reason) {
  g_msc.mediaPresent(false); // the computer sees the card removed (if it still looks)
  {
    std::lock_guard<std::mutex> guard(g_ioLock); // waits for a transfer in progress
    g_withComputer = false;
  }
  g_lastReturn = reason;
  Serial.printf("[USB] Taking the card back: %s\n", reason);
  storage::takeBack();
  g_card = storage::hasCard() ? CardAccess::get() : nullptr;
  acceleration::pause(false);
}

static void hide() {
  g_hidden = true;
  g_hostMounted = false;
  tud_disconnect();
  Serial.println("[USB] Computer connected; the SD card stays in the box (charge mode)");
}

static uint32_t g_vinGoneSince = 0;
static bool vinGone() {
  auto power = charger::status();
  bool noPower = power.present && !power.charging;
  if (!noPower) g_vinGoneSince = 0;
  else if (!g_vinGoneSince) g_vinGoneSince = millis() | 1;
  return g_vinGoneSince && millis() - g_vinGoneSince > NO_POWER_MS;
}

void loop() {
  if (!g_enabled) return;
  if (g_reconnectAt && millis() - g_reconnectAt >= RECONNECT_GAP_MS) {
    g_reconnectAt = 0;
    tud_connect();
  }
  // While dropped off the bus on purpose, "not mounted" is expected.
  bool reconnecting = g_reconnectUntil && (int32_t)(millis() - g_reconnectUntil) < 0;
  if (g_reconnectUntil && (g_hostMounted && !g_reconnectAt)) g_reconnectUntil = 0; // back on
  // Unplugged: the computer can't say so over USB (no VBUS sensing on this board), but the power
  // chip sees its input go away.
  bool unplugged = vinGone();
  if (g_started.exchange(false) && !g_withComputer && !storage::lentToComputer() && !reconnecting) {
    g_computer = true;
    if (g_drive) g_wantHandover = true;
    else hide();
  }
  if (unplugged && (g_computer || g_hidden) && !g_withComputer) {
    g_computer = false;
    g_wantHandover = false;
    if (g_hidden) { // back on the bus, so the next computer is noticed
      g_hidden = false;
      tud_connect();
    }
  }
  if (!g_hidden && !g_hostMounted && !reconnecting && !g_withComputer && !storage::lentToComputer()) g_computer = false;

  if (g_withComputer) {
    if (g_ejected) takeBack("ejected on the computer");
    else if (g_giveBack) takeBack("web page button");
    else if (!g_hostMounted && !reconnecting) takeBack("USB disconnected");
    else if (unplugged && !g_forceLent) takeBack("USB cable unplugged");
    if (!g_withComputer) {
      g_forceLent = false;
      g_ejected = g_giveBack = false;
      g_wantHandover = false; // only a new connection (or the web button) lends it again
      g_computer = g_hostMounted && !unplugged;
      if (g_computer && !g_drive) hide(); // charge mode: offer it again on the web page
    }
    return;
  }
  bool present = g_hostMounted || g_hidden || g_force;
  if (storage::lentToComputer() && !present) { // gone before the handover was finished
    g_wantHandover = false;
    takeBack("USB disconnected before the handover");
    return;
  }
  if (g_wantHandover && present) {
    if (!storage::lentToComputer() && !storage::hasCard()) { // no card in the box
      g_wantHandover = false;
      return;
    }
    lendToComputer();
  }
}

void statusJson(JsonObject out) {
  out["mode"] = settings::manager.usb.mode;
  out["offer"] = offerOpen();
  out["enabled"] = g_enabled;
  out["connected"] = (bool)g_hostMounted;
  out["withComputer"] = (bool)g_withComputer;
  out["waiting"] = storage::lentToComputer() && !g_withComputer;
  if (g_withComputer) {
    out["lentSecondsAgo"] = (millis() - g_lentAt) / 1000;
    if (g_lastWrite) out["writeSecondsAgo"] = (millis() - g_lastWrite) / 1000;
  }
  out["readMB"] = g_bytesRead / 1048576;
  out["writtenMB"] = g_bytesWritten / 1048576;
  out["readKB"] = g_bytesRead / 1024;
  out["writtenKB"] = g_bytesWritten / 1024;
  out["sdReadMs"] = g_sdReadUs / 1000;
  out["sdWriteMs"] = g_sdWriteUs / 1000;
  if (*g_lastReturn) out["lastReturn"] = g_lastReturn;
}

} // namespace usb_drive
