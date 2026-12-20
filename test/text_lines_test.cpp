// The printed line and the font's measures a text cell carries: the line
// rule on its own (LineNumbering), then pages drawn in a standard font
// through PdfiumEngine::Parse.

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "one_page_pdf.h"
#include "pdfium_engine.h"
#include "text_lines.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

bool Near(double got, double want, double within = 0.01) {
  return std::fabs(got - want) <= within;
}

std::vector<pdfv1::TextCell> Cells(const std::string& pdf) {
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(pdf);
  std::vector<pdfv1::TextCell> cells;
  grpc_pdfium::PdfiumEngine::Parse(request, [&](const pdfv1::ParseResponse& msg) {
    if (msg.has_page()) {
      for (const auto& cell : msg.page().text_cells()) cells.push_back(cell);
    }
    return true;
  });
  return cells;
}

// "text@line" of each cell, "text@-" for a cell on no line.
std::string Lines(const std::vector<pdfv1::TextCell>& cells) {
  std::string out;
  for (const auto& cell : cells) {
    out += (out.empty() ? "" : " ") + cell.text() + "@" +
           (cell.has_line() ? std::to_string(cell.line()) : "-");
  }
  return out;
}

void CheckLines(const std::string& what, const std::string& content, const std::string& want) {
  const std::string got = Lines(Cells(OnePagePdf(content)));
  Check(got == want, what + ": got " + got + ", want " + want);
}

// A word of two 6-wide characters starting at `x`, reaching from 97 to 111.
grpc_pdfium::WordEnds Word(double x, double advance = 6, double bottom = 97, double top = 111) {
  return {x, advance, x + 2 * advance, advance, bottom, top, bottom, top};
}

void CheckRule() {
  grpc_pdfium::LineNumbering lines;
  Check(lines.Place(Word(100)) == 0, "the first word is on line 0");
  Check(lines.Place(Word(115)) == 0, "a word a space away continues the line");
  Check(lines.Place(Word(127 + 24)) == 0, "four advances away is still the line");
  Check(lines.Place(Word(163 + 24.5)) == 1, "further than four advances starts a line");
  Check(lines.Place(Word(199.5 - 6)) == 1, "one advance back is still the line");
  Check(lines.Place(Word(205.5 - 6.5)) == 2, "further back starts a line");
  Check(lines.Place(Word(215, 6, 83, 97)) == 3, "a font that reaches no common height starts a line");
  Check(lines.Place(Word(230, 6, 90, 104)) == 3, "a raised word that shares height continues");
  // The wider of the two facing characters sets the scale.
  Check(lines.Place(Word(242 + 30, 9)) == 3, "a wide first character reaches further");
  Check(lines.Place(Word(290 + 30, 3)) == 3, "and so does the wide last character before");
  Check(lines.Place(Word(326 + 13, 3)) == 4, "two narrow characters reach only four of their own");
  lines.Break();
  Check(lines.Place(Word(350)) == 5, "the word after one on no line starts a line");
}

