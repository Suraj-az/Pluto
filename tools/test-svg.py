#!/usr/bin/env python3
"""SVG drawings: what Direct2D draws, what goes to resvg, packed and oddly encoded files, and files made to do harm.

usage: test-svg.py <build dir> <new empty work dir> [mutations]
"""
import gzip, pathlib, random, subprocess, sys, time
from PIL import Image
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
build, work = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 150
work.mkdir(parents=True, exist_ok=False)
exe = build / "Pluto.exe"
bad = done = 0


def check(name, ok, note=""):
    global bad, done
    done += 1
    bad += not ok
    print(("PASS  " if ok else "FAILED  ") + name + ("" if ok or not note else f"  ({note})"))


def draw(name, data, px=200, limit=30):
    """The picture Pluto makes, None = none; and how it ended."""
    f = work / name
    f.write_bytes(data if isinstance(data, bytes) else data.encode())
    out = work / (name + ".png")
    out.unlink(missing_ok=True)
    try: r = subprocess.run([exe, "--thumb", f, out, "--px", str(px)], capture_output=True, timeout=limit, creationflags=subprocess.CREATE_NO_WINDOW)
    except subprocess.TimeoutExpired: return None, "timeout"
    if not out.exists(): return None, r.returncode
    im = Image.open(out)
    im.load()
    return im.convert("RGBA"), r.returncode


def near(im, x, y, rgba):
    if im is None: return False
    return all(abs(a - b) <= 12 for a, b in zip(im.getpixel((x, y)), rgba))


def ink(im, box):   # how much of the box is drawn on
    c = im.crop(box)
    return sum(p[3] > 128 for p in c.get_flattened_data()) / (c.width * c.height)


SVG = '<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" width="200" height="200" viewBox="0 0 200 200"%s>%s</svg>'
G, R, NONE = (0, 128, 0, 255), (255, 0, 0, 255), (0, 0, 0, 0)
BOX = '<rect width="200" height="200" %s/>'
for name, body, want in [
    ("plain", BOX % 'fill="green"', G),
    ("style-sheet", "<style>.a{fill:green}</style>" + BOX % 'class="a" fill="red"', G),
    ("style-cdata", "<style><![CDATA[ rect { fill : green } ]]></style>" + BOX % "", G),
    ("mask", '<mask id="m"><rect width="200" height="200" fill="white"/></mask>' + BOX % 'fill="green" mask="url(#m)"', G),
    ("mask-hides", '<mask id="m"><rect width="200" height="50" fill="white"/></mask>' + BOX % 'fill="red" mask="url(#m)"', NONE),
    ("pattern", '<pattern id="p" width="1" height="1"><rect width="200" height="200" fill="green"/></pattern>' + BOX % 'fill="url(#p)"', G),
    ("filter", '<filter id="f"><feFlood flood-color="green"/></filter>' + BOX % 'fill="red" filter="url(#f)"', G),
    ("symbol", '<symbol id="s"><rect width="200" height="200" fill="green"/></symbol><use xlink:href="#s"/>', G),
    ("plain-href", '<defs><rect id="s" width="200" height="200" fill="green"/></defs><use href="#s"/>', G),
    ("hex-alpha", BOX % 'fill="#008000ff"', G),
    ("half-opacity", BOX % 'fill="green" opacity="50%"', (0, 128, 0, 128)),
    ("rgba", BOX % 'fill="rgba(0,128,0,1)"', G),
    ("nested-svg", '<svg x="0" y="0" width="200" height="200"><rect width="200" height="200" fill="green"/></svg>', G),
    ("variable", "<style>:root{--c: green}</style>" + BOX % 'fill="red" style="fill:var(--c, red)"', G),
    ("variable-fallback", BOX % 'fill="red" style="fill:var(--nowhere, green)"', G),
    ("light-dark", BOX % 'fill="red" style="fill: light-dark(rgb(0, 128, 0), var(--x, red))"', G),
    ("light-dark-broken", BOX % 'fill="green"' + '<rect width="1" height="1" style="fill: light-dark(red"/>', G),
    ("entity", None, G),
]:
    text = SVG % ("", body) if body else '<!DOCTYPE svg [<!ENTITY c "green">]>' + SVG % ("", BOX % 'fill="&c;"')
    im, how = draw(name + ".svg", text)
    check(name, near(im, 100, 100, want), im and im.getpixel((100, 100)) or how)

