"""Variable font sliders: the sample is as wide as fontTools and FreeType say, nothing is installed, and a saved copy keeps every axis.
Usage: python test-font-axes.py <private Pluto.exe> <new output folder>"""
from io import BytesIO
import os
from pathlib import Path
import re
import winreg

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTFont
from fontTools.varLib.instancer import instantiateVariableFont
from PIL import ImageFont

from text_checks import root, save, session

TEXT = "HHOH"


def made():
    """Weight, a fine axis of its own (0 to 1), a hidden axis and a fixed one; widths follow the axes"""
    def box(width, height=700):
        pen = TTGlyphPen(None); pen.moveTo((50, 0)); pen.lineTo((50, height)); pen.lineTo((width - 50, height)); pen.lineTo((width - 50, 0)); pen.closePath(); return pen.glyph()
    order = [".notdef", "space", "H", "O"]; widths = dict(zip(order, (500, 300, 600, 640)))
    fb = FontBuilder(1000, isTTF=True); fb.setupGlyphOrder(order); fb.setupCharacterMap({32: "space", 72: "H", 79: "O"}); fb.setupGlyf({g: box(widths[g]) for g in order})
    fb.setupHorizontalMetrics({g: (w, 50) for g, w in widths.items()}); fb.setupHorizontalHeader(ascent=800, descent=-200); fb.setupNameTable({"familyName": "Pluto Axes", "styleName": "Regular"}); fb.setupOS2(sTypoAscender=800, usWinAscent=900, usWinDescent=200); fb.setupPost()
    fb.setupFvar([("wght", 100, 400, 900, "Weight"), ("GRAD", 0, 0, 1, "Grade"), ("HIDE", 0, 0, 100, "Secret"), ("FIXD", 5, 5, 5, "Fixed")],
                 [{"location": {"wght": 400, "GRAD": 0, "HIDE": 0, "FIXD": 5}, "stylename": "Regular"}, {"location": {"wght": 900, "GRAD": 0.5, "HIDE": 0, "FIXD": 5}, "stylename": "Heavy"}])
    from fontTools.ttLib.tables.TupleVariation import TupleVariation
    grow = lambda dx: [(0, 0), (0, 0), (dx, 0), (dx, 0), (0, 0), (dx, 0), (0, 0), (0, 0)]
    fb.setupGvar({g: [TupleVariation({"wght": (0, 1, 1)}, grow(200)), TupleVariation({"wght": (-1, -1, 0)}, grow(-100)), TupleVariation({"GRAD": (0, 1, 1)}, grow(60))] for g in ("H", "O")})
    fb.font["fvar"].axes[2].flags = 1; out = BytesIO(); fb.save(out); return out.getvalue()


def width(data, at, text):
    """Two independent answers: advances of an instance fontTools makes, and FreeType's own variation (whole numbers only: Pillow cuts the rest off)"""
    font = instantiateVariableFont(TTFont(BytesIO(data)), at); cmap = font.getBestCmap(); units = font["head"].unitsPerEm
    face = ImageFont.truetype(BytesIO(data), 1000, layout_engine=ImageFont.Layout.BASIC); face.set_variation_by_axes([at[a.axisTag] for a in TTFont(BytesIO(data))["fvar"].axes])
    a = sum(font["hmtx"][cmap[ord(c)]][0] for c in text) * 100 / units; return a, face.getlength(text) / 10 if all(v == int(v) for v in at.values()) else a


def fonts():
    found = set()
    for hive in (winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CURRENT_USER):
        try:
            with winreg.OpenKey(hive, r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts") as key: found |= {winreg.EnumValue(key, i)[:2] for i in range(winreg.QueryInfoKey(key)[1])}
        except FileNotFoundError: pass
    return found


state = lambda log: re.findall(r"^\[[^\]]*\]\s+(.*styles \d+ width [\d.]+ lines \d+)$", log, re.M)
shown = lambda line: float(re.search(r"width ([\d.]+)", line)[1])
before, data = fonts(), made()
log = session("made", data, [f"set:Sample text={TEXT}", "waitjob", "x:axes", "set:Style=Heavy", "x:axes", "set:Weight=100", "x:axes", "set:Grade=0.25", "x:axes", "set:Compare with the default=1", "wait:200", "snap:axes.png", "x:axes",
    "press:Reset axes", "x:axes", "expect:dirty=0", "set:Weight=800", "expect:dirty=0", *save("made", "copy.ttf"), *save("made", "copy.woff")], "ttf")
lines = state(log); assert len(lines) == 6, log
for line, (weight, grade) in zip(lines, ((400, 0), (900, .5), (100, .5), (100, .25), (100, .25), (400, 0))):
    a, b = width(data, {"wght": weight, "GRAD": grade, "HIDE": 0, "FIXD": 5}, TEXT); assert abs(shown(line) - a) < .6 and abs(a - b) < .6, (line, a, b)
assert "Secret (hidden) 0..100=0" in lines[0] and lines[3].endswith("lines 3") and lines[4].endswith("lines 4") and shown(lines[1]) > shown(lines[0]) > shown(lines[2]), lines
for name in ("copy.ttf", "copy.woff"):
    old, new = TTFont(BytesIO(data)), TTFont(root / "made" / name); assert old.getTableData("fvar") == new.getTableData("fvar") and old.getTableData("gvar") == new.getTableData("gvar") and old.getTableData("glyf") == new.getTableData("glyf"), name
# Windows' own variable font, when it is there: read only, compared at three settings
real = Path(os.environ["WINDIR"], "Fonts", "bahnschrift.ttf")
if real.exists():
    data = real.read_bytes(); log = session("bahnschrift", data, ["set:Sample text=Hamburg 0123", "waitjob", "x:axes", "set:Weight=700", "x:axes", "set:Width=75", "x:axes", "snap:real.png"], "ttf"); lines = state(log)
    for line, at in zip(lines, ({"wght": 400, "wdth": 100}, {"wght": 700, "wdth": 100}, {"wght": 700, "wdth": 75}), strict=True):
        a, b = width(data, at, "Hamburg 0123"); assert abs(shown(line) - a) < max(1.5, a * .01), (line, a, b)
# a font without axes, and one whose axis table is cut short
plain = instantiateVariableFont(TTFont(BytesIO(made())), {"wght": 400, "GRAD": 0, "HIDE": 0, "FIXD": 5}); out = BytesIO(); plain.save(out); log = session("plain", out.getvalue(), ["x:axes"], "ttf"); assert "styles 0" in log
broken = TTFont(BytesIO(made())); raw = broken.getTableData("fvar"); from fontTools.ttLib.tables.DefaultTable import DefaultTable; cut = DefaultTable("fvar"); cut.data = raw[:30]; broken["fvar"] = cut; out = BytesIO(); broken.save(out); session("broken", out.getvalue(), ["x:axes"], "ttf")
assert fonts() == before, "a font was installed"
print("PASS axis values, styles, hidden axes, comparison, saved copies, no installed fonts")
