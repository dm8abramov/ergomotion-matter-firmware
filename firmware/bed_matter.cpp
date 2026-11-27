#include "bed_matter.h"
#include "bed_bridge.h"
#include "diag.h"
#include "runtime_diag.h"
#include "position_control.h"
#include "ota.h"
#include "status_led.h"
#include <Arduino.h>
#include <Matter.h>
#include <Preferences.h>
#include <app/AttributeAccessInterfaceRegistry.h>
#include <app/AttributeValueEncoder.h>
#include <app/CommandHandlerInterfaceRegistry.h>
#include <app/reporting/reporting.h>
#include <app-common/zap-generated/cluster-objects.h>
#include <esp_event.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <platform/CommissionableDataProvider.h>
#include <app/server/Server.h>
#include <atomic>

// initArduino() asks this before setup(). Only an explicit, local request keeps
// BLE RAM for one boot. A reset or a power cycle returns to normal Matter operation.
namespace {
RTC_NOINIT_ATTR volatile uint32_t nextBootMode;
constexpr uint32_t pairWithBle = 0x45524742;
}
extern "C" bool bleInUse(void) {
  static const bool requested = [] {
    const bool use = esp_reset_reason() == ESP_RST_SW && nextBootMode == pairWithBle;
    nextBootMode = 0;
    return use;
  }();
  return requested;
}

// Matter preserves a saved AP when it enables the station. Select station-only
// after driver initialization and before the radio can advertise an SSID.
extern "C" esp_err_t __real_esp_wifi_start(void);
extern "C" esp_err_t __wrap_esp_wifi_start(void) {
  esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
  if (err != ESP_OK) return err;
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
  return __real_esp_wifi_start();
}

namespace bedmatter {
namespace {
using namespace chip::app;
using namespace chip::app::Clusters;
using Status = chip::Protocols::InteractionModel::Status;
MatterDimmableLight axes[2];
MatterOnOffPlugin switches[3];
char names[5][32] = {"Изголовье", "Ноги", "Ровно", "Невесомость", "Стоп кровати"};
PositionControl positioning;
std::atomic<bool> online{false}, cancelMotion{false}, started{false};
std::atomic<bool> inSession{false}, commissioned{false}, windowOpen{false};
std::atomic<unsigned> caseSessions{0};
std::atomic<uint32_t> completedAt{0};
char onboarding[12]{};

void disableWifiPowerSave(void*, esp_event_base_t, int32_t, void*) {
  if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) signalStatusError();
}

// CHIP serializes Invoke calls. The sketch services one request in its normal
// bus loop. Taking the same lock to cancel on timeout prevents a late start.
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
bool pending = false, accepted = false;
Channel requested = Channel::Stop;
uint8_t requestedLevel = 0;
Power requestedPower = Power::On;
uint32_t submitted = 0;
struct Feedback { uint16_t raw[2]; bool valid[2]; bool fresh; std::optional<Channel> preset; };
Feedback feedback{};
uint64_t lastTelemetry = 0;
uint8_t previousLevel[2]{};

// Reads and subscription reports must encode the same live state. The SDK
// still serves the other OnOff attributes (features, startup settings, etc.).
class OutletAttribute : public AttributeAccessInterface {
 public:
  explicit OutletAttribute(chip::EndpointId id) : AttributeAccessInterface(chip::MakeOptional(id), OnOff::Id), endpoint(id) {}
  const chip::EndpointId endpoint;
  bool on = false;

