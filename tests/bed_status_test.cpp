#include "bed_status.h"
#include <cassert>
#include <vector>

int main() {
  bedbus::BedStatusScanner bed;
  std::vector<uint8_t> status(43);
  status[0] = 40;
  status[1] = 7;
  status[18] = 0x56;
  status[19] = 0x13;
  status[20] = 0x34;
  status[21] = 0x12;
  status.back() = static_cast<uint8_t>(~(40 + 7 + 0x56 + 0x13 + 0x34 + 0x12));
  for (unsigned i = 0; i < 12; ++i) assert(!bed.push(status[i]));
  bed.reset();
  for (unsigned i = 12; i < status.size(); ++i) assert(!bed.push(status[i]));

  status.back() ^= 1;
  for (uint8_t b : status) assert(!bed.push(b));
  status.back() ^= 1;
  for (unsigned i = 0; i < 43; ++i) {
    assert(!bed.push(40));  // Shift the ring before each valid frame.
    for (unsigned j = 0; j < status.size(); ++j) assert(bed.push(status[j]) == (j + 1 == status.size()));
    assert(bed.word(18) == 0x1356 && bed.word(20) == 0x1234);
  }
}
