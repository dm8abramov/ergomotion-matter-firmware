#include <Arduino.h>
#include <atomic>
#include <esp_event.h>
#include <esp_netif.h>
#include <mdns.h>
#include "ota.h"
#include "coredump_http.h"
#include "diag.h"
#include "ota_server.h"
#include "status_led.h"

namespace lan {
namespace {
std::atomic<unsigned> idleRequest{0}, idleReply{0};
std::atomic<bool> idleAnswer{false};

// The Matter stack owns the primary mDNS hostname. Keep the existing OTA alias.
void publishAddress(void*) {
  auto* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ip{};
  if (!station || esp_netif_get_ip_info(station, &ip) != ESP_OK || !ip.ip.addr) return;
  mdns_ip_addr_t address{};
  address.addr.type = ESP_IPADDR_TYPE_V4;
  address.addr.u_addr.ip4.addr = ip.ip.addr;
  constexpr char host[] = "ergomotion";
  if (mdns_init() != ESP_OK ||
      (mdns_hostname_exists(host) ? mdns_delegate_hostname_set_address(host, &address) :
                                    mdns_delegate_hostname_add(host, &address)) != ESP_OK) signalStatusError();
}
} // namespace

bool startOtaServer() {
  httpd_handle_t server = nullptr;
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.stack_size = 12288;
  cfg.max_uri_handlers = 5;
  cfg.max_open_sockets = 2;
  cfg.lru_purge_enable = true;
  cfg.recv_wait_timeout = cfg.send_wait_timeout = 1;
  if (httpd_start(&server, &cfg) != ESP_OK) return false;
  if (registerOta(server) != ESP_OK || registerCoreDump(server) != ESP_OK || diag::registerEndpoint(server) != ESP_OK) {
    httpd_stop(server);
    return false;
  }
  // Register before reading the current address so a DHCP renewal cannot be missed.
  const auto gotIp = [](void* ctx, esp_event_base_t, int32_t, void*) {
    if (httpd_queue_work(ctx, publishAddress, nullptr) != ESP_OK) signalStatusError();
  };
  if (esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, gotIp, server) != ESP_OK)
    signalStatusError();
  publishAddress(nullptr);
  return true;
}

// Only the HTTP task calls this. The bus loop acknowledges after processing
// pending commands. otaInProgress() blocks new motion during both checks.
bool idleForOta() {
  const unsigned request = ++idleRequest;
  const uint32_t start = millis();
  while (millis() - start < 100) {
    if (idleReply.load() == request) return idleAnswer.load();
    vTaskDelay(1);
  }
  return false;
}

void pollOtaIdle(bool idle) {
  const unsigned request = idleRequest.load();
  if (request == idleReply.load()) return;
  idleAnswer.store(idle);
  idleReply.store(request);
}
} // namespace lan