  CHIP_ERROR Read(const ConcreteReadAttributePath& path, AttributeValueEncoder& encoder) override {
    if (path.mAttributeId != OnOff::Attributes::OnOff::Id) return CHIP_NO_ERROR;
    return encoder.Encode(on);
  }
  void publish(bool value, bool confirm) {
    if (value == on && !confirm) return;
    on = value;
    MatterReportingAttributeChangeCallback(endpoint, OnOff::Id, OnOff::Attributes::OnOff::Id);
  }
};
std::optional<OutletAttribute> outlets[3];
StopOutletPulse stopPulse;
uint32_t confirmationAt = 0, confirmationDelay = 0;
std::optional<Channel> reportedPreset() {
  portENTER_CRITICAL(&mux);
  const auto preset = feedback.preset;
  portEXIT_CRITICAL(&mux);
  return preset;
}

void confirmOutlets(chip::System::Layer*, void*) {
  confirmationDelay = 0;
  reportOutlets(outlets, reportedPreset(), stopPulse.remaining(millis()) != 0, true);
}

void acknowledgeOutlets(Channel source, Power power) {
  const uint32_t now = millis();
  if (source == Channel::Stop) stopPulse.command(power, now);
  const uint32_t pulseLeft = stopPulse.remaining(now);
  reportOutlets(outlets, reportedPreset(), pulseLeft != 0, true);
  confirmationAt = now;
  // Stop publishes a distinct falling edge after InvokeResponse. Other commands
  // retain the pending release deadline even if a new preset has already started.
  confirmationDelay = pulseLeft ? pulseLeft : 100;
  chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Milliseconds32(confirmationDelay), confirmOutlets, nullptr);
}

bool submit(Channel channel, uint8_t level, Power power) {
  const uint32_t start = millis();
  portENTER_CRITICAL(&mux);
  requested = channel;
  requestedLevel = level;
  requestedPower = power;
  submitted = start;
  pending = true;
  portEXIT_CRITICAL(&mux);
  for (;;) {
    vTaskDelay(1);
    portENTER_CRITICAL(&mux);
    if (!pending) {
      const bool result = accepted;
      portEXIT_CRITICAL(&mux);
      return result;
    }
    if (millis() - start >= 100) {
      pending = false;
      portEXIT_CRITICAL(&mux);
      return false;
    }
    portEXIT_CRITICAL(&mux);
  }
}

class BedCommands : public CommandHandlerInterface {
 public:
  explicit BedCommands(chip::ClusterId cluster) : CommandHandlerInterface(chip::NullOptional, cluster) {}

  void InvokeCommand(HandlerContext& ctx) override {
    const auto id = ctx.mRequestPath.mEndpointId;
    int index = -1;
    for (int i = 0; i < 2; ++i) if (axes[i].getEndPointId() == id) index = i;
    for (int i = 0; i < 3; ++i) if (switches[i].getEndPointId() == id) index = 2 + i;
    if (index < 0) return;
    // HandleCommand returns InvalidCommand itself when a recognized payload cannot be decoded.
    Status result = Status::InvalidCommand;
    std::optional<uint8_t> commandLevel;
    auto reply = [&](Status status) {
      result = status;
      ctx.SetCommandHandled();
      ctx.mCommandHandler.AddStatus(ctx.mRequestPath, status);
    };
    if (!started.load() || ctx.mCommandHandler.GetSubjectDescriptor().authMode != chip::Access::AuthMode::kCase) {
      reply(Status::UnsupportedAccess);
      return;
    }
    auto send = [&](Channel channel, uint8_t level, Power power = Power::On) {
      const bool ok = submit(channel, level, power);
      if (ok && index < 2 && level) previousLevel[index] = level;
      reply(ok ? Status::Success : Status::Busy);
      const auto source = static_cast<Channel>(index);
      if (ok && (isPreset(channel) || channel == Channel::Stop)) {
        acknowledgeOutlets(source, power);
      } else if (!ok && source == Channel::Stop) {
        // Reconcile a controller that displayed On before receiving Busy.
        acknowledgeOutlets(source, Power::Off);
      }
    };
    const Channel channel = static_cast<Channel>(index);
    if (ctx.mRequestPath.mClusterId == LevelControl::Id && index < 2) {
      auto move = [&](HandlerContext&, const auto& data) {
        if (data.level == 255) reply(Status::ConstraintError);
        else {
          commandLevel = data.level;
          send(channel, data.level);
        }
      };
      HandleCommand<LevelControl::Commands::MoveToLevel::DecodableType>(ctx, move);
      HandleCommand<LevelControl::Commands::MoveToLevelWithOnOff::DecodableType>(ctx, move);
      auto stop = [&](HandlerContext&, const auto&) { send(Channel::Stop, 0); };
      HandleCommand<LevelControl::Commands::Stop::DecodableType>(ctx, stop);
      HandleCommand<LevelControl::Commands::StopWithOnOff::DecodableType>(ctx, stop);
    } else if (ctx.mRequestPath.mClusterId == OnOff::Id) {
      auto power = [&](Power operation) {
        if (isPreset(channel) || channel == Channel::Stop) {
          send(channel, 0, operation);
          return;
        }
        const bool on = operation == Power::Toggle ? !axes[index].getOnOff() : operation == Power::On;
        if (!on) send(channel, 0);
        else if (axes[index].getOnOff() || !previousLevel[index]) reply(Status::Success);
        else send(channel, previousLevel[index]);
      };
      HandleCommand<OnOff::Commands::On::DecodableType>(ctx, [&](auto&, const auto&) { power(Power::On); });
      HandleCommand<OnOff::Commands::Off::DecodableType>(ctx, [&](auto&, const auto&) { power(Power::Off); });
      HandleCommand<OnOff::Commands::Toggle::DecodableType>(ctx, [&](auto&, const auto&) { power(Power::Toggle); });
    }
    if (!ctx.mCommandHandled) reply(Status::UnsupportedCommand);
    diag::recordCommand(ctx.mCommandHandler.GetAccessingFabricIndex(), index, ctx.mRequestPath, result, commandLevel);
  }
};
BedCommands levels(LevelControl::Id), power(OnOff::Id);

