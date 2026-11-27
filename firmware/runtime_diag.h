#pragma once
#include "runtime_history.h"

namespace diag {
using SendBytes = bool (*)(void*, const char*, size_t);
void loopTick(uint64_t ms);
void recordEvent(const char* name, int detail = -1);
void matterBusy();
bool sendRuntimeReport(void* ctx, SendBytes send, const char* prefix, size_t prefixLen);
}