for name, font, words in [("text-latin", "Arial", "Pluto"), ("text-japanese", "sans-serif", "日本語"), ("text-arabic", "serif", "مرحبا"), ("text-unknown-font", "Nobody Has This", "Pluto"),
                          ("text-emoji", "Segoe UI", "😀")]:
    im, how = draw(name + ".svg", SVG % ("", f'<text x="10" y="110" font-family="{font}" font-size="50">{words}</text>'))
    share = ink(im, (10, 60, 190, 130)) if im else 0
    check(name, .02 < share < .7, f"{share:.3f} {how}")
im, how = draw("label.svg", SVG % ("", '<foreignObject x="20" y="80" width="160" height="40"><div xmlns="http://www.w3.org/1999/xhtml" style="color: rgb(0, 0, 0); font-size: 30px"><p>Label</p></div></foreignObject>'))
check("label written as HTML", im and ink(im, (20, 80, 180, 120)) > .03, how)

GREEN = SVG % ("", "<title>grün</title><style>rect{fill:green}</style>" + BOX % "")
for name, data in [("packed.svgz", gzip.compress(GREEN.encode())), ("packed.svg", gzip.compress(GREEN.encode())),
                   ("utf16le.svg", b"\xff\xfe" + ('<?xml version="1.0" encoding="UTF-16"?>' + GREEN).encode("utf-16-le")), ("utf16be.svg", b"\xfe\xff" + GREEN.encode("utf-16-be")),
                   ("bom.svg", b"\xef\xbb\xbf" + GREEN.encode()), ("latin1.svg", ('<?xml version="1.0" encoding="ISO-8859-1"?>\n' + GREEN).encode("latin-1")),
                   ("latin1-undeclared.svg", GREEN.encode("latin-1"))]:
    im, how = draw(name, data)
    check(name, near(im, 100, 100, G), how)

# Never from another file, never from the network.
Image.new("RGB", (50, 50), "red").save(work / "other.png")
for name, href in [("other-file", "other.png"), ("file-url", (work / "other.png").as_uri()), ("web", "http://127.0.0.1:9/x.png")]:
    im, how = draw(name + ".svg", SVG % ("", BOX % 'fill="green"' + f'<image width="200" height="200" href="{href}"/>'))
    check("not loaded: " + name, near(im, 100, 100, G), how)

