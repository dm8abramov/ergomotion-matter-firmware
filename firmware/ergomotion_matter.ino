#include <Arduino.h>
#include <atomic>
#include "bed_bus.h"
#include "bed_matter.h"
#include "diag.h"
#include "runtime_diag.h"
#include "ota.h"
#include "ota_server.h"
#include "service_button.h"
#include "status_led.h"
#include "esp_timer.h"

constexpr uint8_t kButtonPin = 3, kLedPin = 8;
bedmatter::ServiceButton button;
keeson::StatusLed led;
keeson::LedSignal lastSignal = keeson::LedSignal::Off;
std::atomic<bool> ledError{false}, uploadColorApplied{false};
TaskHandle_t ledTask = nullptr;
uint64_t usbFlashUntil = 0;
bool confirmUsbColor = false;
enum class UsbReportState { Idle, Writing, EndLine };
std::atomic<UsbReportState> usbReport{UsbReportState::Idle};

void signalStatusError() { ledError.store(true); }

// A WS2812 write waits for RMT. Keep it off the bus loop.
void writeLed(void*) {
  using S = keeson::LedSignal;
  for (;;) {
    uint32_t value;
    if (xTaskNotifyWait(0, UINT32_MAX, &value, portMAX_DELAY) != pdTRUE) continue;
    const auto signal = static_cast<S>(value);
    uint8_t r = 0, g = 0, b = 0;
    switch (signal) {
      case S::Power: r = g = b = 10; break;
      case S::Bed: g = 16; break;
      case S::WifiOffline: g = b = 14; break;
      case S::MatterPairing: case S::MatterConnected: b = 20; break;
      case S::Command: r = 20; g = 7; break;
      case S::Error: r = 20; break;
      case S::Update: r = 14; b = 20; break;
      default: break;
    }
    rgbLedWrite(kLedPin, r, g, b);
    uploadColorApplied.store(signal == S::Update);
  }
}

void updateLed(uint64_t now) {
  led.observeMatter(bedmatter::pairingActive(), bedmatter::controllerSessionCount());
  const bool error = ledError.exchange(false) || bedbus::control.pendingFault;
  bedbus::control.pendingFault = nullptr;
  const auto signal = led.update(now, bedbus::control.fresh(now), bedbus::sending(now), error,
                                 lan::otaInProgress() || now < usbFlashUntil, diag::wifiUnavailable());
  if (ledTask && signal != lastSignal) {
    lastSignal = signal;
    xTaskNotify(ledTask, static_cast<uint32_t>(signal), eSetValueWithOverwrite);
  }
}

// Only a DIAG request needs this stack. A slow USB reader must not stall the bed bus.
void sendUsbReport(void*) {
  diag::writeUsbReport();
  usbReport.store(UsbReportState::EndLine);
  vTaskDelete(nullptr);
}

void pollUsb(uint64_t now) {
  static char line[16];
  static size_t used = 0;
  if (!Serial) { used = 0; confirmUsbColor = false; return; }
  switch (usbReport.load()) {
    case UsbReportState::Writing: return;
    case UsbReportState::EndLine:
      if (!Serial.availableForWrite() || Serial.write('\n') != 1) return;
      usbReport.store(UsbReportState::Idle);
      break;
    case UsbReportState::Idle: break;
  }
  if (confirmUsbColor && uploadColorApplied.load()) {
    Serial.println("{\"type\":\"status\",\"status_led\":\"update\"}");
    confirmUsbColor = false;
  }
  for (unsigned n = 0; n < 32 && Serial.available(); ++n) {
    const int c = Serial.read();
    if (c == '\r' || c < 0) continue;
    if (c != '\n') {
      if (used < sizeof(line)) line[used++] = static_cast<char>(c);
      continue;
    }
    if (used < sizeof(line)) {
      line[used] = 0;
      if (!strcmp(line, "MATTER CODE")) {
        Serial.printf("{\"type\":\"matter_code\",\"code\":\"%s\"}\n", bedmatter::pairingCode());
      } else if (!strcmp(line, "HELP")) {
        Serial.println("{\"type\":\"help\",\"commands\":[\"MATTER CODE\",\"FLASH LED\",\"DIAG\"]}");
      } else if (!strcmp(line, "DIAG")) {
        used = 0;
        usbReport.store(UsbReportState::Writing);
        if (xTaskCreate(sendUsbReport, "usb-diag", 12288, nullptr, 1, nullptr) != pdPASS) {
          usbReport.store(UsbReportState::Idle);
          Serial.println("{\"type\":\"diag\",\"error\":\"no_memory\"}");
        }
        return;
      } else if (!strcmp(line, "FLASH LED")) {
        usbFlashUntil = now + 15000;
        confirmUsbColor = true;
      }
    }
    used = 0;
  }
}

// Matter initialization needs the networking stack space, but only at boot.
// Let the bus loop keep draining UART and servicing the LED during startup.
void startNetwork(void*) {
  if (!diag::watchWifi()) signalStatusError();
  if (!bedmatter::begin()) signalStatusError();
  else if (!bedmatter::pairingBoot() && !lan::startOtaServer()) signalStatusError();
  vTaskDelete(nullptr);
}

void setup() {
  pinMode(kButtonPin, INPUT_PULLUP);
  Serial.setTxTimeoutMs(0);
  Serial.begin(115200);
  bedbus::begin();
  if (!rmtInit(kLedPin, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, 10000000) ||
      xTaskCreate(writeLed, "status-led", 3072, nullptr, 1, &ledTask) != pdPASS) {
    rmtDeinit(kLedPin);
    Serial.println("{\"type\":\"error\",\"error\":\"status_led_task_failed\"}");
  }
  updateLed(esp_timer_get_time() / 1000);
  if (xTaskCreate(startNetwork, "matter-start", 12288, nullptr, 1, nullptr) != pdPASS) signalStatusError();
}

void loop() {
  diag::loopTick(esp_timer_get_time() / 1000);
  bedbus::receive();
  const uint64_t now = esp_timer_get_time() / 1000;
  bedmatter::poll(bedbus::control, now, bedbus::ready());
  bedbus::transmitSlot();
  pollUsb(now);
  const bool idle = bedbus::control.atRest() && !bedbus::control.armed && !bedmatter::active();
  lan::pollOtaIdle(idle && now >= usbFlashUntil);
  const auto action = button.sample(digitalRead(kButtonPin) == LOW, millis());
  if (action != bedmatter::ServiceButton::Action::None) {
    if (!idle || lan::otaInProgress() || now < usbFlashUntil) signalStatusError();
    else if (action == bedmatter::ServiceButton::Action::Restart) ESP.restart();
    else bedmatter::requestPairing();
  }
  updateLed(now);
  delay(1);
}
