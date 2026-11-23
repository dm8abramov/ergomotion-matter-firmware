#pragma once
#include <stdint.h>

namespace bedmatter {
class ServiceButton {
 public:
  enum class Action { None, Restart, Pair };

  Action sample(bool down, uint32_t now) {
    if (down != rawDown) {
      rawDown = down;
      edgeAt = now;
    }
    if (down == stableDown || now - edgeAt < 30) return Action::None;
    stableDown = down;
    if (down) {
      pressedAt = edgeAt;
      pending = true;
    } else if (pending) {
      pending = false;
      const uint32_t duration = edgeAt - pressedAt;
      if (duration >= 5000) return Action::Pair;
      if (duration <= 1000) return Action::Restart;
    }
    return Action::None;
  }

 private:
  // A button held through power-up must be released before the first gesture.
  bool rawDown = true, stableDown = true, pending = false;
  uint32_t edgeAt = 0, pressedAt = 0;
};
} // namespace bedmatter
