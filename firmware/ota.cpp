#include "ota.h"
#include "status_led.h"
#include "ota_key.h"
#include <Arduino.h>
#include <atomic>
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

namespace lan {
namespace {
constexpr char family[] = "ergomotion-c6-matter-v1";
std::atomic<bool> writingImage{false};
// The HTTP server dispatches one request at a time. Each accepted signature
// consumes its challenge, even if the subsequent transfer fails.
char nonce[33]{};
uint32_t issued = 0;
bool current() { return nonce[0] && millis() - issued < 60000; }

void hex(const uint8_t* bytes, size_t length, char* out) {
  const char* digits = "0123456789abcdef";
  for (size_t i = 0; i < length; ++i) {
    *out++ = digits[bytes[i] >> 4];
    *out++ = digits[bytes[i] & 15];
  }
  *out = 0;
}
int nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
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
  if (!current()) {
    uint8_t rnd[16]; esp_fill_random(rnd, sizeof(rnd));
    hex(rnd, sizeof(rnd), nonce);
    issued = millis();
  }
  char elf[65], response[256];
  hex(esp_app_get_description()->app_elf_sha256, 32, elf);
  snprintf(response, sizeof(response),
           "{\"family\":\"%s\",\"slot\":\"%s\",\"elf\":\"%s\",\"nonce\":\"%s\",\"capacity\":%lu}",
           family, esp_ota_get_running_partition()->label, elf, nonce, (unsigned long)next->size);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, response);
}
bool authorized(httpd_req_t* req, char (&digest)[65]) {
  char encoded[145];
  if (!current() || httpd_req_get_hdr_value_str(req, "X-OTA-SHA256", digest, sizeof(digest)) != ESP_OK ||
      strlen(digest) != 64 || strspn(digest, "0123456789abcdef") != 64 ||
      httpd_req_get_hdr_value_str(req, "X-OTA-Signature", encoded, sizeof(encoded)) != ESP_OK) return false;
  size_t len = strlen(encoded);
  if (!len || len % 2) return false;
  uint8_t signature[72];
  for (size_t i = 0; i < len; i += 2) {
    int a = nibble(encoded[i]), b = nibble(encoded[i + 1]);
    if (a < 0 || b < 0) return false;
    signature[i / 2] = a * 16 + b;
  }
  char manifest[160];
  int n = snprintf(manifest, sizeof(manifest), "%s\n%s\n%u\n%s\n", family, nonce, (unsigned)req->content_len, digest);
  uint8_t hash[32];
  if (n <= 0 || size_t(n) >= sizeof(manifest) ||
      mbedtls_sha256(reinterpret_cast<uint8_t*>(manifest), n, hash, 0)) return false;
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  bool ok = !mbedtls_pk_parse_public_key(&key, reinterpret_cast<const uint8_t*>(otaPublicKey), sizeof(otaPublicKey)) &&
            !mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, sizeof(hash), signature, len / 2);
  mbedtls_pk_free(&key);
  if (ok) nonce[0] = 0;
  return ok;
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
