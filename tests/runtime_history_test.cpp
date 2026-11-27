#include "runtime_history.h"
#include <cassert>

int main() {
  diag::LoopTiming loop;
  loop.tick(0);
  loop.tick(5);
  loop.tick(18005);
  loop.tick(18008);
  assert(loop.seen && loop.maxGapMs == 18000 && loop.maxEndMs == 18005 && loop.lastMs == 18008);

  diag::EventRing events;
  for (int i = 0; i < 45; ++i) events.add({uint64_t(i * 3), "wifi.disconnected", i});
  assert(events.count == 20);
  for (unsigned i = 0; i < events.count; ++i) {
    assert(events.oldestFirst(i).detail == int(i + 25));
    assert(events.oldestFirst(i).ms == (i + 25) * 3);
  }

  diag::LockTiming lock;
  lock.acquire(100);
  lock.busy(290);
  assert(lock.busyReports == 1 && lock.lastBusyHoldUs == 190 && lock.lastBusyOwnerObserved);
  lock.release(300);
  lock.busy(301);
  assert(lock.busyReports == 2 && lock.lastBusyUs == 301 && !lock.lastBusyOwnerObserved);
  lock.acquire(1000);
  lock.release(1010);
  assert(!lock.held && lock.maxUs == 200 && lock.maxStartUs == 100);
  lock.acquire(2000);
  lock.release(4000);
  assert(lock.maxUs == 2000 && lock.maxStartUs == 2000);
}
