#include "pdfium_tier12.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <vector>

#include "fpdf_annot.h"
#include "fpdf_attachment.h"
#include "fpdf_catalog.h"
#include "fpdf_doc.h"
#include "fpdf_edit.h"
#include "fpdf_formfill.h"
#include "fpdf_javascript.h"
#include "fpdf_signature.h"
#include "fpdf_structtree.h"
#include "fpdf_thumbnail.h"
#include "fpdf_transformpage.h"
#include "utf8.h"

namespace grpc_pdfium {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

uint32_t FontInterner::Intern(const std::string& name, int flags,
                              bool* is_new) {
  auto key = std::make_pair(name, flags);
  auto it = ids_.find(key);
  if (it != ids_.end()) {
    *is_new = false;
    return it->second;
  }
  uint32_t id = static_cast<uint32_t>(ids_.size());
  ids_.emplace(key, id);
  *is_new = true;
  return id;
}

namespace tier12 {
namespace {

// Payload ceilings. A Parse message must fit the fleet's 520 MiB limit, and
// decoding is where a hostile document turns a few bytes into gigabytes.
// An image's size is its declared pixel size, checked before PDFium decodes
// anything. An attachment's size is not: FPDFAttachment_GetFile decodes the
// whole stream (up to 1 GiB) just to report it, so it runs only when the
// request asked for attachment data, and the ceiling below only keeps
// oversized bytes out of the message and spares a copy. What bounds that
// decode is the worker's address-space limit
// (GRPC_PDFIUM_WORKER_MAX_BYTES, main.cpp): a bomb costs one worker.
//
// One placed image's pixels, decoded (sized at 4 bytes per pixel, the
// widest layout BitmapToEncodedImage can produce).
constexpr uint64_t kMaxImageDecodeBytes = 256ull << 20;
// All decoded image pixels in one page's chunk.
constexpr uint64_t kMaxPageImageBytes = 384ull << 20;
// One attachment's bytes (each attachment is its own message).
constexpr uint64_t kMaxAttachmentBytes = 256ull << 20;

void Warn(std::vector<pdfv1::ParseWarning>* warnings,
          std::optional<uint32_t> page_index, pdfv1::PdfFamily family,
          std::string message) {
  auto& warning = warnings->emplace_back();
  if (page_index.has_value()) warning.set_page_index(*page_index);
  warning.set_family(family);
  warning.set_message(std::move(message));
}

// UTF-16LE little helper for the many two-call length-then-fill APIs.
// Returns UTF-8; empty when the value is absent.
std::string Utf16Field(
    const std::function<unsigned long(void*, unsigned long)>& fetch) {
  unsigned long bytes = fetch(nullptr, 0);
  if (bytes <= 2) return "";
  std::vector<unsigned char> raw(bytes);
  fetch(raw.data(), bytes);
  std::string out;
  out.reserve(bytes);
  // Units are UTF-16LE; convert with surrogate handling.
  auto unit = [&raw](size_t i) {
    return static_cast<uint32_t>(raw[2 * i]) |
           (static_cast<uint32_t>(raw[2 * i + 1]) << 8);
  };
  size_t units = bytes / 2;
  auto append = [&out](uint32_t cp) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  };
  for (size_t i = 0; i < units; ++i) {
    uint32_t u = unit(i);
    if (u == 0) break;
    if (u >= 0xD800 && u <= 0xDBFF && i + 1 < units) {
      uint32_t lo = unit(i + 1);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        append(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
        ++i;
        continue;
      }
    }
    append(u >= 0xD800 && u <= 0xDFFF ? 0xFFFD : u);
  }
  return out;
}

// Byte-string variant for the two-call APIs that answer raw bytes (URI
// paths, names, dates). The bytes are whatever the document stored, so a
// caller putting one in a proto string field passes it through ValidUtf8.
std::string ByteField(
    const std::function<unsigned long(void*, unsigned long)>& fetch) {
  unsigned long len = fetch(nullptr, 0);
  if (len <= 1) return "";
  std::string out(len, '\0');
  fetch(out.data(), len);
  while (!out.empty() && out.back() == '\0') out.pop_back();
  return out;
}

void SetBox(pdfv1::BoundingBox* box, float l, float b, float r, float t) {
  box->set_x0(std::min(l, r));
  box->set_y0(std::min(b, t));
  box->set_x1(std::max(l, r));
  box->set_y1(std::max(b, t));
}

// Affine maps in PDF's row-vector convention: a point (x, y) goes to
// (a x + c y + e, b x + d y + f).
constexpr FS_MATRIX kIdentity{1, 0, 0, 1, 0, 0};

FS_POINTF Apply(const FS_MATRIX& m, float x, float y) {
  return {m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f};
}

// first, then second.
FS_MATRIX Concat(const FS_MATRIX& first, const FS_MATRIX& second) {
  return {first.a * second.a + first.b * second.c,
          first.a * second.b + first.b * second.d,
          first.c * second.a + first.d * second.c,
          first.c * second.b + first.d * second.d,
          first.e * second.a + first.f * second.c + second.e,
          first.e * second.b + first.f * second.d + second.f};
}

// The page-space bounds of an object whose bounds PDFium reports in its
// parent's space (the page, or the enclosing Form XObject's space).
bool SetPageBounds(FPDF_PAGEOBJECT obj, const FS_MATRIX& to_page,
                   pdfv1::BoundingBox* box) {
  float l = 0;
  float b = 0;
  float r = 0;
  float t = 0;
  if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) return false;
  const FS_POINTF corners[] = {Apply(to_page, l, b), Apply(to_page, r, b),
                               Apply(to_page, r, t), Apply(to_page, l, t)};
  float x0 = corners[0].x;
  float y0 = corners[0].y;
  float x1 = x0;
  float y1 = y0;
  for (const FS_POINTF& c : corners) {
    x0 = std::min(x0, c.x);
    y0 = std::min(y0, c.y);
    x1 = std::max(x1, c.x);
    y1 = std::max(y1, c.y);
  }
  SetBox(box, x0, y0, x1, y1);
  return true;
}

// Fills out from dest. False, with out untouched, when the destination
// names no page of this document: a page object that is in no page tree
// (PDFium reports -1; common after pages were extracted from a larger
// file) or a page number past the last page. Such a destination is never
// reported as page 0.
bool FillDestination(FPDF_DOCUMENT doc, FPDF_DEST dest,
                     pdfv1::PageDestination* out) {
  const int page_index = FPDFDest_GetDestPageIndex(doc, dest);
  if (page_index < 0 || page_index >= FPDF_GetPageCount(doc)) return false;
  out->set_page_index(static_cast<uint32_t>(page_index));
  FPDF_BOOL has_x = 0;
  FPDF_BOOL has_y = 0;
  FPDF_BOOL has_zoom = 0;
  FS_FLOAT x = 0;
  FS_FLOAT y = 0;
  FS_FLOAT zoom = 0;
  if (FPDFDest_GetLocationInPage(dest, &has_x, &has_y, &has_zoom, &x, &y,
                                 &zoom)) {
    if (has_x) out->set_x(x);
    if (has_y) out->set_y(y);
    if (has_zoom) out->set_zoom(zoom);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Document-level families
// ---------------------------------------------------------------------------

void FillDocMeta(FPDF_DOCUMENT doc, const DocFacts& facts, pdfv1::DocMeta* meta) {
  auto info = [doc](const char* tag) {
    return Utf16Field([doc, tag](void* buf, unsigned long len) {
      return FPDF_GetMetaText(doc, tag, buf, len);
    });
  };
  std::string v;
  if (!(v = info("Title")).empty()) meta->set_title(v);
  if (!(v = info("Author")).empty()) meta->set_author(v);
  if (!(v = info("Subject")).empty()) meta->set_subject(v);
  if (!(v = info("Keywords")).empty()) meta->set_keywords(v);
  if (!(v = info("Creator")).empty()) meta->set_creator(v);
  if (!(v = info("Producer")).empty()) meta->set_producer(v);
  if (!(v = info("CreationDate")).empty()) meta->set_created_raw(v);
  if (!(v = info("ModDate")).empty()) meta->set_modified_raw(v);
  int version = 0;
  if (FPDF_GetFileVersion(doc, &version) && version > 0) {
    meta->set_pdf_version(std::to_string(version / 10) + "." +
                          std::to_string(version % 10));
  }
  meta->set_tagged(facts.tagged);
  // The engine exposes neither the raw info dictionary nor the XMP packet,
  // so custom keys and xmp_xml stay absent for this backend.
}

void FillEncryption(FPDF_DOCUMENT doc, pdfv1::EncryptionInfo* enc) {
  int revision = FPDF_GetSecurityHandlerRevision(doc);
  if (revision >= 0) enc->set_revision(static_cast<uint32_t>(revision));
  unsigned long perms = FPDF_GetDocPermissions(doc);
  enc->set_permissions_raw(static_cast<uint32_t>(perms));
  enc->set_can_print(perms & (1u << 2));
  enc->set_can_modify(perms & (1u << 3));
  enc->set_can_copy(perms & (1u << 4));
  enc->set_can_annotate(perms & (1u << 5));
  enc->set_can_fill_forms(perms & (1u << 8));
  enc->set_can_copy_for_accessibility(perms & (1u << 9));
  enc->set_can_assemble(perms & (1u << 10));
  enc->set_can_print_high_res(perms & (1u << 11));
}

// The outline items a walk has reached. PDFium hands back one dictionary
// object per outline item, so the handle names the item: a /First or /Next
// that leads to an item already here is a loop, and the walk stops there.
using SeenBookmarks = std::set<FPDF_BOOKMARK>;

// The children of parent (the root items when parent is null), each one
// not seen before; the chain ends at the first item seen already.
std::vector<FPDF_BOOKMARK> UnseenChildren(FPDF_DOCUMENT doc,
                                          FPDF_BOOKMARK parent,
                                          SeenBookmarks* seen) {
  std::vector<FPDF_BOOKMARK> children;
  for (FPDF_BOOKMARK child = FPDFBookmark_GetFirstChild(doc, parent);
       child != nullptr && seen->insert(child).second;
       child = FPDFBookmark_GetNextSibling(doc, child)) {
    children.push_back(child);
  }
  return children;
}

// Levels of nesting the outline and the structure tree are followed to.
// What lies deeper is left out and said in a warning.
constexpr int kMaxNestingDepth = 64;
// PDFium's own limits, which cut before that one and say nothing. It does
// not read the content of a form XObject nested more than 40 forms deep
// (the form object is there and holds no objects), and it does not attach
// a structure element whose chain of parents is longer than 32 to the
// tree. tier12_fixture_test pins both numbers.
constexpr int kPdfiumFormLevels = 40;
constexpr int kPdfiumStructLevels = 32;

// An item whose destination names no page of the document keeps its title
// with no destination and is counted in unresolved. Items directly under
// the deepest level that is followed are counted in cut.
void FillOutline(FPDF_DOCUMENT doc, FPDF_BOOKMARK bookmark,
                 pdfv1::OutlineNode* node, int depth, SeenBookmarks* seen,
                 uint64_t* unresolved, uint64_t* cut) {
  node->set_title(Utf16Field([bookmark](void* buf, unsigned long len) {
    return FPDFBookmark_GetTitle(bookmark, buf, len);
  }));
  auto fill = [doc, node, unresolved](FPDF_DEST dest) {
    pdfv1::PageDestination destination;
    if (FillDestination(doc, dest, &destination)) {
      *node->mutable_destination() = std::move(destination);
    } else {
      ++*unresolved;
    }
  };
  FPDF_DEST dest = FPDFBookmark_GetDest(doc, bookmark);
  if (dest != nullptr) {
    fill(dest);
  } else if (FPDF_ACTION action = FPDFBookmark_GetAction(bookmark)) {
    unsigned long type = FPDFAction_GetType(action);
    if (type == PDFACTION_URI) {
      node->set_uri(
          ValidUtf8(ByteField([doc, action](void* buf, unsigned long len) {
            return FPDFAction_GetURIPath(doc, action, buf, len);
          })));
    } else if (type == PDFACTION_GOTO) {
      if (FPDF_DEST action_dest = FPDFAction_GetDest(doc, action)) {
        fill(action_dest);
      }
    }
  }
  // Each item is visited once (seen), which ends a /First or /Next loop;
  // the depth cap bounds a chain that is merely deep.
  const std::vector<FPDF_BOOKMARK> children = UnseenChildren(doc, bookmark, seen);
  if (depth >= kMaxNestingDepth) {
    *cut += children.size();
    return;
  }
  for (FPDF_BOOKMARK child : children) {
    FillOutline(doc, child, node->add_children(), depth + 1, seen, unresolved,
                cut);
  }
}

bool EmitAttachments(FPDF_DOCUMENT doc, bool include_data,
                     const std::function<bool(const pdfv1::ParseResponse&)>& emit,
                     std::vector<pdfv1::ParseWarning>* warnings) {
  int count = FPDFDoc_GetAttachmentCount(doc);
  for (int i = 0; i < count; ++i) {
    FPDF_ATTACHMENT att = FPDFDoc_GetAttachment(doc, i);
    if (att == nullptr) {
      Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_ATTACHMENTS,
           "attachment " + std::to_string(i + 1) + " of " +
               std::to_string(count) +
               " is left out: pdfium could not open its entry in the "
               "embedded files tree");
      continue;
    }
    pdfv1::ParseResponse msg;
    auto* meta = msg.mutable_attachment();
    meta->set_name(Utf16Field([att](void* buf, unsigned long len) {
      return FPDFAttachment_GetName(att, static_cast<FPDF_WCHAR*>(buf), len);
    }));
    std::string desc = Utf16Field([att](void* buf, unsigned long len) {
      return FPDFAttachment_GetDescription(att, static_cast<FPDF_WCHAR*>(buf), len);
    });
    if (!desc.empty()) meta->set_description(desc);
    for (const char* key : {"CreationDate", "ModDate"}) {
      if (FPDFAttachment_HasKey(att, key)) {
        std::string date = Utf16Field([att, key](void* buf, unsigned long len) {
          return FPDFAttachment_GetStringValue(att, key,
                                               static_cast<FPDF_WCHAR*>(buf), len);
        });
        if (date.empty()) continue;
        if (std::strcmp(key, "CreationDate") == 0) {
          meta->set_created_raw(date);
        } else {
          meta->set_modified_raw(date);
        }
      }
    }
    // FPDFAttachment_GetFile decodes the whole stream to report its size,
    // and PDFium has no public reader for the recorded /Params /Size, so
    // the size is only known (and the optional size_bytes only set) when
    // the data was asked for. A Parse that did not ask never decodes an
    // attachment, so a bomb fails only the request that wanted its bytes.
    // A file specification with no embedded stream (it names a file kept
    // somewhere else) has no bytes to give; a stream that is there and
    // empty is a file of size 0.
    unsigned long size = 0;
    if (!include_data) {
      // Nothing was asked for and nothing is decoded.
    } else if (!FPDFAttachment_GetFile(att, nullptr, 0, &size)) {
      Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_ATTACHMENTS,
           "attachment " + meta->name() +
               " has no data: its file specification holds no embedded "
               "file stream pdfium can read");
    } else {
      meta->set_size_bytes(size);
      if (size == 0) {
        // An empty file: the size says it all.
      } else if (size > kMaxAttachmentBytes) {
        Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_ATTACHMENTS,
             "attachment " + meta->name() + " data left out: " +
                 std::to_string(size) + " bytes is above the " +
                 std::to_string(kMaxAttachmentBytes >> 20) + " MiB limit");
      } else {
        std::string data(size, '\0');
        unsigned long got = 0;
        if (FPDFAttachment_GetFile(att, data.data(), size, &got) &&
            got == size) {
          meta->set_data(std::move(data));
        } else {
          Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_ATTACHMENTS,
               "attachment " + meta->name() + " data left out: pdfium " +
                   "reported " + std::to_string(size) +
                   " bytes and then could not read them");
        }
      }
    }
    if (!emit(msg)) return false;
  }
  return true;
}

