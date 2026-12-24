"""CAD drawings (DXF) written here from known shapes: colours, layers, blocks, layouts, binary files, texts, damaged and hostile files.
usage: test-cad.py <Pluto.exe> <new work folder>"""
import argparse, concurrent.futures, os, random, re, struct, subprocess, sys, threading, time
from pathlib import Path
from PIL import Image

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:900] for m in more]), flush=True)
        if not ok: failed.append(name)
env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "PLUTO_TEST_SCALE": "1"}

class Shown:
    """what the preview said about a file"""
    def __init__(self, path, script="", tag=""):
        png = path.with_name(path.name + tag + ".png"); steps = "wait:150;" + (script + ";" if script else "") + "move:1,1;wait:120;action:info.toggle;info"
        try: r = subprocess.run([str(exe), "--snap", str(path), str(png), "--script", steps], capture_output=True, timeout=50, env=env); self.out = r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace"); self.code = r.returncode
        except subprocess.TimeoutExpired: self.out = "timeout"; self.code = -1
        m = re.search(r"previewer=(\S+)", self.out); self.by = m and m[1]; self.rows = {}
        for k, v in re.findall(r"^\s*info   (.+?) = (.*?)(?:  \(mono\).*)?$", self.out, re.M): self.rows.setdefault(k, []).append(v.strip())
    def row(self, k): return self.rows.get(k, [None])[0]
def save(name, data): p = work / name; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data); return p
def thumb(p, px=256):
    o = p.with_name(p.name + ".thumb.png"); o.unlink(missing_ok=True)
    try: subprocess.run([str(exe), "--thumb", str(p), str(o), "--px", str(px)], capture_output=True, timeout=50, env=env)
    except subprocess.TimeoutExpired: return "timeout"
    return Image.open(o).convert("RGB") if o.exists() else None

# ---- writing drawings: a list of (group, value)
def layer(n, color=7, flags=0): return [(0, "LAYER"), (2, n), (70, flags), (62, color), (6, "CONTINUOUS")]
def line(x0, y0, x1, y1, on="0", **k): return [(0, "LINE"), (8, on), *more(k), (10, x0), (20, y0), (30, k.get("z", 0.)), (11, x1), (21, y1), (31, k.get("z1", k.get("z", 0.)))]
def more(k): return ([(67, 1)] if k.get("paper") else []) + ([(62, k["color"])] if "color" in k else []) + ([(420, k["rgb"])] if "rgb" in k else [])
def solid(x0, y0, x1, y1, on="0", **k): return [(0, "SOLID"), (8, on), *more(k), (10, x0), (20, y0), (11, x1), (21, y0), (12, x0), (22, y1), (13, x1), (23, y1)]
def text(x, y, h, s, on="0"): return [(0, "TEXT"), (8, on), (10, x), (20, y), (40, h), (1, s)]
def insert(name, x, y, on="0", **k): return [(0, "INSERT"), (8, on), *more(k), (2, name), (10, x), (20, y), (41, k.get("sx", 1.)), (42, k.get("sy", 1.)), (50, k.get("turn", 0.))]
def block(name, *parts, at=(0, 0)): return [(0, "BLOCK"), (8, "0"), (2, name), (70, 0), (10, at[0]), (20, at[1]), *sum(parts, []), (0, "ENDBLK")]
def tags(parts, layers=(), blocks=(), units=4, version="AC1015"):
    t = [(0, "SECTION"), (2, "HEADER"), (9, "$ACADVER"), (1, version), (9, "$INSUNITS"), (70, units), (0, "ENDSEC")]
    t += [(0, "SECTION"), (2, "TABLES"), (0, "TABLE"), (2, "LAYER"), (70, len(layers)), *sum(layers, []), (0, "ENDTAB"), (0, "ENDSEC")]
    return t + [(0, "SECTION"), (2, "BLOCKS"), *sum(blocks, []), (0, "ENDSEC"), (0, "SECTION"), (2, "ENTITIES"), *sum(parts, []), (0, "ENDSEC"), (0, "EOF")]