bool identity(uint32_t& pin) {
  Preferences prefs;
  if (!prefs.begin("ergo-matter", false)) return false;
  pin = prefs.getUInt("pin", 0);
  if (!pin) {
    do { pin = 1 + esp_random() % 99999998; } while (!Matter.setSetupPasscode(pin));
    if (prefs.putUInt("pin", pin) != sizeof(pin)) return false;
  }
  const uint64_t chipMac = ESP.getEfuseMac();
  if (!chipMac) return false;
  char serialNumber[sizeof("ERGO-000000000000")];
  snprintf(serialNumber, sizeof(serialNumber), "ERGO-%012llX", static_cast<unsigned long long>(chipMac));
  return Matter.setSetupPasscode(pin) && Matter.setSetupDiscriminator(chipMac & 4095) &&
         Matter.setProductName("Ergomotion Bed") && Matter.setDeviceName("Ergomotion") &&
         Matter.setSerialNumber(serialNumber);
}
} // namespace

static void publishFeedback(chip::System::Layer*, void*);

bool begin() {
  if (!Matter.selectNetwork(MATTER_NETWORK_WIFI, !bleInUse())) return false;
  for (unsigned i = 0; i < 2; ++i) {
    if (!axes[i].begin(false, 1) || !axes[i].setTagList({MatterTags::Switches::createCustomTag(names[i])})) return false;
  }
  for (unsigned i = 0; i < 3; ++i) {
    if (!switches[i].begin(false) || !switches[i].setTagList({MatterTags::Switches::createCustomTag(names[i + 2])})) return false;
  }
  if (!bedbridge::begin(axes, switches, names)) return false;
  uint32_t expectedPin = 0;
  if (!identity(expectedPin)) return false;
  Matter.onEvent([](matterEvent_t event, const chip::DeviceLayer::ChipDeviceEvent* data) {
    // Keep only lifecycle events; the platform also forwards per-packet traffic.
    switch (event) {
      case MATTER_WIFI_CONNECTIVITY_CHANGE:
        diag::recordEvent(data->WiFiConnectivityChange.Result == chip::DeviceLayer::kConnectivity_Established
                              ? "matter.wifi_up" : "matter.wifi_down");
        break;
      case MATTER_COMMISSIONING_WINDOW_OPEN: diag::recordEvent("matter.window_open"); break;
      case MATTER_COMMISSIONING_WINDOW_CLOSED: diag::recordEvent("matter.window_closed"); break;
      case MATTER_COMMISSIONING_COMPLETE: diag::recordEvent("matter.commissioned"); break;
      case MATTER_FABRIC_REMOVED: diag::recordEvent("matter.fabric_removed"); break;
      case MATTER_SERVER_READY: diag::recordEvent("matter.ready"); break;
      default: break;
    }
    if (event == MATTER_FABRIC_WILL_BE_REMOVED) cancelMotion.store(true);
    if (event == MATTER_WIFI_CONNECTIVITY_CHANGE) {
      const bool connected = data->WiFiConnectivityChange.Result == chip::DeviceLayer::kConnectivity_Established;
      if (online.exchange(connected) && !connected) {
        cancelMotion.store(true);
        signalStatusError();
      }
    }
    if (event == MATTER_COMMISSIONING_WINDOW_OPEN) windowOpen.store(true);
    if (event == MATTER_COMMISSIONING_WINDOW_CLOSED) windowOpen.store(false);
    if (event == MATTER_SECURE_SESSION_ESTABLISHED &&
        static_cast<chip::Transport::SecureSession::Type>(data->SecureSessionEstablished.SecureSessionType) ==
            chip::Transport::SecureSession::Type::kCASE) {
      diag::recordEvent("matter.case_session", data->SecureSessionEstablished.FabricIndex);
      ++caseSessions;
      diag::sessionEstablished(data->SecureSessionEstablished.FabricIndex);
    }
    if (event == MATTER_COMMISSIONING_SESSION_STARTED) inSession.store(true);
    if (event == MATTER_COMMISSIONING_SESSION_STOPPED || event == MATTER_FAIL_SAFE_TIMER_EXPIRED ||
        event == MATTER_COMMISSIONING_COMPLETE) inSession.store(false);
    if (event == MATTER_COMMISSIONING_COMPLETE) completedAt.store(millis());
    if (event == MATTER_FABRIC_COMMITTED || event == MATTER_FABRIC_REMOVED ||
        event == MATTER_COMMISSIONING_COMPLETE) commissioned.store(Matter.isDeviceCommissioned());
  });
  // Matter owns the Wi-Fi driver and starts the station during network setup.
  if (!bleInUse() &&
      esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, disableWifiPowerSave, nullptr) != ESP_OK) {
    signalStatusError();
  }
  Matter.begin();
  if (!Matter.isStackStarted()) return false;
  esp_matter::lock::ScopedChipStackLock guard(portMAX_DELAY);
  diag::begin();
  uint32_t actualPin = 0;
  auto* provider = chip::DeviceLayer::GetCommissionableDataProvider();
  if (!provider || provider->GetSetupPasscode(actualPin) != CHIP_NO_ERROR || actualPin != expectedPin) {
    chip::Server::GetInstance().GetCommissioningWindowManager().CloseCommissioningWindow();
    return false;
  }
  auto& registry = CommandHandlerInterfaceRegistry::Instance();
  if (registry.RegisterCommandHandler(&levels) != CHIP_NO_ERROR ||
      registry.RegisterCommandHandler(&power) != CHIP_NO_ERROR) return false;
  for (unsigned i = 0; i < 3; ++i) {
    outlets[i].emplace(switches[i].getEndPointId());
    if (!AttributeAccessInterfaceRegistry::Instance().Register(&*outlets[i])) return false;
  }
  const String code = Matter.getManualPairingCode();
  if (code.length() != 11) return false;
  code.toCharArray(onboarding, sizeof(onboarding));
  commissioned.store(Matter.isDeviceCommissioned());
  online.store(Matter.isWiFiConnected());
  windowOpen.store(chip::Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen());
  started.store(true);
  publishFeedback(nullptr, nullptr);
  return true;
}

