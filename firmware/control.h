#pragma once
#include <stdint.h>

namespace keeson {
// Wire command bits: four directions, Zero-G=16, Flat=32.
inline void encodeCommand(uint8_t keys, uint8_t (&packet)[8]) {
  packet[0] = 5; packet[1] = 1; packet[2] = keys & 15;
  packet[3] = (keys & 16) ? 16 : 0; packet[4] = 0;
  packet[5] = (keys & 32) ? 8 : 0; packet[6] = 0;
  uint8_t sum = 0;
  for (int i = 0; i < 7; ++i) sum += packet[i];
  packet[7] = static_cast<uint8_t>(~sum);
}

class Control {
 public:
  enum Phase { Idle, Manual, PresetPress, PresetRelease, Automatic, Stopping };
  static constexpr uint64_t kLeaseMs = 650, kTelemetryMs = 600, kMaxRunMs = 30000;
  bool armed = false, ownsMotion = false, observedMoving = false;
  uint8_t held = 0, preset = 0, stopPackets = 0;
  Phase phase = Idle;
  const char* pendingFault = nullptr;
  uint64_t lastTelemetry = 0, lastHeartbeat = 0, runStarted = 0, stopStarted = 0;
  unsigned telemetryCount = 0;
  uint16_t head = 0, foot = 0;
  bool positionValid[2] = {};
  uint8_t flatRestReports = 0;
  bool sawAutomatic = false;
  enum class PresetStop { None, Requested, Verifying };
  PresetStop presetStop = PresetStop::None;
  bool automaticActive = false, advancingPreset = false;
  uint8_t stillReports = 0;
  static constexpr uint64_t kAdjacentReportMs = 250;
  uint64_t lastPositionChange = 0;
  uint64_t releaseBegan = 0;

