#pragma once
#include "control.h"
#include <cstdlib>
#include <optional>

namespace bedmatter {
enum class Channel { Head, Foot, Flat, ZeroG, Stop };
enum class Power { On, Off, Toggle };
inline bool isPreset(Channel channel) { return channel == Channel::Flat || channel == Channel::ZeroG; }

// The Stop outlet acknowledges a press briefly, independently of motor feedback.
class StopOutletPulse {
 public:
  static constexpr uint32_t durationMs = 350;

  uint32_t remaining(uint32_t now) {
    if (!pressedAt) return 0;
    const uint32_t elapsed = now - *pressedAt;
    if (elapsed < durationMs) return durationMs - elapsed;
    pressedAt.reset();
    return 0;
  }

  void command(Power power, uint32_t now) {
    if (power == Power::Off || (power == Power::Toggle && remaining(now))) pressedAt.reset();
    else pressedAt = now;
  }
 private:
  std::optional<uint32_t> pressedAt;
};

template <class Outlet>
void reportOutlets(Outlet (&outlets)[3], std::optional<Channel> preset, bool stopOn, bool confirm = false) {
  outlets[0]->publish(preset == Channel::Flat, confirm);
  outlets[1]->publish(preset == Channel::ZeroG, confirm);
  outlets[2]->publish(stopOn, confirm);
}

constexpr uint16_t travel[] = {22782, 15260};

inline uint8_t positionLevel(unsigned axis, uint16_t raw) {
  if (uint32_t(raw) * 200 < travel[axis]) return 0; // Below half a displayed percent.
  const uint8_t level = raw >= travel[axis] ? 254 : (uint32_t(raw) * 254 + travel[axis] / 2) / travel[axis];
  return level < 2 ? 2 : level; // Level 1 rounds to 0% in a whole-percent UI.
}

// Only the sketch task touches this controller or the physical transmitter.
class PositionControl {
  struct Axis {
    int goal = 0, best = 0, direction = 0;
    uint64_t progress = 0;
  } axes[2];
  bool tracking = false;
  std::optional<Channel> preset;
  bool flatComplete = false;
  uint64_t started = 0;
  using Control = keeson::Control;

  void releaseControl() {
    axes[0] = axes[1] = {};
    tracking = false;
  }
  void syncWithBed(const Control& c, uint64_t now) {
    if (active() && (!c.armed || c.phase == Control::Stopping)) releaseControl();
    // The native automatic flag can outlast travel. Turn the outlet off once
    // both lower limits are confirmed, while retaining the normal bus interlocks.
    if (preset == Channel::Flat && (!active() || c.phase == Control::Automatic) &&
        c.fresh(now) && c.flatRestReports == 3) flatComplete = true;
    // After a bus fault, await fresh evidence that the preset ended.
    if (preset && c.fresh(now) && c.atRest()) preset.reset();
  }
  bool halt(Control& c, uint64_t now, bool ready) {
    if (!ready || !c.fresh(now)) return false;
    c.halt(now, true);
    preset.reset();
    releaseControl();
    return true;
  }
 public:
  bool active() const { return tracking; }
  std::optional<Channel> activePreset() const { return flatComplete ? std::nullopt : preset; }

  bool command(Channel channel, uint8_t level, Control& c, uint64_t now, bool ready, Power power = Power::On) {
    c.tick(now);
    syncWithBed(c, now);
    if (channel == Channel::Stop) return halt(c, now, ready);
    if (isPreset(channel)) {
      const bool running = preset == channel;
      if (running && flatComplete) return true; // Already flat, waiting for the bus to go idle.
      const bool stop = power == Power::Off || (power == Power::Toggle && running);
      if (stop) return !running || halt(c, now, ready);
      if (running) return true; // A repeated On must not launch a second preset.
      if (preset || !c.atRest()) return halt(c, now, ready);
    }
    if (!ready || !c.fresh(now) || c.phase == Control::Stopping || level == 255) return false;
    if (!isPreset(channel) && !c.positionValid[channel == Channel::Head ? 0 : 1]) return false;
    if (preset || (active() && isPreset(channel))) return false;
    if (!active()) {
      if (!c.atRest() || !c.arm(now)) return false;
      tracking = true;
      started = now;
    }
    if (isPreset(channel)) {
      flatComplete = false;
      preset = channel;
      c.startPreset(now, channel == Channel::Flat ? 32 : 16);
    } else {
      const unsigned i = channel == Channel::Head ? 0 : 1;
      const int raw = i == 0 ? c.head : c.foot;
      const int target = (uint32_t(level) * travel[i] + 127) / 254;
      const int delta = target - raw;
      // Endpoints require full travel. Interior setpoints allow half a percent of travel.
      const int tolerance = level == 0 || level == 254 ? 0 : travel[i] / 200;
      const int direction = std::abs(delta) <= tolerance ? 0 : (delta > 0 ? 1 : -1);
      if (direction != axes[i].direction) {
        axes[i].progress = now;
        axes[i].best = raw;
      }
      axes[i].direction = direction;
      axes[i].goal = target - direction * tolerance;
    }
    tick(c, now, ready);
    return true;
  }

  void tick(Control& c, uint64_t now, bool ready) {
    if (!active() && !preset) return;
    c.tick(now);
    syncWithBed(c, now);
    if (!active()) return;
    if (!ready || now - started > Control::kMaxRunMs || (!preset && c.automaticActive)) {
      c.halt(now);
      releaseControl();
      return;
    }
    uint8_t bits = 0;
    for (unsigned i = 0; i < 2; ++i) {
      Axis& a = axes[i];
      if (!a.direction) continue;
      if (!c.positionValid[i]) {
        c.fail(now, "MATTER_POSITION_UNAVAILABLE");
        releaseControl();
        return;
      }
      const int raw = i == 0 ? c.head : c.foot;
      if ((a.goal - raw) * a.direction <= 0) { a.direction = 0; continue; }
      if ((raw - a.best) * a.direction > 0) {
        a.progress = now;
        a.best = raw;
      } else if (now - a.progress > 1500) {
        c.fail(now, "MATTER_NO_PROGRESS");
        releaseControl();
        return;
      }
      bits |= (a.direction > 0 ? 1 : 2) << (2 * i);
    }
    // Renew only from the sketch loop while feedback and Wi-Fi are healthy.
    if (bits != c.held || now - c.lastHeartbeat >= 100)
      c.setDirections(now, bits);
    if (!bits && c.atRest()) {
      c.stop(now, false);
      releaseControl();
    }
  }
};
} // namespace bedmatter