def plain(t, eol="\r\n"): return "".join(f"{g:3d}{eol}{v}{eol}" for g, v in t).encode("utf8")
def binary(t):
    b = b"AutoCAD Binary DXF\r\n\x1a\0"
    for g, v in t:
        b += struct.pack("<H", g)
        b += str(v).encode() + b"\0" if g < 10 else struct.pack("<d", v) if g < 60 else struct.pack("<h", v) if g < 80 else struct.pack("<i", v)
    return b
def dxf(name, parts, layers=(), blocks=(), **k): return save(name, plain(tags(parts, layers, blocks, **k)))
FRAME = [line(0, 0, 200, 0), line(200, 0, 200, 100), line(200, 100, 0, 100), line(0, 100, 0, 0)]   # 200 x 100
def at(t, x, y, w=200., h=100.):   # the colour of a point of the drawing in its thumbnail: 3 % of the longer side is free around it
    e = max(w, h) * .03; k = t.width / (w + 2 * e); return t.getpixel((min(t.width - 1, int((x + e) * k)), min(t.height - 1, int((h - y + e) * k))))
def near(c, want, by=12): return all(abs(p - q) <= by for p, q in zip(c, want))
RED, GREEN, BLUE, WHITE = (255, 0, 0), (0, 200, 0), (0, 0, 255), (255, 255, 255)

def shapes():
    p = dxf("plain.dxf", FRAME + [solid(10, 10, 60, 40, color=1), solid(140, 60, 190, 90, rgb=0x3366CC)]); s = Shown(p); t = thumb(p)
    check("a drawing opens", s.by == "image.cad" and s.row("Drawing size") == "200 × 100 mm" and s.row("Units") == "mm", s.by, s.rows)
    check("colours are where they belong", t and near(at(t, 30, 25), RED) and near(at(t, 165, 75), (0x33, 0x66, 0xCC)) and near(at(t, 100, 50), WHITE), t and [at(t, *q) for q in ((30, 25), (165, 75), (100, 50))])
    check("shape of the picture", t and abs(t.width / t.height - 212 / 112) < .03, t and t.size)
    before = p.read_bytes(); Shown(p, "menu:Dark background;rclick:300,200;wait:300", tag="2"); check("the file stays as it is", p.read_bytes() == before)
    p2 = save("unix.dxf", plain(tags(FRAME + [solid(10, 10, 60, 40, color=1)]), "\n")); check("other line ends", near(at(thumb(p2), 30, 25), RED))
    p3 = save("binary.dxf", binary(tags(FRAME + [solid(10, 10, 60, 40, color=1)]))); s = Shown(p3); t = thumb(p3)
    check("binary DXF", s.by == "image.cad" and "binary" in s.row("Format") and s.row("Drawing size") == "200 × 100 mm" and near(at(t, 30, 25), RED), s.by, s.rows)
    circle = [(0, "CIRCLE"), (8, "0"), (10, 100.), (20, 50.), (40, 50.)]; hatch = [(0, "HATCH"), (8, "0"), (62, 5), (2, "SOLID"), (70, 1), (71, 0), (91, 1), (92, 2), (72, 1), (73, 1), (93, 4), (10, 80.), (20, 30.), (10, 120.), (20, 30.), (10, 120.), (20, 70.), (10, 80.), (20, 70.), (97, 0), (75, 0), (76, 1), (98, 0)]
    p = dxf("hatch.dxf", [circle, hatch]); t = thumb(p); s = Shown(p); check("circle and hatch", s.row("Drawing size") == "100 × 100 mm" and t and near(at(t, 50, 50, 100., 100.), BLUE) and near(at(t, 15, 50, 100., 100.), WHITE), s.rows, t and at(t, 50, 50, 100., 100.))
    far = [line(1e6 + x0, 5e6 + y0, 1e6 + x1, 5e6 + y1) for x0, y0, x1, y1 in ((0, 0, 2, 0), (2, 0, 2, 1), (2, 1, 0, 1), (0, 1, 0, 0))] + [solid(1e6 + .1, 5e6 + .1, 1e6 + .6, 5e6 + .4, color=1)]
    p = dxf("far.dxf", far); s = Shown(p); check("far from the origin", s.row("Lower left corner") == "1000000, 5000000" and near(at(thumb(p), .3, .25, 2., 1.), RED), s.rows)

