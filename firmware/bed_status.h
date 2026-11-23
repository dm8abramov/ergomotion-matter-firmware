#pragma once
#include <stdint.h>

namespace bedbus {
// The CU358 broadcasts a 43-byte status frame, even when no command is pending.
// Keep the last 43 bytes so a corrupt header cannot hide the next valid frame.
class BedStatusScanner {
 public:
  void reset() { used = next = 0; }

  bool push(uint8_t value) {
    bytes[next] = value;
    next = (next + 1) % size;
    if (used < size) ++used;
    if (used != size || (*this)[0] != 40 || (*this)[1] != 7) return false;
    uint8_t sum = 0;
    for (uint8_t b : bytes) sum += b;
    return sum == 0xff;
  }

  uint8_t operator[](unsigned offset) const { return bytes[(next + offset) % size]; }
  uint16_t word(unsigned offset) const { return (*this)[offset] | (uint16_t((*this)[offset + 1]) << 8); }

 private:
  static constexpr unsigned size = 43;
  uint8_t bytes[size]{};
  unsigned used = 0, next = 0;
};
} // namespace bedbus
