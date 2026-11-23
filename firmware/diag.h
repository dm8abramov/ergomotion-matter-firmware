#pragma once
#include <app/ConcreteCommandPath.h>
#include <esp_http_server.h>
#include <protocols/interaction_model/StatusCode.h>

namespace diag {
// These three hooks run under the Matter stack lock.
void begin();
void sessionEstablished(chip::FabricIndex fabric);
void recordCommand(chip::FabricIndex fabric, unsigned channel, const chip::app::ConcreteCommandPath& path,
                   chip::Protocols::InteractionModel::Status result);
esp_err_t registerEndpoint(httpd_handle_t server);
}
