// IMA/DVI ADPCM encoder, 16-bit PCM -> 4 bits per sample.
// Bit-compatible with Python's audioop.adpcm2lin(data, 2, None):
// state starts at (valpred=0, index=0), first sample goes in the HIGH nibble.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace adpcm {

static const int8_t kIndexTable[16] = {-1, -1, -1, -1, 2, 4, 6, 8,
                                       -1, -1, -1, -1, 2, 4, 6, 8};
static const int16_t kStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767};

struct Encoder {
  int valpred = 0;
  int index = 0;
  bool high = true;     // next nibble goes into the high half
  uint8_t pending = 0;

  // Encode n samples into out; returns bytes written. out needs n/2+1 bytes.
  size_t encode(const int16_t* in, size_t n, uint8_t* out) {
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
      int step = kStepTable[index];
      int diff = in[i] - valpred;
      int sign = diff < 0 ? 8 : 0;
      if (sign) diff = -diff;
      int delta = 0, vpdiff = step >> 3;
      if (diff >= step) { delta = 4; diff -= step; vpdiff += step; }
      step >>= 1;
      if (diff >= step) { delta |= 2; diff -= step; vpdiff += step; }
      step >>= 1;
      if (diff >= step) { delta |= 1; vpdiff += step; }
      valpred += sign ? -vpdiff : vpdiff;
      if (valpred > 32767) valpred = 32767;
      else if (valpred < -32768) valpred = -32768;
      delta |= sign;
      index += kIndexTable[delta];
      if (index < 0) index = 0;
      if (index > 88) index = 88;
      if (high) { pending = (delta << 4) & 0xF0; high = false; }
      else { out[w++] = (delta & 0x0F) | pending; high = true; }
    }
    return w;
  }
  // Flush a trailing half byte (odd sample count).
  size_t finish(uint8_t* out) {
    if (high) return 0;
    out[0] = pending; high = true;
    return 1;
  }
};

}  // namespace adpcm
