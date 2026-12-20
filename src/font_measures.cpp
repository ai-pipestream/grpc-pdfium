#include "font_measures.h"

#include <algorithm>
#include <cmath>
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

// Two capitals of one font rise as high when their heights differ by no
// more than this share.
constexpr double kSameHeight = 0.01;

struct OutlinePoint {
  int type = 0;
  float x = 0;
  float y = 0;
  bool operator==(const OutlinePoint&) const = default;
};
using Outline = std::vector<OutlinePoint>;

OutlinePoint PointOf(FPDF_GLYPHPATH path, int index) {
  FPDF_PATHSEGMENT segment = FPDFGlyphPath_GetGlyphPathSegment(path, index);
  OutlinePoint point;
  if (!FPDFPathSegment_GetPoint(segment, &point.x, &point.y)) return point;
  point.type = FPDFPathSegment_GetType(segment);
  return point;
}

// How the font draws `character`, in ems; empty when it draws nothing.
Outline OutlineOf(FPDF_FONT font, char character) {
  Outline outline;
  // The font owns the path.
  FPDF_GLYPHPATH path =
      FPDFFont_GetGlyphPath(font, static_cast<uint32_t>(character), kUnitsPerEm);
  if (path == nullptr) return outline;
  const int count = FPDFGlyphPath_CountGlyphSegments(path);
  for (int i = 0; i < count; ++i) outline.push_back(PointOf(path, i));
  return outline;
}

std::vector<Outline> OutlinesOf(FPDF_FONT font, std::string_view characters) {
  std::vector<Outline> outlines;
  outlines.reserve(characters.size());
  for (const char character : characters) outlines.push_back(OutlineOf(font, character));
  return outlines;
}

double TopOf(const Outline& outline) {
  return outline.empty() ? 0 : std::ranges::max(outline, {}, &OutlinePoint::y).y;
}

// How high the font's capitals rise, in ems, or 0 when that cannot be
// told. A letter a font lacks is drawn as its .notdef glyph, often a box
// about as high as a capital, and PDFium does not say so. Two things tell
// the box from a capital:
//  - Every character the font lacks is drawn as that box, so a capital
//    drawn like two other characters is missing. One other proves nothing:
//    PDFium looks a character that a re-encoded subset lacks up by its
//    code, where the subset may keep the capital.
//  - A font's flat capitals rise to one height. What more than half of
//    those left rise to is the font's. Without such a height there is no
//    telling which of them are capitals.
double CapitalTop(FPDF_FONT font) {
  const std::vector<Outline> capitals = OutlinesOf(font, kFlatCapitals);
  const std::vector<Outline> rare = OutlinesOf(font, kRarelyCarried);
  std::vector<double> tops;
  for (auto capital = capitals.begin(); capital != capitals.end(); ++capital) {
    const double top = TopOf(*capital);
    if (!(top > 0)) continue;
    // Two letters the font lacks are one box, with one say in the height.
    if (std::find(capitals.begin(), capital, *capital) != capital) continue;
    // The capital itself is among the capitals drawn like it.
    if (std::ranges::count(capitals, *capital) + std::ranges::count(rare, *capital) > 2) continue;
    tops.push_back(top);
  }
  for (const double top : tops) {
    const auto as_high = std::ranges::count_if(
        tops, [top](double other) { return std::fabs(other - top) <= kSameHeight * top; });
    if (2 * static_cast<size_t>(as_high) > tops.size()) return top;
  }
  return 0;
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
  const double top = CapitalTop(font);
  const double share = top / ascent;
  if (!(0.05 <= share && share <= 1.0)) return std::nullopt;
  return top;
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