  bool fresh(uint64_t now) const { return telemetryCount >= 2 && now - lastTelemetry <= kTelemetryMs; }
  bool atRest() const { return phase == Idle && !held && !ownsMotion && !observedMoving && !stopPackets; }
  void observe(uint64_t now, uint8_t directions, bool automatic, uint16_t h, uint16_t f,
               bool remotePresetPressed = false) {
    const bool adjacent = telemetryCount && now > lastTelemetry && now - lastTelemetry <= kAdjacentReportMs;
    // CU358 can send 0xffff between zero readings at the lower limit.
    // Keep the last measured position of that axis until a valid reading arrives.
    positionValid[0] = h != UINT16_MAX;
    positionValid[1] = f != UINT16_MAX;
    if (!positionValid[0]) h = head;
    if (!positionValid[1]) f = foot;
    const bool bothValid = positionValid[0] && positionValid[1];
    if (!adjacent || !bothValid || h || f || directions || remotePresetPressed) {
      flatRestReports = 0;
    } else if (flatRestReports < 3) {
      ++flatRestReports;
    }
    const bool changed = telemetryCount && (h != head || f != foot);
    if (changed) lastPositionChange = now;
    if (presetStop == PresetStop::Requested && (!adjacent || (automaticActive && !automatic) ||
                                                directions || remotePresetPressed)) {
      presetStop = PresetStop::Verifying;
    }
    advancingPreset = adjacent && automaticActive && automatic && changed && !directions && !remotePresetPressed;
    automaticActive = automatic;
    if (presetStop != PresetStop::None) {
      if (!adjacent || !bothValid || automatic || directions || remotePresetPressed || changed) stillReports = 0;
      else if (stillReports < 3) ++stillReports;
      if (!stopPackets && stillReports == 3) finishStop();
    }
    head = h; foot = f; lastTelemetry = now; ++telemetryCount;
    observedMoving = directions || automatic || (lastPositionChange && now - lastPositionChange < 250);
    // Keep disconnect/watchdog stops effective while a released drive is coasting.
    if (phase == Idle && !stopPackets && ownsMotion && adjacent && !observedMoving && now - releaseBegan >= kAdjacentReportMs) {
      ownsMotion = false;
    }
    if (phase == Automatic) {
      sawAutomatic |= automatic;
      if (sawAutomatic && !observedMoving) { phase = Idle; ownsMotion = false; }
      // An unaccepted preset is reported rather than assumed to be running forever.
      if (!sawAutomatic && now - runStarted > 2500) fail(now, "PRESET_NOT_OBSERVED");
    }
  }
  bool arm(uint64_t now) {
    if (armed || phase == Stopping || !fresh(now)) return false;
    armed = true;
    held = preset = 0; phase = Idle; ownsMotion = false;
    lastHeartbeat = now; return true;
  }
  void stop(uint64_t now, bool force) {
    if (presetStop == PresetStop::Requested) presetStop = PresetStop::Verifying;
    const bool needed = force || stopPackets || ownsMotion || phase == Manual || phase == PresetPress || phase == PresetRelease;
    armed = false;
    held = 0;
    preset = 0;
    if (needed && phase != Stopping) { stopPackets = 3; stopStarted = now; phase = Stopping; }
    else if (!needed && phase != Stopping) phase = Idle;
  }
  void halt(uint64_t now, bool stopObservedPreset = false) {
    tick(now);
    // A dedicated STOP may also interrupt an externally started preset when
    // two adjacent reports already prove it is advancing. packet() requires
    // another advancing report after the request before sending the interrupt.
    const bool allowInterrupt = fresh(now) && (armed || (stopObservedPreset && automaticActive && advancingPreset));
    const bool checkPreset = automaticActive || phase == PresetRelease || phase == Automatic;
    if (phase == Stopping) {
      armed = false;
      held = 0;
      if (presetStop != PresetStop::None) return;
    } else {
      stop(now, true);
    }
    if (checkPreset) {
      presetStop = allowInterrupt ? PresetStop::Requested : PresetStop::Verifying;
      stillReports = 0;
    }
  }
  void finishStop() {
    phase = Idle;
    ownsMotion = false;
    presetStop = PresetStop::None;
  }
  void fail(uint64_t now, const char* reason) { pendingFault = reason; stop(now, false); }
  void gap(uint64_t now) { fail(now, "RX_GAP"); telemetryCount = 0; observedMoving = true; }
  void startPreset(uint64_t now, uint8_t command) {
    preset = command;
    phase = PresetPress;
    runStarted = now;
    sawAutomatic = false;
    flatRestReports = 0;
  }
  void setDirections(uint64_t now, uint8_t directions) {
    // The positioning loop checks the watchdog before renewing the command.
    if (!armed || phase == Stopping || directions > 15 ||
        (directions & 3) == 3 || (directions & 12) == 12) return;
    lastHeartbeat = now;
    if (directions == held) return;
    held = directions;
    if (directions) {
      if (phase != Manual) runStarted = now;
      phase = Manual;
      preset = 0;
    } else {
      phase = Idle;
      releaseBegan = now;
      stopPackets = 1;
    }
  }
  void tick(uint64_t now) {
    if (phase != Stopping && stopPackets && now - releaseBegan > 1000) fail(now, "STOP_NOT_SENT");
    if (armed && now - lastHeartbeat > kLeaseMs) fail(now, "LEASE_EXPIRED");
    if (armed && !fresh(now)) fail(now, "STALE_TELEMETRY");
    if (armed && (ownsMotion || phase == Manual) && now - runStarted > kMaxRunMs) fail(now, "MAX_RUN_TIME");
    if (phase == Stopping && now - stopStarted > (stopPackets ? 1000u : 1500u)) {
      pendingFault = stopPackets ? "STOP_NOT_SENT" : "PRESET_STOP_UNCONFIRMED";
      finishStop(); stopPackets = 0;
      armed = false; held = 0;
    }
  }
  bool packet(uint8_t (&out)[8]) const {
    if (stopPackets) {
      // A direction can start manual travel at rest. Use it only in a new
      // status slot showing the same automatic cycle is still advancing.
      const bool interrupt = presetStop == PresetStop::Requested && advancingPreset &&
          lastTelemetry > stopStarted && lastTelemetry - stopStarted <= 400;
      encodeCommand(interrupt ? 8 : 0, out);
      return true;
    }
    if (!armed) return false;
    if (phase == Manual && (held & 15)) { encodeCommand(held, out); return true; }
    if (phase == PresetPress) { encodeCommand(preset, out); return true; }
    if (phase == PresetRelease) { encodeCommand(0, out); return true; }
    return false;
  }
  void sent(const uint8_t (&packet)[8]) {
    // A manual release takes one bus slot. Any new held keys follow in the next slot.
    if (phase != Stopping && stopPackets) { --stopPackets; return; }
    if (phase == Stopping) {
      if (packet[2] == 8) {
        presetStop = PresetStop::Verifying;
        stopPackets = 3;
      } else if (--stopPackets == 0) {
        if (presetStop == PresetStop::None || stillReports == 3) finishStop();
        else presetStop = PresetStop::Verifying;
      }
    } else {
      ownsMotion = true;
      if (phase == PresetPress) phase = PresetRelease;
      else if (phase == PresetRelease) phase = Automatic;
    }
  }
};
} // namespace keeson
