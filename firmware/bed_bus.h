#pragma once
#include "control.h"

namespace bedbus {
extern keeson::Control control;
void begin();
void receive();
void transmitSlot();
bool ready();
bool sending(uint64_t now);
}
