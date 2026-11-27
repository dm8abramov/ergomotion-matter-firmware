#include "diag.h"
#include "runtime_diag.h"
#include "bed_matter.h"
#include "wifi_history.h"
#include <WiFi.h>
#include <algorithm>
#include <atomic>
#include <app/InteractionModelEngine.h>
#include <app/server/Server.h>
#include <app-common/zap-generated/cluster-objects.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <lib/support/StringBuilder.h>

namespace diag {
namespace {
using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;
using Status = Protocols::InteractionModel::Status;

portMUX_TYPE wifiMux = portMUX_INITIALIZER_UNLOCKED;
WifiHistory wifiHistory;
std::atomic<bool> watchingWifi{false};
std::atomic<bool> wifiDown{false};

void wifiEvent(void*, esp_event_base_t, int32_t id, void* data) {
  if (id == WIFI_EVENT_STA_START) recordEvent("wifi.start");
  if (id == WIFI_EVENT_STA_STOP) recordEvent("wifi.stop");
  if (id != WIFI_EVENT_STA_CONNECTED && id != WIFI_EVENT_STA_DISCONNECTED) return;
  const uint64_t now = esp_timer_get_time() / 1000;
  const bool connected = id == WIFI_EVENT_STA_CONNECTED;
  portENTER_CRITICAL(&wifiMux);
  if (connected) wifiHistory.connected(now);
  else wifiHistory.disconnected(now, static_cast<wifi_event_sta_disconnected_t*>(data)->reason);
  portEXIT_CRITICAL(&wifiMux);
  if (connected) recordEvent("wifi.connected");
  else recordEvent("wifi.disconnected", static_cast<wifi_event_sta_disconnected_t*>(data)->reason);
  wifiDown.store(!connected);
}

void ipEvent(void*, esp_event_base_t, int32_t id, void* data) {
  if (id == IP_EVENT_STA_GOT_IP) recordEvent("ip.got_v4");
  if (id == IP_EVENT_STA_LOST_IP) recordEvent("ip.lost_v4");
  if (id == IP_EVENT_GOT_IP6 && static_cast<ip_event_got_ip6_t*>(data)->esp_netif ==
                                  esp_netif_get_handle_from_ifkey("WIFI_STA_DEF")) recordEvent("ip.got_v6");
}

const char* resetName() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    case ESP_RST_EFUSE: return "efuse";
    case ESP_RST_PWR_GLITCH: return "power_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default: return "unknown";
  }
}

struct Activity {
  FabricIndex index = kUndefinedFabricIndex;
  uint64_t sessionMs = 0, commandMs = 0;
  unsigned channel = 0;
  ConcreteCommandPath path{};
  Status result = Status::Success;
  std::optional<uint8_t> level;
};
Activity history[CHIP_CONFIG_MAX_FABRICS]{};

Activity* findActivity(FabricIndex index) {
  for (auto& item : history) if (item.index == index) return &item;
  return nullptr;
}

Activity* allocateActivity(FabricIndex index) {
  if (index == kUndefinedFabricIndex) return nullptr;
  if (auto* existing = findActivity(index)) return existing;
  auto* available = findActivity(kUndefinedFabricIndex);
  if (available) available->index = index;
  return available;
}

class FabricEvents : public FabricTable::Delegate {
  void OnFabricRemoved(const FabricTable&, FabricIndex index) override {
    if (auto* item = findActivity(index)) *item = {};
  }
} fabricEvents;

struct FabricSnapshot {
  uint16_t vendor = 0;
  int subscriptions = 0;
  Activity activity;
};
struct Snapshot {
  FabricSnapshot fabrics[CHIP_CONFIG_MAX_FABRICS];
  size_t count = 0;
  Dnssd::CommissioningMode window = Dnssd::CommissioningMode::kDisabled;
  bool pairing = false;
};

// Called under the CHIP lock. Only copy fixed-size state here; send the response after unlocking.
void snapshot(Snapshot& out) {
  auto& server = chip::Server::GetInstance();
  out.window = server.GetCommissioningWindowManager().GetCommissioningMode();
  out.pairing = bedmatter::pairingInProgress();
  auto& table = server.GetFabricTable();
  auto& engine = *InteractionModelEngine::GetInstance();
  constexpr auto subscribe = ReadHandler::InteractionType::Subscribe;
  // The engine counts subscriptions still negotiating. The scheduler registers established ones.
  const auto* scheduler = server.GetReportScheduler();
  const bool allEstablished = scheduler && engine.GetNumActiveReadHandlers(subscribe) == scheduler->GetNumReadHandlers();
  const auto pending = table.GetPendingNewFabricIndex();
  for (const auto& fabric : table) {
    const auto index = fabric.GetFabricIndex();
    if (index == pending) continue;
    auto& row = out.fabrics[out.count++];
    row.vendor = fabric.GetVendorId();
    if (auto* item = findActivity(index)) row.activity = *item;
    row.activity.index = index;
    const int count = engine.GetNumActiveReadHandlers(subscribe, index);
    row.subscriptions = allEstablished || count == 0 ? count : -1;
  }
}

