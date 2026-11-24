#pragma once
#include <stdint.h>

namespace keeson {
enum class LedSignal : uint8_t { Off, Power, Bed, Command, Error, Update, MatterPairing, MatterConnected, WifiOffline };

class StatusLed {
 public:
  void observeMatter(bool pairing, unsigned controllerSessions) {
    matterPairing = pairing;
    if (controllerSessions != lastControllerSessions) {
      enqueue(LedSignal::MatterConnected);
      lastControllerSessions = controllerSessions;
    }
  }

  LedSignal update(uint64_t now, bool bedFresh, bool sending, bool error, bool flashing, bool wifiDown = false) {
    if (error || (bedWasFresh && !bedFresh)) errorWaiting = true;
    if (bedFresh && !bedWasFresh) enqueue(LedSignal::Bed);
    bedWasFresh = bedFresh;

    if (flashing || sending) {
      if (shown == LedSignal::Error) errorWaiting = true;
      return shown = flashing ? LedSignal::Update : LedSignal::Command;
    }
    if (shown == LedSignal::Command || shown == LedSignal::Update) {
      nextChange = now + kGapMs;
      return shown = LedSignal::Off;
    }
    if (now < nextChange) return shown;
    if (shown != LedSignal::Off) {
      if (shown != LedSignal::Error && shown != LedSignal::MatterPairing) {
        first = (first + 1) % kCapacity;
        --count;
      }
      nextChange = now + kGapMs;
      return shown = LedSignal::Off;
    }
    if (errorWaiting) {
      errorWaiting = false;
      nextChange = now + 500;
      return shown = LedSignal::Error;
    }
    if (count) {
      nextChange = now + 1000;
      return shown = queue[first];
    }
    if (matterPairing) {
      nextChange = now + 500;
      return shown = LedSignal::MatterPairing;
    }
    // Only use idle time. Keep this recurring pulse out of the event queue.
    return wifiDown && now % 2000 < 150 ? LedSignal::WifiOffline : LedSignal::Off;
  }

 private:
  static constexpr unsigned kGapMs = 500, kCapacity = 8;
  LedSignal queue[kCapacity] = {LedSignal::Power};
  unsigned first = 0, count = 1;
  LedSignal shown = LedSignal::Off;
  bool bedWasFresh = false;
  bool errorWaiting = false;
  bool matterPairing = false;
  unsigned lastControllerSessions = 0;
  uint64_t nextChange = 0;

  void enqueue(LedSignal signal) {
    if (count < kCapacity) {
      queue[(first + count) % kCapacity] = signal;
      ++count;
    }
  }
};
} // namespace keeson

// May be called from the network task as well as from the main sketch.
void signalStatusError();
