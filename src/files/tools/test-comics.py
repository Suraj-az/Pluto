"""Comic books as pages: order, spreads, direction, damaged and protected archives, wrong names, covers, remembered pages.
usage: test-comics.py <Pluto.exe> [output folder]. Needs Pillow. Uses a private copy of the settings next to a copy of the program."""
import io, os, re, shutil, subprocess, sys, tempfile, zipfile
from PIL import Image

exe = os.path.abspath(sys.argv[1])
out = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="pluto-comics-")
os.makedirs(out, exist_ok=True)
box = os.path.join(out, "app")            # its own pluto.ini and pages.txt
os.makedirs(box, exist_ok=True)
app = os.path.join(box, "Pluto.exe")
shutil.copyfile(exe, app)
ini, store = os.path.join(box, "pluto.ini"), os.path.join(box, "pages.txt")
tar = os.path.join(os.environ["SystemRoot"], "System32", "tar.exe")
fails = []

def check(name, ok, more=""):
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else "   " + str(more)[:600]), flush=True)
    if not ok: fails.append(name)

COL = [(230, 20, 20), (20, 200, 20), (30, 30, 230), (230, 220, 20), (220, 30, 220), (20, 210, 210), (240, 140, 20), (120, 60, 20), (130, 130, 130), (90, 20, 150), (150, 220, 120), (250, 180, 190)]
def pic(n, size=(400, 600), kind="PNG"):
    b = io.BytesIO(); Image.new("RGB", size, COL[n]).save(b, kind, **({"quality": 95} if kind == "JPEG" else {})); return b.getvalue()
def which(p):   # the page this colour belongs to
    d = [sum(abs(a - b) for a, b in zip(p, c)) for c in COL]
    return d.index(min(d)) if min(d) < 40 else -1
def zipped(name, items, method=zipfile.ZIP_DEFLATED):
    p = os.path.join(out, name)
    with zipfile.ZipFile(p, "w", method) as z:
        for n, d in items: z.writestr(n, d)
    return p
def tarred(name, items, *how):
    d = os.path.join(out, "src-" + name); shutil.rmtree(d, True)
    for n, b in items:
        q = os.path.join(d, n); os.makedirs(os.path.dirname(q), exist_ok=True); open(q, "wb").write(b)
    p = os.path.join(out, name)
    subprocess.run([tar, *how, "-cf", p, "-C", d, *[n for n, _ in items]], check=True, timeout=60)
    return p
def config(text): open(ini, "w").write("[Pluto]\nanimations=off\ntheme=dark\nlog=0\n" + text)

def snap(path, label, script="", scale=1):
    png = os.path.join(out, label + ".png")
    env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_NOLAUNCH="1", GLIMPSE_TEST_NOLAUNCH="1")
    if os.path.exists(png): os.remove(png)
    a = [app, "--snap", path, png]
    if script: a += ["--script", script]
    try: r = subprocess.run(a, capture_output=True, timeout=60, env=env)
    except subprocess.TimeoutExpired: return "timeout", None
    return r.stdout.decode("utf-8", "replace"), Image.open(png).convert("RGB") if os.path.exists(png) else None
def at(im, x, y=0.5): return which(im.getpixel((int(im.width * x), int(im.height * y))))
def order(t): return re.findall(r"comic page \d+ = (.*)", t)

config("")
items = [("page10.png", pic(9)), ("page2.png", pic(1)), ("page1.png", pic(0)), ("__MACOSX/._page1.png", b"x" * 40), (".cache/thumb.png", pic(7)), ("Thumbs.db", b"x"), ("b/page1.png", pic(3)), ("a/page1.png", pic(2))]
want = ["page1.png", "page2.png", "page10.png", "a/page1.png", "b/page1.png"]
base = zipped("order.cbz", items)
t, im = snap(base, "order")
check("natural order, folders after, hidden files left out", [x.strip() for x in order(t)] == want, order(t))
check("starts at the first page", im and at(im, .5) == 0)
for name, how in (("order.cbt", ()), ("order.cb7", ("--format=7zip",))):
    t, im = snap(tarred(name, [i for i in items], *how), name)
    check(name + " reads the same", [x.strip() for x in order(t)] == want and im and at(im, .5) == 0, order(t))
    t, im = snap(os.path.join(out, name), name + "-jump", "wait:200;key:end;wait:400;key:home;wait:400;key:end;wait:400")
    check(name + ": the end, the start and the end again", im and at(im, .5) == 3, t[-300:])