const char* commandName(const ConcreteCommandPath& path) {
  if (path.mClusterId == LevelControl::Id) {
    switch (path.mCommandId) {
      case LevelControl::Commands::MoveToLevel::Id: return "MoveToLevel";
      case LevelControl::Commands::MoveToLevelWithOnOff::Id: return "MoveToLevelWithOnOff";
      case LevelControl::Commands::Stop::Id: return "Stop";
      case LevelControl::Commands::StopWithOnOff::Id: return "StopWithOnOff";
    }
  } else if (path.mClusterId == OnOff::Id) {
    switch (path.mCommandId) {
      case OnOff::Commands::On::Id: return "On";
      case OnOff::Commands::Off::Id: return "Off";
      case OnOff::Commands::Toggle::Id: return "Toggle";
    }
  }
  return "Unknown";
}

const char* resultName(Status result) {
  switch (result) {
    case Status::Success: return "Success";
    case Status::Busy: return "Busy";
    case Status::ConstraintError: return "ConstraintError";
    case Status::InvalidCommand: return "InvalidCommand";
    case Status::UnsupportedCommand: return "UnsupportedCommand";
    default: return "Unknown";
  }
}

void writeAge(StringBuilderBase& json, uint64_t now, uint64_t timestamp, unsigned unitMs) {
  if (timestamp) json.AddFormat("%llu", (unsigned long long)((now - timestamp) / unitMs));
  else json.Add("null");
}

void writeFabric(StringBuilderBase& json, const FabricSnapshot& row, uint64_t now) {
  const auto& item = row.activity;
  const char* vendor = "null";
  if (row.vendor == VendorId::Apple) vendor = "\"Apple\"";
  if (row.vendor == 0x132f) vendor = "\"Yandex\"";
  json.AddFormat("{\"admin_vendor\":%s,\"admin_vendor_id\":\"0x%04X\",\"fabric_index\":%u,\"active_subscriptions\":",
                 vendor, unsigned(row.vendor), unsigned(item.index));
  if (row.subscriptions >= 0) json.Add(row.subscriptions);
  else json.Add("null");
  json.Add(",\"last_session_established_ago_s\":");
  writeAge(json, now, item.sessionMs, 1000);
  json.Add(",\"last_command\":");
  if (item.commandMs) {
    constexpr const char* endpoints[] = {"head", "foot", "flat", "zero_g", "stop"};
    json.Add("{\"ago_s\":");
    writeAge(json, now, item.commandMs, 1000);
    json.AddFormat(",\"endpoint\":\"%s\",\"command\":\"%s\",\"result\":\"%s\"",
                   endpoints[item.channel], commandName(item.path), resultName(item.result));
    if (item.level) json.AddFormat(",\"target_percent\":%u", (*item.level * 100u + 127u) / 254u);
    json.Add("}");
  } else json.Add("null");
  json.Add("}");
}

const char* wifiPowerSaveMode() {
  wifi_ps_type_t mode;
  if (esp_wifi_get_ps(&mode) == ESP_OK) {
    switch (mode) {
      case WIFI_PS_NONE: return "\"WIFI_PS_NONE\"";
      case WIFI_PS_MIN_MODEM: return "\"WIFI_PS_MIN_MODEM\"";
      case WIFI_PS_MAX_MODEM: return "\"WIFI_PS_MAX_MODEM\"";
    }
  }
  return "null";
}

using Report = StringBuilder<992 + 320 * CHIP_CONFIG_MAX_FABRICS>;

