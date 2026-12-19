#!/usr/bin/env python3
"""Regenerates subset-fonts.pdf (needs fonttools): one Letter page in two
embedded TrueType subsets whose .notdef is a drawn box 600 thousandths
high, as most subsets in real files have. /F1 holds a, b and c and no
capital. /F2 also holds I, 700 high, but not H. pdfium draws the .notdef
box for a letter neither font has, so asking either for its H answers 600.
The page draws "abc" in /F1 at y 700 and "Iab" in /F2 at y 600, each with
its baseline there at size 20. /F3 is /F1's program set in vertical
writing (Identity-V); "cab" runs down the page from y 500, and "ba" in
/F1 follows at y 100. Then "c" alone in /F3, a column of one character.
/F4 holds a, b and c and every printable ASCII character that is no letter
or digit, but no capital: "Ha" at y 60 draws its H as the .notdef box. /F5
is a Type 3 font whose glyphs are drawn upside down in glyph space, as some
producers write them, and shown through a flipped text matrix, so that "ab"
stands upright on the page at y 30. /F6 holds every printable ASCII character
but H, its capitals 700 high: "Ha" at y 200 draws its H as the .notdef box.
/F7 is /F6's program addressed by glyph (Identity-H): "Ta" at y 170. /F8 is
/F6's with every capital but E, F, L and T left empty, as a subsetter that
keeps the character map leaves them: "Ta" at y 140. /F9 is /F7 with a
character map that calls the a an H: "TH" at y 110, in capitals of two heights.
"""

from io import BytesIO
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

WIDTH = 500


def box(height: int, right: int = 450):
    pen = TTGlyphPen(None)
    pen.moveTo((50, 0))
    pen.lineTo((50, height))
    pen.lineTo((right, height))
    pen.lineTo((right, 0))
    pen.closePath()
    return pen.glyph()


def program(letters: str, emptied: str = "") -> bytes:
    heights = {"I": 700, "a": 450, "b": 480, "c": 440}
    names = {c: c if c.isalpha() else f"uni{ord(c):04X}" for c in letters}
    order = [".notdef", *names.values()]
    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap({ord(c): name for c, name in names.items()})
    # Every symbol has a height of its own, none of them the .notdef's.
    glyphs = {name: box(heights.get(c, 100 + ord(c))) for c, name in names.items()}
    # The capitals share a height, and no two are drawn alike.
    glyphs |= {name: box(700, 300 + ord(c)) for c, name in names.items() if c.isupper() and c != "I"}
    glyphs |= {names[c]: TTGlyphPen(None).glyph() for c in emptied}
    fb.setupGlyf({".notdef": box(600), **glyphs})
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
symbols = program("abc" + "".join(c for c in map(chr, range(33, 127)) if not c.isalnum()))
but_h = "".join(c for c in map(chr, range(33, 127)) if c != "H")
no_h = program(but_h)
emptied = program(but_h, "ABCDGIJKMNOPQRSUVWXYZ")
gids = {c: but_h.index(c) + 1 for c in "Ta"}  # .notdef is glyph 0
content = (b"BT /F1 20 Tf 72 700 Td (abc) Tj ET\n"
           b"BT /F2 20 Tf 72 600 Td (Iab) Tj ET\n"
           b"BT /F3 20 Tf 300 500 Td <000300010002> Tj ET\n"
           b"BT /F1 20 Tf 72 100 Td (ba) Tj ET\n"
           b"BT /F3 20 Tf 400 500 Td <0003> Tj ET\n"
           b"BT /F4 20 Tf 72 60 Td (Ha) Tj ET\n"
           b"BT /F5 1 Tf 20 0 0 -20 72 30 Tm (ab) Tj ET\n"
           b"BT /F6 20 Tf 72 200 Td (Ha) Tj ET\n"
           b"BT /F7 20 Tf 72 170 Td <%04X%04X> Tj ET\n"
           b"BT /F8 20 Tf 72 140 Td (Ta) Tj ET\n"
           b"BT /F9 20 Tf 72 110 Td <%04X%04X> Tj ET" % (gids["T"], gids["a"], gids["T"], gids["a"]))
to_unicode = (b"/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /Subset def"
              b" /CMapType 2 def 1 begincodespacerange <0000> <FFFF> endcodespacerange"
              b" 3 beginbfchar <0001> <0061> <0002> <0062> <0003> <0063> endbfchar"
              b" endcmap end end")
to_unicode_h = (b"/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /Subset def"
                b" /CMapType 2 def 1 begincodespacerange <0000> <FFFF> endcodespacerange"
                b" 2 beginbfchar <%04X> <0054> <%04X> <0061> endbfchar"
                b" endcmap end end" % (gids["T"], gids["a"]))
objects = [
    b"<< /Type /Catalog /Pages 2 0 R >>",
    b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792]"
    b" /Resources << /Font << /F1 5 0 R /F2 6 0 R /F3 7 0 R /F4 14 0 R /F5 17 0 R /F6 19 0 R /F7 22 0 R /F8 25 0 R /F9 28 0 R >> >> /Contents 4 0 R >>",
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
    simple_font(b"MNOPQR+Subset", 15),
    descriptor(b"MNOPQR+Subset", 16),
    stream(symbols, b"/Length1 " + str(len(symbols)).encode() + b" "),
    b"<< /Type /Font /Subtype /Type3 /FontBBox [0 -900 500 200] /FontMatrix [0.001 0 0 0.001 0 0]"
    b" /FirstChar 97 /LastChar 98 /Widths [500 500] /Resources << >>"
    b" /Encoding << /Type /Encoding /Differences [97 /a /b] >> /CharProcs << /a 18 0 R /b 18 0 R >> >>",
    stream(b"500 0 50 -450 450 0 d1 50 -450 400 450 re f"),
    simple_font(b"STUVWX+Subset", 20),
    descriptor(b"STUVWX+Subset", 21),
    stream(no_h, b"/Length1 " + str(len(no_h)).encode() + b" "),
    b"<< /Type /Font /Subtype /Type0 /BaseFont /STUVWX+Subset /Encoding /Identity-H"
    b" /DescendantFonts [23 0 R] /ToUnicode 24 0 R >>",
    b"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /STUVWX+Subset"
    b" /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>"
    b" /CIDToGIDMap /Identity /DW 500 /FontDescriptor 20 0 R >>",
    stream(to_unicode_h),
    simple_font(b"YZABCD+Subset", 26),
    descriptor(b"YZABCD+Subset", 27),
    stream(emptied, b"/Length1 " + str(len(emptied)).encode() + b" "),
    b"<< /Type /Font /Subtype /Type0 /BaseFont /STUVWX+Subset /Encoding /Identity-H"
    b" /DescendantFonts [23 0 R] /ToUnicode 29 0 R >>",
    stream(to_unicode_h.replace(b"<0061>", b"<0048>")),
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
