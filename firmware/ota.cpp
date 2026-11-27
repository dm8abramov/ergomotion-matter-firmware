#include "ota.h"
#include "status_led.h"
#include "lan_auth.h"
#include <Arduino.h>
#include <atomic>
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "mbedtls/sha256.h"

namespace lan {
namespace {
std::atomic<bool> writingImage{false};
SignedChallenge otaChallenge;
esp_err_t reject(httpd_req_t* req, const char* status, const char* msg) {
  signalStatusError();
  httpd_resp_set_status(req, status);
  httpd_resp_set_hdr(req, "Connection", "close");
  httpd_resp_sendstr(req, msg);
  return ESP_FAIL; // discard any unread body
}
esp_err_t info(httpd_req_t* req) {
  const auto* next = esp_ota_get_next_update_partition(nullptr);
  if (!next) return reject(req, "503 Service Unavailable", "No OTA slot");
  char elf[65], response[256];
  hex(esp_app_get_description()->app_elf_sha256, 32, elf);
  snprintf(response, sizeof(response),
           "{\"family\":\"%s\",\"slot\":\"%s\",\"elf\":\"%s\",\"nonce\":\"%s\",\"capacity\":%lu}",
           family, esp_ota_get_running_partition()->label, elf, otaChallenge.issue(), (unsigned long)next->size);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, response);
}
bool authorized(httpd_req_t* req, char (&digest)[65]) {
  if (httpd_req_get_hdr_value_str(req, "X-OTA-SHA256", digest, sizeof(digest)) != ESP_OK ||
      strlen(digest) != 64 || strspn(digest, "0123456789abcdef") != 64) return false;
  char manifest[160];
  int n = snprintf(manifest, sizeof(manifest), "%s\n%s\n%u\n%s\n", family, otaChallenge.value(),
                   (unsigned)req->content_len, digest);
  return n > 0 && size_t(n) < sizeof(manifest) && otaChallenge.verify(req, "X-OTA-Signature", manifest);
}

esp_err_t writeImageAndRestart(httpd_req_t* req, const esp_partition_t* target, const char* expected) {
  esp_ota_handle_t handle;
  if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK)
    return reject(req, "500 Internal Server Error", "Could not open inactive slot");

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  bool ok = !mbedtls_sha256_starts(&sha, 0);
  uint8_t buf[2048], hash[32];
  size_t remaining = req->content_len;
  const uint32_t start = millis();
  while (ok && remaining && millis() - start < 90000) {
    int count = httpd_req_recv(req, reinterpret_cast<char*>(buf), std::min(remaining, sizeof(buf)));
    if (count == HTTPD_SOCK_ERR_TIMEOUT) continue;
    ok = count > 0 && !mbedtls_sha256_update(&sha, buf, count) && esp_ota_write(handle, buf, count) == ESP_OK;
    if (ok) remaining -= count;
  }
  ok = ok && !remaining && !mbedtls_sha256_finish(&sha, hash);
  mbedtls_sha256_free(&sha);
  char actual[65]{};
  if (ok) hex(hash, sizeof(hash), actual);
  if (!ok || strcmp(expected, actual)) {
    esp_ota_abort(handle);
    return reject(req, "400 Bad Request", "Incomplete or invalid image");
  }
  if (esp_ota_end(handle) != ESP_OK) return reject(req, "400 Bad Request", "Invalid ESP32 application");
  if (!idleForOta()) return reject(req, "409 Conflict", "Bed is busy; original slot retained");
  if (esp_ota_set_boot_partition(target) != ESP_OK)
    return reject(req, "500 Internal Server Error", "Could not select new slot");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"restarting\":true}");
  vTaskDelay(pdMS_TO_TICKS(250));
  esp_restart();
  return ESP_OK;
}

esp_err_t install(httpd_req_t* req) {
  const auto* target = esp_ota_get_next_update_partition(nullptr);
  if (!target || req->content_len < 288 || req->content_len > target->size)
    return reject(req, "413 Content Too Large", "Invalid application size");
  char expected[65];
  if (!authorized(req, expected)) return reject(req, "403 Forbidden", "Invalid OTA signature or challenge");
  writingImage.store(true);
  if (!idleForOta()) {
    writingImage.store(false);
    return reject(req, "409 Conflict", "Release control and wait for the bed to stop");
  }
  const esp_err_t result = writeImageAndRestart(req, target, expected);
  writingImage.store(false);
  return result;
}
} // namespace

bool otaInProgress() { return writingImage.load(); }

esp_err_t registerOta(httpd_handle_t server) {
  httpd_uri_t get{}, post{};
  get.uri = post.uri = "/ota";
  get.method = HTTP_GET; get.handler = info;
  post.method = HTTP_POST; post.handler = install;
  esp_err_t err = httpd_register_uri_handler(server, &get);
  return err == ESP_OK ? httpd_register_uri_handler(server, &post) : err;
}
} // namespace lan
