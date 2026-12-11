#pragma once

#include <cstdint>
#include <optional>

namespace grpc_pdfium {

// The two ends of a word set along the page's x axis, as the text page
// places its first and last characters (FPDFText_GetCharOrigin for where a
// character starts, FPDFText_GetLooseCharBox for how far it advances and
// how high its font reaches).
struct WordEnds {
  // Where the first character starts and how far it advances.
  double start_x = 0;
  double first_advance = 0;
  // Where the last character's advance ends, and that advance.
  double end_x = 0;
  double last_advance = 0;
  // The vertical reach of the font at the first and at the last character.
  double first_bottom = 0;
  double first_top = 0;
  double last_bottom = 0;
  double last_top = 0;
};

// Numbers the printed lines of a page as its words come in content order
// (TextCell.line). A word continues the line of the word before it when the
// two meet on one baseline: the font's reach at the facing characters
// overlaps, and the space from the end of the one to the start of the other
// is at most four advances wide, stepping back by at most one. The advance
// is the wider of the two facing characters', so the dots of a leader, each
// a narrow character set far from the next, are lines of their own, and so
// is a label set a column away. The space characters between two words are
// not looked at: only where the words themselves start and end.
class LineNumbering {
 public:
  // The line of the next word.
  uint32_t Place(const WordEnds& word);
  // The next word is on no line this numbers (text set at an angle); the
  // word after it starts a line.
  void Break() { last_.reset(); }

 private:
  std::optional<WordEnds> last_;
  uint32_t next_ = 0;
};

}  // namespace grpc_pdfium
