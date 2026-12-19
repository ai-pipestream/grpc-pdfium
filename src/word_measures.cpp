#include "word_measures.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "fpdf_edit.h"

namespace grpc_pdfium {
namespace {

// How far a baseline may climb, and a letter lean, for what the text runs
// to the right and still be level and upright.
constexpr double kLevel = 1e-3;

// A character sits on the baseline its text is drawn on, to this share of
// its em. In a vertical writing mode it hangs from it by most of one.
constexpr double kOnBaseline = 0.01;

// How many points one em of the character's font is high as drawn: its
// size through the text matrix. 0 or less for a character drawn upside
// down or one the text page gives no matrix.
double EmHeight(FPDF_TEXTPAGE text_page, int index) {
  FS_MATRIX matrix;
  if (!FPDFText_GetMatrix(text_page, index, &matrix)) return 0;
  return FPDFText_GetFontSize(text_page, index) * static_cast<double>(matrix.d);
}

// The font the character is drawn in, or null.
FPDF_FONT FontOf(FPDF_TEXTPAGE text_page, int index) {
  FPDF_PAGEOBJECT text_object = FPDFText_GetTextObject(text_page, index);
  return text_object != nullptr ? FPDFTextObj_GetFont(text_object) : nullptr;
}

// Whether the font draws its glyphs from a font program, its own or the
// one PDFium took in its place, where up is up. A Type 3 font has none: its
// glyphs are content streams, and some producers draw them upside down and
// turn them back with the text matrix.
bool HasFontProgram(FPDF_FONT font) {
  size_t length = 0;
  return font != nullptr && FPDFFont_GetFontData(font, nullptr, 0, &length) && length > 0;
}

// Whether the character is set upright along the page's x axis: its
// baseline runs level to the right, its letters are neither slanted nor
// turned over, and it stands on that baseline. The font size counts with
// the matrix, since a negative one turns the text half around. PDFium's
// angle does not tell: it is that of the matrix alone, and 0 for text set
// upside down, for a baseline that climbs under letters that stand
// straight, and for a vertical writing mode.
bool IsUpright(FPDF_TEXTPAGE text_page, int index, const CharPlacement& placed) {
  FS_MATRIX matrix;
  if (!FPDFText_GetMatrix(text_page, index, &matrix)) return false;
  const double run = FPDFText_GetFontSize(text_page, index) * static_cast<double>(matrix.a);
  if (!(run > 0)) return false;
  if (std::fabs(matrix.b) > kLevel * std::fabs(matrix.a)) return false;
  if (std::fabs(matrix.c) > kLevel * std::fabs(matrix.a)) return false;
  const double em = EmHeight(text_page, index);
  if (em < 0 && HasFontProgram(FontOf(text_page, index))) return false;
  // The matrix places the text's baseline; the origin is the character's.
  return std::fabs(placed.origin_y - matrix.f) <= kOnBaseline * std::fabs(em);
}

// The ends of the word from character `first` to character `last`, when
// both are set upright along the page's x axis; nullopt otherwise, and for
// a character the text page gives no place.
std::optional<WordEnds> LevelWordEnds(FPDF_TEXTPAGE text_page, int first, int last,
                                      const std::vector<CharPlacement>& placements) {
  WordEnds ends;
  for (const int index : {first, last}) {
    const CharPlacement& placed = placements[static_cast<size_t>(index)];
    FS_RECTF box;
    // ReadPlacements leaves the size 0 for a character without an origin.
    if (placed.font_size == 0 || !IsUpright(text_page, index, placed) ||
        !FPDFText_GetLooseCharBox(text_page, index, &box)) {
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
  cell->set_baseline(placements[static_cast<size_t>(first)].origin_y);
  // From the font, not from the word's boxes: PDFium stretches a loose box
  // over a glyph that rises out of its font, and a word joined across a
  // line-end hyphen has a box over both lines.
  const double em = EmHeight(text_page, first);
  FPDF_FONT font = FontOf(text_page, first);
  if (!(em > 0) || font == nullptr) return;
  const FontMeasures& measures = fonts_.Of(font);
  if (measures.ascent.has_value()) cell->set_ascent(*measures.ascent * em);
  if (measures.descent.has_value()) cell->set_descent(*measures.descent * em);
  if (measures.cap_height.has_value()) cell->set_cap_height(*measures.cap_height * em);
}

}  // namespace grpc_pdfium