// Both transports report the same snapshot. Keep the onboarding code out of USB diagnostic logs.
const char* buildReport(Report& json, bool usb) {
  Snapshot state{};
  const bool started = bedmatter::stackReady();
  const bool haveMatter = started && DeviceLayer::PlatformMgr().TryLockChipStack();
  if (started && !haveMatter) matterBusy();
  if (haveMatter) {
    snapshot(state);
    DeviceLayer::PlatformMgr().UnlockChipStack();
  }

  const uint64_t telemetry = bedmatter::lastTelemetryMs();
  portENTER_CRITICAL(&wifiMux);
  const WifiHistory wifi = wifiHistory;
  const uint64_t now = esp_timer_get_time() / 1000;
  portEXIT_CRITICAL(&wifiMux);
  wifi_ap_record_t ap{};
  const bool hasRssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  json.Add(usb ? "{\"type\":\"diag\"," : "{");
  json.AddFormat("\"schema_version\":2,\"uptime_s\":%llu,\"reset_reason\":\"%s\",\"wifi_rssi_dbm\":",
                 (unsigned long long)(now / 1000), resetName());
  if (hasRssi) json.Add(int(ap.rssi));
  else json.Add("null");
  wifi_mode_t mode;
  json.Add(",\"wifi_softap_enabled\":");
  if (esp_wifi_get_mode(&mode) != ESP_OK) json.Add("null");
  else json.Add(mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA ? "true" : "false");
  json.Add(",\"wifi_ps_mode\":").Add(wifiPowerSaveMode());
  json.Add(",\"bed_telemetry_age_ms\":");
  writeAge(json, now, telemetry, 1);
  json.Add(",\"wifi_events\":");
  if (watchingWifi) {
    json.AddFormat("{\"disconnect_count\":%u,\"last_disconnect_ago_s\":", wifi.disconnects);
    writeAge(json, now, wifi.lostMs, 1000);
    json.Add(",\"reason\":");
    if (wifi.disconnects) {
      const char* name = WiFi.disconnectReasonName(static_cast<wifi_err_reason_t>(wifi.reason));
      json.AddFormat("{\"code\":%u,\"name\":\"%s\"}", unsigned(wifi.reason), *name ? name : "UNKNOWN");
    } else json.Add("null");
    json.Add(",\"last_reconnect_ago_s\":");
    writeAge(json, now, wifi.restoredMs, 1000);
    json.Add("}");
  } else json.Add("null");
  if (!haveMatter) {
    json.AddFormat(",\"error\":\"%s\"}", started ? "matter_busy" : "matter_not_ready");
    return "503 Service Unavailable";
  }
  const char* window = "closed";
  if (state.window == Dnssd::CommissioningMode::kEnabledBasic) window = "basic";
  if (state.window == Dnssd::CommissioningMode::kEnabledEnhanced) window = "enhanced";
  if (state.window == Dnssd::CommissioningMode::kEnabledJointFabric) window = "joint";
  const char* pairingStatus = state.pairing ? "pairing" : (state.count ? "paired" : "unpaired");
  if (!usb) json.AddFormat(",\"matter_pairing_code\":\"%s\"", bedmatter::pairingCode());
  json.AddFormat(",\"pairing_status\":\"%s\",\"pairing_window\":\"%s\",\"fabrics\":[", pairingStatus, window);
  for (size_t i = 0; i < state.count; ++i) {
    if (i) json.Add(",");
    writeFabric(json, state.fabrics[i], now);
  }
  json.Add("]}");
  if (!json.Fit()) {
    json.Reset().Add(usb ? "{\"type\":\"diag\",\"error\":\"diag_too_large\"}" : "{\"error\":\"diag_too_large\"}");
    return "500 Internal Server Error";
  }
  return nullptr;
}

bool sendReport(Report& base, void* ctx, SendBytes send) {
  // Stream the history in bounded chunks, with one JSON root for both transports.
  const size_t len = strlen(base.c_str());
  return base.Fit() && len && base.c_str()[len - 1] == '}' &&
         sendRuntimeReport(ctx, send, base.c_str(), len - 1);
}

esp_err_t get(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  Report json;
  if (const char* status = buildReport(json, false)) httpd_resp_set_status(req, status);
  const auto chunk = [](void* ctx, const char* bytes, size_t len) {
    return httpd_resp_send_chunk(static_cast<httpd_req_t*>(ctx), bytes, len) == ESP_OK;
  };
  return sendReport(json, req, chunk) ? httpd_resp_send_chunk(req, nullptr, 0) : ESP_FAIL;
}

bool usbChunk(void*, const char* cursor, size_t left) {
  uint32_t lastWrite = millis();
  while (left && Serial) {
    const size_t chunk = std::min(left, size_t(Serial.availableForWrite()));
    const size_t sent = chunk ? Serial.write(reinterpret_cast<const uint8_t*>(cursor), chunk) : 0;
    if (sent) lastWrite = millis();
    else if (millis() - lastWrite >= 2000) break;
    cursor += sent;
    left -= sent;
    if (left) vTaskDelay(1);
  }
  return left == 0;
}
} // namespace

void writeUsbReport() {
  Report json;
  buildReport(json, true);
  sendReport(json, nullptr, usbChunk);
}

bool watchWifi() {
  // Register before Matter starts the station, including its first association.
  const esp_err_t loop = esp_event_loop_create_default();
  if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE) return false;
  watchingWifi = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifiEvent, nullptr) == ESP_OK;
  // Per-packet netif notifications also enter the Matter event queue. Subscribe only to address changes.
  bool ipReady = true;
  for (int id : {IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP, IP_EVENT_GOT_IP6}) {
    if (esp_event_handler_register(IP_EVENT, id, ipEvent, nullptr) != ESP_OK) ipReady = false;
  }
  return watchingWifi && ipReady;
}

bool wifiUnavailable() { return wifiDown.load(); }

void begin() { chip::Server::GetInstance().GetFabricTable().AddFabricDelegate(&fabricEvents); }

void sessionEstablished(chip::FabricIndex index) {
  if (auto* item = allocateActivity(index)) item->sessionMs = esp_timer_get_time() / 1000;
}

void recordCommand(chip::FabricIndex index, unsigned channel, const ConcreteCommandPath& path, Status result,
                   std::optional<uint8_t> level) {
  if (auto* item = allocateActivity(index)) {
    item->commandMs = esp_timer_get_time() / 1000;
    item->channel = channel;
    item->path = path;
    item->result = result;
    item->level = level;
  }
}

esp_err_t registerEndpoint(httpd_handle_t server) {
  httpd_uri_t route{};
  route.uri = "/diag";
  route.method = HTTP_GET;
  route.handler = get;
  return httpd_register_uri_handler(server, &route);
}
} // namespace diag
