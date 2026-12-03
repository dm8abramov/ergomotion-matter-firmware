#include "position_control.h"
#include <cassert>
#include <cstring>
#include <iostream>

using namespace bedmatter;
using keeson::Control;

struct Bed {
  Control c;
  PositionControl p;
  StopOutletPulse stopPulse;
  uint64_t ms = 100;
  Bed(uint16_t head = 0, uint16_t foot = 0) {
    c.observe(ms - 50, 0, false, head, foot);
    report(head, foot);
  }
  void report(uint16_t head, uint16_t foot, bool automatic = false) {
    ms += 100;
    c.observe(ms, 0, automatic, head, foot);
    p.tick(c, ms, true);
  }
  bool send(Channel ch, uint8_t level = 0, std::optional<Power> power = std::nullopt) {
    const bool ok = p.command(ch, level, c, ms, true, power);
    if (ch == Channel::Stop) stopPulse.command(ok ? power.value_or(Power::On) : Power::Off, ms);
    return ok;
  }
  bool outlet(Channel ch, Power power) { return send(ch, 0, power); }
  void packet(unsigned mask) {
    uint8_t out[8], expected[8];
    keeson::encodeCommand(mask, expected);
    assert(c.packet(out) && !memcmp(out, expected, 8));
    c.sent(out);
  }
  void quiet() { uint8_t out[8]; assert(!c.packet(out)); }
};

// Capture the OnOff values marked for a Matter report during the command itself.
struct OutletReport {
  std::optional<bool> value;
  void publish(bool on, bool confirm) {
    assert(confirm);
    value = on;
  }
};

void checkOutletConfirmation(Bed& bed, bool flatOn, bool zeroGOn, bool stopOn = false) {
  OutletReport flat, zeroG, stop;
  OutletReport* outlets[] = {&flat, &zeroG, &stop};
  reportOutlets(outlets, bed.p.activePreset(), bed.stopPulse.remaining(bed.ms) != 0, true);
  assert(flat.value == flatOn && zeroG.value == zeroGOn && stop.value == stopOn);
}

void checkAxisPower() {
  AxisPower axis;
  assert(axis.on(true) && !axis.resume(true)); // Raised by the remote before any Matter command.
  assert(!axis.on(false) && !axis.resume(false)); // No level to restore yet.
  axis.accepted(180);
  assert(!axis.resume(true));
  axis.accepted(0); // Off: the axis is descending and above zero.
  axis.reported(90, true);
  assert(!axis.on(true) && axis.resume(true) == 180);
  axis.reported(95, true); // Coasting up after Off interrupted a rise.
  axis.reported(70, false); // Held in place by a repeated Off.
  axis.reported(71, false); // Feedback jitter is not a remote rise.
  assert(!axis.on(true) && axis.resume(true) == 180);
  axis.reported(80, false); // Raised by the remote: On again.
  assert(axis.on(true) && !axis.resume(true));
  axis.accepted(0);
  axis.cancelOff(); // On holds the axis and clears the Off indication.
  assert(axis.on(true) && !axis.resume(true));
  axis.accepted(0);
  axis.reported(0, false); // Landed: Off is now the real state.
  assert(axis.resume(false) == 180);
  axis.reported(40, false); // Raised by the remote afterwards: On must not move it.
  assert(axis.on(true) && !axis.resume(true));
}

void checkRepeatedOff() {
  Bed b(12000, 0);
  for (int i = 0; i < 3; ++i) b.report(12000, 0);
  assert(b.send(Channel::Head, 0, Power::Off));
  b.packet(2);
  b.report(9000, 0);
  b.packet(2);
  assert(b.send(Channel::Head, 0, Power::Off)); // Second Off stops in place.
  b.packet(0);
  for (int i = 0; i < 4; ++i) b.report(8900, 0);
  b.quiet();
  assert(!b.p.active() && !b.c.armed);
  assert(b.send(Channel::Head, 0, Power::Off)); // Off at rest descends again.
  b.packet(2);
  assert(b.send(Channel::Head, 0)); // MoveToLevel(0) keeps descending.
  b.packet(2);
}

