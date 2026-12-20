#include "unmapped_characters.h"

#include <algorithm>

namespace grpc_pdfium {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

void UnmappedCharacters::Add(int char_index, uint32_t raw_code) {
  slot_[static_cast<size_t>(char_index)] = static_cast<int>(entries_.size());
  entries_.push_back({char_index, raw_code, -1});
}

void UnmappedCharacters::InCell(int begin, int end, uint32_t cell_index) {
  if (entries_.empty()) return;
  for (int i = begin; i < end; ++i) {
    const int slot = slot_[static_cast<size_t>(i)];
    if (slot >= 0) entries_[static_cast<size_t>(slot)].cell = cell_index;
  }
}

void UnmappedCharacters::Emit(FPDF_TEXTPAGE text_page, pdfv1::PageChunk* chunk) const {
  for (const Entry& entry : entries_) {
    auto* out = chunk->add_unmapped_characters();
    out->set_raw_code(entry.raw_code);
    if (entry.cell >= 0) out->set_text_cell_index(static_cast<uint32_t>(entry.cell));
    FS_RECTF rect;
    if (!FPDFText_GetLooseCharBox(text_page, entry.char_index, &rect)) continue;
    const double x0 = std::min(rect.left, rect.right);
    const double x1 = std::max(rect.left, rect.right);
    const double y0 = std::min(rect.top, rect.bottom);
    const double y1 = std::max(rect.top, rect.bottom);
    if (x1 <= x0 || y1 <= y0) continue;
    auto* bbox = out->mutable_bbox();
    bbox->set_x0(x0);
    bbox->set_y0(y0);
    bbox->set_x1(x1);
    bbox->set_y1(y1);
  }
}

}  // namespace grpc_pdfium
