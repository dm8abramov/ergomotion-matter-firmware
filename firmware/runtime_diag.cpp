#include "runtime_diag.h"
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <lib/support/StringBuilder.h>
#include <cstring>

namespace {
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
struct History {
  diag::LoopTiming loop;
  diag::EventRing events;
  diag::LockTiming lock;
} history;
QueueHandle_t matterMutex = nullptr;
struct WatchedTask { const char* name; uint32_t starts; };
WatchedTask tasks[] = {{"loopTask", 0}, {"CHIP", 0}, {"wifi", 0}, {"tiT", 0},
                       {"sys_evt", 0}, {"httpd", 0}, {"status-led", 0}};

constexpr size_t taskCount = sizeof(tasks) / sizeof(tasks[0]);

void taskStarted(const char* name) {
  for (auto& task : tasks) {
    if (strcmp(task.name, name) == 0) {
      portENTER_CRITICAL(&mux);
      ++task.starts;
      portEXIT_CRITICAL(&mux);
      break;
    }
  }
}

// C6 is single-core. Keep the task alive between lookup and stack scan.
// Release the scheduler between tasks; nothing here blocks or formats JSON.
struct TaskReading { uint32_t starts, freeBytes; bool present; };
TaskReading readTask(const WatchedTask& task) {
  vTaskSuspendAll();
  const TaskHandle_t handle = xTaskGetHandle(task.name);
  TaskReading value{task.starts, handle ? uxTaskGetStackHighWaterMark(handle) : 0, handle != nullptr};
  xTaskResumeAll();
  return value;
}
}

// Only PlatformManagerImpl.cpp.obj calls these two shims. Its semaphore takes
// are exclusively LockChipStack and TryLockChipStack. It also sends to event
// queues, so measure only gives to the mutex seen on a successful take.
extern "C" BaseType_t ergoMatterTake(QueueHandle_t queue, TickType_t wait) {
  const auto ok = xQueueSemaphoreTake(queue, wait);
  if (ok == pdTRUE) {
    portENTER_CRITICAL(&mux);
    matterMutex = queue;
    history.lock.acquire(esp_timer_get_time());
    portEXIT_CRITICAL(&mux);
  }
  return ok;
}

extern "C" BaseType_t ergoMatterSend(QueueHandle_t queue, const void* item, TickType_t wait, BaseType_t position) {
  portENTER_CRITICAL(&mux);
  if (queue == matterMutex) history.lock.release(esp_timer_get_time());
  portEXIT_CRITICAL(&mux);
  return xQueueGenericSend(queue, item, wait, position);
}

extern "C" decltype(xTaskCreatePinnedToCore) __real_xTaskCreatePinnedToCore;
extern "C" decltype(xTaskCreateStaticPinnedToCore) __real_xTaskCreateStaticPinnedToCore;
extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t fn, const char* name, uint32_t depth,
    void* arg, UBaseType_t priority, TaskHandle_t* handle, BaseType_t core) {
  const auto result = __real_xTaskCreatePinnedToCore(fn, name, depth, arg, priority, handle, core);
  if (result == pdPASS && name) taskStarted(name);
  return result;
}
extern "C" TaskHandle_t __wrap_xTaskCreateStaticPinnedToCore(TaskFunction_t fn, const char* name, uint32_t depth,
    void* arg, UBaseType_t priority, StackType_t* stack, StaticTask_t* tcb, BaseType_t core) {
  const auto handle = __real_xTaskCreateStaticPinnedToCore(fn, name, depth, arg, priority, stack, tcb, core);
  if (handle && name) taskStarted(name);
  return handle;
}

namespace diag {
void loopTick(uint64_t ms) {
  portENTER_CRITICAL(&mux);
  history.loop.tick(ms);
  portEXIT_CRITICAL(&mux);
}
void recordEvent(const char* name, int detail) {
  portENTER_CRITICAL(&mux);
  history.events.add({uint64_t(esp_timer_get_time()) / 1000, name, detail});
  portEXIT_CRITICAL(&mux);
}
void matterBusy() {
  portENTER_CRITICAL(&mux);
  history.lock.busy(esp_timer_get_time());
  portEXIT_CRITICAL(&mux);
}

bool sendRuntimeReport(void* ctx, SendBytes send, const char* prefix, size_t prefixLen) {
  History snapshot;
  portENTER_CRITICAL(&mux);
  snapshot = history;
  const uint64_t us = esp_timer_get_time();
  portEXIT_CRITICAL(&mux);
  const auto ms = us / 1000;
  const auto minHeap = esp_get_minimum_free_heap_size();
  TaskReading readings[taskCount];
  for (unsigned i = 0; i < taskCount; ++i) readings[i] = readTask(tasks[i]);
  if (!send(ctx, prefix, prefixLen)) return false;

  chip::StringBuilder<768> chunk;
  auto flush = [&]() {
    const bool ok = chunk.Fit() && send(ctx, chunk.c_str(), strlen(chunk.c_str()));
    chunk.Reset();
    return ok;
  };
  const auto& loop = snapshot.loop;
  chunk.AddFormat(",\"runtime_sample_uptime_ms\":%llu,\"min_free_heap_bytes\":%u,\"loop_timing\":", ms, unsigned(minHeap));
  if (loop.seen) {
    chunk.AddFormat("{\"last_uptime_ms\":%llu,\"current_gap_ms\":%llu,\"max_gap_ms\":%llu,\"max_gap_end_uptime_ms\":%llu}",
                    loop.lastMs, ms - loop.lastMs, loop.maxGapMs, loop.maxEndMs);
  } else chunk.Add("null");
  const auto& lock = snapshot.lock;
  chunk.AddFormat(",\"matter_lock\":{\"max_hold_us\":%llu,\"max_start_uptime_us\":%llu,\"current_hold_us\":%llu,\"busy_reports\":%u,\"last_busy_uptime_us\":",
                  lock.maxUs, lock.maxStartUs, lock.held ? us - lock.sinceUs : 0, unsigned(lock.busyReports));
  if (lock.busyReports) chunk.AddFormat("%llu", lock.lastBusyUs);
  else chunk.Add("null");
  chunk.Add(",\"last_busy_hold_us\":");
  if (lock.lastBusyOwnerObserved) chunk.AddFormat("%llu", lock.lastBusyHoldUs);
  else chunk.Add("null");
  chunk.Add("},\"events\":[");
  if (!flush()) return false;
  for (unsigned i = 0; i < snapshot.events.count; ++i) {
    const auto& e = snapshot.events.oldestFirst(i);
    chunk.AddFormat("%s{\"uptime_ms\":%llu,\"event\":\"%s\"", i ? "," : "", e.ms, e.name);
    if (e.detail >= 0) chunk.AddFormat(",\"detail\":%d", e.detail);
    chunk.Add("}");
    if ((i + 1) % 6 == 0 && !flush()) return false;
  }
  chunk.Add("],\"tasks\":{");
  if (!flush()) return false;
  for (unsigned i = 0; i < taskCount; ++i) {
    const auto& task = tasks[i];
    const auto& reading = readings[i];
    chunk.AddFormat("%s\"%s\":{\"starts\":%u,\"restarts\":%u,\"stack_min_free_bytes\":",
                    i ? "," : "", task.name, unsigned(reading.starts),
                    reading.starts ? unsigned(reading.starts - 1) : 0);
    if (reading.present) chunk.AddFormat("%u", unsigned(reading.freeBytes));
    else chunk.Add("null");
    chunk.Add("}");
  }
  chunk.Add("}}");
  return flush();
}
}
