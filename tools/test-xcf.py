"""GIMP pictures made here from known colours: every way pixels are stored and packed, masks, folders, opacity, places and blend modes, compared
with the values they should have. usage: test-xcf.py <Pluto.exe> <new work folder>"""
import argparse, concurrent.futures, math, os, random, re, struct, subprocess, sys, threading, zlib
from pathlib import Path
from PIL import Image

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []
lin = lambda v: v / 12.92 if v <= .04045 else ((v + .055) / 1.055) ** 2.4
gam = lambda v: v * 12.92 if v <= .0031308 else 1.055 * v ** (1 / 2.4) - .055
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:900] for m in more]), flush=True)
        if not ok: failed.append(name)

def value(v, prec, alpha=False):   # 0..255 as GIMP stores it
    x = v / 255; x = lin(x) if prec % 100 == 0 and not alpha else x
    if prec < 200: return bytes([round(x * 255)])
    if prec < 300: return struct.pack(">H", round(x * 65535))
    if prec < 400: return struct.pack(">I", round(x * 4294967295))
    return struct.pack(">e" if prec < 600 else ">f" if prec < 700 else ">d", x)
def rle(px, bpp):
    o = b""
    for b in range(bpp):
        s = px[b::bpp]; i = 0
        while i < len(s):
            n = 1
            while i + n < len(s) and s[i + n] == s[i] and n < 5000: n += 1
            if n > 1: o += (bytes([n - 1]) if n < 128 else b"\x7f" + struct.pack(">H", n)) + s[i:i + 1]; i += n
            else:
                n = 1
                while i + n < len(s) and n < 300 and s[i + n] != s[i + n - 1]: n += 1
                o += (bytes([256 - n]) if n < 128 else b"\x80" + struct.pack(">H", n)) + s[i:i + n]; i += n
    return o
def xcf(w, h, layers, version=11, base=0, prec=150, pack=1, colours=None):
    """layers, the top one first: dict(name, w, h, x, y, px=function(x, y) -> (r, g, b, a), mode, opacity, mask=function, path, group, hidden)"""
    wide = version >= 11; P = (lambda v: struct.pack(">Q", v)) if wide else (lambda v: struct.pack(">I", v)); I = lambda *v: struct.pack(f">{len(v)}I", *[x & 0xFFFFFFFF for x in v])
    prop = lambda t, d: I(t, len(d)) + d
    head = b"gimp xcf " + (b"file" if not version else b"v%03d" % version) + b"\0" + I(w, h, base) + (I(prec) if version >= 4 else b"")
    head += (prop(1, I(len(colours)) + b"".join(map(bytes, colours))) if colours else b"") + prop(17, bytes([pack])) + I(0, 0)
    out = bytearray(head + P(0) * (len(layers) + 2)); at = len(head)
    def grid(lw, lh, bpp, get):
        out.extend(b""); p = len(out); n = math.ceil(lw / 64) * math.ceil(lh / 64); size = len(P(0)); out.extend(I(lw, lh, bpp) + P(p + 12 + 2 * size) + P(0) + I(lw, lh) + P(0) * (n + 1)); k = p + 20 + 2 * size
        for ty in range(0, lh, 64):
            for tx in range(0, lw, 64):
                d = b"".join(get(x, y) for y in range(ty, min(ty + 64, lh)) for x in range(tx, min(tx + 64, lw))); out[k:k + size] = P(len(out)); k += size; out.extend(d if pack == 0 else rle(d, bpp) if pack == 1 else zlib.compress(d))
        return p
    for i, l in enumerate(layers):
        lw, lh = l.get("w", w), l.get("h", h); kind = l.get("type", 1); n = len(value(0, prec)); name = l["name"].encode() + b"\0"; out[at + i * len(P(0)):at + (i + 1) * len(P(0))] = P(len(out))
        def pixel(x, y, l=l, kind=kind):
            r, g, b, al = l["px"](x, y) if callable(l["px"]) else l["px"]
            c = {0: (r, g, b), 1: (r, g, b), 2: (r,), 3: (r,)}.get(kind)
            return bytes([r]) + (bytes([al]) if kind == 5 else b"") if kind >= 4 else b"".join(value(v, prec) for v in c) + (value(al, prec, True) if kind in (1, 3) else b"")
        body = I(lw, lh, kind, len(name)) + name + prop(6, I(round(l.get("opacity", 1) * 255))) + prop(33, struct.pack(">f", l.get("opacity", 1))) + prop(7, I(l.get("mode", 28))) + prop(8, I(0 if l.get("hidden") else 1)) + prop(11, I(1)) + prop(15, I(l.get("x", 0), l.get("y", 0)))
        body += (prop(29, b"") if l.get("group") else b"") + (prop(30, I(*l["path"])) if "path" in l else b"") + I(0, 0); q = len(out) + len(body); out.extend(body + P(0) * 2)
        size = len(P(0)); out[q:q + size] = P(grid(lw, lh, (n if kind < 4 else 1) * {0: 3, 1: 4, 2: 1, 3: 2, 4: 1, 5: 2}[kind], pixel))
        if "mask" in l: m = len(out); out.extend(I(lw, lh, 2) + b"m\0" + prop(6, I(255)) + I(0, 0) + P(0)); out[-size:] = P(len(out)); out[q + size:q + 2 * size] = P(m); grid(lw, lh, n, lambda x, y: value(l["mask"](x, y), prec, True))
    return bytes(out)

