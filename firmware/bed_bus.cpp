#include <Arduino.h>
#include "bed_bus.h"
#include "wire_port.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "status_led.h"
#include "bed_status.h"

namespace bedbus {
keeson::Control control;
namespace {
constexpr gpio_num_t kDataPin = GPIO_NUM_1;
constexpr uart_port_t kBedUart = UART_NUM_1;
constexpr uint32_t kTxQuietUs = 7000, kTxLatestUs = 10000;
QueueHandle_t uartEvents = nullptr;
rmt_channel_handle_t wireTx = nullptr;
rmt_encoder_handle_t wireEncoder = nullptr;
rmt_symbol_word_t wireSymbols[keeson::kWireBits / 2];
int wireSignal = -1;
bool wireTxReady = false, slotUsed = true, echoPending = false;
uint8_t expectedEcho[8]{};
unsigned echoPosition = 0;
volatile uint32_t lastEdgeUs = 0;
uint64_t lastBedUs = 0, echoStartedUs = 0;
BedStatusScanner scanner;

void ARDUINO_ISR_ATTR lineEdge(void*) {
  lastEdgeUs = static_cast<uint32_t>(esp_timer_get_time());
}

void disableWireTx() {
  wireTxReady = false;
  echoPending = false;
  // A timed-out transfer may still use the encoder. The driver only deletes a stopped channel.
  ESP_ERROR_CHECK_WITHOUT_ABORT(rmt_disable(wireTx));
  if (ESP_ERROR_CHECK_WITHOUT_ABORT(rmt_del_channel(wireTx)) != ESP_OK) return;
  wireTx = nullptr;
  if (ESP_ERROR_CHECK_WITHOUT_ABORT(rmt_del_encoder(wireEncoder)) == ESP_OK) wireEncoder = nullptr;
}

void gap() {
  control.gap(esp_timer_get_time() / 1000);
  slotUsed = true;
  echoPending = false;
  gpio_set_direction(kDataPin, GPIO_MODE_INPUT);
  scanner.reset();
  uart_flush_input(kBedUart);
  xQueueReset(uartEvents);
}

void accept(uint8_t byte) {
  if (echoPending) {
    if (byte != expectedEcho[echoPosition]) {
      echoPending = false;
      control.fail(esp_timer_get_time() / 1000, "TX_ECHO_MISMATCH");
    } else if (++echoPosition == sizeof(expectedEcho)) {
      echoPending = false;
    }
  }
  if (scanner.push(byte)) {
    lastBedUs = esp_timer_get_time();
    control.observe(lastBedUs / 1000, scanner[2] & 15, scanner[11] & 4,
                    scanner.word(18), scanner.word(20), (scanner[3] & 0x10) || (scanner[5] & 0x08));
    slotUsed = false;
  }
}
} // namespace

void begin() {
  wireTxReady = keeson::beginWireTx(kDataPin, wireTx, wireEncoder, wireSignal);
  if (!wireTxReady) {
    disableWireTx();
    signalStatusError();
  }
  ESP_ERROR_CHECK(gpio_install_isr_service(0));
  ESP_ERROR_CHECK(gpio_isr_handler_add(kDataPin, lineEdge, nullptr));
  uart_config_t config{};
  config.baud_rate = keeson::kWireBaud;
  config.data_bits = UART_DATA_8_BITS;
  config.parity = UART_PARITY_EVEN;
  config.stop_bits = UART_STOP_BITS_1;
  config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  config.source_clk = UART_SCLK_DEFAULT;
  ESP_ERROR_CHECK(uart_driver_install(kBedUart, 2048, 0, 32, &uartEvents, 0));
  ESP_ERROR_CHECK(uart_param_config(kBedUart, &config));
  ESP_ERROR_CHECK(uart_set_pin(kBedUart, UART_PIN_NO_CHANGE, kDataPin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
  ESP_ERROR_CHECK(uart_set_rx_timeout(kBedUart, 2));
  ESP_ERROR_CHECK(uart_set_rx_full_threshold(kBedUart, 32));
  ESP_ERROR_CHECK(gpio_set_pull_mode(kDataPin, GPIO_FLOATING));
  ESP_ERROR_CHECK(gpio_set_direction(kDataPin, GPIO_MODE_INPUT));
  ESP_ERROR_CHECK(gpio_set_intr_type(kDataPin, GPIO_INTR_ANYEDGE));
  ESP_ERROR_CHECK(gpio_intr_enable(kDataPin));
}

bool ready() { return wireTxReady; }

bool sending(uint64_t now) {
  uint8_t packet[8];
  return ready() && control.fresh(now) && (echoPending || control.packet(packet));
}

void receive() {
  if (!uxQueueSpacesAvailable(uartEvents)) { gap(); return; }
  uart_event_t event;
  for (unsigned n = 0; n < 16 && xQueueReceive(uartEvents, &event, 0); ++n) {
    if (event.type == UART_DATA) {
      for (size_t remaining = event.size; remaining;) {
        uint8_t bytes[96];
        const size_t wanted = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
        const int count = uart_read_bytes(kBedUart, bytes, wanted, 0);
        if (count <= 0) { gap(); return; }
        for (int i = 0; i < count; ++i) accept(bytes[i]);
        remaining -= count;
      }
    } else if (event.type == UART_PARITY_ERR || event.type == UART_FRAME_ERR ||
               event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL || event.type == UART_BREAK) {
      gap();
      return;
    }
  }
}

void transmitSlot() {
  const uint64_t now = esp_timer_get_time();
  control.tick(now / 1000);
  if (echoPending && now - echoStartedUs > 20000) {
    echoPending = false;
    control.fail(now / 1000, "TX_ECHO_TIMEOUT");
  }
  uint8_t packet[8];
  if (!ready() || echoPending || slotUsed || !control.fresh(now / 1000) ||
      now - lastBedUs < 5000 || now - lastBedUs > kTxLatestUs || !control.packet(packet)) return;
  size_t buffered = 0;
  const uint32_t idle = static_cast<uint32_t>(now) - lastEdgeUs;
  if (uart_get_buffered_data_len(kBedUart, &buffered) != ESP_OK || buffered || uxQueueMessagesWaiting(uartEvents) ||
      idle < kTxQuietUs || idle > kTxLatestUs || !gpio_get_level(kDataPin)) return;

  slotUsed = true;
  keeson::makeWireSymbols(packet, wireSymbols);
  esp_err_t result = keeson::enableWireOutput(kDataPin, wireSignal);
  gpio_io_config_t io{};
  if (result == ESP_OK) result = gpio_get_io_config(kDataPin, &io);
  const uint32_t quiet = static_cast<uint32_t>(esp_timer_get_time()) - lastEdgeUs;
  if (quiet > kTxLatestUs || quiet < kTxQuietUs || !gpio_get_level(kDataPin) ||
      result != ESP_OK || !io.od || !io.oe || !io.ie || io.oe_ctrl_by_periph || io.sig_out != wireSignal) {
    gpio_set_direction(kDataPin, GPIO_MODE_INPUT);
    gpio_pullup_dis(kDataPin);
    if (quiet <= kTxLatestUs) control.fail(now / 1000, "TX_PIN_OR_BUS_BUSY");
    return;
  }
  memcpy(expectedEcho, packet, sizeof(packet));
  echoPosition = 0;
  echoPending = true;
  echoStartedUs = esp_timer_get_time();
  rmt_transmit_config_t send{};
  send.flags.eot_level = 1;
  result = rmt_transmit(wireTx, wireEncoder, wireSymbols, sizeof(wireSymbols), &send);
  if (result == ESP_OK) result = rmt_tx_wait_all_done(wireTx, 10);
  gpio_set_direction(kDataPin, GPIO_MODE_INPUT);
  gpio_pullup_dis(kDataPin);
  if (result != ESP_OK) {
    disableWireTx();
    control.fail(now / 1000, "TX_WRITE_FAILED");
    return;
  }
  control.sent(packet);
}
} // namespace bedbus
