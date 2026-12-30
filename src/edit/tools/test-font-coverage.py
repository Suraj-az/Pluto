"""Use an isolated executable and a new evidence directory, optionally set PLUTO_TEST_OTF."""
import os
import re
from pathlib import Path
from struct import unpack_from
from text_checks import root, session, save


def table(data, name):
    for i in range(unpack_from(">H", data, 4)[0]):
        tag, crc, start, size = unpack_from(">4sIII", data, 12 + i * 16)
        if tag == name:
            return data[start:start + size]
    raise ValueError(name)


def lookup(data):
    # Independent format 4/12 check of the selected file, without DirectWrite or installed fallbacks.
    cmap = table(data, b"cmap")
    u16 = lambda n: unpack_from(">H", cmap, n)[0]
    u32 = lambda n: unpack_from(">I", cmap, n)[0]
    tables = {}
    for i in range(u16(2)):
        platform, encoding, offset = unpack_from(">HHI", cmap, 4 + 8*i)
        if platform == 0 or (platform == 3 and encoding in (1, 10)):
            tables[u16(offset)] = offset
    assert 4 in tables or 12 in tables

    def contains(cp):
        if 12 in tables:
            off = tables[12]
            for i in range(u32(off + 12)):
                lo, hi, start = unpack_from(">III", cmap, off + 16 + 12*i)
                if lo <= cp <= hi:
                    return start + cp - lo != 0
            return False
        off = tables[4]
        count = u16(off + 6) // 2
        for i in range(count):
            end = u16(off + 14 + i * 2)
            base = off + 16 + (i + count)*2
            begin = u16(base)
            if begin <= cp <= end:
                delta = u16(base + 2*count)
                addr = base + 4*count
                step = u16(addr)
                if not step:
                    return (cp + delta) % 65536 != 0
                glyph = u16(addr + step + (cp - begin)*2)
                return glyph != 0 and (glyph + delta) % 65536 != 0
        return False
    return contains


def run(ext, contents, sfnt):
    mixed = "Pluto e\u0301 नमस्ते العربية 😀 🌎"
    steps = ["set:Sample text=Pluto", "waitjob", "x:coverage", "expect:dirty=0",
             "set:Sample text=" + mixed, "waitjob", "x:coverage", "snap:sample.png", "expect:dirty=0",
             "set:Sample text=A\u200d🌎\ufe0f", "waitjob", "x:coverage",
             "press:Languages", "waitjob", "press:Symbols", "waitjob", "theme:light", "testsize:780,530",
             "snap:compact.png", "press:Reset", "waitjob", "expect:dirty=0", "x:info",
             "press:Show all font name fields", "describe:all", "walk", "expect:dirty=0",
             "x:Designer=Test designer", "press:Show fewer name fields", "expect:dirty=1",
             "undo", "expect:dirty=0", "x:Family=Pluto Metadata Test", "expect:dirty=1",
             "set:Sample text=Temporary brand phrase",
             "waitjob", "undo", "expect:dirty=0", "x:info"]
    if ext == "ttf":
        steps += save(ext, "converted.woff")
    if ext != "woff":
        steps += save(ext, "copy." + ext)
    log = session(ext, contents, steps, ext)
    rows = re.findall(r"coverage ready=1 total=(\d+) missing=(\d+) fallback=(\d+) unresolved=(\d+)", log)
    assert len(rows) == 3, log[-2600:]
    coverage = lookup(sfnt)
    for row, text in zip(rows, ["Pluto", mixed, "A🌎"]):
        expected = sum(not coverage(ord(ch)) for ch in text)
        assert int(row[0]) == len(text) and int(row[1]) == expected, (row, text, expected)
        if expected == 0:
            assert row[2:] == ("0", "0"), row
    if ext == "ttf":
        assert rows[1][2] == "1", rows
    if ext != "woff":
        copy = (root/ext/("copy."+ext)).read_bytes()
        assert table(copy, b"name") == table(sfnt, b"name")
        assert table(copy, b"cmap") == table(sfnt, b"cmap")
        assert "Temporary brand phrase".encode("utf-16-be") not in copy
    print(ext, rows)


fonts = Path(os.environ["SystemRoot"])/"Fonts"
arial = (fonts/"arial.ttf").read_bytes()
run("ttf", arial, arial)
run("woff", (root/"ttf"/"converted.woff").read_bytes(), arial)
otf = os.environ.get("PLUTO_TEST_OTF")
if not otf:
    otf = next((p for p in sorted(fonts.glob("*.otf")) if p.read_bytes()[:4] == b"OTTO"), None)
if not otf:   # no CFF font on this PC: a small made one with plain boxes for ASCII
    from fontTools.fontBuilder import FontBuilder
    from fontTools.pens.t2CharStringPen import T2CharStringPen
    names = [".notdef", "space"] + [f"g{i:02x}" for i in range(33, 127)]
    def box(name):
        pen = T2CharStringPen(600, None)
        if name != "space":
            pen.moveTo((50, 0)); pen.lineTo((50, 700)); pen.lineTo((500, 700)); pen.lineTo((500, 0)); pen.closePath()
        return pen.getCharString()
    fb = FontBuilder(1000, isTTF=False); fb.setupGlyphOrder(names); fb.setupCharacterMap({32: "space"} | {i: f"g{i:02x}" for i in range(33, 127)})
    fb.setupCFF("PlutoCff", {"FullName": "Pluto Cff"}, {n: box(n) for n in names}, {}); fb.setupHorizontalMetrics({n: (600, 50) for n in names})
    fb.setupHorizontalHeader(ascent=800, descent=-200); fb.setupNameTable({"familyName": "Pluto Cff", "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=800, usWinAscent=900, usWinDescent=200); fb.setupPost()
    otf = root/"made.otf"; fb.save(otf)
data = Path(otf).read_bytes()
run("otf", data, data)
print("PASS TTF, WOFF and OTF sample coverage, scalar counts, fallback, metadata and Undo")
