#pragma once
#include <stddef.h>
#include <stdint.h>

namespace diag {
struct LoopTiming {
  bool seen = false;
  uint64_t lastMs = 0, maxGapMs = 0, maxEndMs = 0;
  void tick(uint64_t ms) {
    if (seen && ms - lastMs > maxGapMs) {
      maxGapMs = ms - lastMs;
      maxEndMs = ms;
    }
    lastMs = ms;
    seen = true;
  }
};

struct TimedEvent {
  uint64_t ms;
  const char* name;
  int detail;
};
struct EventRing {
  static constexpr unsigned capacity = 20;
  TimedEvent entries[capacity]{};
  unsigned next = 0, count = 0;
  void add(TimedEvent event) {
    entries[next] = event;
    next = (next + 1) % capacity;
    if (count < capacity) ++count;
  }
  const TimedEvent& oldestFirst(unsigned i) const {
    return entries[(next + capacity - count + i) % capacity];
  }
};

struct LockTiming {
  bool held = false;
  uint64_t sinceUs = 0, maxUs = 0, maxStartUs = 0;
  uint32_t busyReports = 0;
  uint64_t lastBusyUs = 0, lastBusyHoldUs = 0;
  bool lastBusyOwnerObserved = false;
  void busy(uint64_t us) {
    ++busyReports;
    lastBusyUs = us;
    lastBusyOwnerObserved = held;
    lastBusyHoldUs = held ? us - sinceUs : 0;
  }
  void acquire(uint64_t us) { sinceUs = us; held = true; }
  void release(uint64_t us) {
    if (held && us - sinceUs > maxUs) {
      maxUs = us - sinceUs;
      maxStartUs = sinceUs;
    }
    held = false;
  }
};
}
