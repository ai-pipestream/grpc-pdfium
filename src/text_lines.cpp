#include "text_lines.h"

#include <algorithm>

namespace grpc_pdfium {
namespace {

// A word starts at most this many advances after the one before it ends,
// and at most this many before.
constexpr double kMaxAdvancesApart = 4.0;
constexpr double kMaxAdvancesBack = 1.0;
// The reach of the two fonts overlaps by more than this.
constexpr double kMinShared = 1e-6;

bool Continues(const WordEnds& before, const WordEnds& word) {
  const double shared = std::min(before.last_top, word.first_top) -
                        std::max(before.last_bottom, word.first_bottom);
  if (shared <= kMinShared) return false;
  const double advance = std::max(before.last_advance, word.first_advance);
  const double space = word.start_x - before.end_x;
  return -kMaxAdvancesBack * advance <= space && space <= kMaxAdvancesApart * advance;
}

}  // namespace

uint32_t LineNumbering::Place(const WordEnds& word) {
  if (!last_.has_value() || !Continues(*last_, word)) ++next_;
  last_ = word;
  return next_ - 1;
}

}  // namespace grpc_pdfium