void FillSignatures(FPDF_DOCUMENT doc, pdfv1::SignatureChunk* chunk) {
  int count = FPDF_GetSignatureCount(doc);
  for (int i = 0; i < count; ++i) {
    FPDF_SIGNATURE sig = FPDF_GetSignatureObject(doc, i);
    if (sig == nullptr) continue;
    auto* info = chunk->add_signatures();
    std::string sub_filter = ByteField([sig](void* buf, unsigned long len) {
      return FPDFSignatureObj_GetSubFilter(sig, static_cast<char*>(buf), len);
    });
    if (!sub_filter.empty()) info->set_sub_filter(ValidUtf8(sub_filter));
    std::string reason = Utf16Field([sig](void* buf, unsigned long len) {
      return FPDFSignatureObj_GetReason(sig, buf, len);
    });
    if (!reason.empty()) info->set_reason(reason);
    std::string time = ByteField([sig](void* buf, unsigned long len) {
      return FPDFSignatureObj_GetTime(sig, static_cast<char*>(buf), len);
    });
    if (!time.empty()) info->set_signing_time_raw(ValidUtf8(time));
    unsigned int mdp = FPDFSignatureObj_GetDocMDPPermission(sig);
    if (mdp > 0) info->set_doc_mdp_permission(mdp);
    unsigned long blob = FPDFSignatureObj_GetContents(sig, nullptr, 0);
    if (blob > 0) {
      std::string contents(blob, '\0');
      FPDFSignatureObj_GetContents(sig, contents.data(), blob);
      info->set_contents(contents);
    }
    unsigned long ranges = FPDFSignatureObj_GetByteRange(sig, nullptr, 0);
    if (ranges >= 2) {
      std::vector<int> values(ranges);
      FPDFSignatureObj_GetByteRange(sig, values.data(), ranges);
      for (size_t r = 0; r + 1 < values.size(); r += 2) {
        auto* range = info->add_byte_ranges();
        range->set_offset(static_cast<uint64_t>(std::max(0, values[r])));
        range->set_length(static_cast<uint64_t>(std::max(0, values[r + 1])));
      }
    }
  }
}

