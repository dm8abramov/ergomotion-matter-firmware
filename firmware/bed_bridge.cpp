#include "bed_bridge.h"
#include <esp_matter.h>
#include <app-common/zap-generated/cluster-objects.h>

namespace bedbridge {
namespace {
using namespace esp_matter;
namespace info = chip::app::Clusters::BridgedDeviceBasicInformation;
uint16_t children[5]{};
bool reachable = false;
}

bool begin(MatterDimmableLight (&axes)[2], MatterOnOffPlugin (&switches)[3], char (&names)[5][32]) {
  auto* node = esp_matter::node::get();
  endpoint::aggregator::config_t aggregatorConfig{};
  // Keep previously commissioned endpoint numbers mapped to the same actuators.
  auto* hub = endpoint::aggregator::create(node, &aggregatorConfig, ENDPOINT_FLAG_NONE, nullptr);
  if (!hub || endpoint::set_parent_endpoint(hub, endpoint::get(node, 0)) != ESP_OK) return false;
  for (unsigned i = 0; i < 5; ++i) {
    const uint16_t id = i < 2 ? axes[i].getEndPointId() : switches[i - 2].getEndPointId();
    auto* ep = endpoint::get(node, id);
    endpoint::bridged_node::config_t config{};
    config.bridged_device_basic_information.reachable = false;
    if (!ep || endpoint::bridged_node::add(ep, &config) != ESP_OK ||
        endpoint::set_parent_endpoint(ep, hub) != ESP_OK) return false;
    auto* cluster = esp_matter::cluster::get(ep, info::Id);
    if (!cluster) return false;
    namespace attr = esp_matter::cluster::bridged_device_basic_information::attribute;
    if (!attr::create_node_label(cluster, names[i], strlen(names[i])) ||
        !attr::create_product_name(cluster, names[i], strlen(names[i]))) return false;
    char uid[32];
    snprintf(uid, sizeof(uid), "ergo-%012llx-%u", (unsigned long long)ESP.getEfuseMac(), i + 1);
    auto* unique = attribute::get(cluster, info::Attributes::UniqueID::Id);
    if (!unique) {
      if (!attr::create_unique_id(cluster, uid, strlen(uid))) return false;
    } else {
      auto value = esp_matter_char_str(uid, strlen(uid));
      if (attribute::set_val(unique, &value, false) != ESP_OK) return false;
    }
    uint32_t primary = 0, bridged = 0;
    uint8_t version = 0;
    if (endpoint::get_parent_endpoint_id(ep) != endpoint::get_id(hub) ||
        endpoint::get_device_type_at_index(ep, 0, primary, version) != ESP_OK ||
        endpoint::get_device_type_at_index(ep, 1, bridged, version) != ESP_OK ||
        bridged != endpoint::bridged_node::get_device_type_id()) return false;
    const uint32_t expected = i < 2 ? endpoint::dimmable_light::get_device_type_id()
                                   : endpoint::on_off_plug_in_unit::get_device_type_id();
    if (primary != expected) return false;
    children[i] = id;
  }
  return true;
}

// Called under the CHIP stack lock. One physical bus serves all five devices.
void reportReachable(bool fresh) {
  if (fresh == reachable) return;
  auto value = esp_matter_bool(fresh);
  for (uint16_t id : children) {
    if (attribute::update(id, info::Id, info::Attributes::Reachable::Id, &value) != ESP_OK) return;
  }
  reachable = fresh;
}

}