def layers():
    L = [layer("seen", 1), layer("off", -3), layer("cold", 5, 1)]; parts = FRAME + [solid(10, 10, 60, 40, "seen"), solid(80, 10, 120, 40, "off"), solid(140, 10, 190, 40, "cold")]
    p = dxf("layers.dxf", parts, L); t = thumb(p)
    check("switched off and frozen layers stay away", near(at(t, 30, 25), RED) and near(at(t, 100, 25), WHITE) and near(at(t, 165, 25), WHITE), at(t, 30, 25), at(t, 100, 25), at(t, 165, 25))
    s = Shown(p); check("the panel counts them", s.row("Layers") == "4, 2 hidden" and s.row("off") == "Off" and s.row("cold") == "Frozen", s.rows)
    s = Shown(p, "menu:Show all;rclick:300,200;wait:300", tag="a"); check("show all", s.row("Layers") == "4", s.rows)
    s = Shown(p, "menu:Show all;rclick:300,200;wait:300;menu:seen;rclick:300,200;wait:300", tag="b"); check("one layer off", s.row("Layers") == "4, 1 hidden" and s.row("seen") == "Off", s.rows)
    s = Shown(p, "menu:Hide all;rclick:300,200;wait:300;menu:As saved;rclick:300,200;wait:300", tag="c"); check("as saved again", s.row("Layers") == "4, 2 hidden", s.rows)
    p = dxf("alloff.dxf", [solid(0, 0, 200, 100, "off")], [layer("off", -3)]); s = Shown(p); check("everything switched off is shown", s.by == "image.cad" and s.row("Layers") == "1", s.by, s.rows)

def blocks():
    B = [block("chip", solid(0, 0, 40, 20, color=0)), block("nest", insert("chip", 0, 0, color=0), insert("chip", 100, 50, color=5))]
    p = dxf("blocks.dxf", FRAME + [insert("chip", 10, 10, color=1), insert("nest", 50, 10, color=1)], (), B); t = thumb(p)
    check("blocks take their colour from the insert", near(at(t, 30, 20), RED) and near(at(t, 70, 20), RED) and near(at(t, 170, 70), BLUE), at(t, 30, 20), at(t, 70, 20), at(t, 170, 70))
    p = dxf("turned.dxf", FRAME + [insert("chip", 100, 10, color=1, turn=90., sx=2., sy=2.)], (), B); t = thumb(p); check("turned and scaled", near(at(t, 80, 50), RED) and near(at(t, 120, 20), WHITE), at(t, 80, 50), at(t, 120, 20))
    loop = [block("a", solid(0, 0, 50, 50, color=1), insert("b", 1, 1)), block("b", insert("a", 1, 1))]; t0 = time.monotonic(); s = Shown(dxf("loop.dxf", FRAME + [insert("a", 0, 0)], (), loop)); check("blocks inside themselves", s.by == "image.cad" and time.monotonic() - t0 < 20, s.by, s.out[-300:])
    bomb = [block("b0", line(0, 0, 1, 1))] + [block(f"b{i}", *[insert(f"b{i - 1}", j, 0) for j in range(10)]) for i in range(1, 13)]; t0 = time.monotonic(); s = Shown(dxf("bomb.dxf", FRAME + [insert("b12", 0, 0)], (), bomb))
    check("a trillion parts", s.by and time.monotonic() - t0 < 30, s.by, round(time.monotonic() - t0, 1), s.out[-300:]); check("... says it is shortened", s.by != "image.cad" or s.row("Shortened"), s.rows)

