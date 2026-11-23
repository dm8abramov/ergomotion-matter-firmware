#include "diag.h"
#include "bed_matter.h"
#include <app/InteractionModelEngine.h>
#include <app/server/Server.h>
#include <app-common/zap-generated/cluster-objects.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <lib/support/StringBuilder.h>

namespace diag {
namespace {
using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;
using Status = Protocols::InteractionModel::Status;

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
  auto& server = Server::GetInstance();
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

esp_err_t get(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  Snapshot state{};
  auto& platform = DeviceLayer::PlatformMgr();
  if (!platform.TryLockChipStack()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_sendstr(req, "{\"error\":\"matter_busy\"}");
  }
  snapshot(state);
  platform.UnlockChipStack();

  const uint64_t telemetry = bedmatter::lastTelemetryMs();
  const uint64_t now = esp_timer_get_time() / 1000;
  wifi_ap_record_t ap{};
  const bool hasRssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  StringBuilder<384 + 320 * CHIP_CONFIG_MAX_FABRICS> json;
  const char* window = "closed";
  if (state.window == Dnssd::CommissioningMode::kEnabledBasic) window = "basic";
  if (state.window == Dnssd::CommissioningMode::kEnabledEnhanced) window = "enhanced";
  if (state.window == Dnssd::CommissioningMode::kEnabledJointFabric) window = "joint";
  const char* pairingStatus = state.pairing ? "pairing" : (state.count ? "paired" : "unpaired");
  json.AddFormat("{\"schema_version\":1,\"uptime_s\":%llu,\"matter_pairing_code\":\"%s\","
                 "\"pairing_status\":\"%s\",\"pairing_window\":\"%s\",\"wifi_rssi_dbm\":",
                 (unsigned long long)(now / 1000), bedmatter::pairingCode(), pairingStatus, window);
  if (hasRssi) json.Add(int(ap.rssi));
  else json.Add("null");
  json.Add(",\"bed_telemetry_age_ms\":");
  writeAge(json, now, telemetry, 1);
  json.Add(",\"fabrics\":[");
  for (size_t i = 0; i < state.count; ++i) {
    if (i) json.Add(",");
    writeFabric(json, state.fabrics[i], now);
  }
  json.Add("]}");
  if (!json.Fit()) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"diag_too_large\"}");
  }
  return httpd_resp_sendstr(req, json.c_str());
}
} // namespace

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