bool stackReady() { return started.load(); }
const char* pairingCode() { return stackReady() ? onboarding : ""; }
bool pairingActive() { return started.load() && (windowOpen.load() || inSession.load()); }
bool pairingInProgress() { return inSession.load(); }
uint64_t lastTelemetryMs() {
  portENTER_CRITICAL(&mux);
  const uint64_t timestamp = lastTelemetry;
  portEXIT_CRITICAL(&mux);
  return timestamp;
}
unsigned controllerSessionCount() { return caseSessions.load(); }
bool pairingBoot() { return bleInUse(); }

void requestPairing() {
  if (!started.load() || bleInUse() || inSession.load()) {
    signalStatusError();
    return;
  }
  if (!commissioned.load()) {
    nextBootMode = pairWithBle;
    ESP.restart();
    return;
  }
  if (chip::DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
    auto& server = chip::Server::GetInstance();
    auto& manager = server.GetCommissioningWindowManager();
    if (manager.IsCommissioningWindowOpen()) return;
    if (!server.GetFailSafeContext().IsFailSafeFullyDisarmed() ||
        manager.OpenBasicCommissioningWindow(chip::System::Clock::Seconds32(600),
            chip::CommissioningWindowAdvertisement::kDnssdOnly) != CHIP_NO_ERROR) signalStatusError();
  }, 0) != CHIP_NO_ERROR) signalStatusError();
}

