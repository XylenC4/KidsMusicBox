#include "mp3_info.h"

namespace mp3_info {

static constexpr size_t SCAN_BYTES = 4096;

// kbit/s for MPEG-1 and MPEG-2/2.5, Layer III
static const uint16_t BITRATE_V1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
static const uint16_t BITRATE_V2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
static const uint32_t SAMPLE_RATE[3] = {44100, 48000, 32000};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

Info read(fs::FS &fs, const char *path) {
  Info info;
  File f = fs.open(path, "r");
  if (!f) return info;
  uint32_t size = f.size();
  info.dataEnd = size;

  uint8_t head[10];
  if (f.read(head, 10) == 10 && memcmp(head, "ID3", 3) == 0) {
    uint32_t tag = (head[6] & 0x7f) << 21 | (head[7] & 0x7f) << 14 | (head[8] & 0x7f) << 7 | (head[9] & 0x7f);
    info.dataStart = 10 + tag + ((head[5] & 0x10) ? 10 : 0);
  }
  if (size > 128) {
    uint8_t tail[3];
    f.seek(size - 128);
    if (f.read(tail, 3) == 3 && memcmp(tail, "TAG", 3) == 0) info.dataEnd = size - 128;
  }

  uint8_t *buf = (uint8_t *)malloc(SCAN_BYTES);
  if (!buf) {
    f.close();
    return info;
  }
  f.seek(info.dataStart);
  size_t n = f.read(buf, SCAN_BYTES);
  f.close();

  for (size_t i = 0; i + 4 <= n; i++) {
    if (buf[i] != 0xFF || (buf[i + 1] & 0xE0) != 0xE0) continue;
    int version = (buf[i + 1] >> 3) & 3; // 3 = MPEG-1, 2 = MPEG-2, 0 = MPEG-2.5
    int layer = (buf[i + 1] >> 1) & 3;   // 1 = Layer III
    int bitrateIndex = buf[i + 2] >> 4;
    int rateIndex = (buf[i + 2] >> 2) & 3;
    if (version == 1 || layer != 1 || bitrateIndex == 0 || bitrateIndex == 15 || rateIndex == 3) continue;

    bool mpeg1 = version == 3;
    bool mono = (buf[i + 3] >> 6) == 3;
    uint32_t sampleRate = SAMPLE_RATE[rateIndex] >> (mpeg1 ? 0 : (version == 2 ? 1 : 2));
    uint32_t samplesPerFrame = mpeg1 ? 1152 : 576;
    uint32_t bitrate = (mpeg1 ? BITRATE_V1 : BITRATE_V2)[bitrateIndex] * 1000;
    info.dataStart += i;

    // A Xing/Info or VBRI header carries the exact frame count, also for variable bitrate.
    size_t xing = i + 4 + (mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17));
    uint32_t frames = 0;
    if (xing + 12 <= n && (memcmp(buf + xing, "Xing", 4) == 0 || memcmp(buf + xing, "Info", 4) == 0) && (buf[xing + 7] & 1)) {
      frames = be32(buf + xing + 8);
    } else if (i + 36 + 18 <= n && memcmp(buf + i + 36, "VBRI", 4) == 0) {
      frames = be32(buf + i + 36 + 14);
    }

    if (frames) info.durationMs = (uint64_t)frames * samplesPerFrame * 1000 / sampleRate;
    else if (bitrate && info.dataEnd > info.dataStart) info.durationMs = (uint64_t)(info.dataEnd - info.dataStart) * 8000 / bitrate;
    break;
  }
  free(buf);
  return info;
}

} // namespace mp3_info
