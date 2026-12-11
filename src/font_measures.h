#pragma once

#include <map>
#include <optional>

#include "fpdfview.h"

namespace grpc_pdfium {

// How high the flat capitals of a font rise, as a share of how high the
// font reaches above the baseline (TextCell.cap_height over
// TextCell.ascent). PDFium reports a font's ascent and descent but not its
// capital height, so it is measured: the top of the outline of the first
// flat-topped capital the font can draw (H first). A share outside 0.05 to
// 1 is not a capital height and reads as 1, the whole ascent. A font that
// draws none of those capitals (a symbol font, a subset without them) has
// no measure. Neither has a font drawn in a multiple-master stand-in face:
// the process shares that face, and reading its outline would change the
// boxes of every page read after. One instance per page; it measures each
// font once.
class CapitalHeights {
 public:
  std::optional<double> ShareOfAscent(FPDF_FONT font);

 private:
  std::map<FPDF_FONT, std::optional<double>> shares_;
};

}  // namespace grpc_pdfium