void CheckPages() {
  // Helvetica at 12: the s of "Wages" and the dot advance 6.0 and 3.336.
  CheckLines("words a space apart", "BT /F1 12 Tf 72 700 Td (Total wages paid) Tj ET",
             "Total@0 wages@0 paid@0");
  CheckLines("a second baseline", "BT /F1 12 Tf 72 700 Td (Name) Tj 0 -14 Td (Address) Tj ET",
             "Name@0 Address@1");
  CheckLines("a label a column away",
             "BT /F1 12 Tf 72 700 Td (Name) Tj 200 0 Td (Date) Tj ET", "Name@0 Date@1");
  CheckLines("a leader's dots set far apart are each a line",
             "BT /F1 12 Tf 72 700 Td [(Wages) -2500 (.) -2500 (.) -2500 (1a)] TJ ET",
             "Wages@0 .@1 .@2 1a@3");
  CheckLines("dots set close continue the line",
             "BT /F1 12 Tf 72 700 Td [(Tips) -600 (.) -600 (.) -600 (2)] TJ ET",
             "Tips@0 .@0 .@0 2@0");
  CheckLines("text set at an angle is on no line, and ends the line before it",
             "BT /F1 12 Tf 72 700 Td (Left) Tj ET BT /F1 12 Tf 0 1 -1 0 110 700 Tm (Up) Tj ET "
             "BT /F1 12 Tf 120 700 Td (Right) Tj ET",
             "Left@0 Up@- Right@1");
  // PDFium reports no angle for these four.
  CheckLines("text set upside down through its matrix is on no line",
             "BT /F1 1 Tf 12 0 0 -12 72 700 Tm (Flip) Tj ET BT /F1 12 Tf 120 700 Td (Next) Tj ET",
             "Flip@- Next@0");
  CheckLines("nor is text mirrored by its matrix at a normal size",
             "BT /F1 12 Tf 1 0 0 -1 72 700 Tm (Flip) Tj ET BT /F1 12 Tf 120 700 Td (Next) Tj ET",
             "Flip@- Next@0");
  CheckLines("nor is text whose baseline climbs while its letters stand straight",
             "BT /F1 12 Tf 1 0.05 0 1 72 700 Tm (Climb) Tj ET BT /F1 12 Tf 120 700 Td (Next) Tj ET",
             "Climb@- Next@0");
  CheckLines("nor is text turned half around by a negative size and a mirroring matrix",
             "BT /F1 -12 Tf 1 0 0 -1 72 700 Tm (Neg) Tj ET BT /F1 12 Tf 90 700 Td (Next) Tj ET",
             "Neg@- Next@0");
  // Nor does it tell of a negative size that its matrix turns back.
  CheckLines("text its size and its matrix both turn half around is upright",
             "BT /F1 -12 Tf -1 0 0 -1 72 700 Tm (Both ways) Tj ET", "Both@0 ways@0");

  const std::vector<pdfv1::TextCell> plain =
      Cells(OnePagePdf("BT /F1 12 Tf 72 700 Td (Total) Tj ET"));
  Check(plain.size() == 1, "one word");
  if (plain.size() == 1) {
    const pdfv1::TextCell& cell = plain[0];
    Check(cell.has_baseline() && Near(cell.baseline(), 700), "the baseline is where the word sits");
    Check(cell.has_ascent() && Near(cell.ascent(), cell.bbox().y1() - 700),
          "the ascent is the box's reach above the baseline");
    Check(cell.has_descent() && Near(cell.descent(), cell.bbox().y0() - 700) && cell.descent() < 0,
          "the descent is its reach below, negative");
    // Helvetica's capitals are 0.718 of the em high.
    Check(cell.has_cap_height() && Near(cell.cap_height(), 0.718 * 12, 0.05),
          "the capital height is measured from the font: got " +
              std::to_string(cell.has_cap_height() ? cell.cap_height() : -1.0));
    Check(cell.cap_height() < cell.ascent(), "and is below the ascent");
  }

  // The baseline is in the page's space like the box: a crop box 100 up
  // lowers both by 100.
  const std::vector<pdfv1::TextCell> cropped =
      Cells(OnePagePdf("BT /F1 12 Tf 72 700 Td (Total) Tj ET", "/CropBox [0 100 612 792]"));
  Check(cropped.size() == 1 && Near(cropped[0].baseline(), 600) &&
            Near(cropped[0].bbox().y1() - cropped[0].baseline(), plain[0].ascent()),
        "the baseline moves with the crop box");

  const std::vector<pdfv1::TextCell> turned =
      Cells(OnePagePdf("BT /F1 12 Tf 0 1 -1 0 110 700 Tm (Up) Tj ET"));
  Check(turned.size() == 1 && !turned[0].has_line() && !turned[0].has_baseline() &&
            !turned[0].has_ascent() && !turned[0].has_descent() && !turned[0].has_cap_height(),
        "text set at an angle carries no line and no measures");
}

// A font that draws no capital letter has a baseline and a reach but no
// capital height.
void CheckFontWithoutCapitals() {
  const std::vector<pdfv1::TextCell> cells = Cells(OnePagePdf(
      "BT /F2 12 Tf 72 700 Td (abc) Tj ET", "", "ZapfDingbats"));
  Check(cells.size() == 1, "one cell in the ornament font: got " + std::to_string(cells.size()));
  if (cells.size() == 1) {
    Check(cells[0].has_line() && cells[0].has_baseline() && cells[0].has_ascent(),
          "it is on a line and has its font's reach");
    Check(!cells[0].has_cap_height(), "but no capital height");
  }
}

// A descriptor with /Descent and no /Ascent gives no ascent to read. The
// three measures stay unset; the cell still has its line and baseline.
void CheckDescriptorWithoutAscent() {
  const std::string descriptor =
      "/FontDescriptor << /Type /FontDescriptor /FontName /Helvetica /Flags 32 "
      "/FontBBox [-166 -225 1000 931] /ItalicAngle 0 /Descent -200 /StemV 88 >>";
  const std::vector<pdfv1::TextCell> cells =
      Cells(OnePagePdf("BT /F2 10 Tf 72 700 Td (Total) Tj ET", "", "Helvetica", descriptor));
  Check(cells.size() == 1, "one cell with Descent and no Ascent: got " + std::to_string(cells.size()));
  if (cells.size() != 1) return;
  const pdfv1::TextCell& cell = cells[0];
  Check(cell.has_line() && cell.has_baseline(), "the cell keeps its line and baseline");
  Check(!cell.has_ascent() && !cell.has_descent() && !cell.has_cap_height(),
        "and has no font measures: ascent " +
            std::to_string(cell.has_ascent() ? cell.ascent() : -1.0) + " descent " +
            std::to_string(cell.has_descent() ? cell.descent() : -1.0));
}