for name, src in (("zip-named.cbr", base), ("zip-named.cb7", base), ("tar-named.cbz", os.path.join(out, "order.cbt"))):
    p = os.path.join(out, name); shutil.copyfile(src, p)
    t, im = snap(p, name)
    check(name + ": read by what is inside", len(order(t)) == 5 and im and at(im, .5) == 0, t[-300:])

# Two pages: cover alone, then pairs; a double page in the middle stands alone and shifts the rest.
wide = [(f"{i + 1:02}.jpg", pic(i, (800, 600) if i == 3 else (400, 600), "JPEG")) for i in range(9)]
book = zipped("spreads.cbz", wide, zipfile.ZIP_STORED)
t, im = snap(book, "spreads", "size:1200,900;wait:200;key:2;wait:700;key:pgdn;wait:400")
spreads = re.findall(r"comic spreads = (.*)", t)
check("spreads around a double page", spreads and spreads[-1].strip() == "1 2+3 4 5+6 7+8 9", spreads)
check("two pages, left to right", im and (at(im, .4), at(im, .6)) == (1, 2), im and (at(im, .4), at(im, .6)))
t, im = snap(book, "spreads-rtl", "size:1200,900;wait:200;key:2;wait:700;menu:Read right to left;rclick:0.5,0.5;key:pgdn;wait:400")
check("two pages, right to left", im and (at(im, .4), at(im, .6)) == (2, 1), im and (at(im, .4), at(im, .6)))
t, im = snap(book, "spreads-turns", "size:1200,900;wait:200;key:2;wait:700;" + "key:pgdn;" * 5 + "key:pgup;" * 3 + "key:pgdn;key:pgup;wait:600")
check("fast turns back and forth end at the right pages", "4 of 9" in t.splitlines()[-2] + str(re.findall(r"page now = (.*)", t)[-1:]) and im and at(im, .5) == 3, re.findall(r"page now = (.*)", t))
info = b'<?xml version="1.0"?><ComicInfo><Title>T &amp; X</Title><Series>S</Series><Number>3</Number><Manga>YesAndRightToLeft</Manga><Pages><Page Image="1" DoublePage="true"/></Pages></ComicInfo>'
manga = zipped("manga.cbz", wide[:3] + wide[4:7] + [("ComicInfo.xml", info)])
t, im = snap(manga, "manga", "size:1200,900;wait:200;key:2;wait:700;key:pgdn;key:pgdn;wait:400;click:0.5,0.5;key:left;wait:400")
check("ComicInfo: title, direction, double page", "right to left, title S #3: T & X" in t and "1 2 3+4 5+6" in t, re.findall(r"comic (?:=|spreads).*", t))
check("the left arrow goes on in a right-to-left book", im and (at(im, .4), at(im, .6)) == (6, 5), im and (at(im, .4), at(im, .6)))

# Wheel: a page a notch when it fits, scrolling first when it doesn't.
t, im = snap(book, "wheel", "wait:200;wheel:0.5,0.5,-120;wait:80;wheel:0.5,0.5,-120;wait:80;wheel:0.5,0.5,120;wait:300")
check("the wheel turns pages", im and at(im, .5) == 1, re.findall(r"page now = (.*)", t))
strip = zipped("strip.cbz", [("1.png", pic(0, (600, 6000))), ("2.png", pic(1, (600, 6000)))])
t, im = snap(strip, "strip", "size:800,700;menu:Fit width;rclick:0.5,0.5;wait:300;key:pgdn;key:pgdn;wait:200;view")
check("fit width scrolls inside a long page", re.search(r"view 0\.0000 0\.[1-9]", t) and im and at(im, .5) == 0, t[-400:])
t, im = snap(strip, "typed", "wait:200;key:g;type:2;key:enter;wait:400")
check("a typed page number", im and at(im, .5) == 1, t[-300:])