void FillJavaScript(FPDF_DOCUMENT doc, pdfv1::JavaScriptChunk* chunk) {
  int count = FPDFDoc_GetJavaScriptActionCount(doc);
  for (int i = 0; i < count; ++i) {
    FPDF_JAVASCRIPT_ACTION action = FPDFDoc_GetJavaScriptAction(doc, i);
    if (action == nullptr) continue;
    auto* entry = chunk->add_entries();
    entry->set_name(Utf16Field([action](void* buf, unsigned long len) {
      return FPDFJavaScriptAction_GetName(action, static_cast<FPDF_WCHAR*>(buf), len);
    }));
    entry->set_script(Utf16Field([action](void* buf, unsigned long len) {
      return FPDFJavaScriptAction_GetScript(action, static_cast<FPDF_WCHAR*>(buf), len);
    }));
    FPDFDoc_CloseJavaScriptAction(action);
  }
}

// ---------------------------------------------------------------------------
// Page-level families
// ---------------------------------------------------------------------------

// A link whose destination names no page of the document is not emitted
// (the contract: a link the engine cannot type is not emitted); one warning
// per page says how many there were.
void FillHyperlinks(FPDF_DOCUMENT doc, FPDF_PAGE page, pdfv1::PageChunk* chunk,
                    std::vector<pdfv1::ParseWarning>* warnings) {
  int pos = 0;
  FPDF_LINK link = nullptr;
  uint64_t unresolved = 0;
  while (FPDFLink_Enumerate(page, &pos, &link)) {
    if (link == nullptr) continue;
    FS_RECTF rect;
    if (!FPDFLink_GetAnnotRect(link, &rect)) continue;
    pdfv1::Hyperlink out;
    SetBox(out.mutable_bbox(), rect.left, rect.bottom, rect.right, rect.top);
    bool typed = false;
    bool dangling = false;
    auto destination = [doc, &out, &typed, &dangling](FPDF_DEST dest) {
      pdfv1::PageDestination target;
      if (FillDestination(doc, dest, &target)) {
        *out.mutable_destination() = std::move(target);
        typed = true;
      } else {
        dangling = true;
      }
    };
    if (FPDF_ACTION action = FPDFLink_GetAction(link)) {
      unsigned long type = FPDFAction_GetType(action);
      if (type == PDFACTION_URI) {
        out.set_uri(
            ValidUtf8(ByteField([doc, action](void* buf, unsigned long len) {
              return FPDFAction_GetURIPath(doc, action, buf, len);
            })));
        typed = true;
      } else if (type == PDFACTION_GOTO) {
        if (FPDF_DEST dest = FPDFAction_GetDest(doc, action)) {
          destination(dest);
        }
      }
    }
    if (!typed && !dangling) {
      if (FPDF_DEST dest = FPDFLink_GetDest(doc, link)) destination(dest);
    }
    // A link whose action the engine cannot type is not emitted.
    if (typed) *chunk->add_hyperlinks() = out;
    if (!typed && dangling) ++unresolved;
  }
  if (unresolved > 0) {
    Warn(warnings, chunk->page_index(), pdfv1::PDF_FAMILY_HYPERLINKS,
         std::to_string(unresolved) +
             " link(s) on this page point at a page the document does not "
             "hold and are not emitted");
  }
}

struct SubtypeEntry {
  pdfv1::AnnotationKind kind;
  const char* name;
};

// Indexed by the FPDF_ANNOT_* subtype constants.
constexpr std::array<SubtypeEntry, 29> kSubtypes{{
    {pdfv1::ANNOTATION_KIND_UNSPECIFIED, "Unknown"},
    {pdfv1::ANNOTATION_KIND_TEXT, "Text"},
    {pdfv1::ANNOTATION_KIND_LINK, "Link"},
    {pdfv1::ANNOTATION_KIND_FREE_TEXT, "FreeText"},
    {pdfv1::ANNOTATION_KIND_LINE, "Line"},
    {pdfv1::ANNOTATION_KIND_SQUARE, "Square"},
    {pdfv1::ANNOTATION_KIND_CIRCLE, "Circle"},
    {pdfv1::ANNOTATION_KIND_POLYGON, "Polygon"},
    {pdfv1::ANNOTATION_KIND_POLYLINE, "PolyLine"},
    {pdfv1::ANNOTATION_KIND_HIGHLIGHT, "Highlight"},
    {pdfv1::ANNOTATION_KIND_UNDERLINE, "Underline"},
    {pdfv1::ANNOTATION_KIND_SQUIGGLY, "Squiggly"},
    {pdfv1::ANNOTATION_KIND_STRIKEOUT, "StrikeOut"},
    {pdfv1::ANNOTATION_KIND_STAMP, "Stamp"},
    {pdfv1::ANNOTATION_KIND_CARET, "Caret"},
    {pdfv1::ANNOTATION_KIND_INK, "Ink"},
    {pdfv1::ANNOTATION_KIND_POPUP, "Popup"},
    {pdfv1::ANNOTATION_KIND_FILE_ATTACHMENT, "FileAttachment"},
    {pdfv1::ANNOTATION_KIND_SOUND, "Sound"},
    {pdfv1::ANNOTATION_KIND_MOVIE, "Movie"},
    {pdfv1::ANNOTATION_KIND_WIDGET, "Widget"},
    {pdfv1::ANNOTATION_KIND_SCREEN, "Screen"},
    {pdfv1::ANNOTATION_KIND_PRINTER_MARK, "PrinterMark"},
    {pdfv1::ANNOTATION_KIND_TRAP_NET, "TrapNet"},
    {pdfv1::ANNOTATION_KIND_WATERMARK, "Watermark"},
    {pdfv1::ANNOTATION_KIND_THREE_D, "3D"},
    {pdfv1::ANNOTATION_KIND_UNSPECIFIED, "RichMedia"},
    {pdfv1::ANNOTATION_KIND_UNSPECIFIED, "XFAWidget"},
    {pdfv1::ANNOTATION_KIND_REDACT, "Redact"},
}};