void checkOnDuringOff() {
  for (Channel section : {Channel::Head, Channel::Foot}) {
    const unsigned axis = section == Channel::Head ? 0 : 1;
    const unsigned down = 2U << (2 * axis);
    const Channel other = section == Channel::Head ? Channel::Foot : Channel::Head;
    const unsigned otherUp = section == Channel::Head ? 4 : 1;
    Bed bed(12000, 9000);
    assert(bed.send(section, 220)); // This target would raise the section if restored.
    assert(bed.send(other, 240));
    assert(bed.outlet(section, Power::Off));
    bed.packet(down | otherUp);
    const uint16_t head = axis == 0 ? 11000 : 13000;
    const uint16_t foot = axis == 0 ? 10000 : 8000;
    bed.report(head, foot);
    const uint16_t heldPosition = axis == 0 ? head : foot;
    assert(!bed.p.axisOn(axis, heldPosition));
    assert(bed.outlet(section, Power::On));
    bed.packet(otherUp);
    assert(bed.p.axisOn(axis, heldPosition));
    assert(bed.outlet(section, Power::On));
    bed.packet(otherUp); // A repeated On must not restart the held motor.
    bed.report(head, foot);
    bed.packet(otherUp);
  }

  Bed remote(8000, 0); // Raised by the remote, with no saved level to restore.
  assert(remote.outlet(Channel::Head, Power::Off));
  assert(remote.outlet(Channel::Head, Power::Toggle)); // Before the first down packet.
  remote.packet(0);
  for (int i = 0; i < 4; ++i) remote.report(8000, 0);
  remote.quiet();
  assert(remote.p.axisOn(0, remote.c.head) && !remote.p.active());

  Bed landed(8000, 0);
  assert(landed.send(Channel::Head, 180));
  assert(landed.outlet(Channel::Head, Power::Off));
  landed.packet(2);
  landed.report(5000, 0);
  assert(landed.outlet(Channel::Head, Power::On));
  landed.packet(0);
  for (int i = 0; i < 4; ++i) landed.report(4950, 0); // Allow for mechanical coast.
  landed.quiet();
  assert(landed.outlet(Channel::Head, Power::Off));
  landed.packet(2);
  landed.report(0, 0);
  landed.packet(0);
  for (int i = 0; i < 4; ++i) landed.report(0, 0);
  assert(landed.outlet(Channel::Head, Power::On));
  landed.packet(1);
  landed.report(8000, 0);
  landed.packet(1); // Restore the explicit target, above the intermediate hold.
  landed.report(16200, 0);
  landed.packet(0);
}

