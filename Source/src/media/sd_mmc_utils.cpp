#include "sd_mmc_utils.h"

namespace sd_mmc_utils {

bool begin() {
  if (!SD_MMC.setPins(SDMMC_SLOT_CLK, SDMMC_SLOT_CMD, SDMMC_SLOT_D0, SDMMC_SLOT_D1, SDMMC_SLOT_D2, SDMMC_SLOT_D3)) {
    Serial.println("[ERROR] SD_MMC pin change failed");
    return false;
  }

  // All four data lines are wired (schematic v1.2.2): try 4-bit at 40 MHz first, then the safe
  // 1-bit 20 MHz mode in case a card or the wiring doesn't cope.
  struct Mode { bool oneBit; int khz; const char *name; };
  static const Mode modes[] = {{false, SDMMC_FREQ_HIGHSPEED, "4-bit 40 MHz"}, {false, SDMMC_FREQ_DEFAULT, "4-bit 20 MHz"}, {true, SDMMC_FREQ_DEFAULT, "1-bit 20 MHz"}};
  const Mode *used = nullptr;
  for (auto &m : modes) {
    if (SD_MMC.begin("/sdcard", m.oneBit, false, m.khz) && SD_MMC.cardType() != CARD_NONE) {
      used = &m;
      break;
    }
    SD_MMC.end();
  }
  if (!used) {
    Serial.println("[INFO] No SD card mounted");
    return false;
  }
  Serial.printf("[INFO] SD card bus: %s\n", used->name);

  if (SD_MMC.cardType() == CARD_NONE) {
    SD_MMC.end();
    return false;
  }

  Serial.printf("SD_MMC card: %lluMB, %lluMB used\n", SD_MMC.cardSize() / (1024 * 1024), SD_MMC.usedBytes() / (1024 * 1024));
  return true;
}

} // namespace sd_mmc_utils
