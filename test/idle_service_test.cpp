// The real service gives memory back: after a page of many small shapes the
// front and its text worker return to what they held before it. Without the
// idle trim each keeps tens of megabytes for its next allocation.

#include <dirent.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "front_process.h"
#include "one_page_pdf.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

// A number from /proc/<pid>/status; 0 when the process is gone.
long StatusValue(pid_t pid, const std::string& name) {
  std::ifstream status("/proc/" + std::to_string(pid) + "/status");
  for (std::string line; std::getline(status, line);) {
    if (line.starts_with(name + ":")) return std::atol(line.c_str() + name.size() + 1);
  }
  return 0;
}

// The front and its workers together, in MiB.
long Mib(pid_t front, const std::string& name) {
  long kib = StatusValue(front, name);
  DIR* proc = opendir("/proc");
  if (proc == nullptr) return 0;
  while (const dirent* entry = readdir(proc)) {
    const pid_t pid = std::atoi(entry->d_name);
    if (pid > 0 && StatusValue(pid, "PPid") == front) kib += StatusValue(pid, name);
  }
  closedir(proc);
  return kib / 1024;
}

// One page of small filled shapes, each with a colour of its own.
std::string DensePdf() {
  std::string content;
  for (int i = 0; i < 60000; ++i) {
    char shape[128];
    std::snprintf(shape, sizeof(shape), "0.%03d 0.%03d 0 rg %d %d m %d %d l %d %d l f\n",
                  i % 1000, i / 1000, i % 600, i / 100, i % 600 + 3, i / 100, i % 600, i / 100 + 3);
    content += shape;
  }
  return OnePagePdf(content);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <grpc_pdfium binary>\n", argv[0]);
    return 2;
  }
  Front front = LaunchFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                                      {"GRPC_PDFIUM_RENDER_WORKERS", "1"},
                                      {"GRPC_PDFIUM_CACHE_MAX_DOCUMENTS", "0"}});
  Check(front.port > 0, "the front started");
  if (front.port > 0) {
    grpc::ChannelArguments arguments;
    arguments.SetMaxReceiveMessageSize(-1);  // the page is one message
    const auto stub = pdfv1::PdfBackendService::NewStub(
        grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(front.port),
                                  grpc::InsecureChannelCredentials(), arguments));
    const auto parse = [&](const std::string& data) {
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + std::chrono::minutes(2));
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(data);
      request.add_families(pdfv1::PDF_FAMILY_VECTOR_SHAPES);
      const auto reader = stub->Parse(&context, request);
      int shapes = 0;
      for (pdfv1::ParseResponse message; reader->Read(&message);) {
        shapes += message.page().shapes_size();
      }
      return reader->Finish().ok() ? shapes : -1;
    };
    // The first call pays for what every process sets up once.
    Check(parse(OnePagePdf("0 0 m 9 9 l S")) == 1, "a small page parses");
    const long before = Mib(front.pid, "RssAnon");
    Check(parse(DensePdf()) == 60000, "every shape of the dense page arrives");
    Check(Mib(front.pid, "VmHWM") > before + 100, "the dense page needs memory");
    long after = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      after = Mib(front.pid, "RssAnon");
    } while (after > before + 16 && std::chrono::steady_clock::now() < deadline);
    std::printf("idle_service: %ld MiB before, %ld MiB after\n", before, after);
    Check(after <= before + 16, "the memory goes back once the service is idle");
  }
  StopFront(&front);
  if (failures == 0) {
    std::printf("idle_service: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "idle_service: %d check(s) failed\n", failures);
  return 1;
}