def views():
    p = dxf("paper.dxf", FRAME + [solid(10, 10, 60, 40, color=1)] + [line(0, 0, 420, 297, paper=1), solid(100, 100, 200, 200, color=5, paper=1)]); s = Shown(p); check("layouts are listed", s.row("Layouts") == "1" and s.row("Drawing size") == "200 × 100 mm", s.rows)
    s = Shown(p, "key:N;wait:500", tag="n"); check("N opens the layout", s.row("Sheet") and s.row("Sheet").startswith("420 × 297"), s.rows)
    s = Shown(p, "key:N;wait:500;key:N;wait:500", tag="nn"); check("and goes round", s.row("Drawing size") == "200 × 100 mm", s.rows)
    p = dxf("tall.dxf", [line(0, 0, 100, 0), line(0, 0, 0, 100), line(0, 0, 0, 0, z1=80.)]); s = Shown(p, "menu:From the front;rclick:300,200;wait:500"); check("from the front", s.row("Drawing size") == "100 × 80 mm", s.rows)
    s = Shown(p, "menu:From the right;rclick:300,200;wait:500", tag="r"); check("from the right", s.row("Drawing size") == "100 × 80 mm", s.rows)

def words():
    p = dxf("text.dxf", FRAME + [text(20, 30, 40, "HHH")]); t = thumb(p, 512); dark = [(x, y) for x in range(20, 160, 2) for y in range(32, 68, 4) if at(t, x, y)[0] < 128]; check("text has its height", dark and min(y for _, y in dark) <= 36 and max(y for _, y in dark) >= 60 and at(t, 100, 80)[0] > 240, dark[:3])
    mt = lambda s: [(0, "MTEXT"), (8, "0"), (10, 10.), (20, 90.), (40, 10.), (41, 180.), (71, 1), (1, s)]
    for i, s in enumerate((r"{\H2x;big} \H.5x;small\P\C1;red \S1/2; \pxqc;middle", r"\H", r"\C", r"\f", r"{{{{{{", r"\S^", r"\U+", r"\H1e999x;x", r"\pi1e99,l-1e99;x", "%%", "%%999", "\\", r"\W0;x", r"\T-5;x", r"\Q999;x")):
        r = Shown(dxf(f"mtext{i}.dxf", FRAME + [mt(s)])); check("text codes " + s, r.by == "image.cad" and r.row("Drawing size"), r.by, r.out[-300:])

