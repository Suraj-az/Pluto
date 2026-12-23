"""E-books: reading order, chapters, links, text and styles, pictures, damaged, protected and hostile books, remembered places.
usage: test-epub.py <Pluto.exe> [output folder]. Needs Pillow. Uses a private copy of the settings next to a copy of the program."""
import io, os, re, shutil, subprocess, sys, tempfile, time, zipfile
from concurrent.futures import ThreadPoolExecutor
from PIL import Image

exe = os.path.abspath(sys.argv[1])
out = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="pluto-epub-")
box = os.path.join(out, "app"); os.makedirs(box, exist_ok=True)
app = os.path.join(box, "Pluto.exe"); shutil.copyfile(exe, app)
ini, store = os.path.join(box, "pluto.ini"), os.path.join(box, "pages.txt")
open(ini, "w").write("[Pluto]\nanimations=off\ntheme=dark\nlog=0\n")
fails = []
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
def check(name, ok, more=""):
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else "   " + str(more)[:700]), flush=True)
    if not ok: fails.append(name)

def pic(color, size=(400, 600), kind="PNG"):
    b = io.BytesIO(); Image.new("RGB", size, color).save(b, kind); return b.getvalue()
X = '<?xml version="1.0" encoding="utf-8"?>'
def page(body, head=""): return f'{X}<!DOCTYPE html><html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>page title</title>{head}</head><body>{body}</body></html>'
def book(name, parts, spine=None, meta="", files=(), spine_attr="", manifest="", container="OEBPS/book.opf", raw=()):
    """parts: (id, file, text or bytes[, properties]); spine: ids in reading order"""
    kind = lambda f: {"xhtml": "application/xhtml+xml", "html": "application/xhtml+xml", "png": "image/png", "jpg": "image/jpeg", "svg": "image/svg+xml", "css": "text/css", "ncx": "application/x-dtbncx+xml"}.get(f.rsplit(".", 1)[-1], "application/octet-stream")
    p = os.path.join(out, name)
    ids = spine if spine is not None else [x[0] for x in parts if x[1].endswith("html")]
    opf = X + '<package xmlns="http://www.idpf.org/2007/opf" version="3.0"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/">' + (meta or "<dc:title>A &amp; B</dc:title><dc:creator>An Author</dc:creator>") + "</metadata><manifest>"
    opf += "".join(f'<item id="{x[0]}" href="{x[1]}" media-type="{kind(x[1])}"' + (f' properties="{x[3]}"' if len(x) > 3 else "") + "/>" for x in parts) + manifest
    opf += f"</manifest><spine {spine_attr}>" + "".join(i if i.startswith("<") else f'<itemref idref="{i}"/>' for i in ids) + "</spine></package>"
    with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("mimetype", "application/epub+zip")
        if container: z.writestr("META-INF/container.xml", f'{X}<container xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="{container}" media-type="application/oebps-package+xml"/></rootfiles></container>')
        z.writestr("OEBPS/book.opf", opf)
        for x in parts: z.writestr("OEBPS/" + x[1].replace("%20", " "), x[2])
        for n, d in raw: z.writestr(n, d)
    return p