// subtype_raw is the annotation's own /Subtype name. PDFium numbers the
// subtypes it knows and reports every other one as number 0, so the name
// is read from the dictionary; the table only supplies the kind, and the
// name where the dictionary read comes back empty for a subtype PDFium
// did recognise.
void FillAnnotations(FPDF_PAGE page, pdfv1::PageChunk* chunk,
                     std::vector<pdfv1::ParseWarning>* warnings) {
  int count = FPDFPage_GetAnnotCount(page);
  uint64_t unnamed = 0;
  uint64_t unopened = 0;
  for (int i = 0; i < count; ++i) {
    FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
    if (annot == nullptr) {
      ++unopened;
      continue;
    }
    auto* out = chunk->add_annotations();
    auto str = [annot](const char* key) {
      return Utf16Field([annot, key](void* buf, unsigned long len) {
        return FPDFAnnot_GetStringValue(annot, key,
                                        static_cast<FPDF_WCHAR*>(buf), len);
      });
    };
    int subtype = FPDFAnnot_GetSubtype(annot);
    const bool listed = subtype > FPDF_ANNOT_UNKNOWN &&
                        subtype < static_cast<int>(kSubtypes.size());
    out->set_kind(listed ? kSubtypes[static_cast<size_t>(subtype)].kind
                         : pdfv1::ANNOTATION_KIND_UNSPECIFIED);
    std::string name = str("Subtype");
    if (name.empty() && listed) {
      name = kSubtypes[static_cast<size_t>(subtype)].name;
    }
    if (name.empty()) {
      ++unnamed;
    } else {
      out->set_subtype_raw(name);
    }
    FS_RECTF rect;
    if (FPDFAnnot_GetRect(annot, &rect)) {
      SetBox(out->mutable_rect(), rect.left, rect.bottom, rect.right, rect.top);
    }
    std::string v;
    if (!(v = str("Contents")).empty()) out->set_contents(v);
    if (!(v = str("T")).empty()) out->set_author(v);
    if (!(v = str("M")).empty()) out->set_modified_raw(v);
    out->set_flags(static_cast<uint32_t>(FPDFAnnot_GetFlags(annot)));
    size_t quad_count = FPDFAnnot_CountAttachmentPoints(annot);
    for (size_t q = 0; q < quad_count; ++q) {
      FS_QUADPOINTSF pts;
      if (!FPDFAnnot_GetAttachmentPoints(annot, q, &pts)) continue;
      auto* quad = out->add_quads();
      quad->set_x0(pts.x3);
      quad->set_y0(pts.y3);
      quad->set_x1(pts.x4);
      quad->set_y1(pts.y4);
      quad->set_x2(pts.x2);
      quad->set_y2(pts.y2);
      quad->set_x3(pts.x1);
      quad->set_y3(pts.y1);
    }
    unsigned int r = 0;
    unsigned int g = 0;
    unsigned int b = 0;
    unsigned int a = 0;
    if (FPDFAnnot_GetColor(annot, FPDFANNOT_COLORTYPE_Color, &r, &g, &b, &a)) {
      auto* color = out->mutable_color();
      color->set_red(r / 255.0);
      color->set_green(g / 255.0);
      color->set_blue(b / 255.0);
      color->set_alpha(a / 255.0);
    }
    FPDFPage_CloseAnnot(annot);
  }
  if (unnamed > 0) {
    Warn(warnings, chunk->page_index(), pdfv1::PDF_FAMILY_ANNOTATIONS,
         std::to_string(unnamed) +
             " annotation(s) have no /Subtype name; each is listed with an "
             "empty subtype_raw");
  }
  if (unopened > 0) {
    Warn(warnings, chunk->page_index(), pdfv1::PDF_FAMILY_ANNOTATIONS,
         std::to_string(unopened) + " of the page's " + std::to_string(count) +
             " /Annots entries are not annotations pdfium could open and "
             "are left out");
  }
}

void FillFormFields(FPDF_FORMHANDLE handle, FPDF_PAGE page,
                    pdfv1::PageChunk* chunk) {
  int count = FPDFPage_GetAnnotCount(page);
  for (int i = 0; i < count; ++i) {
    FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
    if (annot == nullptr) continue;
    if (FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_WIDGET) {
      FPDFPage_CloseAnnot(annot);
      continue;
    }
    auto* field = chunk->add_form_fields();
    static constexpr std::array<pdfv1::FormFieldKind, 8> kFieldKinds{
        pdfv1::FORM_FIELD_KIND_UNSPECIFIED, pdfv1::FORM_FIELD_KIND_PUSH_BUTTON,
        pdfv1::FORM_FIELD_KIND_CHECK_BOX,   pdfv1::FORM_FIELD_KIND_RADIO_BUTTON,
        pdfv1::FORM_FIELD_KIND_COMBO_BOX,   pdfv1::FORM_FIELD_KIND_LIST_BOX,
        pdfv1::FORM_FIELD_KIND_TEXT,        pdfv1::FORM_FIELD_KIND_SIGNATURE};
    int type = FPDFAnnot_GetFormFieldType(handle, annot);
    if (type >= 0 && type < static_cast<int>(kFieldKinds.size())) {
      field->set_kind(kFieldKinds[static_cast<size_t>(type)]);
    }
    auto str = [handle, annot](auto fn) {
      return Utf16Field([handle, annot, fn](void* buf, unsigned long len) {
        return fn(handle, annot, static_cast<FPDF_WCHAR*>(buf), len);
      });
    };
    field->set_name(str(FPDFAnnot_GetFormFieldName));
    std::string v = str(FPDFAnnot_GetFormFieldValue);
    if (!v.empty()) field->set_value(v);
    std::string alt = str(FPDFAnnot_GetFormFieldAlternateName);
    if (!alt.empty()) field->set_alternate_name(alt);
    // PDFium resolves /Ff through the field's /Parent chain, so the flags
    // are the inherited mask docling-core reports as widget_field_flags.
    // -1 is PDFium's failure answer, not a mask.
    int flags = FPDFAnnot_GetFormFieldFlags(handle, annot);
    if (flags >= 0) {
      field->set_flags(static_cast<uint32_t>(flags));
      field->set_read_only((flags & 1) != 0);
    }
    // /AS lives on the widget annotation itself and is never inherited.
    // PDFium answers a name with its decoded text; the contract keeps the
    // PDF spelling with the leading slash.
    if (FPDFAnnot_GetValueType(annot, "AS") == FPDF_OBJECT_NAME) {
      std::string state = Utf16Field([annot](void* buf, unsigned long len) {
        return FPDFAnnot_GetStringValue(annot, "AS",
                                        static_cast<FPDF_WCHAR*>(buf), len);
      });
      field->set_appearance_state("/" + state);
    }
    int options = FPDFAnnot_GetOptionCount(handle, annot);
    for (int o = 0; o < options; ++o) {
      field->add_options(Utf16Field([handle, annot, o](void* buf,
                                                       unsigned long len) {
        return FPDFAnnot_GetOptionLabel(handle, annot, o,
                                        static_cast<FPDF_WCHAR*>(buf), len);
      }));
    }
    FS_RECTF rect;
    if (FPDFAnnot_GetRect(annot, &rect)) {
      SetBox(field->mutable_rect(), rect.left, rect.bottom, rect.right, rect.top);
    }
    FPDFPage_CloseAnnot(annot);
  }
}

void FillQuadFromRotatedBounds(FPDF_PAGEOBJECT obj, const FS_MATRIX& to_page,
                               pdfv1::Quad* quad,
                               const pdfv1::BoundingBox& fallback) {
  FS_QUADPOINTSF pts;
  if (FPDFPageObj_GetRotatedBounds(obj, &pts)) {
    // Rotated bounds arrive as the four corners in drawing order; map to
    // the contract's lower-left-first convention via the bounding order.
    const FS_POINTF p1 = Apply(to_page, pts.x1, pts.y1);
    const FS_POINTF p2 = Apply(to_page, pts.x2, pts.y2);
    const FS_POINTF p3 = Apply(to_page, pts.x3, pts.y3);
    const FS_POINTF p4 = Apply(to_page, pts.x4, pts.y4);
    quad->set_x0(p1.x);
    quad->set_y0(p1.y);
    quad->set_x1(p2.x);
    quad->set_y1(p2.y);
    quad->set_x2(p3.x);
    quad->set_y2(p3.y);
    quad->set_x3(p4.x);
    quad->set_y3(p4.y);
    return;
  }
  quad->set_x0(fallback.x0());
  quad->set_y0(fallback.y0());
  quad->set_x1(fallback.x1());
  quad->set_y1(fallback.y0());
  quad->set_x2(fallback.x1());
  quad->set_y2(fallback.y1());
  quad->set_x3(fallback.x0());
  quad->set_y3(fallback.y1());
}

