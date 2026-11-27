#include "lan_auth.h"
#include "ota_key.h"
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <cstring>

namespace lan {
void hex(const uint8_t* bytes, size_t length, char* out) {
  constexpr char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < length; ++i) {
    *out++ = digits[bytes[i] >> 4];
    *out++ = digits[bytes[i] & 15];
  }
  *out = 0;
}

bool SignedChallenge::current() const {
  return nonce[0] && esp_timer_get_time() < deadline;
}

const char* SignedChallenge::issue() {
  if (!current()) {
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    hex(random, sizeof(random), nonce);
    deadline = esp_timer_get_time() + 60000000;
  }
  return nonce;
}

static int nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool SignedChallenge::verify(httpd_req_t* req, const char* header, const char* manifest) {
  uint8_t signature[72], hash[32];
  char encoded[2 * sizeof(signature) + 1];
  if (!current() || httpd_req_get_hdr_value_str(req, header, encoded, sizeof(encoded)) != ESP_OK) return false;
  size_t len = strlen(encoded);
  if (!len || len % 2) return false;
  for (size_t i = 0; i < len; i += 2) {
    int a = nibble(encoded[i]), b = nibble(encoded[i + 1]);
    if (a < 0 || b < 0) return false;
    signature[i / 2] = a * 16 + b;
  }
  if (mbedtls_sha256(reinterpret_cast<const uint8_t*>(manifest), strlen(manifest), hash, 0)) return false;
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  bool ok = !mbedtls_pk_parse_public_key(&key, reinterpret_cast<const uint8_t*>(otaPublicKey), sizeof(otaPublicKey)) &&
            !mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, sizeof(hash), signature, len / 2);
  mbedtls_pk_free(&key);
  if (ok) nonce[0] = 0;
  return ok;
}
}
