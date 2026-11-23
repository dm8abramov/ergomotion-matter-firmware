#pragma once
#include <stdint.h>

namespace keeson {
constexpr unsigned kWireBaud = 38400;
constexpr unsigned kWireClock = 4000000;
constexpr unsigned kReleaseAdvanceUs = 8;
constexpr unsigned kWireBits = 8 * 11;

// 8E1, LSB first. A released open-drain line takes time to cross the
// receiver threshold. Advance rising edges only, keeping byte starts fixed.
template <typename Symbol>
void makeWireSymbols(const uint8_t (&packet)[8], Symbol (&out)[kWireBits / 2]) {
  bool level[kWireBits + 1] = {};
  for (unsigned i = 0; i < 8; ++i) {
    bool parity = false;
    for (unsigned bit = 0; bit < 8; ++bit) {
      const bool one = (packet[i] >> bit) & 1;
      level[i * 11 + 1 + bit] = one;
      parity ^= one;
    }
    level[i * 11 + 9] = parity;
    level[i * 11 + 10] = true;
  }
  level[kWireBits] = true; // Idle after the final stop bit.
  unsigned start = 0;
  for (unsigned bit = 0; bit < kWireBits; ++bit) {
    unsigned end = ((bit + 1) * kWireClock + kWireBaud / 2) / kWireBaud;
    if (!level[bit] && level[bit + 1]) end -= kReleaseAdvanceUs * (kWireClock / 1000000);
    auto &s = out[bit / 2];
    if ((bit & 1) == 0) {
      s.level0 = level[bit];
      s.duration0 = end - start;
    } else {
      s.level1 = level[bit];
      s.duration1 = end - start;
    }
    start = end;
  }
}
}  // namespace keeson
