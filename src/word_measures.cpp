#include "word_measures.h"

#include <algorithm>
#include <optional>

#include "fpdf_edit.h"

namespace grpc_pdfium {
namespace {

// Radians either side of level, of a full turn.
constexpr double kLevel = 1e-3;
constexpr double kTurn = 6.283185307179586;

// The ends of the word from character `first` to character `last`, when
// both are set along the page's x axis; nullopt for text at an angle and
// for a character the text page gives no place.
std::optional<WordEnds> LevelWordEnds(FPDF_TEXTPAGE text_page, int first, int last,
                                      const std::vector<CharPlacement>& placements) {
  WordEnds ends;
  for (const int index : {first, last}) {
    const double angle = FPDFText_GetCharAngle(text_page, index);
    if (angle < 0 || (angle > kLevel && angle < kTurn - kLevel)) return std::nullopt;
    const CharPlacement& placed = placements[static_cast<size_t>(index)];
    FS_RECTF box;
    // ReadPlacements leaves the size 0 for a character without an origin.
    if (placed.font_size == 0 || !FPDFText_GetLooseCharBox(text_page, index, &box)) {
      return std::nullopt;
    }
    const double advance = static_cast<double>(box.right) - box.left;
    const double bottom = std::min(box.top, box.bottom);
    const double top = std::max(box.top, box.bottom);
    if (advance < 0 || !(top > bottom)) return std::nullopt;
    if (index == first) {
      ends.start_x = placed.origin_x;
      ends.first_advance = advance;
      ends.first_bottom = bottom;
      ends.first_top = top;
    }
    if (index == last) {
      ends.end_x = placed.origin_x + advance;
      ends.last_advance = advance;
      ends.last_bottom = bottom;
      ends.last_top = top;
    }
  }
  return ends;
}

}  // namespace

void WordMeasures::Fill(FPDF_TEXTPAGE text_page, int first, int last,
                        const std::vector<CharPlacement>& placements,
                        ai::protomolt::parse::pdf::v1::TextCell* cell) {
  const std::optional<WordEnds> ends = LevelWordEnds(text_page, first, last, placements);
  if (!ends.has_value()) {
    lines_.Break();
    return;
  }
  cell->set_line(lines_.Place(*ends));
  const double baseline = placements[static_cast<size_t>(first)].origin_y;
  cell->set_baseline(baseline);
  const double bottom = std::min(cell->bbox().y0(), cell->bbox().y1());
  const double top = std::max(cell->bbox().y0(), cell->bbox().y1());
  if (!(top > baseline) || bottom > baseline) return;
  cell->set_ascent(top - baseline);
  cell->set_descent(bottom - baseline);
  FPDF_PAGEOBJECT text_object = FPDFText_GetTextObject(text_page, first);
  FPDF_FONT font = text_object != nullptr ? FPDFTextObj_GetFont(text_object) : nullptr;
  if (const std::optional<double> share = capitals_.ShareOfAscent(font)) {
    cell->set_cap_height(*share * (top - baseline));
  }
}

}  // namespace grpc_pdfium