// A font whose descriptor declares no /CapHeight and an ascent its
// capitals do not fit: Helvetica's H rises 718 thousandths, above a
// declared ascent of 500 and below 5 percent of one of 20000. The measured
// share is no capital height, so the cell has none; it must not report its
// ascent in its place.
void CheckCapitalsOutsideTheAscent() {
  for (const char* ascent : {"500", "20000"}) {
    const std::string descriptor =
        std::string("/FontDescriptor << /Type /FontDescriptor /FontName /Helvetica /Flags 32 "
                    "/FontBBox [-166 -225 1000 931] /ItalicAngle 0 /Ascent ") +
        ascent + " /Descent -207 /StemV 88 >>";
    const std::vector<pdfv1::TextCell> cells =
        Cells(OnePagePdf("BT /F2 12 Tf 72 700 Td (Total) Tj ET", "", "Helvetica", descriptor));
    Check(cells.size() == 1, std::string("one cell at ascent ") + ascent + ": got " +
                                 std::to_string(cells.size()));
    if (cells.size() != 1) continue;
    const pdfv1::TextCell& cell = cells[0];
    Check(cell.has_line() && cell.has_baseline() && cell.has_ascent(),
          std::string("the cell has its line and reach at ascent ") + ascent);
    Check(!cell.has_cap_height(),
          std::string("but no capital height at ascent ") + ascent + ": got " +
              std::to_string(cell.has_cap_height() ? cell.cap_height() : -1.0));
  }
}

// Subsets with a drawn .notdef, which pdfium answers for every letter the
// font does not have (test/fixtures/make_subset_fonts_pdf.py): the box is no
// capital, and the first capital the font does have is the one measured.
// Then a word in vertical writing: it runs down the page, so it is on no
// line and carries no measures, and it ends the line before it. So is one
// character in vertical writing on its own. Text in a Type 3 font is
// upright when its glyphs and its matrix are both flipped.
void CheckSubsetFonts(const std::string& fixtures) {
  std::ifstream file(fixtures + "/subset-fonts.pdf", std::ios::binary);
  Check(file.good(), "subset-fonts.pdf opens");
  const std::vector<pdfv1::TextCell> cells =
      Cells({std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()});
  const std::string lines = Lines(cells);
  Check(lines == "abc@0 Iab@1 cab@- ba@2 c@- Ha@3 ab@4 Ha@5 Ta@6 Ta@7 TH@8", "the lines of the subset page: got " + lines);
  if (cells.size() != 11) return;
  Check(Near(cells[0].ascent(), 18) && !cells[0].has_cap_height(),
        "a subset without capitals has no capital height: got " +
            std::to_string(cells[0].has_cap_height() ? cells[0].cap_height() : -1.0));
  Check(cells[1].has_cap_height() && Near(cells[1].cap_height(), 14),
        "a subset with I but no H is measured by its I: got " +
            std::to_string(cells[1].has_cap_height() ? cells[1].cap_height() : -1.0));
  Check(!cells[2].has_baseline() && !cells[2].has_ascent() && !cells[2].has_descent() &&
            !cells[2].has_cap_height(),
        "a word in vertical writing carries no measures: got descent " +
            std::to_string(cells[2].descent()));
  Check(!cells[4].has_baseline() && !cells[4].has_ascent() && !cells[4].has_descent() &&
            !cells[4].has_cap_height(),
        "nor does a single character in vertical writing");
  Check(Near(cells[5].ascent(), 18) && !cells[5].has_cap_height(),
        "a subset with every symbol but no capitals has no capital height: got " +
            std::to_string(cells[5].has_cap_height() ? cells[5].cap_height() : -1.0));
  Check(Near(cells[6].baseline(), 30), "the Type 3 word sits on its baseline");
  Check(cells[7].has_cap_height() && Near(cells[7].cap_height(), 14),
        "a subset that lacks only H is measured by its other capitals: got " +
            std::to_string(cells[7].has_cap_height() ? cells[7].cap_height() : -1.0));
  Check(cells[8].has_cap_height() && Near(cells[8].cap_height(), 14),
        "a font addressed by glyph is measured by its capitals: got " +
            std::to_string(cells[8].has_cap_height() ? cells[8].cap_height() : -1.0));
  Check(cells[9].has_cap_height() && Near(cells[9].cap_height(), 14),
        "a subset that lacks H and draws four capitals is measured by those: got " +
            std::to_string(cells[9].has_cap_height() ? cells[9].cap_height() : -1.0));
  Check(Near(cells[10].ascent(), 18) && !cells[10].has_cap_height(),
        "a font whose capitals agree on no height has no capital height: got " +
            std::to_string(cells[10].has_cap_height() ? cells[10].cap_height() : -1.0));
}