// Compare against the live attributes. The SDK may have restored a stored
// level before the first telemetry report after a power cycle.
static void reportPower(MatterEndPoint& ep, bool on) {
  esp_matter_attr_val_t val{};
  constexpr auto attr = OnOff::Attributes::OnOff::Id;
  if (ep.getAttributeVal(OnOff::Id, attr, &val) && val.val.b != on) {
    val.val.b = on;
    ep.updateAttributeVal(OnOff::Id, attr, &val);
  }
}

// Runs under the CHIP lock. The bus loop never waits for a network operation.
static void publishFeedback(chip::System::Layer*, void*) {
  if (chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Milliseconds32(250),
          publishFeedback, nullptr) != CHIP_NO_ERROR) signalStatusError();
  if (!online.load()) return;
  portENTER_CRITICAL(&mux);
  const Feedback sample = feedback;
  portEXIT_CRITICAL(&mux);
  bedbridge::reportReachable(sample.fresh);
  const uint32_t now = millis();
  if (confirmationDelay && now - confirmationAt >= confirmationDelay) {
    chip::DeviceLayer::SystemLayer().CancelTimer(confirmOutlets, nullptr);
    confirmOutlets(nullptr, nullptr);
  } else {
    reportOutlets(outlets, sample.preset, stopPulse.remaining(now) != 0);
  }
  if (!sample.fresh) return;
  for (unsigned i = 0; i < 2; ++i) {
    if (!sample.valid[i]) continue;
    const uint8_t level = positionLevel(i, sample.raw[i]);
    if (!level) reportPower(axes[i], false);
    auto value = esp_matter_nullable_uint8(level ? level : 1);
    esp_matter_attr_val_t current{};
    constexpr auto attr = LevelControl::Attributes::CurrentLevel::Id;
    if (axes[i].getAttributeVal(LevelControl::Id, attr, &current) && current.val.u8 != value.val.u8)
      axes[i].updateAttributeVal(LevelControl::Id, attr, &value);
    if (level) reportPower(axes[i], true);
  }
}

bool active() { return positioning.active(); }

void poll(keeson::Control& c, uint64_t now, bool txReady) {
  if (bleInUse()) {
    const uint32_t completed = completedAt.load();
    if (millis() >= 900000 || (completed && millis() - completed >= 60000)) ESP.restart();
  }
  const bool ready = txReady && started.load() && online.load() && !bleInUse();
  const bool cancel = cancelMotion.exchange(false);
  positioning.tick(c, now, ready && !cancel);
  portENTER_CRITICAL(&mux);
  if (pending) {
    accepted = !cancel && millis() - submitted < 100 &&
               (requested == Channel::Stop || !lan::otaInProgress()) &&
               positioning.command(requested, requestedLevel, c, now, ready, requestedPower);
    pending = false;
  }
  feedback = {{c.head, c.foot}, {c.positionValid[0], c.positionValid[1]}, c.fresh(now), positioning.activePreset()};
  lastTelemetry = c.lastTelemetry;
  portEXIT_CRITICAL(&mux);
}
} // namespace bedmatter