const char* ColorspaceName(int cs) {
  switch (cs) {
    case FPDF_COLORSPACE_DEVICEGRAY: return "DeviceGray";
    case FPDF_COLORSPACE_DEVICERGB: return "DeviceRGB";
    case FPDF_COLORSPACE_DEVICECMYK: return "DeviceCMYK";
    case FPDF_COLORSPACE_CALGRAY: return "CalGray";
    case FPDF_COLORSPACE_CALRGB: return "CalRGB";
    case FPDF_COLORSPACE_LAB: return "Lab";
    case FPDF_COLORSPACE_ICCBASED: return "ICCBased";
    case FPDF_COLORSPACE_SEPARATION: return "Separation";
    case FPDF_COLORSPACE_DEVICEN: return "DeviceN";
    case FPDF_COLORSPACE_INDEXED: return "Indexed";
    case FPDF_COLORSPACE_PATTERN: return "Pattern";
    default: return nullptr;
  }
}

// How many colour components one pixel of a PDFium colour space holds, or 0
// when the space has no fixed count PDFium can tell (ICCBased and DeviceN
// carry theirs in a stream PDFium does not expose; Pattern and an unknown
// space have none).
int ComponentsOf(int cs) {
  switch (cs) {
    case FPDF_COLORSPACE_DEVICEGRAY:
    case FPDF_COLORSPACE_CALGRAY:
    case FPDF_COLORSPACE_SEPARATION:
    case FPDF_COLORSPACE_INDEXED:
      return 1;
    case FPDF_COLORSPACE_DEVICERGB:
    case FPDF_COLORSPACE_CALRGB:
    case FPDF_COLORSPACE_LAB:
      return 3;
    case FPDF_COLORSPACE_DEVICECMYK:
      return 4;
    default:
      return 0;
  }
}

// Copies a PDFium bitmap into an EncodedImage as decoded pixels.
bool BitmapToEncodedImage(FPDF_BITMAP bitmap, pdfv1::EncodedImage* out) {
  int format = FPDFBitmap_GetFormat(bitmap);
  int width = FPDFBitmap_GetWidth(bitmap);
  int height = FPDFBitmap_GetHeight(bitmap);
  int stride = FPDFBitmap_GetStride(bitmap);
  const auto* buffer = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bitmap));
  if (buffer == nullptr || width <= 0 || height <= 0) return false;
  pdfv1::PixelFormat pixel_format;
  int bytes_per_pixel;
  switch (format) {
    case FPDFBitmap_Gray:
      pixel_format = pdfv1::PIXEL_FORMAT_GRAY8;
      bytes_per_pixel = 1;
      break;
    case FPDFBitmap_BGR:
      pixel_format = pdfv1::PIXEL_FORMAT_BGR8;
      bytes_per_pixel = 3;
      break;
    case FPDFBitmap_BGRA:
      pixel_format = pdfv1::PIXEL_FORMAT_BGRA8;
      bytes_per_pixel = 4;
      break;
    case FPDFBitmap_BGRx: {
      // Drop the padding byte so the payload is honest BGR8.
      std::string pixels;
      pixels.reserve(static_cast<size_t>(width) * height * 3);
      for (int y = 0; y < height; ++y) {
        const unsigned char* row = buffer + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x) {
          pixels.append(reinterpret_cast<const char*>(row + x * 4), 3);
        }
      }
      out->set_encoding(pdfv1::IMAGE_ENCODING_PIXELS);
      out->set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
      out->set_width_px(static_cast<uint32_t>(width));
      out->set_height_px(static_cast<uint32_t>(height));
      out->set_stride_bytes(static_cast<uint32_t>(width * 3));
      out->set_data(std::move(pixels));
      return true;
    }
    default:
      return false;
  }
  out->set_encoding(pdfv1::IMAGE_ENCODING_PIXELS);
  out->set_pixel_format(pixel_format);
  out->set_width_px(static_cast<uint32_t>(width));
  out->set_height_px(static_cast<uint32_t>(height));
  out->set_stride_bytes(static_cast<uint32_t>(width * bytes_per_pixel));
  std::string pixels;
  pixels.reserve(static_cast<size_t>(width) * height * bytes_per_pixel);
  for (int y = 0; y < height; ++y) {
    pixels.append(
        reinterpret_cast<const char*>(buffer + static_cast<size_t>(y) * stride),
        static_cast<size_t>(width) * bytes_per_pixel);
  }
  out->set_data(std::move(pixels));
  return true;
}

// Decodes an image's pixels into image->image when they fit the decode
// limits, counting them against the page's budget; otherwise leaves them
// out with a warning. The size check reads the image's declared pixel size,
// before PDFium allocates anything.
void FillImageData(FPDF_PAGEOBJECT obj, pdfv1::PlacedImage* image,
                   uint32_t page_index, uint64_t* page_image_bytes,
                   std::vector<pdfv1::ParseWarning>* warnings) {
  unsigned int width = 0;
  unsigned int height = 0;
  if (!FPDFImageObj_GetImagePixelSize(obj, &width, &height)) return;
  // Two 32-bit factors cannot overflow 64 bits; the factor of 4 is applied
  // only below the limit.
  const uint64_t pixels = uint64_t{width} * height;
  if (pixels > kMaxImageDecodeBytes / 4) {
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_PLACED_IMAGES,
         "image data left out: " + std::to_string(width) + "x" +
             std::to_string(height) + " pixels is above the " +
             std::to_string(kMaxImageDecodeBytes >> 20) + " MiB decode limit");
    return;
  }
  const uint64_t decoded = pixels * 4;
  if (*page_image_bytes + decoded > kMaxPageImageBytes) {
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_PLACED_IMAGES,
         "image data left out: the page's decoded images pass the " +
             std::to_string(kMaxPageImageBytes >> 20) + " MiB limit");
    return;
  }
  FPDF_BITMAP bitmap = FPDFImageObj_GetBitmap(obj);
  if (bitmap == nullptr) {
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_PLACED_IMAGES,
         "image data left out: pdfium could not decode the " +
             std::to_string(width) + "x" + std::to_string(height) +
             " image's samples");
    return;
  }
  // Converted on the side and moved in only when it worked, so a failure
  // never leaves an empty EncodedImage in the message.
  pdfv1::EncodedImage encoded;
  if (BitmapToEncodedImage(bitmap, &encoded)) {
    *page_image_bytes += encoded.data().size();
    *image->mutable_image() = std::move(encoded);
  } else {
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_PLACED_IMAGES,
         "image data left out: pdfium could not decode the " +
             std::to_string(width) + "x" + std::to_string(height) +
             " image into a pixel layout this service carries (bitmap "
             "format " + std::to_string(FPDFBitmap_GetFormat(bitmap)) + ")");
  }
  FPDFBitmap_Destroy(bitmap);
}

void FillImage(FPDF_PAGE page, FPDF_PAGEOBJECT obj, const FS_MATRIX& to_page,
               bool include_data, uint64_t* page_image_bytes,
               pdfv1::PageChunk* chunk,
               std::vector<pdfv1::ParseWarning>* warnings) {
  auto* image = chunk->add_images();
  SetPageBounds(obj, to_page, image->mutable_bbox());
  FillQuadFromRotatedBounds(obj, to_page, image->mutable_quad(), image->bbox());
  FPDF_IMAGEOBJ_METADATA meta;
  if (FPDFImageObj_GetImageMetadata(obj, page, &meta)) {
    image->set_source_width_px(meta.width);
    image->set_source_height_px(meta.height);
    // PDFium reports the whole pixel; the field is one component. A space
    // whose component count PDFium cannot tell leaves it unset, not guessed.
    const int components = ComponentsOf(meta.colorspace);
    if (meta.bits_per_pixel > 0 && components > 0 &&
        meta.bits_per_pixel % static_cast<unsigned int>(components) == 0) {
      image->set_bits_per_component(meta.bits_per_pixel /
                                    static_cast<unsigned int>(components));
    }
    if (const char* cs = ColorspaceName(meta.colorspace)) {
      image->set_colorspace(cs);
    }
  }
  if (include_data) {
    FillImageData(obj, image, chunk->page_index(), page_image_bytes, warnings);
  }
}

