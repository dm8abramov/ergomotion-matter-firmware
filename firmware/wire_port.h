#pragma once
#include "driver/gpio.h"
#include "esp_private/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#include "hal/gpio_ll.h"
#include "wire_tx.h"

namespace keeson {
inline void inputOnly(gpio_num_t kDataPin) {
  gpio_config_t config = {};
  config.pin_bit_mask = 1ULL << kDataPin;
  config.mode = GPIO_MODE_INPUT;
  config.pull_up_en = GPIO_PULLUP_DISABLE;
  config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  config.intr_type = GPIO_INTR_DISABLE;
  ESP_ERROR_CHECK(gpio_config(&config));
}

inline bool beginWireTx(gpio_num_t kDataPin, rmt_channel_handle_t& wireTx,
                        rmt_encoder_handle_t& wireEncoder, int& wireSignal) {
  inputOnly(kDataPin);
  // Keep the line released while the channel is allocated and routed.
  ESP_ERROR_CHECK(gpio_set_level(kDataPin, 1));
  ESP_ERROR_CHECK(gpio_od_enable(kDataPin));
  rmt_tx_channel_config_t cfg = {};
  cfg.gpio_num = kDataPin;
  cfg.clk_src = RMT_CLK_SRC_DEFAULT;
  cfg.resolution_hz = keeson::kWireClock;
  cfg.mem_block_symbols = 48;
  cfg.trans_queue_depth = 1;
  cfg.flags.init_level = cfg.flags.io_od_mode = cfg.flags.io_loop_back = 1;
  ESP_ERROR_CHECK(rmt_new_tx_channel(&cfg, &wireTx));
  gpio_io_config_t io = {};
  ESP_ERROR_CHECK(gpio_get_io_config(kDataPin, &io));
  wireSignal = io.sig_out;
  inputOnly(kDataPin);
  rmt_copy_encoder_config_t enc = {};
  ESP_ERROR_CHECK(rmt_new_copy_encoder(&enc, &wireEncoder));
  ESP_ERROR_CHECK(rmt_enable(wireTx));
  // Commit the RMT shadow registers and released end level while output is
  // physically disabled, before the first connection to the shared bus.
  rmt_symbol_word_t idle = {};
  idle.level0 = idle.level1 = 1;
  idle.duration0 = idle.duration1 = 40;
  rmt_transmit_config_t prime = {};
  prime.flags.eot_level = 1;
  ESP_ERROR_CHECK(rmt_transmit(wireTx, wireEncoder, &idle, sizeof(idle), &prime));
  ESP_ERROR_CHECK(rmt_tx_wait_all_done(wireTx, 20));
  return wireSignal == RMT_SIG_OUT0_IDX || wireSignal == RMT_SIG_OUT1_IDX;
}

// Called only after checking the telemetry slot, timestamp of the last bus edge,
// and UART queue. Verify the output matrix and open-drain mode before sending.
inline esp_err_t enableWireOutput(gpio_num_t kDataPin, int wireSignal) {
  esp_err_t result = gpio_pullup_en(kDataPin);
  if (result == ESP_OK) result = gpio_od_enable(kDataPin);
  if (result == ESP_OK) {
    esp_rom_gpio_connect_out_signal(kDataPin, wireSignal, false, false);
    gpio_ll_set_output_enable_ctrl(&GPIO, kDataPin, false, false);
    // gpio_set_direction()/gpio_output_enable() reset the output matrix to
    // the GPIO latch in IDF 5.5. Preserve the RMT route when enabling output.
    gpio_ll_output_enable(&GPIO, kDataPin);
  }
  return result;
}
} // namespace keeson
