#pragma once
#include <esp_http_server.h>

namespace lan {
esp_err_t registerCoreDump(httpd_handle_t server);
}