void FillShape(FPDF_PAGEOBJECT obj, const FS_MATRIX& to_page,
               pdfv1::PageChunk* chunk) {
  auto* shape = chunk->add_shapes();
  FS_MATRIX m = kIdentity;
  FPDFPageObj_GetMatrix(obj, &m);
  m = Concat(m, to_page);
  auto transform = [&m](float x, float y, pdfv1::PathPoint* out) {
    const FS_POINTF p = Apply(m, x, y);
    out->set_x(p.x);
    out->set_y(p.y);
  };
  int segments = FPDFPath_CountSegments(obj);
  int bezier_phase = 0;
  pdfv1::CubicBezier* pending_bezier = nullptr;
  for (int s = 0; s < segments; ++s) {
    FPDF_PATHSEGMENT seg = FPDFPath_GetPathSegment(obj, s);
    if (seg == nullptr) continue;
    float x = 0;
    float y = 0;
    FPDFPathSegment_GetPoint(seg, &x, &y);
    int type = FPDFPathSegment_GetType(seg);
    if (type == FPDF_SEGMENT_BEZIERTO) {
      // A cubic arrives as three BEZIERTO segments: two control points
      // then the end point.
      if (bezier_phase == 0) {
        pending_bezier = shape->add_segments()->mutable_cubic_to();
        transform(x, y, pending_bezier->mutable_control1());
        bezier_phase = 1;
      } else if (bezier_phase == 1) {
        transform(x, y, pending_bezier->mutable_control2());
        bezier_phase = 2;
      } else {
        transform(x, y, pending_bezier->mutable_end());
        bezier_phase = 0;
        pending_bezier = nullptr;
      }
      continue;
    }
    bezier_phase = 0;
    pending_bezier = nullptr;
    auto* out_seg = shape->add_segments();
    if (type == FPDF_SEGMENT_MOVETO) {
      transform(x, y, out_seg->mutable_move_to());
    } else {
      transform(x, y, out_seg->mutable_line_to());
    }
    if (FPDFPathSegment_GetClose(seg)) {
      shape->add_segments()->set_close(true);
    }
  }
  int fill_mode = 0;
  FPDF_BOOL stroke = 0;
  if (FPDFPath_GetDrawMode(obj, &fill_mode, &stroke)) {
    bool fills = fill_mode != FPDF_FILLMODE_NONE;
    if (fills && stroke) {
      shape->set_paint_mode(pdfv1::PATH_PAINT_MODE_FILL_STROKE);
    } else if (fills) {
      shape->set_paint_mode(pdfv1::PATH_PAINT_MODE_FILL);
    } else if (stroke) {
      shape->set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
    } else {
      shape->set_paint_mode(pdfv1::PATH_PAINT_MODE_CLIP);
    }
    if (fills) {
      shape->set_fill_rule(fill_mode == FPDF_FILLMODE_ALTERNATE
                               ? pdfv1::FILL_RULE_EVEN_ODD
                               : pdfv1::FILL_RULE_NONZERO);
    }
  }
  unsigned int cr = 0;
  unsigned int cg = 0;
  unsigned int cb = 0;
  unsigned int ca = 0;
  if (FPDFPageObj_GetFillColor(obj, &cr, &cg, &cb, &ca)) {
    auto* c = shape->mutable_fill_color();
    c->set_red(cr / 255.0);
    c->set_green(cg / 255.0);
    c->set_blue(cb / 255.0);
    c->set_alpha(ca / 255.0);
  }
  if (FPDFPageObj_GetStrokeColor(obj, &cr, &cg, &cb, &ca)) {
    auto* c = shape->mutable_stroke_color();
    c->set_red(cr / 255.0);
    c->set_green(cg / 255.0);
    c->set_blue(cb / 255.0);
    c->set_alpha(ca / 255.0);
  }
  float width = 0;
  if (FPDFPageObj_GetStrokeWidth(obj, &width)) shape->set_line_width(width);
  SetPageBounds(obj, to_page, shape->mutable_bbox());
}

// FPDFText_GetFontInfo reports PDFium's internal font flags; the descriptor
// bits ISO 32000-1 table 123 defines (what FPDFFont_GetFlags reports) are
// the low 19.
constexpr int kDescriptorFlagBits = 0x7FFFF;

// Interns a font. The first time a font is seen, its complete table entry
// (base name, family, descriptor flags, whether a program is embedded) goes
// into new_fonts and, when want_program is set, its embedded program into
// embedded_fonts, so whichever path meets a font first leaves nothing for
// the other to add. The interner keys on the raw name bytes; only the
// names written into the table are made valid UTF-8 (ValidUtf8).
uint32_t InternFont(FPDF_FONT font, const std::string& name, bool want_program,
                    FontInterner* fonts, pdfv1::FontTableChunk* new_fonts,
                    std::vector<pdfv1::EmbeddedFont>* embedded_fonts) {
  const int flags = FPDFFont_GetFlags(font);
  bool is_new = false;
  const uint32_t id = fonts->Intern(name, flags, &is_new);
  if (!is_new) return id;
  auto* ref = new_fonts->add_fonts();
  ref->set_font_id(id);
  ref->set_base_name(ValidUtf8(name));
  if (flags >= 0) ref->set_descriptor_flags(static_cast<uint32_t>(flags));
  std::string family = ByteField([font](void* buf, unsigned long len) {
    return FPDFFont_GetFamilyName(font, static_cast<char*>(buf), len);
  });
  if (!family.empty()) ref->set_family(ValidUtf8(family));
  ref->set_embedded(FPDFFont_GetIsEmbedded(font) == 1);
  if (ref->embedded() && want_program) {
    size_t size = 0;
    if (FPDFFont_GetFontData(font, nullptr, 0, &size) && size > 0) {
      std::string data(size, '\0');
      if (FPDFFont_GetFontData(font, reinterpret_cast<uint8_t*>(data.data()),
                               size, &size)) {
        data.resize(size);
        pdfv1::EmbeddedFont program;
        program.set_font_id(id);
        program.set_program(std::move(data));
        embedded_fonts->push_back(std::move(program));
      }
    }
  }
  return id;
}

std::string BaseFontName(FPDF_FONT font) {
  return ByteField([font](void* buf, unsigned long len) {
    return FPDFFont_GetBaseFontName(font, static_cast<char*>(buf), len);
  });
}

void FillFontFromObject(FPDF_PAGEOBJECT obj, bool want_program,
                        FontInterner* fonts, pdfv1::FontTableChunk* new_fonts,
                        std::vector<pdfv1::EmbeddedFont>* embedded_fonts) {
  FPDF_FONT font = FPDFTextObj_GetFont(obj);
  if (font == nullptr) return;
  const std::string name = BaseFontName(font);
  if (name.empty()) return;
  InternFont(font, name, want_program, fonts, new_fonts, embedded_fonts);
}

// What one page's object walk fills.
struct ObjectWalk {
  FPDF_PAGE page;
  bool want_images;
  bool want_shapes;
  bool want_fonts;
  bool want_programs;
  bool include_image_data;
  FontInterner* fonts;
  pdfv1::PageChunk* chunk;
  pdfv1::FontTableChunk* new_fonts;
  std::vector<pdfv1::EmbeddedFont>* embedded_fonts;
  std::vector<pdfv1::ParseWarning>* warnings;
  // Decoded image pixels placed in the chunk so far.
  uint64_t* image_bytes;
  // Form XObjects whose content is missing: nested deeper than PDFium
  // reads, and ones whose matrix PDFium could not give.
  uint64_t* forms_too_deep;
  uint64_t* forms_without_matrix;
};

