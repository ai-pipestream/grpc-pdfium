// Pool test: launch the real front binary (which spawns its worker
// processes), parse its listening line for the ephemeral port, dial it,
// and check that Probe and Parse round-trip through the pool. This is the
// process topology production runs, not an in-process shortcut.
//
// A front with one text worker and one render worker parses a generated
// page set in a substituted multiple-master font, renders it, and parses it
// again: the cells must not move, which they did while one worker served
// both. Bare workers started per role must refuse the other role's RPCs.
//
// The second half exercises the content-addressed handshake
// (PdfDocument.sha256): the byte cache lives in the front, so these checks
// must go through the real binary. The child runs with
// GRPC_PDFIUM_CACHE_MAX_DOCUMENTS=2 so eviction is reachable.
//
// The last part runs fronts with one worker and short limits, and freezes
// the worker with SIGSTOP the way a pathological document wedges one, to
// check that deadlines, cancellation, the bounded wait for a worker and
// the watchdog all free the pool.
// A front under a one-second watchdog parses a document whose page
// inventory takes seconds, which the worker's progress signals must carry
// through. A last front runs its worker under a 1 GiB address-space limit
// and feeds it a decompression bomb, which must cost that worker and
// nothing more.

#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>
#include <grpcpp/support/byte_buffer.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "parse_stream_checks.h"
#include "sha256.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

// A check about a call: a failure also prints the call's gRPC status, so
// the log says how the call ended.
void CheckCall(bool ok, const char* what, const grpc::Status& status) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s (gRPC status %d: %s)\n", what,
                 static_cast<int>(status.error_code()),
                 status.error_message().c_str());
    ++failures;
  }
}

// A running front process and the port it bound.
struct Front {
  pid_t pid = -1;
  int port = 0;
  int out_fd = -1;
};

// Launches the front binary on an ephemeral port with extra environment and
// reads its listening line for the bound port.
Front StartFront(const char* binary,
                 const std::vector<std::pair<const char*, const char*>>& env) {
  Front front;
  int out_pipe[2];
  Check(pipe(out_pipe) == 0, "stdout pipe created");
  front.pid = fork();
  if (front.pid == 0) {
    dup2(out_pipe[1], STDOUT_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    setenv("GRPC_PDFIUM_PORT", "0", 1);
    for (const auto& [name, value] : env) setenv(name, value, 1);
    execl(binary, binary, static_cast<char*>(nullptr));
    std::perror("execl front");
    _exit(127);
  }
  close(out_pipe[1]);
  front.out_fd = out_pipe[0];
  std::string line;
  char c = 0;
  while (read(front.out_fd, &c, 1) == 1 && c != '\n') line.push_back(c);
  const char* marker = "listening on 0.0.0.0:";
  size_t pos = line.find(marker);
  if (pos != std::string::npos) {
    front.port = std::atoi(line.c_str() + pos + std::strlen(marker));
  }
  Check(front.port > 0, "front reported its bound port");
  return front;
}

// True when the front binary, run with extra environment, exits with a
// failure status within ten seconds instead of starting to serve.
bool RefusesToStart(
    const char* binary,
    const std::vector<std::pair<const char*, const char*>>& env) {
  const pid_t pid = fork();
  if (pid == 0) {
    setenv("GRPC_PDFIUM_PORT", "0", 1);
    setenv("GRPC_PDFIUM_WORKERS", "1", 1);
    for (const auto& [name, value] : env) setenv(name, value, 1);
    execl(binary, binary, static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  for (int i = 0; i < 100; ++i) {
    if (waitpid(pid, &status, WNOHANG) == pid) {
      return WIFEXITED(status) && WEXITSTATUS(status) != 0 &&
             WEXITSTATUS(status) != 127;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(pid, SIGKILL);
  waitpid(pid, &status, 0);
  return false;
}

void StopFront(Front* front) {
  kill(front->pid, SIGTERM);
  // The front owns worker children; give it a moment, then make sure it is
  // gone either way.
  int status = 0;
  if (waitpid(front->pid, &status, WNOHANG) == 0) {
    sleep(1);
    if (waitpid(front->pid, &status, WNOHANG) == 0) {
      kill(front->pid, SIGKILL);
      waitpid(front->pid, &status, 0);
    }
  }
  close(front->out_fd);
}

// The front's worker processes: its children, found through /proc.
std::vector<pid_t> WorkerPids(pid_t front) {
  std::vector<pid_t> pids;
  DIR* proc = opendir("/proc");
  if (proc == nullptr) return pids;
  while (dirent* entry = readdir(proc)) {
    const pid_t pid = std::atoi(entry->d_name);
    if (pid <= 0) continue;
    std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
    std::string stat;
    std::getline(stat_file, stat);
    // Fields after the command name, which sits in parentheses: state, ppid.
    const size_t close_paren = stat.rfind(')');
    if (close_paren == std::string::npos) continue;
    std::istringstream rest(stat.substr(close_paren + 1));
    std::string state;
    pid_t ppid = 0;
    rest >> state >> ppid;
    if (ppid == front) pids.push_back(pid);
  }
  closedir(proc);
  return pids;
}

// The front's worker processes of one role: those whose command line
// carries --role <role>.
std::vector<pid_t> WorkerPids(pid_t front, const std::string& role) {
  std::vector<pid_t> pids;
  for (pid_t pid : WorkerPids(front)) {
    std::ifstream cmdline_file("/proc/" + std::to_string(pid) + "/cmdline",
                               std::ios::binary);
    std::ostringstream cmdline;
    cmdline << cmdline_file.rdbuf();
    const std::string wanted = std::string("--role") + '\0' + role + '\0';
    if (cmdline.str().find(wanted) != std::string::npos) pids.push_back(pid);
  }
  return pids;
}

// Whether pid is a live process rather than a zombie its parent has not
// reaped, from /proc.
bool Running(pid_t pid) {
  std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
  std::string stat;
  std::getline(stat_file, stat);
  const size_t close_paren = stat.rfind(')');
  if (close_paren == std::string::npos) return false;
  std::istringstream rest(stat.substr(close_paren + 1));
  std::string state;
  rest >> state;
  return !state.empty() && state != "Z" && state != "X";
}

// Freezes the front's only text worker (the one Probe and Parse lease), the
// way a document that never finishes wedges one. The front's kill (SIGKILL)
// still ends it.
//
// kill() returns before the stop takes hold: the kernel hands SIGSTOP to
// one thread, and only once that thread runs are the others told to stop.
// On a loaded host that can take long enough for a thread still running to
// serve the next call, so this waits until every thread is stopped.
bool FreezeWorker(pid_t front) {
  const std::vector<pid_t> workers = WorkerPids(front, "text");
  if (workers.size() != 1 || kill(workers[0], SIGSTOP) != 0) return false;
  const std::string tasks = "/proc/" + std::to_string(workers[0]) + "/task";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    DIR* dir = opendir(tasks.c_str());
    if (dir == nullptr) return false;
    bool all_stopped = true;
    while (dirent* entry = readdir(dir)) {
      if (entry->d_name[0] == '.') continue;
      std::ifstream stat_file(tasks + "/" + entry->d_name + "/stat");
      std::string stat;
      std::getline(stat_file, stat);
      const size_t close_paren = stat.rfind(')');
      const char state =
          close_paren == std::string::npos || close_paren + 2 >= stat.size()
              ? '?'
              : stat[close_paren + 2];
      if (state != 'T') all_stopped = false;
    }
    closedir(dir);
    if (all_stopped) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

// What grpc.health.v1.Health/Check answers for the whole server (service
// ""), as the HealthCheckResponse.ServingStatus number: 1 SERVING, 2
// NOT_SERVING; -1 when the call fails. The request is the empty message
// and the response one enum field, read here without generated stubs.
int HealthStatus(int port) {
  auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                     grpc::InsecureChannelCredentials());
  grpc::GenericStub stub(channel);
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
  const grpc::Slice empty;
  const grpc::ByteBuffer request(&empty, 1);
  grpc::ByteBuffer response;
  std::promise<grpc::Status> done;
  stub.UnaryCall(&ctx, "/grpc.health.v1.Health/Check", grpc::StubOptions(),
                 &request, &response,
                 [&done](grpc::Status status) { done.set_value(status); });
  if (!done.get_future().get().ok()) return -1;
  std::vector<grpc::Slice> slices;
  if (!response.Dump(&slices).ok()) return -1;
  std::string bytes;
  for (const grpc::Slice& slice : slices) {
    bytes.append(reinterpret_cast<const char*>(slice.begin()), slice.size());
  }
  // Field 1, varint: tag 0x08 then the status. An absent field is 0.
  if (bytes.empty()) return 0;
  return bytes.size() == 2 && bytes[0] == 0x08 ? bytes[1] : -1;
}

// Waits up to limit for the health status to become wanted.
bool HealthBecomes(int port, int wanted, std::chrono::seconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (HealthStatus(port) == wanted) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return HealthStatus(port) == wanted;
}

// The directory holding the front's worker sockets, read from a worker's
// command line (--worker <socket path>); empty when it cannot be read.
std::string SocketDirOf(pid_t worker) {
  std::ifstream cmdline_file("/proc/" + std::to_string(worker) + "/cmdline",
                             std::ios::binary);
  std::ostringstream cmdline;
  cmdline << cmdline_file.rdbuf();
  const std::string all = cmdline.str();
  const std::string flag = std::string("--worker") + '\0';
  const size_t at = all.find(flag);
  if (at == std::string::npos) return "";
  const std::string socket_path = all.substr(at + flag.size()).c_str();
  const size_t slash = socket_path.rfind('/');
  return slash == std::string::npos ? "" : socket_path.substr(0, slash);
}

std::unique_ptr<pdfv1::PdfBackendService::Stub> Dial(int port) {
  return pdfv1::PdfBackendService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                          grpc::InsecureChannelCredentials()));
}

// A process's resident set size in KiB, from /proc.
long RssKib(pid_t pid) {
  std::ifstream status("/proc/" + std::to_string(pid) + "/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmRSS:", 0) == 0) return std::atol(line.c_str() + 6);
  }
  return -1;
}

// A process's peak resident set size in KiB, from /proc; -1 once it is gone.
long PeakRssKib(pid_t pid) {
  std::ifstream status("/proc/" + std::to_string(pid) + "/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmHWM:", 0) == 0) return std::atol(line.c_str() + 6);
  }
  return -1;
}

