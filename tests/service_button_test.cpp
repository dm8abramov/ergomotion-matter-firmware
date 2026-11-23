#include "service_button.h"
#include <cassert>

using bedmatter::ServiceButton;
using Action = ServiceButton::Action;

int main() {
  ServiceButton button;
  auto edge = [&](bool down, uint32_t at, Action expected) {
    assert(button.sample(down, at) == Action::None);
    assert(button.sample(down, at + 29) == Action::None);
    assert(button.sample(down, at + 30) == expected);
    assert(button.sample(down, at + 31) == Action::None);
  };

  assert(button.sample(true, 0) == Action::None);
  edge(false, 8000, Action::None); // Held at power-up.
  assert(button.sample(true, 8100) == Action::None);
  assert(button.sample(false, 8110) == Action::None);
  edge(true, 8200, Action::None);
  assert(button.sample(false, 8250) == Action::None);
  assert(button.sample(true, 8260) == Action::None);
  edge(false, 8280, Action::Restart);

  auto gesture = [&](uint32_t at, uint32_t duration, Action expected) {
    edge(true, at, Action::None);
    edge(false, at + duration, expected);
  };
  gesture(9000, 1000, Action::Restart);
  gesture(11000, 1001, Action::None);
  gesture(13000, 4999, Action::None);
  gesture(19000, 5000, Action::Pair);
  gesture(UINT32_MAX - 1000, 7000, Action::Pair);
}