def draw(name, data):
    f, o = work / (name + ".xcf"), work / (name + ".png"); f.write_bytes(data); r = subprocess.run([str(exe), "--thumb", str(f), str(o), "--px", "4096"], capture_output=True, timeout=45); return Image.open(o).convert("RGBA") if o.exists() else None
def near(got, want, by=2): return got is not None and (got[3] <= 2 and want[3] <= 2 or all(abs(x - y) <= by for x, y in zip(got, want)))

A, B, C = (200, 40, 90, 255), (60, 160, 220, 255), (250, 250, 20, 255)
def storage():
    px = lambda x, y: ((x * 3) % 256, (y * 5) % 256, (x + y) % 256, 255 if x < 90 else 128 if x < 100 else 0)
    for version, prec in ((0, 150), (3, 150), (11, 150), (12, 100), (12, 250), (12, 200), (12, 350), (12, 550), (12, 500), (12, 600), (12, 750)):
        for pack in ((0, 1, 2) if prec == 150 else (2,)):
            im = draw(f"s{version}-{prec}-{pack}", xcf(130, 70, [dict(name="L", px=px)], version, 0, prec, pack)); bad = [(x, y, im.getpixel((x, y)), px(x, y)) for x in range(0, 130, 7) for y in range(0, 70, 5) if not near(im.getpixel((x, y)), px(x, y), 6 if prec == 100 else 2)] if im else "nothing"
            check(f"version {version}, precision {prec}, packing {pack}", im and im.size == (130, 70) and not bad, bad)
    pal = [(10, 20, 30), (200, 100, 50), (0, 255, 0)]; im = draw("pal", xcf(70, 70, [dict(name="L", type=5, px=lambda x, y: (x % 3, 0, 0, 255 if y < 60 else 0))], 0, 2, colours=pal)); check("indexed", im and all(near(im.getpixel((x, 5)), pal[x % 3] + (255,)) for x in range(6)) and im.getpixel((1, 65))[3] == 0, im and im.getpixel((1, 5)))
    im = draw("grey", xcf(70, 70, [dict(name="L", type=3, px=lambda x, y: (x, 0, 0, 255))], 11, 1)); check("grey", im and near(im.getpixel((50, 5)), (50, 50, 50, 255)), im and im.getpixel((50, 5)))

def over(b, s, al, f=lambda b, s: s, light=True, comp=True):   # below, layer, its share, the mode; in linear light or not
    o = []
    for x, y in zip(b[:3], s[:3]):
        x, y = x / 255, y / 255; m = f(lin(x), lin(y)) if light else lin(min(1, max(0, f(x, y)))); m = min(1, max(0, m))
        o.append(round(255 * (gam(lin(x) * (1 - al) + m * al) if comp else x * (1 - al) + gam(m) * al)))
    return (*o, 255)
