"""FITS, Radiance HDR and PFM pictures made here from known numbers: ranges, stretches, exposure, planes, missing values, damaged and hostile files.
usage: test-range.py <Pluto.exe> <new work folder>"""
import argparse, concurrent.futures, math, os, re, struct, subprocess, sys, threading, time, zlib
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
W, H = 200, 120

class Shown:
    """what the preview said, and the picture itself out of the window (shown at 100 %)"""
    def __init__(self, path, script="", tag=""):
        png = path.with_name(path.name + tag + ".png"); steps = "wait:150;" + (script + ";" if script else "") + "move:1,1;wait:120;action:info.toggle;info"
        try: r = subprocess.run([str(exe), "--snap", str(path), str(png), "--script", steps], capture_output=True, timeout=50, env=env); self.out = r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace")
        except subprocess.TimeoutExpired: self.out = "timeout"
        m = re.search(r"previewer=(\S+)", self.out); self.by = m and m[1]; self.rows = {}
        for k, v in re.findall(r"^\s*info   (.+?) = (.*?)(?:  \(mono\).*)?$", self.out, re.M): self.rows.setdefault(k, []).append(v.strip())
    def row(self, k): return self.rows.get(k, [None])[0]
def save(name, data): p = work / name; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data); return p
def thumb(p, px=256):
    o = p.with_name(p.name + ".thumb.png"); subprocess.run([str(exe), "--thumb", str(p), str(o), "--px", str(px)], capture_output=True, timeout=50, env=env); return Image.open(o).convert("RGBA") if o.exists() else None

def cards(*kv): return b"".join((f"{k:<8}= {v}" if v is not None else k).ljust(80).encode() for k, v in kv)
def block(b, fill=b" "): return b + fill * (-len(b) % 2880)
CODE = {8: "B", 16: "h", 32: "i", 64: "q", -32: "f", -64: "d"}
def hdu(bits, dims, values, *more, ext=None, cut=0):
    head = [("XTENSION", f"'{ext}'") if ext else ("SIMPLE", "T"), ("BITPIX", bits), ("NAXIS", len(dims)), *((f"NAXIS{i + 1}", n) for i, n in enumerate(dims)), *([("PCOUNT", 0), ("GCOUNT", 1)] if ext else []), *more, ("END", None)]
    data = struct.pack(f">{len(values)}{CODE[bits]}", *values); return block(cards(*head)) + block(data[:len(data) - cut] if cut else data, b"\0" if not cut else b"")[:None if not cut else len(data) - cut]
