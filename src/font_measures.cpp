#include "font_measures.h"

#include <algorithm>
#include <string_view>
#include <vector>

#include "fpdf_edit.h"

namespace grpc_pdfium {
namespace {

// Capitals whose outline ends flat at the capital height, without the
// overshoot of a round or pointed one.
constexpr char kFlatCapitals[] = "HIEFLTZKNMXBDPRUVWY";
// FPDFFont_GetGlyphPath draws in units of the em whatever size is asked
// for; the ascent is asked for at this size, so it is in thousandths.
constexpr float kUnitsPerEm = 1000.0F;

// Characters a font rarely carries without carrying every capital.
constexpr char kRarelyCarried[] = "~^`{|}\\";

struct OutlinePoint {
  int type = 0;
  float x = 0;
  float y = 0;
  bool operator==(const OutlinePoint&) const = default;
};
using Outline = std::vector<OutlinePoint>;

// How the font draws `character`, in ems, or null. The font owns it.
FPDF_GLYPHPATH PathOf(FPDF_FONT font, char character) {
  return FPDFFont_GetGlyphPath(font, static_cast<uint32_t>(character), kUnitsPerEm);
}

OutlinePoint PointOf(FPDF_GLYPHPATH path, int index) {
  FPDF_PATHSEGMENT segment = FPDFGlyphPath_GetGlyphPathSegment(path, index);
  OutlinePoint point;
  if (!FPDFPathSegment_GetPoint(segment, &point.x, &point.y)) return point;
  point.type = FPDFPathSegment_GetType(segment);
  return point;
}

// The outline of `character`; empty when the font draws nothing.
Outline OutlineOf(FPDF_FONT font, char character) {
  Outline outline;
  FPDF_GLYPHPATH path = PathOf(font, character);
  if (path == nullptr) return outline;
  const int count = FPDFGlyphPath_CountGlyphSegments(path);
  for (int i = 0; i < count; ++i) outline.push_back(PointOf(path, i));
  return outline;
}

// Whether the font draws `character` as `outline`.
bool IsDrawnAs(FPDF_FONT font, char character, const Outline& outline) {
  FPDF_GLYPHPATH path = PathOf(font, character);
  if (path == nullptr) return false;
  const int count = FPDFGlyphPath_CountGlyphSegments(path);
  if (count < 0 || static_cast<size_t>(count) != outline.size()) return false;
  for (int i = 0; i < count; ++i) {
    if (PointOf(path, i) != outline[static_cast<size_t>(i)]) return false;
  }
  return true;
}

// Whether the font has no `capital` of its own, which it draws as
// `outline`. A letter a font lacks is drawn as its .notdef glyph, often a
// box about as high as a capital, and PDFium does not say so. But every
// character the font lacks is drawn like that, so the box turns up for two
// others at least. One other proves nothing: PDFium looks a character that
// a re-encoded subset lacks up by its code, where the subset may keep the
// capital.
bool IsMissing(FPDF_FONT font, char capital, const Outline& outline) {
  int alike = 0;
  for (const char* others : {kRarelyCarried, kFlatCapitals}) {
    for (const char* other = others; *other != '\0'; ++other) {
      if (*other != capital && IsDrawnAs(font, *other, outline) && ++alike == 2) return true;
    }
  }
  return false;
}

// Whether `font` is drawn in one of PDFium's multiple-master stand-ins,
// the faces it takes for a font the file does not carry and it does not
// know by name. Every document of the process shares the one face, and
// reading an outline of it sets its weight: every page read after that
// would have other boxes in it. PDFium names them "... MM".
bool IsSharedStandIn(FPDF_FONT font) {
  char name[128] = {};
  const size_t length = FPDFFont_GetFamilyName(font, name, sizeof(name));
  if (length == 0 || length > sizeof(name)) return false;
  return std::string_view(name).ends_with(" MM");
}

std::optional<double> CapHeight(FPDF_FONT font, double ascent) {
  if (IsSharedStandIn(font)) return std::nullopt;
  for (const char* capital = kFlatCapitals; *capital != '\0'; ++capital) {
    const Outline outline = OutlineOf(font, *capital);
    if (outline.empty() || IsMissing(font, *capital, outline)) continue;
    const double top = std::ranges::max(outline, {}, &OutlinePoint::y).y;
    if (!(top > 0)) continue;
    const double share = top / ascent;
    if (0.05 <= share && share <= 1.0) return top;
    return std::nullopt;
  }
  return std::nullopt;
}

FontMeasures Measure(FPDF_FONT font) {
  FontMeasures measures;
  float ascent = 0;
  float descent = 0;
  if (!FPDFFont_GetAscent(font, kUnitsPerEm, &ascent) ||
      !FPDFFont_GetDescent(font, kUnitsPerEm, &descent) || !(ascent > 0)) {
    return measures;
  }
  measures.ascent = ascent / kUnitsPerEm;
  if (!(descent > 0)) measures.descent = descent / kUnitsPerEm;
  measures.cap_height = CapHeight(font, *measures.ascent);
  return measures;
}

}  // namespace

const FontMeasures& FontMeasuresCache::Of(FPDF_FONT font) {
  const auto [found, inserted] = fonts_.try_emplace(font);
  if (inserted) found->second = Measure(font);
  return found->second;
}

}  // namespace grpc_pdfium
