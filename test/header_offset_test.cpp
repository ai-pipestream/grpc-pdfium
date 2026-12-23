// A PDF whose header does not start at byte 0. The document goes through the
// real front to its workers, by bytes and then by hash, and must give what the
// same document gives without the leading bytes. Bytes with no header where
// PDFium looks for one stay LOAD_STATUS_NOT_PDF. PDFium itself is asked where
// that limit is, so an upgrade that moves it fails here.

#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "fpdfview.h"
#include "front_process.h"
#include "sha256.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

// What the three document RPCs answered for one document.
struct Answers {
  pdfv1::LoadStatus probe = pdfv1::LOAD_STATUS_UNSPECIFIED;
  pdfv1::LoadStatus parse = pdfv1::LOAD_STATUS_UNSPECIFIED;
  pdfv1::LoadStatus render = pdfv1::LOAD_STATUS_UNSPECIFIED;
  std::string pages;    // The page inventory and every page chunk, serialized.
  std::string rasters;  // Every raster, serialized.
  int cells = 0;
};

Answers Ask(pdfv1::PdfBackendService::Stub* stub,
            const pdfv1::PdfDocument& document, const std::string& name) {
  Answers answers;
  {
    grpc::ClientContext ctx;
    pdfv1::ProbeRequest request;
    *request.mutable_document() = document;
    pdfv1::ProbeResponse response;
    Check(stub->Probe(&ctx, request, &response).ok(), name + ": Probe is OK");
    answers.probe = response.capabilities().load_status();
  }
  {
    grpc::ClientContext ctx;
    pdfv1::ParseRequest request;
    *request.mutable_document() = document;
    auto reader = stub->Parse(&ctx, request);
    pdfv1::ParseResponse message;
    while (reader->Read(&message)) {
      if (message.has_header()) {
        answers.parse = message.header().capabilities().load_status();
        for (const auto& page : message.header().pages()) {
          answers.pages += page.SerializeAsString();
        }
      }
      if (message.has_page()) {
        answers.pages += message.page().SerializeAsString();
        answers.cells += message.page().text_cells_size();
      }
    }
    Check(reader->Finish().ok(), name + ": Parse is OK");
  }
  {
    grpc::ClientContext ctx;
    pdfv1::RenderRequest request;
    *request.mutable_document() = document;
    request.set_dpi(72.0);
    auto reader = stub->Render(&ctx, request);
    pdfv1::RenderResponse message;
    // Render sends a head only to say why there is no raster.
    answers.render = pdfv1::LOAD_STATUS_OK;
    while (reader->Read(&message)) {
      if (message.has_head()) answers.render = message.head().load_status();
      if (message.has_raster()) {
        answers.rasters += message.raster().SerializeAsString();
      }
    }
    Check(reader->Finish().ok(), name + ": Render is OK");
  }
  return answers;
}

void CheckStatus(const Answers& answers, pdfv1::LoadStatus expected,
                 const std::string& name) {
  const std::string want = " is " + pdfv1::LoadStatus_Name(expected);
  Check(answers.probe == expected, name + ": Probe" + want);
  Check(answers.parse == expected, name + ": Parse" + want);
  Check(answers.render == expected, name + ": Render" + want);
  Check(answers.rasters.empty() == (expected != pdfv1::LOAD_STATUS_OK),
        name + ": rasters only from a document that opens");
}

// Whether PDFium opens the document with this many bytes in front of it.
bool EngineOpens(const std::string& pdf, size_t leading_bytes) {
  const std::string bytes = std::string(leading_bytes, '\n') + pdf;
  FPDF_DOCUMENT document =
      FPDF_LoadMemDocument64(bytes.data(), bytes.size(), nullptr);
  if (document == nullptr) return false;
  FPDF_CloseDocument(document);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <grpc_pdfium binary> <hello.pdf>\n",
                 argv[0]);
    return 2;
  }
  std::ifstream in(argv[2], std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const std::string hello = buffer.str();
  Check(!hello.empty(), "fixture PDF read");

  Front front = LaunchFront(argv[1], {{"GRPC_PDFIUM_WORKERS", "1"},
                                      {"GRPC_PDFIUM_RENDER_WORKERS", "1"}});
  Check(front.port > 0, "front reported its bound port");
  if (failures > 0) {
    StopFront(&front);
    return 1;
  }
  auto stub = pdfv1::PdfBackendService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(front.port),
                          grpc::InsecureChannelCredentials()));

  pdfv1::PdfDocument plain;
  plain.set_data(hello);
  const Answers expected = Ask(stub.get(), plain, "hello.pdf");
  CheckStatus(expected, pdfv1::LOAD_STATUS_OK, "hello.pdf");
  Check(expected.cells > 0, "hello.pdf has text cells");
  Check(!expected.rasters.empty(), "hello.pdf has a raster");

  struct Prefix {
    std::string name;
    std::string bytes;
  };
  const std::vector<Prefix> readable = {
      {"byte order mark", "\xEF\xBB\xBF"},
      {"line break", "\r\n"},
      {"37 junk bytes", "HTTP/1.1 200 OK; not part of the PDF\n"},
      {"header at byte 1024", std::string(1024, '\n')},
  };
  for (const Prefix& prefix : readable) {
    const std::string bytes = prefix.bytes + hello;
    pdfv1::PdfDocument document;
    document.set_data(bytes);
    document.set_sha256(grpc_pdfium::Sha256Hex(bytes));
    const Answers by_bytes = Ask(stub.get(), document, prefix.name);
    CheckStatus(by_bytes, pdfv1::LOAD_STATUS_OK, prefix.name);
    Check(by_bytes.pages == expected.pages,
          prefix.name + ": the same pages and text cells");
    Check(by_bytes.rasters == expected.rasters,
          prefix.name + ": the same raster");

    // The cache key is the hash of the bytes as sent, leading bytes included.
    document.clear_data();
    const Answers by_hash = Ask(stub.get(), document, prefix.name + " by hash");
    CheckStatus(by_hash, pdfv1::LOAD_STATUS_OK, prefix.name + " by hash");
    Check(by_hash.pages == expected.pages,
          prefix.name + " by hash: the same pages and text cells");
  }

  const std::vector<Prefix> unreadable = {
      {"header at byte 1025", std::string(1025, '\n') + hello},
      {"no header", "not a pdf"},
      {"no bytes after a cut header", "%PD"},
  };
  for (const Prefix& bad : unreadable) {
    pdfv1::PdfDocument document;
    document.set_data(bad.bytes);
    CheckStatus(Ask(stub.get(), document, bad.name), pdfv1::LOAD_STATUS_NOT_PDF,
                bad.name);
  }

  // A header with nothing behind it is a PDF too damaged to open.
  pdfv1::PdfDocument damaged;
  damaged.set_data("junk\n%PDF-1.7\n");
  CheckStatus(Ask(stub.get(), damaged, "header only"),
              pdfv1::LOAD_STATUS_CORRUPT, "header only");

  StopFront(&front);

  FPDF_InitLibrary();
  Check(EngineOpens(hello, 1024), "PDFium reads a header at byte 1024");
  Check(!EngineOpens(hello, 1025), "PDFium reads no header at byte 1025");
  FPDF_DestroyLibrary();

  if (failures == 0) std::printf("header offset test passed\n");
  return failures == 0 ? 0 : 1;
}
