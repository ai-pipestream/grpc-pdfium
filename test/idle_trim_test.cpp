// The idle trim: none while the process works, one when it stops, no other
// until it has worked again, and with the real heap the memory really goes
// back to the system.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "idle_trim.h"

namespace {

using namespace std::chrono_literals;

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

template <typename Condition>
bool Soon(Condition&& condition) {
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

void TrimsOnceWhenTheWorkIsDone() {
  std::atomic<bool> working{true};
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  std::chrono::nanoseconds used{0};  // the trim's thread only
  const auto cpu_time = [&]() -> std::chrono::nanoseconds {
    if (working) used += 100ms;
    ++looks;
    return used;
  };
  const grpc_pdfium::IdleTrim idle_trim(1ms, cpu_time, [&] { ++trims; });
  const auto looked = [&](int times) {
    const int from = looks;
    return Soon([&, from] { return looks >= from + times; });
  };
  Check(looked(20), "it looks once a period");
  Check(trims == 0, "no trim while the process works");
  working = false;
  Check(Soon([&] { return trims == 1; }), "a trim when the work is done");
  Check(looked(20), "it keeps looking");
  Check(trims == 1, "one is enough while nothing happens");
  working = true;
  Check(looked(5), "it keeps looking");
  Check(trims == 1, "no trim while it works again");
  working = false;
  Check(Soon([&] { return trims == 2; }), "and one when that is done");
}

void LeavesAnIdleProcessAlone() {
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  const auto cpu_time = [&]() -> std::chrono::nanoseconds {
    return std::min(++looks, 100) * 100us;  // timers and watchdogs, no call
  };
  const grpc_pdfium::IdleTrim idle_trim(1ms, cpu_time, [&] { ++trims; });
  Check(Soon([&] { return looks >= 100; }), "it keeps looking");
  Check(trims == 0, "10 ms of processor time in all is no work");
}

void ReadsTheProcessorTimeOfTheProcess() {
  std::atomic<int> trims{0};
  const grpc_pdfium::IdleTrim idle_trim(20ms, {}, [&] { ++trims; });
  const std::clock_t start = std::clock();
  while (std::clock() - start < CLOCKS_PER_SEC / 5) {
  }
  Check(Soon([&] { return trims >= 1; }), "a fifth of a second of real work, then a trim");
}

// Not under the sanitizers that bring an allocator of their own.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
long ResidentMib() {
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    if (line.rfind("RssAnon:", 0) == 0) return std::atol(line.c_str() + 8) / 1024;
  }
  Check(false, "RssAnon in /proc/self/status");
  return 0;
}

void TheSystemGetsTheMemoryBack() {
  // Small blocks, a few of which stay: the free ones between them are what
  // glibc keeps.
  constexpr std::size_t kBlock = 4000;
  std::vector<std::unique_ptr<char[]>> blocks((200u << 20) / kBlock);
  for (auto& block : blocks) {
    block = std::make_unique<char[]>(kBlock);
    std::fill_n(block.get(), kBlock, 'x');
  }
  const long full = ResidentMib();
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (i % 1000 != 999) blocks[i].reset();
  }
  Check(full > 180 && ResidentMib() > full - 50, "glibc keeps what was freed");
  bool first = true;
  const auto worked = [&]() -> std::chrono::nanoseconds { return std::exchange(first, false) ? 0s : 1s; };
  const grpc_pdfium::IdleTrim idle_trim(1ms, worked);
  Check(Soon([&] { return ResidentMib() < full - 150; }), "the memory goes back once the process is idle");
}
#endif

}  // namespace

int main() {
  TrimsOnceWhenTheWorkIsDone();
  LeavesAnIdleProcessAlone();
  ReadsTheProcessorTimeOfTheProcess();
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  TheSystemGetsTheMemoryBack();
#endif
  if (failures == 0) {
    std::printf("idle_trim: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "idle_trim: %d check(s) failed\n", failures);
  return 1;
}
