#pragma once

#include <esp_http_server.h>

namespace lan {
constexpr char family[] = "ergomotion-c6-matter-v1";
void hex(const uint8_t* bytes, size_t length, char* out);

// Used only on the single HTTP server task. Each operation owns its own challenge.
class SignedChallenge {
 public:
  const char* issue();
  const char* value() const { return nonce; }
  bool verify(httpd_req_t* req, const char* header, const char* manifest);

 private:
  bool current() const;
  char nonce[33]{};
  int64_t deadline = 0;
};
}