// Visits the objects of the page (form null) or of one Form XObject,
// descending into nested forms: many generators wrap a whole page in one,
// and its images, paths and fonts belong to the page all the same. A
// form's objects live in the form's space; to_page maps that space onto
// the page. PDFium reads no content of a form below kPdfiumFormLevels, so
// the walk stops there and counts the forms it met.
void WalkObjects(const ObjectWalk& walk, FPDF_PAGEOBJECT form,
                 const FS_MATRIX& to_page, int depth) {
  const int count = form == nullptr ? FPDFPage_CountObjects(walk.page)
                                    : FPDFFormObj_CountObjects(form);
  for (int i = 0; i < count; ++i) {
    FPDF_PAGEOBJECT obj =
        form == nullptr
            ? FPDFPage_GetObject(walk.page, i)
            : FPDFFormObj_GetObject(form, static_cast<unsigned long>(i));
    if (obj == nullptr) continue;
    switch (FPDFPageObj_GetType(obj)) {
      case FPDF_PAGEOBJ_IMAGE:
        if (walk.want_images) {
          FillImage(walk.page, obj, to_page, walk.include_image_data,
                    walk.image_bytes, walk.chunk, walk.warnings);
        }
        break;
      case FPDF_PAGEOBJ_PATH:
        if (walk.want_shapes) FillShape(obj, to_page, walk.chunk);
        break;
      case FPDF_PAGEOBJ_TEXT:
        if (walk.want_fonts) {
          FillFontFromObject(obj, walk.want_programs, walk.fonts,
                             walk.new_fonts, walk.embedded_fonts);
        }
        break;
      case FPDF_PAGEOBJ_FORM: {
        // The form object's matrix maps the form's space into its parent's.
        FS_MATRIX form_matrix;
        if (depth >= kPdfiumFormLevels) {
          ++*walk.forms_too_deep;
        } else if (!FPDFPageObj_GetMatrix(obj, &form_matrix)) {
          ++*walk.forms_without_matrix;
        } else {
          WalkObjects(walk, obj, Concat(form_matrix, to_page), depth + 1);
        }
        break;
      }
      default:
        break;
    }
  }
}

// A page with no /Thumb has no thumbnail and that is not a warning. One
// whose /Thumb stream is there and yields no bitmap is.
void FillThumbnail(FPDF_PAGE page, pdfv1::PageChunk* chunk,
                   std::vector<pdfv1::ParseWarning>* warnings) {
  FPDF_BITMAP bitmap = FPDFPage_GetThumbnailAsBitmap(page);
  if (bitmap == nullptr) {
    if (FPDFPage_GetRawThumbnailData(page, nullptr, 0) > 0) {
      Warn(warnings, chunk->page_index(), pdfv1::PDF_FAMILY_THUMBNAILS,
           "thumbnail left out: pdfium could not decode the page's /Thumb "
           "image");
    }
    return;
  }
  pdfv1::EncodedImage encoded;
  if (BitmapToEncodedImage(bitmap, &encoded)) {
    *chunk->mutable_thumbnail() = std::move(encoded);
  } else {
    Warn(warnings, chunk->page_index(), pdfv1::PDF_FAMILY_THUMBNAILS,
         "thumbnail left out: pdfium could not decode the page's /Thumb "
         "image into a pixel layout this service carries (bitmap format " +
             std::to_string(FPDFBitmap_GetFormat(bitmap)) + ")");
  }
  FPDFBitmap_Destroy(bitmap);
}

// What one page's structure walk gathers besides the nodes.
struct StructWalk {
  // Nodes filled.
  uint64_t* count;
  // Marked-content ids the filled nodes own.
  std::set<int> mcids;
  // Children directly under the deepest level that is followed.
  uint64_t cut = 0;
};

void FillStructElement(FPDF_STRUCTELEMENT elem, uint32_t page_index,
                       pdfv1::StructNode* node, int depth, StructWalk* walk) {
  ++*walk->count;
  auto str = [elem](auto fn) {
    return Utf16Field([elem, fn](void* buf, unsigned long len) {
      return fn(elem, buf, len);
    });
  };
  node->set_role(str(FPDF_StructElement_GetType));
  std::string v;
  if (!(v = str(FPDF_StructElement_GetTitle)).empty()) node->set_title(v);
  if (!(v = str(FPDF_StructElement_GetAltText)).empty()) node->set_alt_text(v);
  if (!(v = str(FPDF_StructElement_GetActualText)).empty()) {
    node->set_actual_text(v);
  }
  if (!(v = str(FPDF_StructElement_GetLang)).empty()) node->set_lang(v);
  int mcid_count = FPDF_StructElement_GetMarkedContentIdCount(elem);
  for (int m = 0; m < mcid_count; ++m) {
    int mcid = FPDF_StructElement_GetMarkedContentIdAtIndex(elem, m);
    if (mcid < 0) continue;
    walk->mcids.insert(mcid);
    auto* ref = node->add_content();
    ref->set_page_index(page_index);
    ref->set_mcid(static_cast<uint32_t>(mcid));
  }
  int children = FPDF_StructElement_CountChildren(elem);
  for (int c = 0; c < children; ++c) {
    // A child that is marked content or an object reference has no element
    // handle; that is not a loss.
    FPDF_STRUCTELEMENT child = FPDF_StructElement_GetChildAtIndex(elem, c);
    if (child == nullptr) continue;
    if (depth >= kMaxNestingDepth) {
      ++walk->cut;
      continue;
    }
    FillStructElement(child, page_index, node->add_children(), depth + 1, walk);
  }
}

}  // namespace

DocFacts GatherDocFacts(FPDF_DOCUMENT doc) {
  DocFacts facts;
  facts.tagged = FPDFCatalog_IsTagged(doc) != 0;
  facts.encrypted = FPDF_GetSecurityHandlerRevision(doc) >= 0;
  facts.has_outline = FPDFBookmark_GetFirstChild(doc, nullptr) != nullptr;
  facts.signature_count = FPDF_GetSignatureCount(doc);
  facts.javascript_count = FPDFDoc_GetJavaScriptActionCount(doc);
  facts.attachment_count = FPDFDoc_GetAttachmentCount(doc);
  facts.has_form = FPDF_GetFormType(doc) != FORMTYPE_NONE;
  return facts;
}

bool WantFamily(const pdfv1::ParseRequest& request, pdfv1::PdfFamily family) {
  if (request.families().empty()) return true;
  return std::find(request.families().begin(), request.families().end(),
                   family) != request.families().end();
}

std::optional<uint32_t> InternCharFont(
    FPDF_TEXTPAGE text_page, int index, FPDF_PAGEOBJECT text_object,
    bool want_program, FontInterner* fonts, pdfv1::FontTableChunk* new_fonts,
    std::vector<pdfv1::EmbeddedFont>* embedded_fonts) {
  if (FPDF_FONT font =
          text_object != nullptr ? FPDFTextObj_GetFont(text_object) : nullptr) {
    const std::string name = BaseFontName(font);
    if (name.empty()) return std::nullopt;
    return InternFont(font, name, want_program, fonts, new_fonts,
                      embedded_fonts);
  }
  // No text object behind the character: the text page still knows the
  // font's name and flags, enough for a table entry under the same key.
  int flags = 0;
  const std::string name =
      ByteField([text_page, index, &flags](void* buf, unsigned long len) {
        return FPDFText_GetFontInfo(text_page, index, buf, len, &flags);
      });
  if (name.empty()) return std::nullopt;
  flags &= kDescriptorFlagBits;
  bool is_new = false;
  const uint32_t id = fonts->Intern(name, flags, &is_new);
  if (is_new) {
    auto* ref = new_fonts->add_fonts();
    ref->set_font_id(id);
    ref->set_base_name(ValidUtf8(name));
    ref->set_descriptor_flags(static_cast<uint32_t>(flags));
  }
  return id;
}

