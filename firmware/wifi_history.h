#pragma once
#include <stdint.h>

namespace diag {
struct WifiHistory {
  bool associated = false;
  unsigned disconnects = 0;
  uint8_t reason = 0;
  uint64_t lostMs = 0, restoredMs = 0;

  void connected(uint64_t now) {
    if (!associated && disconnects) restoredMs = now;
    associated = true;
  }

  void disconnected(uint64_t now, uint8_t code) {
    // Failed attempts to join also emit DISCONNECTED. Preserve the original loss.
    if (!associated) return;
    associated = false;
    ++disconnects;
    reason = code;
    lostMs = now;
    restoredMs = 0;
  }
};
} // namespace diag
