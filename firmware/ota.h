#pragma once
#include "esp_http_server.h"

namespace lan {
esp_err_t registerOta(httpd_handle_t server);
bool idleForOta();
bool otaInProgress();
}