def damaged():
    whole = plain(tags(FRAME + [solid(10, 10, 60, 40, color=1)] * 40)); s = Shown(save("cut.dxf", whole[:-900])); check("cut DXF", s.by == "image.cad" and s.row("Damaged"), s.by, s.rows)
    b = binary(tags(FRAME + [solid(10, 10, 60, 40, color=1)] * 40)); s = Shown(save("cutb.dxf", b[:-900])); check("cut binary DXF", s.by == "image.cad" and s.row("Damaged"), s.by, s.rows)
    huge = lambda *v: [(0, "LINE"), (8, "0"), *zip((10, 20, 11, 21), v)]
    bad = {"empty.dxf": b"", "words.dxf": b"just some words, no drawing at all\n" * 9, "zero.dxf": bytes(5000), "head.dxf": b[:22], "none.dxf": plain(tags([])),
           "nan.dxf": plain(tags([huge("nan", "inf", "-inf", "1e999")] + FRAME)), "wide.dxf": plain(tags([huge("1e300", "-1e300", "-1e300", "1e300")] + FRAME)), "point.dxf": plain(tags([huge(5, 5, 5, 5)])),
           "circle.dxf": plain(tags(FRAME + [[(0, "CIRCLE"), (8, "0"), (10, 0.), (20, 0.), (40, r)] for r in ("-5", "0", "1e200", "nan")])),
           "poly.dxf": plain(tags(FRAME + [[(0, "LWPOLYLINE"), (8, "0"), (90, 2147483647), (70, 1), (10, 1), (20, 1), (42, "1e99"), (10, 5), (20, 5), (42, "-1e-99"), (10, 9), (20, 1)]])),
           "spline.dxf": plain(tags(FRAME + [[(0, "SPLINE"), (8, "0"), (70, 8), (71, d), (72, 9), (73, 2), *[(40, 0)] * 9, (10, 1), (20, 1), (10, 5), (20, 5)] for d in (-1, 0, 3, 99999)])),
           "ellipse.dxf": plain(tags(FRAME + [[(0, "ELLIPSE"), (8, "0"), (10, 5), (20, 5), (11, m), (21, 0), (40, r), (41, 0), (42, e)] for m, r, e in ((0, 1, 6), (5, 0, 6), (5, 1e9, 1e12), (5, -1, -1e9))])),
           "array.dxf": plain(tags(FRAME + [insert("c", 0, 0) + [(70, 32767), (71, 32767), (44, 1.), (45, 1.)]], (), [block("c", line(0, 0, 1, 1))])),
           "pattern.dxf": plain(tags(FRAME + [[(0, "HATCH"), (8, "0"), (2, "X"), (70, 0), (91, 1), (92, 2), (72, 0), (73, 1), (93, 4), (10, 0), (20, 0), (10, 200), (20, 0), (10, 200), (20, 100), (10, 0), (20, 100), (75, 0), (76, 1), (52, 0), (41, 1), (77, 0), (78, 1), (53, 0), (43, 0), (44, 0), (45, "1e-9"), (46, "1e-9"), (79, 2), (49, "1e-9"), (49, "-1e-9")]])),
           "far.dxf": plain(tags([[(0, "HATCH"), (8, "0"), (2, "X"), (70, 0), (91, 1), (92, 2), (72, 0), (73, 1), (93, 4), (10, 5e13), (20, 0), (10, 5e13 + 1), (20, 0), (10, 5e13 + 1), (20, 1), (10, 5e13), (20, 1), (75, 1), (76, 1), (52, 0), (41, 1), (77, 0), (78, 1), (53, 0), (43, 0), (44, 0), (45, 0), (46, .1), (79, 2), (49, .00155), (49, -.00155)]])),
           "mesh.dxf": plain(tags(FRAME + [[(0, "MESH"), (8, "0"), (92, 3), *[(10, 1), (20, 1), (30, 1)] * 3, (93, 8), (90, 3), (90, -1), (90, 99999), (90, 2), (90, 2147483647), (90, 1), (90, 0), (90, 0)]])),
           "long.dxf": b"  0\r\n" + b"A" * 3000000 + b"\r\n" + whole, "tables.dxf": whole.replace(b"ENDTAB", b"TABLES")}
    rnd = random.Random(245)
    for i in range(24):
        c = bytearray(whole if i % 2 else b)
        for _ in range(60): c[rnd.randrange(30, len(c))] = rnd.randrange(256)
        bad[f"noise{i}.dxf"] = bytes(c)
    def one(kv): t = time.monotonic(); s = Shown(save("bad/" + kv[0], kv[1])); check("harmless: " + kv[0], s.by and s.code >= 0 and time.monotonic() - t < 25, s.by, s.code, round(time.monotonic() - t, 1), s.out[-300:])
    with concurrent.futures.ThreadPoolExecutor(4) as x: list(x.map(one, bad.items()))

with concurrent.futures.ThreadPoolExecutor(6) as pool:
    for job in [pool.submit(g) for g in (shapes, layers, blocks, views, words, damaged)]: job.result()
print(len(failed), "failed", *failed, sep="\n" if failed else " "); sys.exit(bool(failed))