int main() {
  checkAxisPower();
  checkRepeatedOff();
  checkOnDuringOff();
  // Same feedback as a physical remote must never start motors on its own.
  Bed b;
  b.report(1500, 2000);
  b.quiet();
  assert(!b.send(Channel::Head, 127)); // moving without a local owner
  for (int i = 0; i < 3; ++i) b.report(1500, 2000);
  assert(b.send(Channel::Head, 127) && b.send(Channel::Foot, 254));
  b.packet(1 | 4);
  b.report(11550, 9500); // crossed the midpoint between two reports
  b.packet(4);
  b.report(11600, 15260);
  b.packet(0);
  for (int i = 0; i < 4; ++i) b.report(11600, 15260);
  assert(!b.p.active() && !b.c.armed);
  assert(positionLevel(1, 15260) == 254 && positionLevel(0, 11391) == 127);
  for (unsigned i = 0; i < 2; ++i) {
    for (uint16_t raw = 0; raw <= travel[i]; ++raw) {
      const auto level = positionLevel(i, raw);
      assert((level == 0) == (uint32_t(raw) * 200 < travel[i]));
      assert(level != 1);
    }
  }
  assert(b.send(Channel::Foot, 0));
  b.packet(8);
  b.report(11600, 1);
  b.packet(8);
  b.report(11600, 0);
  b.packet(0);

  Bed preset;
  assert(preset.outlet(Channel::ZeroG, Power::Toggle));
  assert(preset.p.activePreset() == Channel::ZeroG);
  preset.packet(16);
  preset.packet(0);
  assert(!preset.send(Channel::Head, 12));
  preset.report(12, 12, true);
  assert(preset.outlet(Channel::ZeroG, Power::On));
  assert(preset.outlet(Channel::Flat, Power::Off));
  preset.quiet(); // Duplicate On and Off for the other outlet send nothing.
  assert(preset.outlet(Channel::ZeroG, Power::Off));
  assert(preset.outlet(Channel::ZeroG, Power::Off));
  assert(!preset.p.activePreset());
  preset.report(50, 40, true);
  preset.packet(8); // interrupt only after a new advancing automatic status
  for (int i = 0; i < 3; ++i) { preset.report(50, 40); preset.packet(0); }
  preset.report(50, 40);
  preset.quiet();
  assert(!preset.p.active() && !preset.p.activePreset());

  for (Channel first : {Channel::Flat, Channel::ZeroG}) {
    const Channel other = first == Channel::Flat ? Channel::ZeroG : Channel::Flat;
    for (Channel pressed : {other, Channel::Stop}) {
      for (Power power : {Power::On, Power::Toggle, Power::Off}) {
        if (pressed != Channel::Stop && power == Power::Off) continue;
        Bed interrupted(600, 600);
        assert(interrupted.send(first));
        checkOutletConfirmation(interrupted, first == Channel::Flat, first == Channel::ZeroG);
        interrupted.packet(first == Channel::Flat ? 32 : 16);
        interrupted.packet(0);
        interrupted.report(550, 540, true);
        assert(interrupted.outlet(pressed, power));
        checkOutletConfirmation(interrupted, false, false, pressed == Channel::Stop && power != Power::Off);
        assert(!interrupted.p.activePreset() && !interrupted.p.active());
        interrupted.report(500, 480, true);
        interrupted.packet(8);
        for (int i = 0; i < 3; ++i) {
          interrupted.report(480, 450);
          interrupted.packet(0);
        }
        for (int i = 0; i < 5; ++i) interrupted.report(480, 450);
        interrupted.quiet(); // The other preset is never queued after stopping.
        checkOutletConfirmation(interrupted, false, false);
        assert(!interrupted.p.activePreset() && interrupted.send(other));
        interrupted.packet(other == Channel::Flat ? 32 : 16);
      }
    }
  }

  Bed manual;
  assert(manual.send(Channel::Head, 160));
  manual.packet(1);
  assert(manual.send(Channel::Flat));
  assert(!manual.p.active() && !manual.p.activePreset());
  for (int i = 0; i < 3; ++i) { manual.report(50, 0); manual.packet(0); }
  manual.quiet();

  Bed idleStop;
  // Controllers may send Off even when the bridge already reports Off.
  for (Power power : {Power::Off, Power::Off, Power::On, Power::Off, Power::Toggle}) {
    assert(idleStop.outlet(Channel::Stop, power));
    checkOutletConfirmation(idleStop, false, false, power != Power::Off);
    for (int i = 0; i < 3; ++i) idleStop.packet(0);
    idleStop.quiet();
  }
  idleStop.ms += StopOutletPulse::durationMs;
  checkOutletConfirmation(idleStop, false, false);
  idleStop.quiet(); // The automatic Off report is not a new button press.
  idleStop.ms += Control::kTelemetryMs;
  for (Power power : {Power::Off, Power::On, Power::Toggle}) {
    assert(!idleStop.outlet(Channel::Stop, power));
    idleStop.quiet();
  }

  StopOutletPulse pulse;
  const uint32_t nearWrap = UINT32_MAX - 99;
  pulse.command(Power::On, nearWrap);
  assert(pulse.remaining(0) == StopOutletPulse::durationMs - 100);
  pulse.command(Power::On, 50);
  assert(pulse.remaining(nearWrap + StopOutletPulse::durationMs) == 150);
  assert(pulse.remaining(50 + StopOutletPulse::durationMs) == 0);
  pulse.command(Power::Toggle, 600);
  assert(pulse.remaining(601) > 0);
  pulse.command(Power::Toggle, 602);
  assert(pulse.remaining(602) == 0);
  pulse.command(Power::On, 700);
  pulse.command(Power::Off, 701);
  assert(pulse.remaining(701) == 0);

  Bed early;
  assert(early.outlet(Channel::Flat, Power::On));
  assert(early.outlet(Channel::Flat, Power::Toggle)); // Cancel before the first transmit slot.
  for (int i = 0; i < 3; ++i) { early.report(0, 0); early.packet(0); }
  early.report(0, 0);
  assert(!early.p.activePreset());
  early.quiet();

  Bed physical;
  physical.report(10, 10, true);
  physical.report(25, 30, true);
  assert(physical.outlet(Channel::Flat, Power::Off));
  assert(physical.outlet(Channel::ZeroG, Power::Off));
  physical.quiet();
  assert(!physical.c.armed && physical.send(Channel::ZeroG));
  assert(!physical.p.activePreset());
  physical.report(38, 40, true);
  physical.packet(8);
  physical.report(38, 40);
  physical.packet(0);

  Bed finishing;
  finishing.report(10, 10, true);
  finishing.report(30, 30, true);
  assert(finishing.send(Channel::Stop));
  finishing.report(30, 30, false);
  finishing.packet(0); // preset stopped between request and the next bus slot

  Bed flat(3000, 3000);
  assert(flat.send(Channel::Flat));
  flat.packet(32);
  flat.packet(0);
  flat.report(2900, 2800, true);
  flat.report(1800, 1500, true);
  flat.report(500, 200, true);
  assert(flat.p.activePreset() == Channel::Flat); // Stays on throughout preset travel.
  flat.report(0, 0);
  assert(flat.p.activePreset() == Channel::Flat); // Wait for coast to end.
  for (int i = 0; i < 5; ++i) flat.report(0, 0);
  assert(!flat.p.active() && !flat.c.armed && !flat.p.activePreset());
  flat.quiet();
  assert(flat.outlet(Channel::ZeroG, Power::On));
  assert(flat.outlet(Channel::Flat, Power::Off)); // Late Off from the previous preset.
  flat.packet(16);

  Bed lowerLimit(300, 150);
  assert(lowerLimit.send(Channel::Flat));
  lowerLimit.packet(32);
  lowerLimit.packet(0);
  lowerLimit.report(150, 40, true);
  lowerLimit.report(80, UINT16_MAX, true);
  assert(lowerLimit.c.foot == 40 && !lowerLimit.c.positionValid[1]);
  for (int i = 0; i < 6; ++i) lowerLimit.report(0, UINT16_MAX, true);
  assert(lowerLimit.p.activePreset() == Channel::Flat); // Need both real lower limits.
  lowerLimit.report(0, 0, true);
  lowerLimit.report(0, 0, true);
  for (int i = 0; i < 50; ++i) lowerLimit.p.tick(lowerLimit.c, lowerLimit.ms + i, true);
  assert(lowerLimit.p.activePreset() == Channel::Flat); // Polls do not count as bed reports.
  lowerLimit.report(0, UINT16_MAX, true);
  lowerLimit.report(0, 0, true);
  lowerLimit.report(0, 0, true);
  assert(lowerLimit.p.activePreset() == Channel::Flat);
  lowerLimit.report(0, 0, true);
  assert(!lowerLimit.p.activePreset() && lowerLimit.p.active());
  assert(lowerLimit.outlet(Channel::Flat, Power::Toggle));
  lowerLimit.quiet();
  lowerLimit.report(UINT16_MAX, UINT16_MAX, true);
  assert(!lowerLimit.p.activePreset() && lowerLimit.c.head == 0 && lowerLimit.c.foot == 0);
  lowerLimit.report(0, 0);
  assert(!lowerLimit.p.active() && !lowerLimit.c.armed);
  lowerLimit.quiet();
  assert(lowerLimit.send(Channel::ZeroG) && lowerLimit.p.activePreset() == Channel::ZeroG);

  Bed missing(400, 0);
  missing.report(UINT16_MAX, 0);
  assert(!missing.send(Channel::Head, 200) && !missing.c.armed);
  missing.report(400, 0);
  assert(missing.send(Channel::Head, 200));
  missing.packet(1);
  missing.report(UINT16_MAX, 0);
  assert(!missing.c.armed && missing.c.pendingFault && !strcmp(missing.c.pendingFault, "MATTER_POSITION_UNAVAILABLE"));
  missing.packet(0);

  Bed noMotion;
  assert(noMotion.outlet(Channel::Flat, Power::On));
  noMotion.packet(32);
  noMotion.packet(0);
  for (int i = 0; i < 27; ++i) noMotion.report(0, 0);
  assert(noMotion.c.pendingFault && !strcmp(noMotion.c.pendingFault, "PRESET_NOT_OBSERVED"));
  for (int i = 0; i < 3; ++i) { noMotion.report(0, 0); noMotion.packet(0); }
  noMotion.report(0, 0);
  assert(!noMotion.p.activePreset());

  Bed lostFeedback;
  assert(lostFeedback.outlet(Channel::Flat, Power::On));
  lostFeedback.packet(32);
  lostFeedback.packet(0);
  lostFeedback.report(100, 100, true);
  lostFeedback.c.gap(lostFeedback.ms);
  lostFeedback.p.tick(lostFeedback.c, lostFeedback.ms, true);
  assert(lostFeedback.p.activePreset() == Channel::Flat); // Missing telemetry cannot prove rest.
  for (int i = 0; i < 3; ++i) { lostFeedback.report(100, 100); lostFeedback.packet(0); }
  lostFeedback.report(100, 100);
  assert(!lostFeedback.p.activePreset());

  Bed stale;
  assert(stale.send(Channel::Head, 254));
  stale.packet(1);
  for (int i = 0; i < 7; ++i) stale.p.tick(stale.c, stale.ms += 100, true);
  assert(!stale.p.active() && !stale.c.armed);
  assert(!stale.send(Channel::Head, 254));
  for (int i = 0; i < 3; ++i) { stale.report(80, 0); stale.packet(0); }
  stale.quiet();

  Bed stalled;
  assert(stalled.send(Channel::Foot, 200));
  stalled.packet(4);
  for (int i = 0; i < 17; ++i) stalled.report(0, 0);
  assert(!stalled.c.armed && stalled.c.pendingFault && !strcmp(stalled.c.pendingFault, "MATTER_NO_PROGRESS"));
  stalled.packet(0);

  Bed watchdog;
  assert(watchdog.send(Channel::Foot, 150));
  watchdog.packet(4);
  watchdog.ms += Control::kLeaseMs + 1;
  watchdog.report(0, 100);
  assert(!watchdog.c.armed && !watchdog.p.active());
  assert(watchdog.c.pendingFault && !strcmp(watchdog.c.pendingFault, "LEASE_EXPIRED"));
  for (int i = 0; i < 3; ++i) watchdog.packet(0);
  watchdog.quiet();

  Bed reconnect;
  assert(reconnect.send(Channel::Head, 254));
  reconnect.packet(1);
  reconnect.p.tick(reconnect.c, reconnect.ms + 1, false);
  for (int i = 0; i < 3; ++i) { reconnect.report(100, 0); reconnect.packet(0); }
  reconnect.quiet();
  assert(!reconnect.p.active());
  std::cout << "Matter bed control passed\n";
}
