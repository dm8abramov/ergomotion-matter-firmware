#pragma once
#include "control.h"

namespace bedmatter {
bool begin();
bool stackReady();
void poll(keeson::Control& control, uint64_t now, bool txReady);
bool active();
bool pairingBoot();
bool pairingActive();
bool pairingInProgress();
uint64_t lastTelemetryMs();
unsigned controllerSessionCount();
const char* pairingCode();
void requestPairing();
}
