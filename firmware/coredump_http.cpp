#include "coredump_http.h"
#include "lan_auth.h"
#include <esp_core_dump.h>
#include <esp_partition.h>
#include <algorithm>
#include <cstdio>

namespace lan {
namespace {
SignedChallenge readChallenge;

esp_err_t challenge(httpd_req_t* req) {
  char json[128];
  snprintf(json, sizeof(json), "{\"family\":\"%s\",\"nonce\":\"%s\"}", family, readChallenge.issue());
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, json);
}

esp_err_t download(httpd_req_t* req) {
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  if (req->content_len) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected an empty request");
  char manifest[96];
  snprintf(manifest, sizeof(manifest), "%s\nread-coredump-v1\n%s\n", family, readChallenge.value());
  if (!readChallenge.verify(req, "X-Coredump-Signature", manifest))
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Invalid signature or challenge");

  const auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, "coredump");
  if (!part) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Missing coredump partition");
  uint32_t length = 0;
  if (esp_partition_read(part, 0, &length, sizeof(length)) != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot read coredump partition");
  if (!length || length == UINT32_MAX)
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No saved coredump");
  if (length < 24 || length > part->size || esp_core_dump_image_check() != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid coredump length or checksum");

  httpd_resp_set_type(req, "application/octet-stream");
  char chunk[1024];
  for (size_t offset = 0; offset < length;) {
    size_t n = std::min<size_t>(sizeof(chunk), length - offset);
    if (esp_partition_read(part, offset, chunk, n) != ESP_OK || httpd_resp_send_chunk(req, chunk, n) != ESP_OK)
      return ESP_FAIL;
    offset += n;
  }
  return httpd_resp_send_chunk(req, nullptr, 0);
}
}

esp_err_t registerCoreDump(httpd_handle_t server) {
  httpd_uri_t get{}, post{};
  get.uri = post.uri = "/coredump";
  get.method = HTTP_GET; get.handler = challenge;
  post.method = HTTP_POST; post.handler = download;
  esp_err_t err = httpd_register_uri_handler(server, &get);
  return err == ESP_OK ? httpd_register_uri_handler(server, &post) : err;
}
}