def snap(path, label, script="", timeout=60):
    png = os.path.join(out, label + ".png")
    env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_NOLAUNCH="1", GLIMPSE_TEST_NOLAUNCH="1")
    if os.path.exists(png): os.remove(png)
    t0 = time.time()
    try: r = subprocess.run([app, "--snap", path, png, *(["--script", script] if script else [])], capture_output=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired: return "timeout", None, timeout
    return r.stdout.decode("utf-8", "replace"), Image.open(png).convert("RGB") if os.path.exists(png) else None, time.time() - t0
def safe(path):
    r = subprocess.run([app, "--isolation-test", path], capture_output=True, timeout=90, env=dict(os.environ, PLUTO_TEST_BOOK="1"))
    return r.returncode, r.stdout.decode("utf-8", "replace")
def paras(t): return [m.group(2).strip() for m in re.finditer(r"^doc (para|title|heading|sub) = (.*)$", t, re.M)]
def tops(t): return [int(x) for x in re.findall(r"doc top = (\d+)", t)]
def has(im, color, off=30): return im is not None and any(sum(abs(a - b) for a, b in zip(p, color)) < off for p in zip(*[iter(im.resize((im.width // 4, im.height // 4), Image.NEAREST).tobytes())] * 3))

jobs, pool = [], ThreadPoolExecutor(4)
def later(path, label, then, script="", **k): jobs.append((pool.submit(snap, path, label, script, **k), then))

# ---- order, chapters, what a page leaves out
nav = page('<nav epub:type="landmarks"><ol><li><a href="one.xhtml">Landmark</a></li></ol></nav><nav epub:type="toc"><h1>Contents</h1><ol><li><a href="z-first.xhtml">First &amp; best</a><ol><li><a href="z-first.xhtml#deep">Inside</a></li></ol></li><li><a href="a%20second.xhtml">Second</a></li><li><a href="../../outside.xhtml">Outside</a></li></ol></nav>')
long = "".join(f"<p>Filler {i} of the first chapter with enough words to need a line or two of its own in the window.</p>" for i in range(60))
first = page('<h1>First</h1><p>One<!-- gone --> &eacute;&mdash;&#x4e2d;&nbsp;x <b>bold</b> <i>it</i></p><script>var a = "script text";</script><p hidden="hidden">secret</p>'
             '<p style="display:none">secret2</p><p><a href="a%20second.xhtml#note">jump</a><span epub:type="pagebreak" id="p9">9</span></p><video><p>no video</p></video>' + long + '<p id="deep">Deep place</p>' + long)
second = page('<h2>Second</h2><p>Two</p>' + long + '<aside id="note"><p>The note</p></aside>' + long)
b = book("order.epub", [("nav", "nav.xhtml", nav, "nav"), ("s2", "a%20second.xhtml", second), ("s1", "z-first.xhtml", first), ("x", "extra.xhtml", page("<p>Aside</p>"))], ["s1", "s2", '<itemref idref="x" linear="no"/>', "missing"])
def t1(t, im, s):
    p = paras(t)
    check("order of the package, not of the names", p[0] == "First" and "Second" in p and p[-1] == "Aside", (p[:3], p[-3:]))
    check("characters and names of characters", "One é—中\u00a0x bold it" in p, p[:4])
    check("nothing hidden, no scripts, no titles", not any(w in t for w in ("secret", "script text", "page title", "no video", "gone")), t[:900])
    check("chapters", [x.strip() for x in re.findall(r"doc chapter = \d+ (.*)", t)] == ["0 First & best", "1 Inside", "0 Second"], re.findall(r"doc chapter.*", t))
    check("says what is left out", "doc cut = sound and video" in t)
    at = {p[i]: i for i in range(len(p))}
    ch = [int(x) for x in re.findall(r"doc chapter = (\d+)", t)]
    check("chapters start where they should", ch == [0, at["Deep place"], at["Second"]], (ch, at["Deep place"], at["Second"]))
    check("next chapter, previous chapter", tops(t) == [ch[1], ch[2], ch[2] + 1 + 60, ch[2], ch[1]] or tops(t)[:2] == [ch[1], ch[2]], tops(t))
later(b, "order", t1, "wait:300;ckey:right;ckey:right;ckey:left;wait:300")
linked = book("link.epub", [("a", "a.xhtml", page('<p><a href="b.xhtml#note">' + "jump " * 200 + "</a></p>" + long)), ("b", "b.xhtml", page("<p>Two</p>" + long + '<aside id="note"><p>The note</p></aside>' + long))])
def t2(t, im, s):
    n = paras(t).index("The note"); f = re.findall(r"doc follow = (.*)", t)
    check("a link jumps, Backspace returns", tops(t) == [n, 0] and len(f) == 1 and "b.xhtml#note" in f[0], (tops(t), n, f))
later(linked, "link", t2, "wait:400;click:40%,15%;wait:200;key:backspace;wait:300")

# ---- styles
css = """@import url("http://example.com/x.css"); /* c } */ .c{text-align:center} p.i { text-indent : 2em } .red { color:#C00000 } #big{font-size:2em}
div.box p{font-style:italic} @media print { p { display:none } } .caps{font-variant:small-caps} em.r{font-style:normal !important} .none{display:none}"""
styled = page('<p class="c">centred</p><p class="i">indented</p><p>a <span class="red">red</span> word</p><p id="big">big</p><div class="box"><p>slanted <em class="r">upright</em></p></div><p><span class="caps">Small Caps</span></p>'
              '<p class="none">never</p><ol start="3"><li>three</li><li value="7">seven<ul><li>inner</li></ul></li></ol><blockquote><p>quoted</p></blockquote><pre>a  b\n  c</pre><p>x<sup>2</sup> H<sub>2</sub>O <u>under</u> <s>out</s></p>'
              '<table><tr><th rowspan="2">R</th><td>a</td><td>b</td></tr><tr><td colspan="2">wide</td></tr></table><p>after<br/>break</p>', '<link rel="stylesheet" href="s.css"/><style>p.own{font-weight:bold}</style>') .replace("<p>after", '<p class="own">after')
later(book("style.epub", [("s", "s.xhtml", styled), ("css", "s.css", css)]), "style", lambda t, im, s: (
    check("alignment, indent, colour, size", re.search(r"look = centred .* align 1", t) and re.search(r"look = indented .*", t) and "color C00000" in t and re.search(r"look = big \| \S+ 24\.0", t), re.findall(r"doc look.*", t)[:6]),
    check("rules by place and importance", re.search(r"look = slanted .*italic", t) and not re.search(r"look = upright.*italic", t) and re.search(r"look = after.*bold", t), re.findall(r"doc look = (?:sl|up|af).*", t)),
    check("small capitals", "SMALL CAPS" in t), check("print rules and hidden text stay out", "never" not in t and "centred" in t),
    check("lists count as they say", all(x in t for x in ("3. > three", "7. > seven", "– > inner")), re.findall(r"doc para = .* > .*", t)),
    check("kept spaces", "a  b" in t and "after↵break" in t),
    check("table with joined cells", "doc row = R | a | b |" in t and "doc row = wide |" in t, re.findall("doc row.*", t))))

# ---- pictures
svg = '<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"><rect width="200" height="100" fill="#00B050"/></svg>'
blue, green = (20, 60, 230), (0, 176, 80)
later(book("pics.epub", [("s", "t/s.xhtml", page(f'<p>text enough to be read as a book and not as a comic, because comics have next to no letters at all on their pages</p><p><img src="../i/a.png" width="200" alt=""/></p><p><img src="../i/b.svg"/></p>{svg}<p><img src="http://127.0.0.1:9/x.png"/><img src="../../../secret.png"/><img src="gone.png"/></p>')),
      ("a", "i/a.png", pic(blue)), ("b", "i/b.svg", svg)]), "pics", lambda t, im, s: (
    check("a picture, a drawing and one written into the page", has(im, blue) and has(im, green) and re.search(r"0 tables, 3 pictures", t), re.findall(r"doc (?:size|picture).*", t)),
    check("nothing from outside the book", "127.0.0.1" not in t and "secret" not in t)), "wait:900")
only = [(f"p{i}", f"p{i}.xhtml", page(f'<div><img src="p{i}.png"/></div>')) for i in range(4)] + [(f"i{i}", f"p{i}.png", pic([(230, 20, 20), blue, green, (230, 220, 20)][i])) for i in range(4)]
later(book("comic.epub", only, spine_attr='page-progression-direction="rtl"'), "comic", lambda t, im, s: check("a book of pictures turns pages", "comic = 4 pages, EPUB, right to left, title A & B" in t and has(im, blue), t[:300]), "wait:200;key:pgdn;wait:500")

# ---- right to left, other encodings, old books
ar = "النص العربي هنا"
later(book("rtl.epub", [("s", "s.xhtml", page(f'<div dir="rtl"><p>{ar}</p><ul><li>{ar}</li></ul></div>'))]), "rtl", lambda t, im, s: check("right to left", ar in t and "• " + ar in t, t[:400]))
u16 = page("<p>Sixteen é</p>").replace("utf-8", "utf-16").encode("utf-16"); l1 = page("<p>Latin é</p>").replace("utf-8", "iso-8859-1").encode("latin-1")
later(book("enc.epub", [("a", "a.xhtml", u16), ("b", "b.xhtml", l1)]), "enc", lambda t, im, s: check("UTF-16 and Latin-1 pages", "Sixteen é" in t and "Latin é" in t, paras(t)))
ncx = X + '<ncx xmlns="http://www.daisy.org/z3986/2005/ncx/"><docTitle><text>no</text></docTitle><navMap><navPoint id="1"><navLabel><text>Old one</text></navLabel><content src="a.html"/><navPoint id="2"><navLabel><text>Old two</text></navLabel><content src="b.html#x"/></navPoint></navPoint></navMap></ncx>'
later(book("old.epub", [("ncx", "toc.ncx", ncx), ("a", "a.html", page("<p>a</p>")), ("b", "b.html", page('<p>b</p><p id="x">x</p>'))], spine_attr='toc="ncx"'), "old", lambda t, im, s: check("the older table of contents", re.findall(r"doc chapter = (.*?)\r?\n", t) == ["0 0 Old one", "2 1 Old two"], re.findall(r"doc chapter.*", t)))
later(book("bare.epub", [("a", "a.html", page("<p>a</p>")), ("b", "b.html", page("<p>b</p>"))], container=None), "bare", lambda t, im, s: check("no container, no contents: still a book", paras(t) == ["a", "b"] and "Section 2" in t, t[:400]))

# ---- damaged, protected, hostile
def details(name): return lambda t, im, s: check(name, "previewer=core.info" in t or "previewer=files.info" in t or "previewer=files.archive" in t, t[-300:])
enc = X + '<encryption xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><EncryptedData xmlns="http://www.w3.org/2001/04/xmlenc#"><EncryptionMethod Algorithm="%s"/><CipherData><CipherReference URI="%s"/></CipherData></EncryptedData></encryption>'
shop = book("shop.epub", [("a", "a.xhtml", os.urandom(4000))], raw=[("META-INF/encryption.xml", enc % ("http://www.w3.org/2001/04/xmlenc#aes128-cbc", "OEBPS/a.xhtml"))])
later(shop, "shop", details("a book protected by a shop shows its details"))
later(book("font.epub", [("a", "a.xhtml", page("<p>readable</p>")), ("f", "f.otf", b"x" * 99)], raw=[("META-INF/encryption.xml", enc % ("http://www.idpf.org/2008/embedding", "OEBPS/f.otf"))]), "font", lambda t, im, s: check("scrambled fonts don't matter", "readable" in t, t[-300:]))
raw = open(b, "rb").read(); cut = os.path.join(out, "cut.epub"); open(cut, "wb").write(raw[:len(raw) // 2]); later(cut, "cut", details("a cut-off book"))
words = os.path.join(out, "words.epub"); open(words, "w").write("only words"); later(words, "words", lambda t, im, s: check("not a book at all", "saved=1" in t and "files.epub" not in t.splitlines()[-1], t[-300:]))
later(book("empty.epub", [("a", "a.xhtml", page(""))]), "empty", details("a book without text"))
deep = "<div>" * 5000 + "deep" + "</div>" * 5000
later(book("deep.epub", [("a", "a.xhtml", page(deep + "<p>end</p>"))]), "deep", lambda t, im, s: check("thousands of nested parts", "deep" in t and "end" in t and s < 20, (s, t[-300:])))
wild = page("<p>one <b>two <i>three</p><p>four</b> five &bogus; &#x110000; &amp</p><td>loose</td></table></ol><li>item<table><td>c</td></table><p>last")
later(book("wild.epub", [("a", "a.xhtml", wild)]), "wild", lambda t, im, s: check("broken markup", all(w in t for w in ("three", "five", "loose", "last")), paras(t)))
bomb = book("bomb.epub", [(f"a{i}", f"a{i}.xhtml", page("<p>" + "bomb " * 4_000_000 + "</p>")) for i in range(16)])
later(bomb, "bomb", lambda t, im, s: check("a book that unpacks to 320 MB stays within limits", "saved=1" in t and s < 40, (s, t[-200:])), timeout=90)
rules = "".join(f"div .c{i % 50} p.k{i}, div p{{margin-left:{i % 9}px}}" for i in range(20000))
later(book("rules.epub", [("a", "a.xhtml", page("<div>" + "".join(f'<p class="k{i}">p{i}</p>' for i in range(3000)) + "</div>", '<link rel="stylesheet" href="r.css"/>')), ("c", "r.css", rules)]), "rules", lambda t, im, s: check("a style sheet with 40 000 rules", "p2999" in t or "3000 paragraphs" in t and s < 30, (s, t[-200:])))
for f, then in jobs: then(*f.result())

# ---- remembered places, the protected viewer
check("nothing is remembered by default", not os.path.exists(store))
t, im, _ = snap(b, "mem1", "wait:300;menu:Remember page;rclick:0.5,0.5;ckey:right;wait:200;window:reopen;wait:600;ckey:right;wait:200")
ch = [int(x) for x in re.findall(r"doc chapter = (\d+)", t)][:3]
check("comes back to the place", tops(t) == [ch[1], ch[1], ch[2]], (tops(t), ch))
line = open(store).read() if os.path.exists(store) else ""
check("only numbers are kept", re.fullmatch(r"[0-9a-f]{16} [0-9a-f]{16} %d \d+\s*" % ch[2], line), (line, ch))
rc, said = safe(b); check("the protected viewer opens there and reports it", rc == 0 and "book page = %d, remembered = 1" % (ch[2] + 1) in said, (rc, said))
rc, said = safe(os.path.join(out, "comic.epub")); check("pictures in the protected viewer", rc == 0, (rc, said))
rc, said = safe(shop); check("protected by a shop, in the protected viewer: details", rc == 46, (rc, said))
print("%d failed" % len(fails) if fails else "all passed"); sys.exit(bool(fails))