# Files made to do harm: an answer in time, no crash.
laughs = "<!DOCTYPE svg [<!ENTITY a0 'ha'>" + "".join(f"<!ENTITY a{i} '{f'&a{i - 1};' * 10}'>" for i in range(1, 12)) + "]>"
head = SVG.split("%s>")[0]
hostile = {
    "laughs": laughs + SVG % ("", "<text>&a11;</text>"),
    "deep": SVG % ("", "<g>" * 100000 + BOX % "" + "</g>" * 100000),
    "deep-filter": SVG % ("", "<style/>" + "<g opacity='.9'>" * 2000 + BOX % "" + "</g>" * 2000),
    "uses": SVG % ("", '<symbol/><g id="u0"><rect width="9" height="9"/></g>' + "".join(f'<g id="u{i}">' + f'<use xlink:href="#u{i - 1}"/>' * 10 + "</g>" for i in range(1, 10))),
    "patterns": SVG % ("", "".join(f'<pattern id="p{i}" width="1" height="1"><g>' + (f'<rect width="9" height="9" fill="url(#p{i - 1})"/>' * 10 if i else "") + "</g></pattern>" for i in range(9)) + BOX % 'fill="url(#p8)"'),
    "self-use": SVG % ("", '<symbol id="s"><use xlink:href="#s"/></symbol><use xlink:href="#s"/>'),
    "self-variable": SVG % ("", "<style>:root{--a:var(--a);--b:var(--c);--c:var(--b)var(--b)}</style>" + BOX % 'style="fill:var(--b)"'),
    "variables": SVG % ("", "<style>:root{" + "".join(f"--v{i}:{f'var(--v{i - 1})' * 9};" for i in range(1, 60)) + "}</style>" + BOX % 'style="fill:var(--v59)"'),
    "huge": '<svg xmlns="http://www.w3.org/2000/svg" width="1e30" height="1e30"><text>x</text></svg>',
    "thin": '<svg xmlns="http://www.w3.org/2000/svg" width="1000000" height=".0001"><text>x</text></svg>',
    "nan": '<svg xmlns="http://www.w3.org/2000/svg" width="NaN" height="-5" viewBox="0 0 0 0"><text>x</text></svg>',
    "blur": SVG % ("", '<filter id="f" x="-1e9" y="-1e9" width="1e10" height="1e10"><feGaussianBlur stdDeviation="1e9"/></filter>' + BOX % 'filter="url(#f)"'),
    "tiny-pattern": SVG % ("", '<pattern id="p" width=".0000001" height=".0000001" patternUnits="userSpaceOnUse"><rect width="1" height="1"/></pattern>' + BOX % 'fill="url(#p)"'),
    "dashes": SVG % ("", '<style/><path d="M0 0H1e9" stroke="red" stroke-dasharray=".0001"/>'),
    "empty": "", "words": "just words", "html": "<html><body>no</body></html>",
}
for name, text in hostile.items():
    t = time.time()
    im, how = draw(name + ".svg", text, limit=45)
    check("harmless: " + name, how != "timeout" and how in range(0, 256), f"{how} after {time.time() - t:.0f} s")
# Text that nothing closes is read once, not again for every tag in it.
OPEN = SVG.split("%s")[0]
for name, text in {
    "open tags": OPEN + "<g " * 500000, "one bracket for many tags": OPEN + ">" + "<g " * 300000 + "></svg>", "open ids": OPEN + ">" + '<g id="' * 300000 + "</svg>",
    "open labels": OPEN + ">" + "<foreignObject " * 300000, "nested labels": OPEN + ">" + "<foreignObject>" * 150000 + "x</foreignObject></svg>",
    "references": SVG % ("", '<path d="' + "url(#" * 300000 + '"/>'), "many variables": SVG % ("", "".join(f'<g fill="var(--a{i})"/>' for i in range(75000))),
}.items():
    im, how = draw(name.replace(" ", "-") + ".svg", text, limit=6)
    check("read once: " + name, how != "timeout" and how in range(0, 256), how)
im, how = draw("bomb.svgz", gzip.compress(b"<svg>" + b" " * 900_000_000))
check("harmless: packed bomb", im is None and how in range(0, 256), how)

rng = random.Random(1300)
seeds = [(work / f).read_bytes() for f in ("style-cdata.svg", "mask.svg", "pattern.svg", "filter.svg", "text-japanese.svg", "label.svg", "light-dark.svg", "variable.svg", "packed.svgz")]
broken = []
for i in range(rounds):
    b = bytearray(rng.choice(seeds))
    for _ in range(rng.randint(1, 6)):
        at, kind = rng.randrange(len(b)), rng.randrange(4)
        if kind == 0: b[at] = rng.randrange(256)
        elif kind == 1: del b[at:at + rng.randint(1, 20)]
        elif kind == 2: b[at:at] = b[at:at + 30] * rng.randint(1, 5)
        else: b[at:at] = rng.choice([b"<g>", b"</svg>", b'"', b"999999999999", b"-1", b"url(#p)", b"%", b"(", b"&#0;", b"<foreignObject width='9' height='9'>", b"var(--"])
        if not b: b = bytearray(b"<")
    _, how = draw(f"m{i}.svg", bytes(b))
    if how == "timeout" or how not in range(0, 256): broken.append((i, how))
check(f"{rounds} damaged files", not broken, broken[:5])
print(f"{done} checks, {bad} failed")
sys.exit(1 if bad else 0)
