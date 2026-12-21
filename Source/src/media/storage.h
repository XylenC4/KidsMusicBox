#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <FS.h>

// Music lives on the SD card only. Flash ("config" LittleFS partition) keeps the box settings
// and every per-folder setting. The only hidden folder on the card is /.camlog (camera log).
namespace storage {
bool begin();
fs::FS &media();  // the SD card (operations fail cleanly when no card is mounted)
fs::FS &config(); // flash
bool hasCard(); // mounted and not lent to a computer over USB
const char *name();

// Per-folder setting file in flash, e.g. folderConfigPath("/14", ".lights") = "/folders/14/.lights".
String folderConfigPath(const String &folder, const char *file);
bool isAudio(const String &name); // file types the player can decode
void list(const char *dirname, uint8_t levels);

uint64_t totalBytes();
uint64_t usedBytes();
inline uint64_t freeBytes() { return totalBytes() - usedBytes(); }

// Accepts only absolute paths without "..", and never the private /.config tree.
bool validPath(const String &path);
bool removeTree(const String &path);
void listJson(const String &path, JsonObject out);

// USB mass storage: while a computer has the card, the box must not touch its file system.
// Short SD jobs hold a CardUse; lending waits until there are none and refuses new ones.
bool lentToComputer();
void lend();          // no new card use from now on (hasCard() is false)
int cardUsers();      // jobs still running on the card
void takeBack();      // remount (the computer may have changed everything) and allow use again
bool acquire();       // false while lent or without a card
void release();
struct CardUse {
  bool ok;
  CardUse() : ok(acquire()) {}
  ~CardUse() { if (ok) release(); }
  CardUse(const CardUse &) = delete;
  CardUse &operator=(const CardUse &) = delete;
};

// How many songs a plate plays from this folder: 0 = continuous. Stored in flash.
int folderPlayCount(const String &folder);
// A display name for the folder, e.g. "Das Dschungelbuch" for /14. Stored in flash; "" = none.
String folderName(const String &folder);
bool setFolderName(const String &folder, const String &name);
bool setFolderPlayCount(const String &folder, int count);

// Audio book folders play in name order and continue where they stopped (even after power off).
bool folderAudiobook(const String &folder);
bool setFolderAudiobook(const String &folder, bool on); // switching off also forgets the bookmark
// Where an audio book stopped: file name inside the folder and seconds into it. false = none.
bool readBookmark(const String &folder, String &track, uint32_t &seconds);
bool saveBookmark(const String &folder, const String &track, uint32_t seconds); // "" track = forget
} // namespace storage
