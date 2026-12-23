"""Packs the preset shapes of DrawingML (ECMA-376, presetShapeDefinitions.xml) for the slide preview.

    python tools/make-shapes.py <presetShapeDefinitions.xml>      writes src/files/fil_shapes_data.cpp

One line per shape: name, guides ("name=formula"), text rectangle, then its paths. Handles and connection points are left out.
"""
import sys, zlib
import xml.etree.ElementTree as ET
from pathlib import Path

tag = lambda e: e.tag.split("}")[-1]
out = []
for shape in ET.parse(sys.argv[1]).getroot():
    guides, rect, paths = [], "", []
    for part in shape:
        if tag(part) in ("avLst", "gdLst"): guides += [f"{g.get('name')}={' '.join(g.get('fmla').split())}" for g in part if tag(g) == "gd"]
        elif tag(part) == "rect": rect = " ".join(part.get(k) for k in "ltrb")
        elif tag(part) == "pathLst":
            for p in part:
                s = [f"{p.get('w', '0')} {p.get('h', '0')} {p.get('fill', 'norm')} {'0' if p.get('stroke') in ('false', '0') else '1'}"]
                for c in p:
                    k = tag(c)
                    if k == "close": s.append("Z")
                    elif k == "arcTo": s.append("A " + " ".join(c.get(a) for a in ("wR", "hR", "stAng", "swAng")))
                    else: s.append({"moveTo": "M", "lnTo": "L", "cubicBezTo": "C", "quadBezTo": "Q"}[k] + " " + " ".join(f"{q.get('x')} {q.get('y')}" for q in c))
                paths.append(",".join(s))
    out.append("|".join([tag(shape), ";".join(guides), rect, *paths]))
text = "\n".join(sorted(set(out))).encode()
c = zlib.compressobj(9, zlib.DEFLATED, -15)
data = c.compress(text) + c.flush()
rows = [",".join(str(b) for b in data[i:i + 40]) for i in range(0, len(data), 40)]
Path(__file__).resolve().parent.parent.joinpath("src/files/fil_shapes_data.cpp").write_text(
    "// Made by tools/make-shapes.py from the preset shape definitions of ECMA-376 (Office Open XML). Don't edit.\n#include \"fil_shape.h\"\n\n"
    f"namespace glimpse::fil::shape {{\nextern const size_t kPresetSize = {len(text)};\nextern const unsigned char kPresets[] = {{\n" + ",\n".join(rows) +
    "};\nextern const size_t kPresetPacked = sizeof kPresets;\n} // namespace glimpse::fil::shape\n", newline="\n")
print(len(out), "shapes,", len(text), "bytes,", len(data), "packed")
