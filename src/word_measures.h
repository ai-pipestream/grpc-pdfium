#pragma once

#include <vector>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "font_measures.h"
#include "fpdf_text.h"
#include "text_lines.h"
#include "word_breaks.h"

namespace grpc_pdfium {

// What a text cell says of its place on a printed line, for a word set
// upright along the page's x axis: the line it is on (TextCell.line), its
// baseline (where its first character sits), and the ascent, descent and
// capital height of that character's font (font_measures.h) at the size it
// is drawn.
// A word that is at an angle, slanted, upside down or in a vertical writing
// mode gets none of these, and the word after it starts a line. One
// instance per page, fed the words in content order.
class WordMeasures {
 public:
  // `first` and `last` are the word's first and last characters on
  // `text_page`.
  void Fill(FPDF_TEXTPAGE text_page, int first, int last,
            const std::vector<CharPlacement>& placements,
            ai::protomolt::parse::pdf::v1::TextCell* cell);

 private:
  LineNumbering lines_;
  FontMeasuresCache fonts_;
};

}  // namespace grpc_pdfium
