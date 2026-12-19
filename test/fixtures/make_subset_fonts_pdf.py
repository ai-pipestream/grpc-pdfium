#!/usr/bin/env python3
"""Regenerates subset-fonts.pdf (needs fonttools): one Letter page in two
embedded TrueType subsets whose .notdef is a drawn box 600 thousandths
high, as most subsets in real files have. /F1 holds a, b and c and no
capital. /F2 also holds I, 700 high, but not H. pdfium draws the .notdef
box for a letter neither font has, so asking either for its H answers 600.
The page draws "abc" in /F1 at y 700 and "Iab" in /F2 at y 600, each with
its baseline there at size 20. /F3 is /F1's program set in vertical
writing (Identity-V); "cab" runs down the page from y 500, and "ba" in
/F1 follows at y 100.
"""

from io import BytesIO
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

WIDTH = 500


def box(height: int):
    pen = TTGlyphPen(None)
    pen.moveTo((50, 0))
    pen.lineTo((50, height))
    pen.lineTo((450, height))
    pen.lineTo((450, 0))
    pen.closePath()
    return pen.glyph()


def program(letters: str) -> bytes:
    heights = {".notdef": 600, "I": 700, "a": 450, "b": 480, "c": 440}
    order = [".notdef", *letters]
    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap({ord(c): c for c in letters})
    fb.setupGlyf({name: box(heights[name]) for name in order})
    fb.setupHorizontalMetrics({name: (WIDTH, 50) for name in order})
    fb.setupHorizontalHeader(ascent=900, descent=-200)
    fb.setupNameTable({"familyName": "Subset", "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=900, sTypoDescender=-200, usWinAscent=900, usWinDescent=200)
    fb.setupPost()
    fb.updateHead(created=0, modified=0)
    fb.font.recalcTimestamp = False
    out = BytesIO()
    fb.save(out)
    return out.getvalue()


def stream(body: bytes, entries: bytes = b"") -> bytes:
    return b"<< " + entries + b"/Length " + str(len(body)).encode() + b" >>\nstream\n" + body + b"\nendstream"


def simple_font(name: bytes, descriptor: int) -> bytes:
    widths = b" ".join([str(WIDTH).encode()] * 95)
    return (b"<< /Type /Font /Subtype /TrueType /BaseFont /" + name + b" /Encoding /WinAnsiEncoding"
            b" /FirstChar 32 /LastChar 126 /Widths [" + widths + b"] /FontDescriptor " +
            str(descriptor).encode() + b" 0 R >>")


def descriptor(name: bytes, file: int) -> bytes:
    return (b"<< /Type /FontDescriptor /FontName /" + name + b" /Flags 32 /FontBBox [0 -200 500 900]"
            b" /ItalicAngle 0 /Ascent 900 /Descent -200 /StemV 80 /FontFile2 " + str(file).encode() + b" 0 R >>")


small = program("abc")
capital = program("Iab")
content = (b"BT /F1 20 Tf 72 700 Td (abc) Tj ET\n"
           b"BT /F2 20 Tf 72 600 Td (Iab) Tj ET\n"
           b"BT /F3 20 Tf 300 500 Td <000300010002> Tj ET\n"
           b"BT /F1 20 Tf 72 100 Td (ba) Tj ET")
to_unicode = (b"/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /Subset def"
              b" /CMapType 2 def 1 begincodespacerange <0000> <FFFF> endcodespacerange"
              b" 3 beginbfchar <0001> <0061> <0002> <0062> <0003> <0063> endbfchar"
              b" endcmap end end")
objects = [
    b"<< /Type /Catalog /Pages 2 0 R >>",
    b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792]"
    b" /Resources << /Font << /F1 5 0 R /F2 6 0 R /F3 7 0 R >> >> /Contents 4 0 R >>",
    stream(content),
    simple_font(b"ABCDEF+Subset", 8),
    simple_font(b"GHIJKL+Subset", 9),
    b"<< /Type /Font /Subtype /Type0 /BaseFont /ABCDEF+Subset /Encoding /Identity-V"
    b" /DescendantFonts [10 0 R] /ToUnicode 11 0 R >>",
    descriptor(b"ABCDEF+Subset", 12),
    descriptor(b"GHIJKL+Subset", 13),
    b"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /ABCDEF+Subset"
    b" /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>"
    b" /CIDToGIDMap /Identity /DW 500 /FontDescriptor 8 0 R >>",
    stream(to_unicode),
    stream(small, b"/Length1 " + str(len(small)).encode() + b" "),
    stream(capital, b"/Length1 " + str(len(capital)).encode() + b" "),
]
out = bytearray(b"%PDF-1.4\n")
offsets = []
for number, body in enumerate(objects, 1):
    offsets.append(len(out))
    out += str(number).encode() + b" 0 obj\n" + body + b"\nendobj\n"
xref = len(out)
out += b"xref\n0 " + str(len(objects) + 1).encode() + b"\n0000000000 65535 f \n"
for offset in offsets:
    out += f"{offset:010d} 00000 n \n".encode()
out += b"trailer\n<< /Size " + str(len(objects) + 1).encode() + b" /Root 1 0 R >>\nstartxref\n" + str(xref).encode() + b"\n%%EOF\n"
Path(__file__).with_name("subset-fonts.pdf").write_bytes(bytes(out))
print(f"wrote subset-fonts.pdf ({len(out)} bytes)")