// A process's address-space size in KiB, from /proc; -1 once it is gone.
long AddressSpaceKib(pid_t pid) {
  std::ifstream status("/proc/" + std::to_string(pid) + "/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmSize:", 0) == 0) return std::atol(line.c_str() + 7);
  }
  return -1;
}

// A fixture that sits next to the one at fixture_path.
std::string ReadSibling(const std::string& fixture_path, const char* name) {
  const std::string dir = fixture_path.substr(0, fixture_path.rfind('/') + 1);
  std::ifstream in(dir + name, std::ios::binary);
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

// One Parse of the last page of a 100-page document (by hash alone when
// data is empty), and how long it took. inventory is the header's page
// count.
struct TimedParse {
  grpc::Status status;
  int inventory = 0;
  std::chrono::steady_clock::duration took{};
};

TimedParse ParseLastPage(pdfv1::PdfBackendService::Stub* stub,
                         const std::string& data, const std::string& sha) {
  TimedParse out;
  const auto started = std::chrono::steady_clock::now();
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(120));
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(data);
  request.mutable_document()->set_sha256(sha);
  request.add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
  request.mutable_pages()->set_begin(99);
  request.mutable_pages()->set_end(100);
  auto reader = stub->Parse(&ctx, request);
  pdfv1::ParseResponse message;
  while (reader->Read(&message)) {
    if (message.has_header()) out.inventory = message.header().pages_size();
  }
  out.status = reader->Finish();
  out.took = std::chrono::steady_clock::now() - started;
  return out;
}

// A Probe of data with an optional deadline (zero means none).
grpc::Status ProbeWithin(pdfv1::PdfBackendService::Stub* stub,
                         const std::string& data,
                         std::chrono::milliseconds deadline) {
  grpc::ClientContext ctx;
  if (deadline.count() > 0) {
    ctx.set_deadline(std::chrono::system_clock::now() + deadline);
  }
  pdfv1::ProbeRequest request;
  request.mutable_document()->set_data(data);
  pdfv1::ProbeResponse response;
  return stub->Probe(&ctx, request, &response);
}

