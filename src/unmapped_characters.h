#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"
#include "fpdf_text.h"

namespace grpc_pdfium {

// The characters of one page's text layer that have no Unicode text,
// collected while the text cells are built and then listed on the page's
// chunk with the place each is drawn at, so a client can read them from the
// page's pixels.
class UnmappedCharacters {
 public:
  // char_count is the text page's character count.
  explicit UnmappedCharacters(size_t char_count) : slot_(char_count, -1) {}

  // Character char_index has no Unicode text; pdfium reads raw_code for it.
  void Add(int char_index, uint32_t raw_code);

  // Characters [begin, end) went into text cell cell_index.
  void InCell(int begin, int end, uint32_t cell_index);

  // Lists every character added, in character order. The box is the loose
  // character box the text cells are made of.
  void Emit(FPDF_TEXTPAGE text_page,
            ai::protomolt::parse::pdf::v1::PageChunk* chunk) const;

 private:
  struct Entry {
    int char_index = 0;
    uint32_t raw_code = 0;
    int64_t cell = -1;
  };
  // Position in entries_ by character index; -1 for a mapped character.
  std::vector<int> slot_;
  std::vector<Entry> entries_;
};

}  // namespace grpc_pdfium