def fits(name, bits, dims, values, *more, **kw): return save(name, hdu(bits, dims, values, *more, **kw))
near = lambda v, want, by=3: v is not None and abs(v - want) <= by
greys = lambda im, at: [im.getpixel((round(x * (im.width - 1)), im.height // 2))[0] for x in at] if im else []

def numbers():
    """the same ramp, 100 to 299 from left to right, in every way FITS can write it"""
    for bits, scale, zero in ((8, 1, 100), (16, 1, 0), (16, .5, 200), (32, 1, 0), (64, 1, 0), (-32, 1, 0), (-64, 1, 0)):
        v = [round((100 + x - zero) / scale) if bits > 0 else 100. + x for _ in range(H) for x in range(W)]
        more = ([("BSCALE", scale)] if scale != 1 else []) + ([("BZERO", zero)] if zero else []); p = fits(f"ramp{bits}-{zero}.fits", bits, (W, H), v, *more); s = Shown(p); t = thumb(p)
        check(f"ramp, {bits} bits, zero {zero}", s.by == "image.range" and s.row("Lowest") == "100" and s.row("Highest") == "299" and s.row("Mean") == "199.5" and s.row("Dimensions") == f"{W} × {H} px", s.by, s.rows)
        g = greys(t, (.02, .25, .5, .75, .98)); check(f"ramp drawn, {bits} bits, zero {zero}", len(g) == 5 and all(near(x, y, 5) for x, y in zip(g, (5, 64, 128, 191, 250))), g)

def values():
    n = [float("nan") if x < 50 else -5. + x / 10 for _ in range(H) for x in range(W)]; p = fits("nan.fits", -32, (W, H), n, ("BUNIT", "'adu     '")); s = Shown(p); t = thumb(p)
    check("no value is no number", s.row("Lowest") == "0 adu" and s.row("Highest") == "14.9 adu" and s.row("Without a value", ) == f"{50 * H} px, drawn see-through", s.rows)
    check("no value is see-through", t and t.getpixel((10, 60))[3] == 0 and t.getpixel((150, 60))[3] == 255, t and [t.getpixel((x, 60)) for x in (10, 150)])
    s = Shown(fits("blank.fits", 16, (W, H), [-32768 if y < 20 else y for y in range(H) for _ in range(W)], ("BLANK", -32768))); check("BLANK", s.row("Lowest") == "20" and s.row("Without a value") == f"{20 * W} px, drawn see-through", s.rows)
    s = Shown(fits("flat.fits", 16, (W, H), [7] * (W * H))); check("one number everywhere", s.by == "image.range" and s.row("Lowest") == s.row("Highest") == "7", s.rows)
    s = Shown(fits("none.fits", -32, (W, H), [float("nan")] * (W * H))); check("no number at all", s.by == "image.range" and s.row("Lowest") is None, s.rows)
    s = Shown(fits("wild.fits", -64, (W, H), [1e300 if x % 2 else -1e300 for x in range(W * H)])); check("numbers beyond a float", s.by == "image.range", s.out[-300:])
    # up is up: FITS begins at the bottom, unless the file says otherwise
    up = [y for y in range(H) for _ in range(W)]
    for n, more, top in (("up", (), 250), ("down", (("ROWORDER", "'TOP-DOWN'"),), 5)):
        t = thumb(fits(n + ".fits", 16, (W, H), up, *more)); check("direction " + n, t and near(t.getpixel((100, 3))[0], top, 9), t and t.getpixel((100, 3)))
    # the number under the pointer, counted as FITS does
    p = fits("point.fits", 32, (W, H), [y * 1000 + x for y in range(1, H + 1) for x in range(1, W + 1)]); before = p.read_bytes()
    s = Shown(p); check("source untouched", p.read_bytes() == before)

def stretches():
    """a dark sky with a few bright stars: nothing to see in plain numbers, and every stretch against the formula"""
    sky = [1000 + (x * 7 + y * 13) % 21 for y in range(H) for x in range(W)]
    for i in range(100): sky[(10 + i) * W + i + 10] = 60000
    p = fits("sky.fits", 16, (W, H), [v - 32768 for v in sky], ("BZERO", 32768)); t = thumb(p); g = t.convert("L").resize((1, 1), Image.BOX).getpixel((0, 0))
    check("a dark sky becomes visible", 40 < g < 110, g)
    s = Shown(p, "menu:Linear, lowest to highest;rclick:100,60;wait:400"); check("stretch from the menu", s.row("Stretch") == "Linear, lowest to highest" and s.row("Black to white") == "1000 to 60000", s.rows)
    s = Shown(p, "menu:Logarithmic;rclick:100,60;wait:400;menu:Inverted;rclick:100,60;wait:400"); check("inverted", s.row("Stretch") == "Logarithmic, inverted" and "White to black" in s.rows, s.rows)
    s = Shown(p, "menu:Logarithmic;rclick:100,60;wait:400;menu:Reset the view;rclick:100,60;wait:400"); check("reset", s.row("Stretch") == "Automatic", s.rows)

def planes():
    v = [k * 100 + x for k in range(5) for _ in range(H) for x in range(W)]; p = fits("cube.fits", 16, (W, H, 5), v, ("CTYPE3", "'FREQ    '"), ("CUNIT3", "'Hz      '"))
    s = Shown(p); check("cube", s.row("Plane") == "1 of 5. The others are not shown" and s.row("Lowest") == "0" and s.row("Axis 3") == "FREQ, Hz", s.rows)
    s = Shown(p, "key:N;wait:300;key:N;wait:300"); check("next plane", s.row("Plane", ).startswith("3 of 5") and s.row("Lowest") == "200", s.rows)
    s = Shown(p, "skey:N;wait:300"); check("previous plane", s.row("Plane").startswith("5 of 5") and s.row("Lowest") == "400", s.rows)
    s = Shown(fits("deep.fits", 8, (W, H, 1, 300), bytes(W * H * 300)), "key:N;wait:300"); check("many planes", s.row("Plane").startswith("2 of 300"), s.rows)
    rgb = [c for c in (3000, 100, 100) for _ in range(W * H)]; rgb[0] = 0; rgb[-1] = 3000; p = fits("rgb.fits", 16, (W, H, 3), rgb); t = thumb(p); s = Shown(p); c = t and t.getpixel((100, 60))
    check("three planes are a colour picture", c and c[0] > 200 and c[1] < 60 and c[2] < 60 and "red, green and blue" in (s.row("Colour") or ""), c, s.rows)
    two = hdu(16, (), []) + hdu(16, (W, H), [5] * (W * H - 1) + [9], ("EXTNAME", "'SCI     '"), ext="IMAGE   ") + block(cards(("XTENSION", "'BINTABLE'"), ("BITPIX", 8), ("NAXIS", 2), ("NAXIS1", 4), ("NAXIS2", 10), ("PCOUNT", 0), ("GCOUNT", 1), ("TFIELDS", 1), ("END", None))) + block(bytes(40), b"\0") + hdu(-32, (30, 20), [1.] * 600, ("EXTNAME", "'ERR     '"), ext="IMAGE   ")
    p = save("parts.fits", two); s = Shown(p); check("several pictures and a table", s.row("Picture") == "SCI (1 of 2)" and s.row("Not shown") == "1 table" and s.row("Highest") == "9", s.rows)
    s = Shown(p, "menu:ERR  (30 × 20);rclick:100,60;wait:400"); check("the other picture", s.row("Picture") == "ERR (2 of 2)" and s.row("Dimensions") == "30 × 20 px", s.rows)

def rgbe(r, g, b):
    m = max(r, g, b)
    if m < 1e-32: return bytes(4)
    f, e = math.frexp(m); k = f * 256 / m; return bytes((int(r * k), int(g * k), int(b * k), e + 128))
def hdr(name, px, w, h, rle=True, head=b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n"):
    out = bytearray(head + f"-Y {h} +X {w}\n".encode())
    for y in range(h):
        row = [rgbe(*px(x, y)) for x in range(w)]
        if not rle: out += b"".join(row); continue
        out += bytes((2, 2, w >> 8, w & 255))
        for k in range(4):
            ch = [q[k] for q in row]; x = 0
            while x < w:
                n = 1
                while x + n < w and n < 127 and ch[x + n] == ch[x]: n += 1
                if n > 2: out += bytes((128 + n, ch[x])); x += n
                else: n = min(2, w - x); out += bytes((n, *ch[x:x + n])); x += n
    return save(name, bytes(out))
srgb = lambda v: 255 * (0 if v <= 0 else 1 if v >= 1 else 12.92 * v if v < .0031308 else 1.055 * v ** (1 / 2.4) - .055)

def light():
    f = lambda x, y: ((x + 1) / W * .5, .25, .5 if y < 60 else .125)
    for rle in (True, False):
        p = hdr(f"light{rle}.hdr", f, W, H, rle); t = thumb(p); c = t and t.getpixel((100, 20)); want = [srgb(v) for v in f(100, 20)]
        check(f"Radiance, run lengths {rle}", c and all(near(x, y, 4) for x, y in zip(c, want)), c, want)
        s = Shown(p); check(f"Radiance rows, run lengths {rle}", s.by == "image.range" and s.row("Highest") == "0.5" and s.row("Shown") == "Exposure as saved, soft highlights", s.rows)
    p = work / "lightTrue.hdr"
    s = Shown(p, "menu:+2 EV;rclick:100,60;wait:400"); check("exposure from the menu", s.row("Shown") == "+2 EV, soft highlights", s.rows)
    s = Shown(p, "menu:Soft highlights;rclick:100,60;wait:400"); check("cut off at white", s.row("Shown") == "Exposure as saved, cut off at white", s.rows)
    p = hdr("dark.hdr", lambda x, y: (.0001 * (x + 1), .01, .01), W, H); s = Shown(p); check("much too dark: made visible, and said so", "EV, chosen by Pluto" in (s.row("Shown") or "") and s.row("Shown")[0] == "+", s.rows)
    p = hdr("bright.hdr", lambda x, y: (900., 4000., 500.), W, H); s = Shown(p); check("much too bright", (s.row("Shown") or "")[0] == "-", s.rows)
    pf = lambda name, mark, order, v: save(name, f"{mark}\n{W} {H}\n{'-' if order == '<' else ''}1.0\n".encode() + struct.pack(f"{order}{len(v)}f", *v))
    for order in "<>":
        p = pf(f"colour{ord(order)}.pfm", "PF", order, [c for y in range(H) for x in range(W) for c in (.5, .25, y / H)]); t = thumb(p); c = t and t.getpixel((100, 5)); want = [srgb(.5), srgb(.25), srgb((H - 6) / H)]
        check("PFM colour " + order, c and near(c[0], want[0], 4) and near(c[1], want[1], 4) and c[2] > 215, c, want)
    s = Shown(pf("grey.pfm", "Pf", "<", [-3. + x for _ in range(H) for x in range(W)])); check("PFM of numbers", s.by == "image.range" and s.row("Lowest") == "-3" and s.row("Stretch") == "Automatic", s.rows)

def exr(name, channels, w=W, h=H, black=False):
    """an EXR without compression, one 32-bit channel per function of x and y; or black, up to 16 rows packed into one block"""
    names = sorted(channels); att = lambda n, t, v: n.encode() + b"\0" + t.encode() + b"\0" + struct.pack("<i", len(v)) + v; box = struct.pack("<4i", 0, 0, w - 1, h - 1)
    head = struct.pack("<ii", 20000630, 2) + att("channels", "chlist", b"".join(n.encode() + b"\0" + struct.pack("<iiii", 2, 0, 1, 1) for n in names) + b"\0") + att("compression", "compression", b"\3" if black else b"\0") + att("dataWindow", "box2i", box) + att("displayWindow", "box2i", box) \
        + att("lineOrder", "lineOrder", b"\0") + att("pixelAspectRatio", "float", struct.pack("<f", 1)) + att("screenWindowCenter", "v2f", bytes(8)) + att("screenWindowWidth", "float", struct.pack("<f", 1)) + b"\0"
    if black: z = zlib.compress(b"\0" + b"\x80" * (4 * w * h * len(names) - 1)); return save(name, head + struct.pack("<Qii", len(head) + 8, 0, len(z)) + z)
    row = 8 + 4 * w * len(names); at = len(head) + 8 * h
    return save(name, head + struct.pack(f"<{h}Q", *(at + y * row for y in range(h))) + b"".join(struct.pack("<ii", y, row - 8) + b"".join(struct.pack(f"<{w}f", *(channels[n](x, y) for x in range(w))) for n in names) for y in range(h)))
def passes():
    c = {"R": lambda x, y: .5, "G": lambda x, y: .25, "B": lambda x, y: 4., "height.V": lambda x, y: -100. + 3 * x, "mask.V": lambda x, y: x / W}; p = exr("passes.exr", c)
    s = Shown(p); check("EXR colours", s.by == "image.exr" and s.row("Highest") == "4", s.by, s.rows)
    t = thumb(p); c = t and t.getpixel((50, 50)); check("EXR colours drawn", c and near(c[0], srgb(.5)) and near(c[1], srgb(.25)) and c[2] == 255, c)
    s = Shown(p, "menu:height;rclick:100,60;wait:400;menu:height.V;rclick:100,60;wait:400"); check("EXR numbers beyond white get a stretch", s.row("Stretch") == "Linear, without the extremes" and s.row("Lowest") == "-100" and s.row("Highest") == "497", s.rows)
    s = Shown(p, "menu:mask;rclick:100,60;wait:400;menu:mask.V;rclick:100,60;wait:400"); check("EXR numbers from 0 to 1 stay", s.row("Stretch") == "No stretch", s.rows)
    s = Shown(p, "menu:mask;rclick:100,60;wait:400;menu:mask.V;rclick:100,60;wait:400;menu:Logarithmic;rclick:100,60;wait:400"); check("EXR stretch from the menu", s.row("Stretch") == "Logarithmic", s.rows)
    s = Shown(p, "menu:+3 EV;rclick:100,60;wait:400;menu:Soft highlights;rclick:100,60;wait:400"); check("EXR exposure and highlights", "+3 EV" in s.row("Showing") and "Highlights" in s.rows, s.rows)
    p = exr("many.exr", [*"RGB", *(f"pass{i:02}.V" for i in range(61))], 8192, 16, True); s = Shown(p); check("EXR of 64 passes, 33 MB in one block", s.by == "image.exr" and s.row("pass60"), s.by, s.rows)
    p = exr("dim.exr", {k: lambda x, y: .0002 for k in "RGB"}); s = Shown(p); check("EXR stays as saved", "EV" not in s.row("Showing"), s.rows); s = Shown(p, "menu:Automatic;rclick:100,60;wait:400"); check("EXR automatic exposure", "+10 EV" in s.row("Showing"), s.rows)

def damaged():
    v = [x for _ in range(H) for x in range(W)]; full = hdu(16, (W, H), v)
    s = Shown(save("cut.fits", full[:2880 + W * 60])); check("cut FITS", s.by == "image.range" and s.row("Damaged") == "The end of the file is missing" and s.row("Without a value"), s.by, s.rows)
    p = hdr("whole.hdr", lambda x, y: (.2, .3, x / W), W, H); s = Shown(save("cut.hdr", p.read_bytes()[:-9000])); check("cut HDR", s.by == "image.range" and s.row("Damaged"), s.by, s.rows)
    bad = {"noend.fits": full[:2000], "huge.fits": block(cards(("SIMPLE", "T"), ("BITPIX", -64), ("NAXIS", 3), ("NAXIS1", 10 ** 14), ("NAXIS2", 10 ** 14), ("NAXIS3", 10 ** 14), ("END", None))),
           "wide.fits": block(cards(("SIMPLE", "T"), ("BITPIX", 16), ("NAXIS", 2), ("NAXIS1", 1000000), ("NAXIS2", 1000000), ("END", None))) + bytes(5000), "bits.fits": block(cards(("SIMPLE", "T"), ("BITPIX", 7), ("NAXIS", 2), ("NAXIS1", 5), ("NAXIS2", 5), ("END", None))) + bytes(2880),
           "axes.fits": block(cards(("SIMPLE", "T"), ("BITPIX", 8), ("NAXIS", 999), ("END", None))), "minus.fits": block(cards(("SIMPLE", "T"), ("BITPIX", 8), ("NAXIS", 2), ("NAXIS1", -5), ("NAXIS2", 5), ("END", None))), "runs.hdr": b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 90000 +X 20000\n" + bytes((2, 2, 78, 32, 255, 1)) * 50,
           "sizes.pfm": b"PF\n99999999 99999999\n-1\n" + bytes(100), "scale.pfm": b"PF\n4 4\nnan\n" + bytes(300), "empty.fits": b"", "text.fit": b"just some words, no picture at all\n" * 9, "envi.hdr": b"ENVI\nsamples = 100\nlines = 100\nbands = 3\n"}
    def one(kv): t = time.monotonic(); s = Shown(save("bad/" + kv[0], kv[1])); check("harmless: " + kv[0], s.by and time.monotonic() - t < 20, s.by, round(time.monotonic() - t, 1), s.out[-300:])
    with concurrent.futures.ThreadPoolExecutor(3) as x: list(x.map(one, bad.items()))

with concurrent.futures.ThreadPoolExecutor(6) as pool:
    for job in [pool.submit(g) for g in (numbers, values, stretches, planes, light, passes, damaged)]: job.result()
print(len(failed), "failed", *failed, sep="\n" if failed else " "); sys.exit(bool(failed))
