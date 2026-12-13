#include "font_measures.h"

#include <string_view>

#include "fpdf_edit.h"

namespace grpc_pdfium {
namespace {

// Capitals whose outline ends flat at the capital height, without the
// overshoot of a round or pointed one.
constexpr char kFlatCapitals[] = "HIEFLTZKNMXBDPRUVWY";
// FPDFFont_GetGlyphPath draws in units of the em whatever size is asked
// for; the ascent is asked for at this size, so it is in thousandths.
constexpr float kUnitsPerEm = 1000.0F;

// The top of the outline of `capital` in ems; nullopt when the font does
// not draw it.
std::optional<double> OutlineTop(FPDF_FONT font, char capital) {
  FPDF_GLYPHPATH path =
      FPDFFont_GetGlyphPath(font, static_cast<uint32_t>(capital), kUnitsPerEm);
  if (path == nullptr) return std::nullopt;
  std::optional<double> top;
  const int count = FPDFGlyphPath_CountGlyphSegments(path);
  for (int i = 0; i < count; ++i) {
    float x = 0;
    float y = 0;
    if (!FPDFPathSegment_GetPoint(FPDFGlyphPath_GetGlyphPathSegment(path, i), &x, &y)) continue;
    if (!top.has_value() || y > *top) top = y;
  }
  if (top.has_value() && !(*top > 0)) return std::nullopt;
  return top;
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

std::optional<double> Measure(FPDF_FONT font) {
  if (IsSharedStandIn(font)) return std::nullopt;
  float ascent = 0;
  if (!FPDFFont_GetAscent(font, kUnitsPerEm, &ascent) || !(ascent > 0)) return std::nullopt;
  for (const char* capital = kFlatCapitals; *capital != '\0'; ++capital) {
    const std::optional<double> top = OutlineTop(font, *capital);
    if (!top.has_value()) continue;
    const double share = *top * kUnitsPerEm / ascent;
    if (0.05 <= share && share <= 1.0) return share;
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

std::optional<double> CapitalHeights::ShareOfAscent(FPDF_FONT font) {
  if (font == nullptr) return std::nullopt;
  const auto [found, inserted] = shares_.try_emplace(font);
  if (inserted) found->second = Measure(font);
  return found->second;
}

}  // namespace grpc_pdfium