bool EmitDocLevelFamilies(
    FPDF_DOCUMENT doc, const pdfv1::ParseRequest& request, const DocFacts& facts,
    const CropOrigins& origins,
    const std::function<bool(const pdfv1::ParseResponse&)>& emit,
    std::vector<pdfv1::ParseWarning>* warnings) {
  if (WantFamily(request, pdfv1::PDF_FAMILY_DOC_METADATA)) {
    pdfv1::ParseResponse msg;
    FillDocMeta(doc, facts, msg.mutable_doc_meta());
    if (!emit(msg)) return false;
  }
  if (facts.encrypted && WantFamily(request, pdfv1::PDF_FAMILY_ENCRYPTION_INFO)) {
    pdfv1::ParseResponse msg;
    FillEncryption(doc, msg.mutable_encryption());
    if (!emit(msg)) return false;
  }
  if (facts.has_outline && WantFamily(request, pdfv1::PDF_FAMILY_OUTLINE)) {
    pdfv1::ParseResponse msg;
    auto* chunk = msg.mutable_outline();
    SeenBookmarks seen;
    uint64_t unresolved = 0;
    uint64_t cut = 0;
    for (FPDF_BOOKMARK bookmark : UnseenChildren(doc, nullptr, &seen)) {
      FillOutline(doc, bookmark, chunk->add_roots(), 0, &seen, &unresolved,
                  &cut);
    }
    if (cut > 0) {
      Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_OUTLINE,
           std::to_string(cut) + " outline item(s) lie below level " +
               std::to_string(kMaxNestingDepth + 1) +
               ", the deepest this service follows; they and every item "
               "under them are left out");
    }
    if (unresolved > 0) {
      Warn(warnings, std::nullopt, pdfv1::PDF_FAMILY_OUTLINE,
           std::to_string(unresolved) +
               " outline item(s) point at a page the document does not hold; "
               "each keeps its title and has no destination");
    }
    ShiftToCropSpace(origins, chunk);
    if (!emit(msg)) return false;
  }
  if (facts.attachment_count > 0 &&
      WantFamily(request, pdfv1::PDF_FAMILY_ATTACHMENTS)) {
    if (!EmitAttachments(doc, request.options().include_attachment_data(), emit,
                         warnings)) {
      return false;
    }
  }
  if (facts.signature_count > 0 &&
      WantFamily(request, pdfv1::PDF_FAMILY_SIGNATURES)) {
    pdfv1::ParseResponse msg;
    FillSignatures(doc, msg.mutable_signatures());
    if (!emit(msg)) return false;
  }
  if (facts.javascript_count > 0 &&
      WantFamily(request, pdfv1::PDF_FAMILY_JAVASCRIPT)) {
    pdfv1::ParseResponse msg;
    FillJavaScript(doc, msg.mutable_javascript());
    if (!emit(msg)) return false;
  }
  return true;
}

void ExtractPageTier12(FPDF_DOCUMENT doc, FPDF_PAGE page,
                       FPDF_FORMHANDLE form_handle,
                       const pdfv1::ParseRequest& request, FontInterner* fonts,
                       pdfv1::PageChunk* chunk, pdfv1::FontTableChunk* new_fonts,
                       std::vector<pdfv1::EmbeddedFont>* embedded_fonts,
                       std::vector<pdfv1::ParseWarning>* warnings) {
  const bool want_images = WantFamily(request, pdfv1::PDF_FAMILY_PLACED_IMAGES);
  const bool want_shapes = WantFamily(request, pdfv1::PDF_FAMILY_VECTOR_SHAPES);
  const bool want_programs =
      WantFamily(request, pdfv1::PDF_FAMILY_EMBEDDED_FONTS);
  const bool want_fonts =
      WantFamily(request, pdfv1::PDF_FAMILY_FONTS) || want_programs;
  // Text cells come from the same page objects, so a form PDFium did not
  // read costs them too: the walk runs for them as well, only to count.
  const bool want_text = WantFamily(request, pdfv1::PDF_FAMILY_TEXT_CELLS);
  if (want_images || want_shapes || want_fonts || want_text) {
    uint64_t image_bytes = 0;
    uint64_t forms_too_deep = 0;
    uint64_t forms_without_matrix = 0;
    const ObjectWalk walk{page,
                          want_images,
                          want_shapes,
                          want_fonts,
                          want_programs,
                          request.options().include_image_data(),
                          fonts,
                          chunk,
                          new_fonts,
                          embedded_fonts,
                          warnings,
                          &image_bytes,
                          &forms_too_deep,
                          &forms_without_matrix};
    WalkObjects(walk, nullptr, kIdentity, 0);
    if (forms_too_deep > 0 || forms_without_matrix > 0) {
      std::string message;
      if (forms_too_deep > 0) {
        message = std::to_string(forms_too_deep) +
                  " form XObject(s) are nested more than " +
                  std::to_string(kPdfiumFormLevels) +
                  " forms deep, where pdfium reads no content";
      }
      if (forms_without_matrix > 0) {
        if (!message.empty()) message += "; ";
        message += std::to_string(forms_without_matrix) +
                   " form XObject(s) have a matrix pdfium could not read";
      }
      message += ": whatever they draw is missing from this family";
      // One warning for each family the forms could have fed.
      const std::pair<bool, pdfv1::PdfFamily> fed[] = {
          {want_text, pdfv1::PDF_FAMILY_TEXT_CELLS},
          {want_images, pdfv1::PDF_FAMILY_PLACED_IMAGES},
          {want_shapes, pdfv1::PDF_FAMILY_VECTOR_SHAPES},
          {WantFamily(request, pdfv1::PDF_FAMILY_FONTS),
           pdfv1::PDF_FAMILY_FONTS},
      };
      for (const auto& [wanted, family] : fed) {
        if (wanted) Warn(warnings, chunk->page_index(), family, message);
      }
    }
  }
  if (WantFamily(request, pdfv1::PDF_FAMILY_HYPERLINKS)) {
    FillHyperlinks(doc, page, chunk, warnings);
  }
  if (WantFamily(request, pdfv1::PDF_FAMILY_ANNOTATIONS)) {
    FillAnnotations(page, chunk, warnings);
  }
  if (form_handle != nullptr &&
      WantFamily(request, pdfv1::PDF_FAMILY_FORM_FIELDS)) {
    FillFormFields(form_handle, page, chunk);
  }
  if (WantFamily(request, pdfv1::PDF_FAMILY_THUMBNAILS)) {
    FillThumbnail(page, chunk, warnings);
  }
}

void AppendStructTree(FPDF_PAGE page, uint32_t page_index,
                      pdfv1::StructTreeChunk* chunk, uint64_t* node_count,
                      std::vector<pdfv1::ParseWarning>* warnings) {
  StructWalk walk;
  walk.count = node_count;
  FPDF_STRUCTTREE tree = FPDF_StructTree_GetForPage(page);
  if (tree != nullptr) {
    int children = FPDF_StructTree_CountChildren(tree);
    for (int c = 0; c < children; ++c) {
      FPDF_STRUCTELEMENT elem = FPDF_StructTree_GetChildAtIndex(tree, c);
      if (elem == nullptr) continue;
      FillStructElement(elem, page_index, chunk->add_roots(), 0, &walk);
    }
    FPDF_StructTree_Close(tree);
  }
  if (walk.cut > 0) {
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_STRUCT_TREE,
         std::to_string(walk.cut) + " structure element(s) lie below level " +
             std::to_string(kMaxNestingDepth + 1) +
             ", the deepest this service follows; they and every element "
             "under them are left out");
  }
  // PDFium drops what it does not attach without a word, so the page's own
  // marked content is the check: every run the page draws under an MCID
  // belongs to some element, and one no returned node owns is structure
  // that did not arrive. Only the page's own objects are read: the ids
  // inside a form XObject count from that form's own parent tree entry.
  std::set<int> orphans;
  const int objects = FPDFPage_CountObjects(page);
  for (int i = 0; i < objects; ++i) {
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
    if (obj == nullptr) continue;
    const int mcid = FPDFPageObj_GetMarkedContentID(obj);
    if (mcid >= 0 && walk.mcids.count(mcid) == 0) orphans.insert(mcid);
  }
  if (!orphans.empty()) {
    std::string ids;
    size_t listed = 0;
    for (int mcid : orphans) {
      if (listed == 8) {
        ids += ", ...";
        break;
      }
      if (listed++ > 0) ids += ", ";
      ids += std::to_string(mcid);
    }
    Warn(warnings, page_index, pdfv1::PDF_FAMILY_STRUCT_TREE,
         std::to_string(orphans.size()) +
             " marked-content run(s) of the page (MCID " + ids +
             ") are under no structure element pdfium returned, so their "
             "structure is missing; pdfium leaves out an element nested "
             "more than " + std::to_string(kPdfiumStructLevels) +
             " levels below the tree's root, and a damaged parent tree does "
             "the same");
  }
}

}  // namespace tier12
}  // namespace grpc_pdfium
