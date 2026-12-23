#include "idle_trim.h"

#include <malloc.h>
#include <time.h>

#include <cstdio>
#include <mutex>
#include <utility>

namespace grpc_pdfium {
namespace {

// What gRPC's own timers and the pool's watchdog use in a second without a
// call is well below this.
constexpr std::chrono::milliseconds kIdle{10};
// Little enough that a trim in the middle of a document, while a slow client
// reads it, is followed by one after its end. The timers of an idle process
// add up to it in some seconds too; that trim finds nothing and costs a
// fraction of a millisecond.
constexpr std::chrono::milliseconds kWorked{10};

std::chrono::nanoseconds ProcessCpuTime() {
  timespec used{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used) != 0) {
    static std::once_flag reported;
    std::call_once(reported, [] { std::perror("unused memory stays, no processor time to read"); });
  }
  return std::chrono::seconds(used.tv_sec) + std::chrono::nanoseconds(used.tv_nsec);
}

}  // namespace

IdleTrim::IdleTrim(std::chrono::milliseconds period, CpuTime cpu_time, Trim trim)
    : period_(period),
      cpu_time_(cpu_time ? std::move(cpu_time) : ProcessCpuTime),
      trim_(trim ? std::move(trim) : [] { malloc_trim(0); }),
      thread_([this, start = cpu_time_()](const std::stop_token& stop) { Run(stop, start); }) {}

void IdleTrim::Run(const std::stop_token& stop, std::chrono::nanoseconds at_last_trim) const {
  std::chrono::nanoseconds at_last_look = at_last_trim;
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      stopped_.wait_for(lock, stop, period_, [&] { return stop.stop_requested(); });
    }
    if (stop.stop_requested()) return;
    const std::chrono::nanoseconds now = cpu_time_();
    const bool idle = now - at_last_look < kIdle;
    at_last_look = now;
    if (!idle || now - at_last_trim < kWorked) continue;
    trim_();
    at_last_trim = at_last_look = cpu_time_();
  }
}

}  // namespace grpc_pdfium
