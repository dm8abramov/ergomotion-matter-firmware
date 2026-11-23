#include "status_led.h"
#include "control.h"
#include <cassert>
#include <iostream>
#include <utility>
#include <vector>

using keeson::LedSignal;
using keeson::StatusLed;

int main() {
  using S = LedSignal;
  StatusLed led;
  using Edge = std::pair<unsigned, S>;
  std::vector<Edge> edges;
  S last = S::Off;
  for (unsigned ms = 0; ms <= 12000; ++ms) {
    const bool bed = ms >= 50 && (ms < 4500 || ms >= 4700);
    const bool sending = ms >= 6100 && ms < 6400;
    const auto signal = led.update(ms, bed, sending, ms == 6200 || ms == 6201, false);
    if (signal != last) edges.emplace_back(ms, signal);
    last = signal;
  }
  const std::vector<Edge> expected = {
    {0, S::Power}, {1000, S::Off}, {1500, S::Bed}, {2500, S::Off},
    {4500, S::Error}, {5000, S::Off},
    {5500, S::Bed}, {6100, S::Command}, {6400, S::Off},
    {6900, S::Error}, {7400, S::Off}, {7900, S::Bed}, {8900, S::Off}
  };
  assert(edges == expected);
  keeson::Control control;
  for (unsigned ms : {12500, 14000}) {
    control.fail(ms, "RX_GAP");
    assert(control.pendingFault);
    assert(led.update(ms, true, false, control.pendingFault, false) == S::Error);
    control.pendingFault = nullptr;
    for (unsigned t = ms + 1; t < ms + 500; ++t)
      assert(led.update(t, true, false, control.pendingFault, false) == S::Error);
    assert(led.update(ms + 500, true, false, control.pendingFault, false) == S::Off);
  }
  control.halt(16000);
  control.tick(17500);
  assert(control.pendingFault);
  StatusLed upload;
  assert(upload.update(0, false, false, false, false) == S::Power);
  for (unsigned ms : {20, 2000, 60000})
    assert(upload.update(ms, true, true, ms == 60000, true) == S::Update);
  assert(upload.update(60001, true, false, false, false) == S::Off);
  assert(upload.update(60501, true, false, false, false) == S::Error);
  StatusLed matter;
  edges.clear();
  last = S::Off;
  for (unsigned ms = 0; ms <= 14000; ++ms) {
    const bool pairing = ms >= 100 && ms < 4650;
    const unsigned sessions = (ms >= 4650) + (ms >= 10500);
    matter.observeMatter(pairing, sessions);
    const auto signal = matter.update(ms, false, ms >= 2700 && ms < 2900, ms == 2800, false);
    if (signal != last) edges.emplace_back(ms, signal);
    last = signal;
  }
  const std::vector<Edge> matterExpected = {
    {0, S::Power}, {1000, S::Off}, {1500, S::MatterPairing}, {2000, S::Off},
    {2500, S::MatterPairing}, {2700, S::Command}, {2900, S::Off},
    {3400, S::Error}, {3900, S::Off}, {4400, S::MatterPairing}, {4900, S::Off},
    {5400, S::MatterConnected}, {6400, S::Off},
    {10500, S::MatterConnected}, {11500, S::Off}
  };
  assert(edges == matterExpected);
  std::cout << "LED: boot, bed telemetry, Matter pairing and reconnection, faults, command and firmware update priority passed\n";
}
