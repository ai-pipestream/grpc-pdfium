#pragma once

#include <vector>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "font_measures.h"
#include "fpdf_text.h"
#include "text_lines.h"
#include "word_breaks.h"

namespace grpc_pdfium {

// What a text cell says of its place on a printed line, for a word set
// along the page's x axis: the line it is on (TextCell.line), its baseline
// (where its first character sits), and its font at its size: the loose box
// reaches from the font's descent to its ascent around the baseline, and
// the capital height is the measured share of that ascent (font_measures.h).
// A word set at an angle gets none of these, and the word after it starts a
// line. One instance per page, fed the words in content order.
class WordMeasures {
 public:
  // `cell` already has the word's box; `first` and `last` are the word's
  // first and last characters on `text_page`.
  void Fill(FPDF_TEXTPAGE text_page, int first, int last,
            const std::vector<CharPlacement>& placements,
            ai::protomolt::parse::pdf::v1::TextCell* cell);

 private:
  LineNumbering lines_;
  CapitalHeights capitals_;
};

}  // namespace grpc_pdfium