// A word pdfium joins across a line-end hyphen has a box over both lines.
// Its font reaches no further for that.
void CheckHyphenatedWord() {
  const std::vector<pdfv1::TextCell> cells = Cells(
      OnePagePdf("BT /F1 12 Tf 72 700 Td (The selec-) Tj 0 -14 Td (tion) Tj ET"));
  Check(cells.size() == 2, "the hyphenated word is one cell: got " + Lines(cells));
  if (cells.size() != 2) return;
  Check(cells[1].bbox().y0() < 686 && cells[1].bbox().y1() > 700, "its box spans two lines");
  Check(Near(cells[1].ascent(), cells[0].ascent()) && Near(cells[1].descent(), cells[0].descent()),
        "its ascent and descent are the font's: got descent " +
            std::to_string(cells[1].descent()) + ", want " + std::to_string(cells[0].descent()));
}

// A glyph that rises out of its font stretches the box of its word, not the
// font: /F2 is Helvetica with a declared ascent of 600, under the top of its
// capitals and its l but not of its x-height letters.
void CheckGlyphAboveTheAscent() {
  const std::string descriptor =
      "/FontDescriptor << /Type /FontDescriptor /FontName /Helvetica /Flags 32 "
      "/FontBBox [-166 -225 1000 931] /ItalicAngle 0 /Ascent 600 /Descent -207 /StemV 88 >>";
  const std::vector<pdfv1::TextCell> cells =
      Cells(OnePagePdf("BT /F2 10 Tf 72 700 Td (are all) Tj ET", "", "Helvetica", descriptor));
  Check(cells.size() == 2, "two words: got " + Lines(cells));
  if (cells.size() != 2) return;
  Check(cells[1].bbox().y1() > cells[0].bbox().y1() + 0.5, "the l rises out of the font");
  Check(Near(cells[0].ascent(), 6) && Near(cells[1].ascent(), 6),
        "both words have the font's ascent: got " + std::to_string(cells[0].ascent()) + " and " +
            std::to_string(cells[1].ascent()));
}

// "text x0 y0 x1 y1" of each cell.
std::string Boxes(const std::vector<pdfv1::TextCell>& cells) {
  std::string out;
  for (const auto& cell : cells) {
    char box[96];
    std::snprintf(box, sizeof(box), " %.4f %.4f %.4f %.4f;", cell.bbox().x0(), cell.bbox().y0(),
                  cell.bbox().x1(), cell.bbox().y1());
    out += cell.text() + box;
  }
  return out;
}

// A font the file does not carry and the library does not know by name is
// drawn in a stand-in face that every document of the process shares, and
// reading an outline of it sets its weight for all of them. Measuring must
// not move a later page's boxes: such a font has no capital height, and the
// same page parses into the same boxes however often it is read.
void CheckStandInFace() {
  const std::string page =
      OnePagePdf("BT /F2 24 Tf 72 700 Td (PIONEERS of the WMQ ilj) Tj ET", "", "BauhausITC-Demi");
  const std::vector<pdfv1::TextCell> first = Cells(page);
  Check(first.size() == 5, "five cells in the stand-in face: got " + std::to_string(first.size()));
  for (const auto& cell : first) {
    Check(cell.has_line() && cell.has_baseline() && cell.has_ascent() && !cell.has_cap_height(),
          "a word in a stand-in face has its line and reach but no capital height: " + cell.text());
  }
  const std::string again = Boxes(Cells(page));
  Check(again == Boxes(first), "the page reads the same a second time: " + again + " after " +
                                   Boxes(first));
  // A page in a font the library knows, measured in between, changes nothing.
  Cells(OnePagePdf("BT /F1 12 Tf 72 700 Td (Total) Tj ET"));
  Check(Boxes(Cells(page)) == Boxes(first), "and a third time, after another font was measured");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: text_lines_test FIXTURE_DIR\n");
    return 2;
  }
  grpc_pdfium::PdfiumEngine::InitProcess();
  CheckRule();
  CheckPages();
  CheckFontWithoutCapitals();
  CheckDescriptorWithoutAscent();
  CheckCapitalsOutsideTheAscent();
  CheckSubsetFonts(argv[1]);
  CheckHyphenatedWord();
  CheckGlyphAboveTheAscent();
  CheckStandInFace();
  if (failures == 0) std::printf("text_lines_test: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
