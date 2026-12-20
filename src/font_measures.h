#pragma once

#include <map>
#include <optional>

#include "fpdfview.h"

namespace grpc_pdfium {

// The vertical measures of a font in ems from the baseline (TextCell.ascent,
// descent and cap_height before the size), each unset when PDFium cannot
// read it.
struct FontMeasures {
  // Above zero.
  std::optional<double> ascent;
  // Zero or below.
  std::optional<double> descent;
  // How high the flat capitals rise. PDFium has no call for it, so it is
  // measured: the height that the outlines of most of the flat-topped
  // capitals the font draws rise to. Capitals that agree on none give none.
  // One outside 0.05 to 1 of the ascent is not a
  // capital height, and the font has none; neither has a font that draws
  // none of those capitals (a symbol font, or a subset without them, for
  // which PDFium draws its .notdef glyph instead). Nor has a font drawn in
  // a multiple-master stand-in face: the process shares that face, and
  // reading its outline would change the boxes of every page read after.
  std::optional<double> cap_height;
};

// Reads each font once. One instance per page.
class FontMeasuresCache {
 public:
  const FontMeasures& Of(FPDF_FONT font);

 private:
  std::map<FPDF_FONT, FontMeasures> fonts_;
};

}  // namespace grpc_pdfium