// A one-page PDF whose text is set in a non-embedded TrueType font with
// /Widths and a name PDFium has no face for, so PDFium substitutes its
// built-in multiple-master face and fits each glyph to the declared width.
// Rendering such a page leaves that shared face in a different state; text
// cells measured after it in the same process came out with other right
// edges. Built here, byte offsets and all, so the test carries no corpus
// file.
std::string SubstitutedFontPdf() {
  std::string widths;
  for (int c = 32; c <= 126; ++c) {
    widths += std::to_string(500 + (c * 37) % 400) + " ";
  }
  const std::string content =
      "BT /F1 24 Tf 72 700 Td (PIONEERS of the Bauhaus) Tj 0 -40 Td "
      "(Substituted widths WMQ ilj) Tj ET";
  const std::vector<std::string> objects = {
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources "
      "<< /Font << /F1 5 0 R >> >> /Contents 4 0 R >>",
      "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
          content + "\nendstream",
      "<< /Type /Font /Subtype /TrueType /BaseFont /BauhausITC-Demi "
      "/FirstChar 32 /LastChar 126 /Widths [" + widths +
          "] /FontDescriptor 6 0 R /Encoding /WinAnsiEncoding >>",
      "<< /Type /FontDescriptor /FontName /BauhausITC-Demi /Flags 32 "
      "/FontBBox [-100 -250 1100 950] /ItalicAngle 0 /Ascent 900 "
      "/Descent -250 /CapHeight 700 /StemV 120 >>",
  };
  std::string pdf = "%PDF-1.4\n";
  std::vector<size_t> offsets;
  for (size_t i = 0; i < objects.size(); ++i) {
    offsets.push_back(pdf.size());
    pdf += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
  }
  const size_t xref = pdf.size();
  pdf += "xref\n0 " + std::to_string(objects.size() + 1) +
         "\n0000000000 65535 f \n";
  for (size_t offset : offsets) {
    char entry[32];
    std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", offset);
    pdf += entry;
  }
  pdf += "trailer\n<< /Size " + std::to_string(objects.size() + 1) +
         " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
  return pdf;
}

// Every text cell a Parse of data returns, as text and bbox, in order.
std::vector<std::string> TextCells(pdfv1::PdfBackendService::Stub* stub,
                                   const std::string& data) {
  std::vector<std::string> cells;
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(data);
  request.add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
  auto reader = stub->Parse(&ctx, request);
  pdfv1::ParseResponse message;
  while (reader->Read(&message)) {
    if (!message.has_page()) continue;
    for (const auto& cell : message.page().text_cells()) {
      char box[160];
      std::snprintf(box, sizeof(box), " [%.4f %.4f %.4f %.4f]", cell.bbox().x0(),
                    cell.bbox().y0(), cell.bbox().x1(), cell.bbox().y1());
      cells.push_back(cell.text() + box);
    }
  }
  if (!reader->Finish().ok()) cells.push_back("<parse failed>");
  return cells;
}

// Renders every page of the document (by hash alone when data is empty) and
// counts the rasters.
int RenderPages(pdfv1::PdfBackendService::Stub* stub, const std::string& data,
                const std::string& sha, double dpi) {
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
  pdfv1::RenderRequest request;
  request.mutable_document()->set_data(data);
  if (!sha.empty()) request.mutable_document()->set_sha256(sha);
  request.set_dpi(dpi);
  auto reader = stub->Render(&ctx, request);
  pdfv1::RenderResponse message;
  int rasters = 0;
  while (reader->Read(&message)) rasters += message.has_raster() ? 1 : 0;
  return reader->Finish().ok() ? rasters : -1;
}