# Damaged, missing and protected.
bad = zipped("bad.cbz", [("1.png", pic(0)), ("2.png", b"not a picture at all, only some words"), ("3.png", b""), ("4.png", pic(3))])
t, im = snap(bad, "bad", "wait:200;key:pgdn;key:pgdn;key:pgdn;wait:500")
check("unreadable pages don't stop the book", "comic picture 2 = unreadable" in t and im and at(im, .5) == 3, re.findall(r"comic picture.*", t))
data = bytearray(open(book, "rb").read())
cut = os.path.join(out, "cut.cbz"); open(cut, "wb").write(data[:len(data) // 2])
t, _ = snap(cut, "cut"); check("a cut-off archive still shows something", "saved=1" in t and "timeout" not in t, t[-300:])
shut = bytearray(open(zipped("shut.cbz", [("1.png", pic(0)), ("2.png", pic(1))]), "rb").read())
for sig, off in ((b"PK\x03\x04", 6), (b"PK\x01\x02", 8)):
    i = shut.find(sig)
    while i >= 0: shut[i + off] |= 1; i = shut.find(sig, i + 4)
locked = os.path.join(out, "shut.cbz"); open(locked, "wb").write(shut)
t, _ = snap(locked, "shut"); check("a protected archive shows its list of files", "previewer=files.archive" in t, t[-300:])
none = zipped("none.cbz", [("ComicInfo.xml", info), ("read.txt", b"x")])
t, _ = snap(none, "none"); check("no pages: the list of files", "previewer=files.archive" in t, t[-300:])
t, _ = snap(base, "files", "wait:200;menu:Show the files inside;rclick:0.5,0.5;wait:600;expect:previewer")
check("Show the files inside", "previewer=files.archive" in t, t[-300:])

# Remembered pages: off by default, numbers only, gone when switched off.
check("nothing is remembered by default", not os.path.exists(store))
t, im = snap(book, "mem1", "wait:200;menu:Remember page;rclick:0.5,0.5;key:pgdn;key:pgdn;wait:200;window:reopen;wait:600")
check("comes back to the page", im and at(im, .5) == 2, t[-300:])
line = open(store).read() if os.path.exists(store) else ""
check("only numbers are kept", re.fullmatch(r"[0-9a-f]{16} [0-9a-f]{16} 2 \d+\s*", line), line)
moved = os.path.join(out, "moved"); os.makedirs(moved, exist_ok=True); shutil.copyfile(book, os.path.join(moved, "spreads.cbz"))
t, im = snap(os.path.join(moved, "spreads.cbz"), "mem2", "wait:400"); check("also after the file moved", im and at(im, .5) == 2)
r = subprocess.run([app, "--isolation-test", book], capture_output=True, timeout=90, env=dict(os.environ, PLUTO_TEST_BOOK="1"))
said = r.stdout.decode("utf-8", "replace")
check("the protected viewer opens there and reports it", r.returncode == 0 and "book page = 3, remembered = 1" in said, (r.returncode, said))
for p in (os.path.join(out, "order.cbt"), os.path.join(out, "order.cb7")):
    r = subprocess.run([app, "--isolation-test", p], capture_output=True, timeout=90); check(os.path.basename(p) + " in the protected viewer", r.returncode == 0, r.returncode)
t, im = snap(book, "mem3", "wait:200;menu:Remember page;rclick:0.5,0.5;window:reopen;wait:600")
check("switched off: forgotten", im and at(im, .5) == 0 and not os.path.exists(store), t[-300:])

print("%d failed" % len(fails) if fails else "all passed"); sys.exit(bool(fails))