def composing():
    two = lambda **k: [dict(name="Top", px=A, **k), dict(name="Back", px=B)]
    im = lambda n, l, **k: draw(n, xcf(80, 80, l, **k)); at = lambda i, x=40, y=40: i.getpixel((x, y)) if i else None
    g = at(im("half", two(opacity=.5))); check("half of a layer, in linear light", near(g, over(B, A, .5)), g, over(B, A, .5))
    g = at(im("halfold", two(opacity=128 / 255, mode=0), version=3)); check("half of an older layer", near(g, over(B, A, 128 / 255, light=False, comp=False)), g, over(B, A, 128 / 255, light=False, comp=False))
    P, L = False, True
    modes = {30: (lambda b, s: b * s, L), 31: (lambda b, s: 1 - (1 - b) * (1 - s), P), 32: (lambda b, s: abs(b - s), P), 33: (lambda b, s: b + s, L), 34: (lambda b, s: b - s, L), 35: (min, P), 36: (max, P), 41: (lambda b, s: b / s if s else 1, L), 42: (lambda b, s: b / (1 - s) if s < 1 else 1, P), 43: (lambda b, s: 1 - (1 - b) / s if s else 0, P),
             44: (lambda b, s: 1 - (1 - b) * (1 - 2 * (s - .5)) if s > .5 else 2 * b * s, P), 23: (lambda b, s: 2 * b * s if b < .5 else 1 - 2 * (1 - b) * (1 - s), P), 46: (lambda b, s: b - s + .5, P), 47: (lambda b, s: b + s - .5, P), 52: (lambda b, s: .5 - 2 * (b - .5) * (s - .5), P)}
    for m, (f, light) in modes.items(): i = im(f"m{m}", two(mode=m, opacity=.75)); check(f"blend mode {m}", near(at(i), over(B, A, .75, f, light)), at(i), over(B, A, .75, f, light))
    for m, f in ((3, lambda b, s: b * s), (4, lambda b, s: 1 - (1 - b) * (1 - s)), (7, lambda b, s: b + s), (9, min)): i = im(f"o{m}", two(mode=m, opacity=.75), version=3); check(f"older blend mode {m}", near(at(i), over(B, A, 191 / 255, f, P, False), 3), at(i), over(B, A, 191 / 255, f, P, False))
    i = im("mask", [dict(name="Top", px=A, mask=lambda x, y: 255 if x < 30 else 0 if x < 60 else 128), dict(name="Back", px=B)]); check("a mask", near(at(i, 10), A) and near(at(i, 45), B) and near(at(i, 70), over(B, A, 128 / 255)), at(i, 10), at(i, 45), at(i, 70))
    i = im("place", [dict(name="Top", px=A, x=-10, y=50, w=30, h=100), dict(name="Off", px=C, x=500, y=0), dict(name="Back", px=B, w=70)]); check("places, partly outside", near(at(i, 5, 60), A) and near(at(i, 5, 40), B) and near(at(i, 25, 60), B) and at(i, 75)[3] == 0, [at(i, 5, 60), at(i, 5, 40), at(i, 25, 60), at(i, 75)])
    i = im("hidden", [dict(name="Top", px=A, hidden=True), dict(name="Back", px=B)]); check("a hidden layer", near(at(i), B), at(i))
    folder = lambda **k: [dict(name="Folder", px=(0, 0, 0, 0), group=True, path=[0], **k), dict(name="In 1", px=A, path=[0, 0], w=40, opacity=1), dict(name="In 2", px=C, path=[0, 1], w=60), dict(name="Back", px=B, path=[1])]
    i = im("folder", folder(opacity=.5)); check("a folder as one layer", near(at(i, 20), over(B, A, .5)) and near(at(i, 50), over(B, C, .5)) and near(at(i, 70), B), at(i, 20), at(i, 50), at(i, 70))
    i = im("foldermask", folder(mask=lambda x, y: 255 if y < 40 else 0)); check("a folder's mask", near(at(i, 20, 20), A) and near(at(i, 20, 60), B), at(i, 20, 20), at(i, 20, 60))
    l = folder(mode=61); l[1]["mode"] = 30; l[2]["hidden"] = True; i = im("through", l); want = over(B, A, 1, lambda b, s: b * s); check("a folder that lets through", near(at(i, 20), want), at(i, 20), want)
    f = work / "folder.xcf"; r = subprocess.run([str(exe), "--snap", str(f), str(work / "folder.snap.png"), "--script", "action:info.toggle;wait:300;info;action:info.toggle;wait:100"], capture_output=True, timeout=45); t = r.stdout.decode("utf8", "replace"); check("the view: its layers and program", "previewer=image.saved" in t and all(x in t for x in ("Folder", "In 1", "In 2", "Back", "GIMP")), t[:900])

def others():
    big = Image.new("RGB", (8, 8)); good = xcf(130, 70, [dict(name="T", px=A, w=60, mask=lambda x, y: x * 4), dict(name="B", px=lambda x, y: (x, y, 9, 255))]); bad = []
    def one(i):
        q = random.Random(i); b = bytearray(good)
        for _ in range(q.randint(1, 12)): b[q.randrange(400 if q.random() < .6 else len(b))] = q.choice((0, 255, 127, q.randrange(256)))
        if i % 5 == 0: b = b[:q.randrange(20, len(b))]
        f = work / f"x{i}.xcf"; f.write_bytes(b)
        try: rc = subprocess.run([str(exe), "--thumb", str(f), str(work / f"x{i}.png"), "--px", "256"], capture_output=True, timeout=30).returncode
        except subprocess.TimeoutExpired: rc = "slow"
        if rc not in (0, 1): bad.append((i, rc))
    with concurrent.futures.ThreadPoolExecutor(5) as ex: list(ex.map(one, range(80)))
    check("80 damaged files", not bad, bad)
    f = work / "p.xcf"; f.write_bytes(good); r = subprocess.run([str(exe), "--isolation-test", str(f)], capture_output=True, timeout=50); check("protected viewer", r.returncode == 0, r.returncode)
    f = work / "words.xcf"; f.write_text("only words"); r = subprocess.run([str(exe), "--snap", str(f), str(work / "w.png"), "--script", "wait:100"], capture_output=True, timeout=45); check("words named .xcf", b"previewer=image.saved" not in r.stdout and r.returncode == 0, r.stdout[-300:])

with concurrent.futures.ThreadPoolExecutor(3) as ex:
    for f in [ex.submit(g) for g in (storage, composing, others)]:
        try: f.result()
        except Exception as e: failed.append(repr(e)); print("FAIL", repr(e), flush=True)
print(f"{len(failed)} failed" if failed else "all passed"); sys.exit(len(failed))