// Starts a bare worker of role on socket_path, the way the pool does, and
// waits for its socket.
pid_t StartWorker(const char* binary, const std::string& socket_path,
                  const char* role) {
  unlink(socket_path.c_str());
  const pid_t pid = fork();
  if (pid == 0) {
    execl(binary, binary, "--worker", socket_path.c_str(), "--role", role,
          static_cast<char*>(nullptr));
    _exit(127);
  }
  return pid;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <grpc_pdfium binary> <hello.pdf>\n",
                 argv[0]);
    return 2;
  }

  std::string fixture;
  {
    std::ifstream in(argv[2], std::ios::binary);
    std::ostringstream buf;
    buf << in.rdbuf();
    fixture = buf.str();
  }
  Check(!fixture.empty(), "fixture PDF read");

  Front front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "2"},
                                     {"GRPC_PDFIUM_CACHE_MAX_DOCUMENTS", "2"}});
  if (front.port > 0) {
    auto stub = Dial(front.port);

    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_data(fixture);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok(), "Probe through the pool succeeded");
      Check(response.capabilities().load_status() == pdfv1::LOAD_STATUS_OK,
            "pool Probe loads the fixture");
    }

    // GetServiceInfo is answered by the front itself, no worker round-trip.
    {
      grpc::ClientContext ctx;
      pdfv1::ServiceInfoRequest request;
      pdfv1::ServiceInfoResponse response;
      grpc::Status status = stub->GetServiceInfo(&ctx, request, &response);
      Check(status.ok(), "GetServiceInfo through the front succeeded");
      Check(response.backend_name() == "grpc-pdfium",
            "front service info reports the backend name");
      Check(response.engine_version() ==
                "pdfium 154.0.8035.0 (chromium/8035)",
            "front service info reports the engine version");
      Check(!response.build_version().empty(),
            "front service info reports a build version");
      Check(response.ui().title() == "PDFium" &&
                response.ui().path() == "/ui/pdfium" &&
                !response.ui().description().empty(),
            "front service info carries the UiInfo block");
    }

    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(fixture);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      std::string all_text;
      bool saw_header = false;
      bool saw_trailer = false;
      while (reader->Read(&message)) {
        if (message.has_header()) saw_header = true;
        if (message.has_trailer()) saw_trailer = true;
        if (message.has_page()) {
          for (const auto& cell : message.page().text_cells()) {
            all_text += cell.text() + " ";
          }
        }
      }
      Check(reader->Finish().ok(), "pool Parse finished OK");
      Check(saw_header && saw_trailer, "pool Parse framed header and trailer");
      Check(all_text.find("Hello PDF") != std::string::npos,
            "pool Parse returned the fixture text");
    }

    // A range the contract forbids (end not above begin) is answered
    // INVALID_ARGUMENT by the front itself, before it costs a worker.
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(fixture);
      request.mutable_pages()->set_begin(0xFFFFFFFFu);
      request.mutable_pages()->set_end(0xFFFFFFFFu);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      Check(!reader->Read(&message), "front streams nothing for a bad range");
      Check(reader->Finish().error_code() == grpc::INVALID_ARGUMENT,
            "front rejects a Parse range with end not above begin");
    }
    // A range above INT_MAX used to reach a worker as a negative page
    // index and crash it, twice per request with the retry. The worker now
    // clamps it to the page count, so it renders nothing, and to the end
    // of the document when begin is in range.
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      request.mutable_document()->set_data(fixture);
      request.set_dpi(72.0);
      request.mutable_pages()->set_begin(0x80000000u);
      request.mutable_pages()->set_end(0x80000001u);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      bool rastered = false;
      while (reader->Read(&message)) rastered = rastered || message.has_raster();
      Check(reader->Finish().ok() && !rastered,
            "a Render range above INT_MAX is clamped to no page");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      request.mutable_document()->set_data(fixture);
      request.set_dpi(72.0);
      request.mutable_pages()->set_begin(0);
      request.mutable_pages()->set_end(0xFFFFFFFFu);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      int rasters = 0;
      while (reader->Read(&message)) rasters += message.has_raster() ? 1 : 0;
      Check(reader->Finish().ok() && rasters == 1,
            "a Render range to UINT32_MAX renders the document");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(fixture);
      request.mutable_pages()->set_begin(0);
      request.mutable_pages()->set_end(1);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      bool saw_page = false;
      while (reader->Read(&message)) {
        if (message.has_page()) saw_page = true;
      }
      Check(reader->Finish().ok() && saw_page,
            "pool still parses after the out-of-range requests");
    }

    // The content-addressed handshake. The cache runs with capacity 2
    // (GRPC_PDFIUM_CACHE_MAX_DOCUMENTS above) so eviction is testable.
    Check(grpc_pdfium::Sha256Hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256 matches the empty-string vector");
    const std::string fixture_sha = grpc_pdfium::Sha256Hex(fixture);
    Check(fixture_sha.size() == 64, "fixture hash is lowercase hex");
    std::string wrong_sha = fixture_sha;
    wrong_sha[0] = wrong_sha[0] == '0' ? '1' : '0';

    // First call by hash: cache miss, typed BYTES_REQUIRED, no gRPC error.
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_sha256(fixture_sha);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok(), "Probe by hash is not a gRPC error");
      Check(response.capabilities().load_status() ==
                pdfv1::LOAD_STATUS_BYTES_REQUIRED,
            "unknown hash reports LOAD_STATUS_BYTES_REQUIRED");
    }

    // Bytes with a wrong hash: typed HASH_MISMATCH on all three surfaces.
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      auto* doc = request.mutable_document();
      doc->set_data(fixture);
      doc->set_sha256(wrong_sha);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok(), "hash mismatch Probe is not a gRPC error");
      Check(response.capabilities().load_status() ==
                pdfv1::LOAD_STATUS_HASH_MISMATCH,
            "wrong hash reports LOAD_STATUS_HASH_MISMATCH");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      auto* doc = request.mutable_document();
      doc->set_data(fixture);
      doc->set_sha256(wrong_sha);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      Check(reader->Read(&message) && message.has_header(),
            "hash mismatch Parse still sends the header");
      Check(message.header().capabilities().load_status() ==
                pdfv1::LOAD_STATUS_HASH_MISMATCH,
            "Parse header reports LOAD_STATUS_HASH_MISMATCH");
      Check(!reader->Read(&message), "Parse ends after the mismatch header");
      Check(reader->Finish().ok(), "hash mismatch Parse is not a gRPC error");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      auto* doc = request.mutable_document();
      doc->set_data(fixture);
      doc->set_sha256(wrong_sha);
      request.set_dpi(72.0);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      Check(reader->Read(&message) && message.has_head(),
            "hash mismatch Render sends the head");
      Check(message.head().load_status() == pdfv1::LOAD_STATUS_HASH_MISMATCH,
            "Render head reports LOAD_STATUS_HASH_MISMATCH");
      Check(!reader->Read(&message), "Render ends after the mismatch head");
      Check(reader->Finish().ok(), "hash mismatch Render is not a gRPC error");
    }

    // The retry with bytes and the right hash succeeds and caches them.
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      auto* doc = request.mutable_document();
      doc->set_data(fixture);
      doc->set_sha256(fixture_sha);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok(), "Probe with bytes and hash succeeded");
      Check(response.capabilities().load_status() == pdfv1::LOAD_STATUS_OK,
            "retry with bytes loads the fixture");
    }

    // Second call by hash: the bytes are cached, none ride the wire.
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_sha256(fixture_sha);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok(), "second Probe by hash succeeded");
      Check(response.capabilities().load_status() == pdfv1::LOAD_STATUS_OK,
            "cached hash probes the fixture");
      Check(response.capabilities().page_count() == 1,
            "cached hash reports the fixture's page count");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_sha256(fixture_sha);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      std::string all_text;
      bool saw_trailer = false;
      while (reader->Read(&message)) {
        if (message.has_trailer()) saw_trailer = true;
        if (message.has_page()) {
          for (const auto& cell : message.page().text_cells()) {
            all_text += cell.text() + " ";
          }
        }
      }
      Check(reader->Finish().ok(), "Parse by hash finished OK");
      Check(all_text.find("Hello PDF") != std::string::npos,
            "Parse by hash returned the fixture text");
      Check(saw_trailer, "Parse by hash ends with the trailer");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      request.mutable_document()->set_sha256(fixture_sha);
      request.set_dpi(72.0);
      request.set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      Check(reader->Read(&message) && message.has_raster(),
            "Render by hash produced a raster");
      Check(message.raster().width_px() == 612 &&
                message.raster().height_px() == 792,
            "Render by hash rasterized the cached bytes");
      Check(reader->Finish().ok(), "Render by hash finished OK");
    }

    // Cache misses on Parse and Render: one typed message, then the stream
    // ends, and Finish stays OK.
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_sha256(
          "0000000000000000000000000000000000000000000000000000000000000000");
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      Check(reader->Read(&message) && message.has_header(),
            "Parse cache miss sends the header");
      Check(message.header().capabilities().load_status() ==
                pdfv1::LOAD_STATUS_BYTES_REQUIRED,
            "Parse header reports LOAD_STATUS_BYTES_REQUIRED");
      Check(!reader->Read(&message), "Parse cache miss ends after the header");
      Check(reader->Finish().ok(), "Parse cache miss is not a gRPC error");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      request.mutable_document()->set_sha256(
          "0000000000000000000000000000000000000000000000000000000000000000");
      request.set_dpi(72.0);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      Check(reader->Read(&message) && message.has_head(),
            "Render cache miss sends the head");
      Check(message.head().load_status() == pdfv1::LOAD_STATUS_BYTES_REQUIRED,
            "Render head reports LOAD_STATUS_BYTES_REQUIRED");
      Check(!reader->Read(&message), "Render cache miss ends after the head");
      Check(reader->Finish().ok(), "Render cache miss is not a gRPC error");
    }

    // Empty data without a hash is INVALID_ARGUMENT on all three RPCs.
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.error_code() == grpc::INVALID_ARGUMENT,
            "empty data without hash is INVALID_ARGUMENT on Probe");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      Check(!reader->Read(&message), "invalid Parse streams nothing");
      Check(reader->Finish().error_code() == grpc::INVALID_ARGUMENT,
            "empty data without hash is INVALID_ARGUMENT on Parse");
    }
    {
      grpc::ClientContext ctx;
      pdfv1::RenderRequest request;
      request.set_dpi(72.0);
      auto reader = stub->Render(&ctx, request);
      pdfv1::RenderResponse message;
      Check(!reader->Read(&message), "invalid Render streams nothing");
      Check(reader->Finish().error_code() == grpc::INVALID_ARGUMENT,
            "empty data without hash is INVALID_ARGUMENT on Render");
    }

    // Eviction: capacity is 2, so caching two junk documents evicts the
    // fixture; the junk bytes stay cached even though they are not PDFs.
    {
      const std::string junk_a = "junk document a bytes";
      const std::string junk_b = "junk document b bytes";
      for (const std::string* junk : {&junk_a, &junk_b}) {
        grpc::ClientContext ctx;
        pdfv1::ProbeRequest request;
        auto* doc = request.mutable_document();
        doc->set_data(*junk);
        doc->set_sha256(grpc_pdfium::Sha256Hex(*junk));
        pdfv1::ProbeResponse response;
        grpc::Status status = stub->Probe(&ctx, request, &response);
        Check(status.ok(), "junk upload Probe succeeded");
        Check(response.capabilities().load_status() ==
                  pdfv1::LOAD_STATUS_NOT_PDF,
              "junk bytes report LOAD_STATUS_NOT_PDF");
      }
      {
        grpc::ClientContext ctx;
        pdfv1::ProbeRequest request;
        request.mutable_document()->set_sha256(fixture_sha);
        pdfv1::ProbeResponse response;
        grpc::Status status = stub->Probe(&ctx, request, &response);
        Check(status.ok(), "evicted Probe is not a gRPC error");
        Check(response.capabilities().load_status() ==
                  pdfv1::LOAD_STATUS_BYTES_REQUIRED,
              "the fixture was evicted at capacity 2");
      }
      {
        grpc::ClientContext ctx;
        pdfv1::ProbeRequest request;
        request.mutable_document()->set_sha256(grpc_pdfium::Sha256Hex(junk_a));
        pdfv1::ProbeResponse response;
        grpc::Status status = stub->Probe(&ctx, request, &response);
        Check(status.ok(), "junk Probe by hash succeeded");
        Check(response.capabilities().load_status() ==
                  pdfv1::LOAD_STATUS_NOT_PDF,
              "the newest junk document stayed cached");
      }
    }

    // ParseStream through the front: the chunked upload is assembled in
    // the front, the open and ParsePages go to text workers and RenderPages
    // to render workers, and a cancel ends its request. A verified upload
    // lands in the byte cache, so a client falling back to the unary RPCs
    // can address it by hash.
    parse_stream_checks::CheckAll(stub.get(), fixture, fixture_sha, Check);
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_sha256(fixture_sha);
      pdfv1::ProbeResponse response;
      grpc::Status status = stub->Probe(&ctx, request, &response);
      Check(status.ok() && response.capabilities().load_status() ==
                               pdfv1::LOAD_STATUS_OK,
            "a ParseStream upload is cached for Probe by hash");
    }
  }

  StopFront(&front);

  // Text work and rendering run on separate workers. PDFium substitutes a
  // multiple-master face for a non-embedded TrueType font with /Widths, and
  // rendering a page in it left the face changed: a Parse after a Render on
  // the same worker returned other right edges for the same cells, so the
  // output depended on which worker served it and what it had rendered.
  // With one worker of each role every call lands on the same two
  // processes, and the cells must not move.
  front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                               {"GRPC_PDFIUM_RENDER_WORKERS", "1"}});
  if (front.port > 0) {
    Check(WorkerPids(front.pid, "text").size() == 1 &&
              WorkerPids(front.pid, "render").size() == 1 &&
              WorkerPids(front.pid).size() == 2,
          "the pool runs one text worker and one render worker");
    auto stub = Dial(front.port);
    const std::string substituted = SubstitutedFontPdf();
    const std::vector<std::string> before = TextCells(stub.get(), substituted);
    Check(before.size() == 8, "the substituted-font page parses into 8 cells");
    Check(RenderPages(stub.get(), substituted, "", 72.0) == 1,
          "the substituted-font page renders");
    const std::vector<std::string> after = TextCells(stub.get(), substituted);
    Check(after == before,
          "text cells are identical after the same document was rendered");
    if (after != before) {
      for (size_t i = 0; i < std::max(before.size(), after.size()); ++i) {
        std::fprintf(stderr, "  before: %s\n  after:  %s\n",
                     i < before.size() ? before[i].c_str() : "-",
                     i < after.size() ? after[i].c_str() : "-");
      }
    }
    // The byte cache is the front's, so a Render by hash finds the bytes a
    // Parse uploaded although a different worker serves it.
    {
      grpc::ClientContext ctx;
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(fixture);
      request.mutable_document()->set_sha256(grpc_pdfium::Sha256Hex(fixture));
      request.add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      while (reader->Read(&message)) {
      }
      Check(reader->Finish().ok(), "Parse with bytes and hash caches them");
    }
    Check(RenderPages(stub.get(), "", grpc_pdfium::Sha256Hex(fixture), 72.0) == 1,
          "a Render by hash alone is served from the bytes a Parse cached");
  }
  StopFront(&front);

  // A worker refuses the other role's RPCs, so a text worker cannot render
  // even when dialed directly.
  {
    char dir_template[] = "/tmp/grpc-pdfium-role-XXXXXX";
    const char* dir = mkdtemp(dir_template);
    Check(dir != nullptr, "worker socket directory created");
    if (dir != nullptr) {
      const std::string text_socket = std::string(dir) + "/text.sock";
      const std::string render_socket = std::string(dir) + "/render.sock";
      const pid_t text_pid = StartWorker(argv[1], text_socket, "text");
      const pid_t render_pid = StartWorker(argv[1], render_socket, "render");
      auto text_channel = grpc::CreateChannel("unix://" + text_socket,
                                              grpc::InsecureChannelCredentials());
      auto render_channel = grpc::CreateChannel(
          "unix://" + render_socket, grpc::InsecureChannelCredentials());
      const auto up_by = std::chrono::system_clock::now() + std::chrono::seconds(15);
      Check(text_channel->WaitForConnected(up_by) &&
                render_channel->WaitForConnected(up_by),
            "bare text and render workers come up");
      auto text_stub = pdfv1::PdfBackendService::NewStub(text_channel);
      auto render_stub = pdfv1::PdfBackendService::NewStub(render_channel);
      {
        grpc::ClientContext ctx;
        pdfv1::RenderRequest request;
        request.mutable_document()->set_data(fixture);
        request.set_dpi(72.0);
        auto reader = text_stub->Render(&ctx, request);
        pdfv1::RenderResponse message;
        bool rastered = false;
        while (reader->Read(&message)) rastered = rastered || message.has_raster();
        Check(!rastered && reader->Finish().error_code() ==
                               grpc::StatusCode::FAILED_PRECONDITION,
              "a text worker refuses Render");
      }
      {
        // A stream both parses and renders, which no role worker may do:
        // the front assembles streams and forwards their requests by role.
        grpc::ClientContext ctx;
        auto stream = text_stub->ParseStream(&ctx);
        pdfv1::ParseStreamRequest open;
        open.mutable_open()->set_header_only(true);
        stream->Write(open);
        stream->WritesDone();
        pdfv1::ParseStreamResponse message;
        while (stream->Read(&message)) {
        }
        Check(stream->Finish().error_code() == grpc::StatusCode::FAILED_PRECONDITION,
              "a text worker refuses ParseStream");
      }
      Check(TextCells(text_stub.get(), fixture).size() > 0,
            "a text worker serves Parse");
      Check(TextCells(render_stub.get(), fixture) ==
                std::vector<std::string>{"<parse failed>"},
            "a render worker refuses Parse");
      Check(RenderPages(render_stub.get(), fixture, "", 72.0) == 1,
            "a render worker serves Render");
      for (pid_t pid : {text_pid, render_pid}) {
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, 0);
      }
      unlink(text_socket.c_str());
      unlink(render_socket.c_str());
      rmdir(dir);
    }
  }

  using std::chrono::milliseconds;
  using std::chrono::seconds;

  // Limits that are not counts, or so large that adding them to a clock
  // would overflow it and put every deadline in the past, stop the front at
  // startup instead of being replaced or wrapping.
  Check(RefusesToStart(argv[1], {{"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "10000000000"}}),
        "a request timeout past the ceiling stops the start");
  Check(RefusesToStart(argv[1],
                       {{"GRPC_PDFIUM_QUEUE_TIMEOUT_S", "99999999999999999999"}}),
        "a queue timeout that overflows strtoll stops the start");
  Check(RefusesToStart(argv[1], {{"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "5m"}}),
        "a timeout that is not a number stops the start");
  Check(RefusesToStart(argv[1], {{"GRPC_PDFIUM_WORKER_MAX_BYTES", "1000"}}),
        "a worker limit below the minimum stops the start");

  // One worker, a long watchdog limit and a three-second wait for a free
  // worker: client deadlines and cancellation must reach the worker call,
  // and the wait must end. Before, the front waited on a frozen worker
  // forever and every later request queued behind it.
  front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                               {"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "60"},
                               {"GRPC_PDFIUM_QUEUE_TIMEOUT_S", "3"}});
  if (front.port > 0) {
    auto stub = Dial(front.port);
    {
      const grpc::Status status = ProbeWithin(stub.get(), fixture, seconds(20));
      CheckCall(status.ok(), "one-worker front serves", status);
    }

    Check(FreezeWorker(front.pid), "worker frozen");
    {
      const grpc::Status status = ProbeWithin(stub.get(), fixture, seconds(1));
      CheckCall(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
                "a frozen worker runs into the client's deadline", status);
    }
    {
      const grpc::Status status = ProbeWithin(stub.get(), fixture, seconds(20));
      CheckCall(status.ok(), "the expired call's worker was replaced", status);
    }

    Check(FreezeWorker(front.pid), "worker frozen again");
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_data(fixture);
      pdfv1::ProbeResponse response;
      std::thread canceller([&ctx] {
        std::this_thread::sleep_for(milliseconds(500));
        ctx.TryCancel();
      });
      const grpc::Status status = stub->Probe(&ctx, request, &response);
      canceller.join();
      CheckCall(status.error_code() == grpc::StatusCode::CANCELLED,
                "the client cancels its call to a frozen worker", status);
    }
    {
      const grpc::Status status = ProbeWithin(stub.get(), fixture, seconds(20));
      CheckCall(status.ok(), "the cancelled call's worker was replaced", status);
    }

    Check(FreezeWorker(front.pid), "worker frozen a third time");
    grpc::Status held;
    std::thread holder([&] { held = ProbeWithin(stub.get(), fixture, seconds(8)); });
    std::this_thread::sleep_for(milliseconds(500));
    const auto waited_from = std::chrono::steady_clock::now();
    const grpc::Status queued = ProbeWithin(stub.get(), fixture, seconds(30));
    const auto waited = std::chrono::steady_clock::now() - waited_from;
    holder.join();
    CheckCall(queued.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
              "a request that finds every worker busy gets RESOURCE_EXHAUSTED",
              queued);
    Check(waited >= seconds(2) && waited < seconds(7),
          "the wait for a worker ends at the queue limit");
    CheckCall(held.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
              "the call holding the frozen worker hits its deadline", held);
    Check(ProbeWithin(stub.get(), fixture, seconds(20)).ok(),
          "the pool serves again after the frozen worker is replaced");
  }
  StopFront(&front);

  // A worker call still sending a large request to a worker that stopped
  // reading does not end when its client goes away, so the watchdog kills
  // the worker of a lease still held after its client left. Requests
  // waiting for a worker meanwhile hold no copy of the document: a request
  // addressed by hash gets the cached bytes filled in only once it leases a
  // worker (before, every queued request held a full copy in the front).
  front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                               {"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "60"},
                               {"GRPC_PDFIUM_QUEUE_TIMEOUT_S", "60"}});
  if (front.port > 0) {
    auto stub = Dial(front.port);
    constexpr long kDocumentKib = 16 * 1024;
    const std::string big(static_cast<size_t>(kDocumentKib) * 1024, 'x');
    const std::string big_sha = grpc_pdfium::Sha256Hex(big);
    auto probe_by_hash = [&stub, &big_sha](std::chrono::milliseconds deadline) {
      grpc::ClientContext ctx;
      ctx.set_deadline(std::chrono::system_clock::now() + deadline);
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_sha256(big_sha);
      pdfv1::ProbeResponse response;
      return stub->Probe(&ctx, request, &response);
    };
    {
      grpc::ClientContext ctx;
      pdfv1::ProbeRequest request;
      request.mutable_document()->set_data(big);
      request.mutable_document()->set_sha256(big_sha);
      pdfv1::ProbeResponse response;
      Check(stub->Probe(&ctx, request, &response).ok(),
            "16 MiB document uploaded and cached");
    }
    Check(FreezeWorker(front.pid), "large-request worker frozen");
    // One request holds the frozen worker (with the one copy a worker call
    // needs); eight more queue behind it.
    grpc::Status held;
    std::thread holder([&] { held = probe_by_hash(seconds(4)); });
    std::this_thread::sleep_for(milliseconds(500));
    const long rss_before = RssKib(front.pid);
    std::vector<std::thread> queued;
    for (int i = 0; i < 8; ++i) {
      queued.emplace_back([&] { probe_by_hash(seconds(3)); });
    }
    std::this_thread::sleep_for(milliseconds(1500));
    const long rss_queued = RssKib(front.pid);
    for (auto& t : queued) t.join();
    holder.join();
    Check(rss_before > 0 && rss_queued - rss_before < 2 * kDocumentKib,
          "requests queued by hash hold no copy of the document");
    Check(held.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a large request to a frozen worker runs into its deadline");
    Check(ProbeWithin(stub.get(), fixture, seconds(20)).ok(),
          "the pool serves again after the abandoned large request");
  }
  StopFront(&front);

  // A one-second watchdog: a call that makes no progress has its worker
  // killed and ends DEADLINE_EXCEEDED although its client set no deadline,
  // and the pool recovers on its own.
  front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                               {"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "1"}});
  if (front.port > 0) {
    auto stub = Dial(front.port);
    Check(FreezeWorker(front.pid), "watchdog front's worker frozen");
    const auto started = std::chrono::steady_clock::now();
    const grpc::Status stalled = ProbeWithin(stub.get(), fixture, milliseconds(0));
    const auto took = std::chrono::steady_clock::now() - started;
    Check(stalled.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "the watchdog ends a call whose worker makes no progress");
    Check(took >= seconds(1) && took < seconds(15),
          "the watchdog acts after its limit");
    Check(ProbeWithin(stub.get(), fixture, seconds(20)).ok(),
          "the watchdog's worker was replaced");

    // A client that stops reading: the front blocks writing a 600 DPI raster
    // (about 100 MB, more than any flow-control window) and the lease makes
    // no progress, so the watchdog cuts the call itself.
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(520 * 1024 * 1024);
    auto raster_stub = pdfv1::PdfBackendService::NewStub(grpc::CreateCustomChannel(
        "127.0.0.1:" + std::to_string(front.port),
        grpc::InsecureChannelCredentials(), args));
    grpc::ClientContext ctx;
    pdfv1::RenderRequest request;
    request.mutable_document()->set_data(fixture);
    request.set_dpi(600.0);
    auto reader = raster_stub->Render(&ctx, request);
    std::this_thread::sleep_for(seconds(5));
    pdfv1::RenderResponse message;
    const bool read = reader->Read(&message);
    const grpc::StatusCode cut = reader->Finish().error_code();
    Check(!read && (cut == grpc::StatusCode::CANCELLED ||
                    cut == grpc::StatusCode::DEADLINE_EXCEEDED),
          "the watchdog cuts a call whose client stopped reading");
    Check(ProbeWithin(stub.get(), fixture, seconds(20)).ok(),
          "the pool serves again after the stalled client");
  }
  StopFront(&front);

  // A long document's first Parse: the page inventory loads all 100 pages
  // before the header goes out, several seconds that forward nothing. The
  // engine signals progress per page, so a one-second watchdog leaves the
  // worker alone and its inventory cache survives for the next Parse of
  // the same hash. Before, the watchdog killed the worker on every first
  // Parse, and with it the cache, so the document could never be parsed.
  {
    const std::string slow = ReadSibling(argv[2], "slow-inventory.pdf");
    Check(!slow.empty(), "slow-inventory fixture read");
    front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                                 {"GRPC_PDFIUM_REQUEST_TIMEOUT_S", "1"}});
    if (front.port > 0 && !slow.empty()) {
      auto stub = Dial(front.port);
      const std::string slow_sha = grpc_pdfium::Sha256Hex(slow);
      const TimedParse first = ParseLastPage(stub.get(), slow, slow_sha);
      Check(first.status.ok() && first.inventory == 100,
            "a page inventory longer than the watchdog limit completes");
      Check(first.took >= seconds(2),
            "the fixture's inventory outlasts the watchdog limit (else this "
            "check proves nothing)");
      const TimedParse second = ParseLastPage(stub.get(), "", slow_sha);
      Check(second.status.ok() && second.inventory == 100,
            "the next Parse by hash is served");
      Check(second.took * 2 < first.took,
            "the next Parse by hash reuses the worker's inventory");
    }
    StopFront(&front);
  }

  // A decompression bomb: about two kilobytes whose one attachment inflates
  // to 1 GiB, which PDFium decodes in full just to report its size (about
  // 2 GiB resident at the peak). A Parse that does not ask for attachment
  // data never decodes it and is served whole. One that does: under a 1 GiB
  // worker address-space limit the decode fails inside the worker, which
  // dies; the call ends UNAVAILABLE, no worker ever holds more than the
  // limit, and the pool serves again.
  {
    const std::string bomb = ReadSibling(argv[2], "attachment-bomb.pdf");
    Check(!bomb.empty(), "attachment-bomb fixture read");

    constexpr long kLimitKib = 1024 * 1024;
    front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                                 {"GRPC_PDFIUM_WORKER_MAX_BYTES", "1073741824"}});
    if (front.port > 0 && !bomb.empty()) {
      auto stub = Dial(front.port);
      // The limit is for documents. An idle worker that has already
      // reserved most of it (glibc malloc arenas, 64 MiB of address space
      // each, one per thread that met another in malloc) fails ordinary
      // requests, the default Parse below among them.
      const std::vector<pid_t> idle = WorkerPids(front.pid, "text");
      const long idle_kib = idle.size() == 1 ? AddressSpaceKib(idle[0]) : -1;
      if (idle_kib <= 0 || idle_kib >= kLimitKib / 2) {
        std::fprintf(stderr, "idle bomb worker address space: %ld KiB\n",
                     idle_kib);
      }
      Check(idle_kib > 0 && idle_kib < kLimitKib / 2,
            "an idle worker leaves most of its address-space limit to documents");
      {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
        pdfv1::ParseRequest request;
        request.mutable_document()->set_data(bomb);
        auto reader = stub->Parse(&ctx, request);
        pdfv1::ParseResponse message;
        bool saw_trailer = false;
        int attachments = 0;
        bool sized = false;
        while (reader->Read(&message)) {
          if (message.has_trailer()) saw_trailer = true;
          if (message.has_attachment()) {
            ++attachments;
            sized = sized || message.attachment().has_size_bytes() ||
                    !message.attachment().data().empty();
          }
        }
        const grpc::Status status = reader->Finish();
        CheckCall(status.ok() && saw_trailer,
                  "a default Parse of the bomb is served whole", status);
        CheckCall(attachments == 1 && !sized,
                  "the bomb's attachment is listed without decoding it", status);
      }
      // Sample the worker's peak resident size while the call runs: a
      // worker that survives keeps its peak, one that dies is read until
      // it goes.
      std::atomic<bool> done{false};
      long peak_kib = 0;
      const std::vector<pid_t> workers = WorkerPids(front.pid, "text");
      Check(workers.size() == 1, "bomb front has one text worker");
      std::thread sampler([&] {
        while (!done.load()) {
          for (pid_t pid : workers) peak_kib = std::max(peak_kib, PeakRssKib(pid));
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (pid_t pid : workers) peak_kib = std::max(peak_kib, PeakRssKib(pid));
      });
      grpc::ClientContext ctx;
      ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
      pdfv1::ParseRequest request;
      request.mutable_document()->set_data(bomb);
      request.add_families(pdfv1::PDF_FAMILY_ATTACHMENTS);
      request.mutable_options()->set_include_attachment_data(true);
      auto reader = stub->Parse(&ctx, request);
      pdfv1::ParseResponse message;
      bool saw_trailer = false;
      while (reader->Read(&message)) {
        if (message.has_trailer()) saw_trailer = true;
      }
      const grpc::Status status = reader->Finish();
      done.store(true);
      sampler.join();
      CheckCall(status.error_code() == grpc::StatusCode::UNAVAILABLE && !saw_trailer,
                "a decompression bomb costs its worker and answers UNAVAILABLE",
                status);
      Check(peak_kib > 0 && peak_kib < kLimitKib,
            "the bomb's worker stays under its address-space limit");
      Check(ProbeWithin(stub.get(), fixture, std::chrono::seconds(20)).ok(),
            "the pool serves again after the bomb");
    }
    StopFront(&front);
  }

  // A respawned worker outlives the gRPC thread that respawned it. The
  // worker's parent-death signal follows the thread that forked it, and the
  // synchronous server shuts down threads it no longer needs, so a worker
  // forked on one exited seconds after it came up and the next call routed
  // to it failed. A decompression bomb costs one worker, which the call's
  // own thread respawns; the pool must then keep the same live workers
  // across calls spaced out enough for the server to shut threads down.
  {
    const std::string bomb = ReadSibling(argv[2], "attachment-bomb.pdf");
    // The 1 GiB limit makes the bomb fatal on any host, as above.
    front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "2"},
                                 {"GRPC_PDFIUM_WORKER_MAX_BYTES", "1073741824"}});
    if (front.port > 0 && !bomb.empty()) {
      auto stub = Dial(front.port);
      {
        // Calls beside the bomb make the server start threads it shuts
        // down once they are idle again; the bomb's respawn runs on one.
        std::vector<std::thread> beside;
        for (int call = 0; call < 6; ++call) {
          beside.emplace_back([&] {
            auto caller = Dial(front.port);
            (void)ProbeWithin(caller.get(), fixture, std::chrono::seconds(30));
          });
        }
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
        pdfv1::ParseRequest request;
        request.mutable_document()->set_data(bomb);
        request.add_families(pdfv1::PDF_FAMILY_ATTACHMENTS);
        request.mutable_options()->set_include_attachment_data(true);
        auto reader = stub->Parse(&ctx, request);
        pdfv1::ParseResponse message;
        while (reader->Read(&message)) {
        }
        const grpc::Status status = reader->Finish();
        CheckCall(status.error_code() == grpc::StatusCode::UNAVAILABLE,
                  "the bomb costs a worker", status);
        for (std::thread& caller : beside) caller.join();
      }
      Check(ProbeWithin(stub.get(), fixture, std::chrono::seconds(20)).ok(),
            "the pool serves after the bomb");
      const std::vector<pid_t> respawned = WorkerPids(front.pid, "text");
      bool all_served = true;
      for (int call = 0; call < 4; ++call) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        // A new connection per call, as independent clients make them.
        auto caller = Dial(front.port);
        all_served = ProbeWithin(caller.get(), fixture, std::chrono::seconds(20)).ok() && all_served;
      }
      Check(all_served, "calls spaced out after a respawn are served");
      const std::vector<pid_t> later = WorkerPids(front.pid, "text");
      Check(respawned.size() == 2 && later == respawned &&
                std::ranges::all_of(later, [](pid_t pid) { return Running(pid); }),
            "the respawned worker is still the same running process seconds later");
    }
    StopFront(&front);
  }

  // The health service follows the pool. With its socket directory gone a
  // worker cannot come back, so killing the only render worker leaves the
  // front with none: health must say NOT_SERVING while Render cannot be
  // served, and SERVING again once a render worker is back.
  {
    front = StartFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                                 {"GRPC_PDFIUM_RENDER_WORKERS", "1"}});
    if (front.port > 0) {
      auto stub = Dial(front.port);
      Check(HealthStatus(front.port) == 1, "health: SERVING with the pool up");
      const std::vector<pid_t> render = WorkerPids(front.pid, "render");
      const std::string socket_dir =
          render.size() == 1 ? SocketDirOf(render[0]) : "";
      Check(socket_dir.rfind("/tmp/grpc-pdfium-", 0) == 0,
            "health: found the front's socket directory");
      if (socket_dir.rfind("/tmp/grpc-pdfium-", 0) == 0) {
        if (DIR* dir = opendir(socket_dir.c_str())) {
          while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name != "." && name != "..") {
              unlink((socket_dir + "/" + name).c_str());
            }
          }
          closedir(dir);
        }
        Check(rmdir(socket_dir.c_str()) == 0, "health: socket directory removed");
        Check(kill(render[0], SIGKILL) == 0, "health: render worker killed");
        Check(HealthBecomes(front.port, 2, std::chrono::seconds(15)),
              "health: NOT_SERVING while no render worker is alive");
        Check(ProbeWithin(stub.get(), fixture, std::chrono::seconds(20)).ok(),
              "health: the text worker still answers Probe meanwhile");
        Check(mkdir(socket_dir.c_str(), 0700) == 0,
              "health: socket directory put back");
        Check(HealthBecomes(front.port, 1, std::chrono::seconds(30)),
              "health: SERVING again once a render worker is back");
        Check(RenderPages(stub.get(), fixture, "", 36.0) > 0,
              "health: Render is served after the recovery");
      }
    }
    StopFront(&front);
  }

  if (failures == 0) {
    std::printf("pool_roundtrip: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "pool_roundtrip: %d check(s) failed\n", failures);
  return 1;
}
