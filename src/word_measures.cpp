#include "word_measures.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "fpdf_edit.h"

namespace grpc_pdfium {
namespace {

// Radians either side of level, of a full turn.
constexpr double kLevel = 1e-3;
constexpr double kTurn = 6.283185307179586;

// Two characters stand one under the other when their boxes have the same
// sides, to this share of their width, and the second sits at least this
// share of the font's reach lower.
constexpr double kSameSides = 0.01;
constexpr double kMinStep = 0.5;

// Whether the word runs down the page: text in a vertical writing mode,
// which PDFium reports at no angle and whose boxes it makes one em wide
// around the column. One character alone does not tell.
bool SetDownThePage(FPDF_TEXTPAGE text_page, int first, int last,
                    const std::vector<CharPlacement>& placements) {
  if (first == last) return false;
  FS_RECTF box;
  FS_RECTF next;
  if (!FPDFText_GetLooseCharBox(text_page, first, &box) ||
      !FPDFText_GetLooseCharBox(text_page, first + 1, &next)) {
    return false;
  }
  const double sides = kSameSides * std::fabs(box.right - box.left);
  if (std::fabs(next.left - box.left) > sides || std::fabs(next.right - box.right) > sides) {
    return false;
  }
  const double down = placements[static_cast<size_t>(first)].origin_y -
                      placements[static_cast<size_t>(first) + 1].origin_y;
  return down > kMinStep * std::fabs(box.top - box.bottom);
}

// How many points one em of the character's font is high as drawn: its
// size through the text matrix. 0 or less for a character drawn upside
// down or one the text page gives no matrix.
double EmHeight(FPDF_TEXTPAGE text_page, int index) {
  FS_MATRIX matrix;
  if (!FPDFText_GetMatrix(text_page, index, &matrix)) return 0;
  return FPDFText_GetFontSize(text_page, index) * static_cast<double>(matrix.d);
}

// The ends of the word from character `first` to character `last`, when
// both are set along the page's x axis; nullopt for text at an angle or
// down the page and for a character the text page gives no place.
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
  if (SetDownThePage(text_page, first, last, placements)) return std::nullopt;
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
  cell->set_baseline(placements[static_cast<size_t>(first)].origin_y);
  // From the font, not from the word's boxes: PDFium stretches a loose box
  // over a glyph that rises out of its font, and a word joined across a
  // line-end hyphen has a box over both lines.
  const double em = EmHeight(text_page, first);
  FPDF_PAGEOBJECT text_object = FPDFText_GetTextObject(text_page, first);
  FPDF_FONT font = text_object != nullptr ? FPDFTextObj_GetFont(text_object) : nullptr;
  if (!(em > 0) || font == nullptr) return;
  const FontMeasures& measures = fonts_.Of(font);
  if (measures.ascent.has_value()) cell->set_ascent(*measures.ascent * em);
  if (measures.descent.has_value()) cell->set_descent(*measures.descent * em);
  if (measures.cap_height.has_value()) cell->set_cap_height(*measures.cap_height * em);
}

}  // namespace grpc_pdfium
