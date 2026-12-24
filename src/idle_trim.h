// Hands a process's unused heap memory back to the system once its work is
// done. glibc keeps what a program frees for its next allocation, and small
// blocks that outlive a document keep whole pages between them: after one
// 11-page paper with dense drawings a text worker held 294 MB of which it
// used 9. On a small board, where every process and the GPU share one
// memory, that is what the next service lacks.
#ifndef GRPC_PDFIUM_IDLE_TRIM_H_
#define GRPC_PDFIUM_IDLE_TRIM_H_

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

namespace grpc_pdfium {

// Looks once a period at the processor time the process has used. A period
// that used almost none, after work since the last trim, is the end of that
// work: then it trims, once. A process that stays busy is left alone. One
// that has done nothing since trims again only when its timers have added up
// to a little work, and finds nothing.
class IdleTrim {
 public:
  using CpuTime = std::function<std::chrono::nanoseconds()>;
  using Trim = std::function<void()>;

  // The defaults read the process's own processor time and call malloc_trim;
  // tests pass their own.
  explicit IdleTrim(std::chrono::milliseconds period = std::chrono::seconds(1),
                    CpuTime cpu_time = {}, Trim trim = {});
  IdleTrim(const IdleTrim&) = delete;
  IdleTrim& operator=(const IdleTrim&) = delete;

 private:
  void Run(const std::stop_token& stop, std::chrono::nanoseconds at_last_trim) const;

  const std::chrono::milliseconds period_;
  const CpuTime cpu_time_;
  const Trim trim_;
  mutable std::mutex mutex_;  // mutable, because the thread of a const one uses them
  mutable std::condition_variable_any stopped_;
  std::jthread thread_;  // last: it uses all of the above
};

}  // namespace grpc_pdfium

#endif  // GRPC_PDFIUM_IDLE_TRIM_H_
