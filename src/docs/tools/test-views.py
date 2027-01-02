"""Text, Markdown, table, JSON and PDF views: found text comes into view, big files stay small, links, narrow bars, keys.
usage: test-views.py <Pluto.exe> [output folder]"""
import ctypes, os, re, subprocess, sys, tempfile, zipfile
from ctypes import wintypes as W
from PIL import Image

exe = os.path.abspath(sys.argv[1])
out = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="pluto-views-")
temp = os.path.join(out, "temp")
os.makedirs(temp, exist_ok=True)
fails = []

def check(name, ok, more=""):
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else "   " + str(more)[-700:]), flush=True)
    if not ok: fails.append(name)

def write(name, data):
    p = os.path.join(out, name)
    with open(p, "wb") as f: f.write(data if isinstance(data, bytes) else data.encode("utf-8"))
    return p

class Memory(ctypes.Structure):
    _fields_ = [("cb", W.DWORD), ("faults", W.DWORD)] + [(n, ctypes.c_size_t) for n in "peak now ppq pq pnq nq commit peakCommit".split()]

def show(path, script, size="700,460"):
    """-> output, picture (after "@"), peak commit in MB, processor seconds"""
    shot = os.path.join(out, "shot.png")
    if os.path.exists(shot): os.remove(shot)
    env = dict(os.environ, PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_SCALE="1", PLUTO_TEST_THEME="dark", TEMP=temp, TMP=temp)
    with open(os.path.join(out, "log.txt"), "wb") as f:
        p = subprocess.Popen([exe, "--snap", path, os.path.join(out, "end.png"), "--script", f"size:{size};wait:500;" + script.replace("@", "snap:" + shot)],
                             stdout=f, stderr=subprocess.STDOUT, env=env, cwd=out)
        try: p.wait(90)
        except subprocess.TimeoutExpired: p.kill(); p.wait()
    h, m, t = W.HANDLE(int(p._handle)), Memory(), [ctypes.c_uint64() for _ in range(4)]
    m.cb = ctypes.sizeof(m)
    ctypes.windll.kernel32.K32GetProcessMemoryInfo(h, ctypes.byref(m), m.cb)
    ctypes.windll.kernel32.GetProcessTimes(h, *[ctypes.byref(x) for x in t])
    text = open(os.path.join(out, "log.txt"), "rb").read().decode("utf-8", "replace")
    pic = Image.open(shot).convert("RGB") if os.path.exists(shot) else None
    return text, pic, m.peakCommit >> 20, (t[2].value + t[3].value) / 1e7

def area(pic, like):   # box of the pixels like this one below the title bar and the find bar
    b = pic.crop((0, 112, pic.width, pic.height))
    px = b.load()
    at = [(x, y) for y in range(b.height) for x in range(b.width) if all(abs(px[x, y][k] - like[k]) < 9 for k in range(3))]
    return (b, min(x for x, _ in at), min(y for _, y in at), max(x for x, _ in at), max(y for _, y in at)) if len(at) > 40 else None

HIT = (255, 152, 0)
def find(what): return f"ckey:f;type:{what};wait:700;@"

# Found text comes into view, also inside one long block and at the very end.
code = write("code.md", "# Title\n\n```\n" + "".join(f"line {i} of the code\n" for i in range(300)) + "```\n\nLast words here.\n")
words = write("words.txt", "First.\n" + " ".join(f"word{i}" for i in range(3000)) + "\nEnd.\n")
for name, file, what in (("a long code block", code, "line 250"), ("a long paragraph", words, "word1950"), ("the end", code, "Last words")):
    _, pic, _, _ = show(file, find(what))
    check("found text shows in " + name, pic and area(pic, HIT), "no highlight in view")

# Select all marks every line of a long paragraph, not only the first ones.
_, a, _, _ = show(words, "key:pgdn;key:pgdn;wait:500;@")
_, b, _, _ = show(words, "ckey:a;key:pgdn;key:pgdn;wait:500;@")
rows = [y for y in range(70, 440) if a.getpixel((28, y)) != b.getpixel((28, y))]
check("select all marks a long paragraph", len(rows) > 330, len(rows))

# Files that used to need a lot of memory or time for little text.
big = "| a | b | c | d | e | f | g | h |\n|--|--|--|--|--|--|--|--|\n" + "".join("|" + "|".join(f" cell {r} {c} " for c in range(8)) + "|\n" for r in range(8000))
_, pic, mb, _ = show(write("table.md", "# T\n\n" + big), find("cell 7000 3"))
check("a long Markdown table stays small", mb < 350, f"{mb} MB")
check("found text shows in a long table", pic and area(pic, HIT))
_, _, mb, _ = show(write("deep.json", "[" * 10000 + "]" * 10000), "wait:1000")
check("deeply nested JSON stays small", mb < 350, f"{mb} MB")
_, _, _, s = show(write("open.md", "[" * 120000 + "\n\n" + "*a " * 40000 + "\n\n" + "<a " * 40000 + "\n"), "wait:1500")
check("unclosed Markdown marks are quick", s < 4, f"{s:.1f} s")

# Nothing of the text gets lost or cut.
_, pic, _, _ = show(write("comment.md", "Before\n\n<!-- one --> kept\n\n<!-- a\nb --> tail\n"), find("tail"))
check("text after a comment is there", pic and area(pic, HIT) or pic and pic.getpixel((5, 5)) and any(pic.getpixel((x, y)) == HIT for x in range(30, 90) for y in range(48, 200)))
t, _, _, _ = show(write("sep.csv", "sep=;\r\nname;price,eur\r\nalpha;1,5\r\nbeta;2,5\r\n"), "action:info.toggle;wait:400;info")
check("sep= names the delimiter", "Delimiter = Semicolon" in t and "Header = name, price,eur" in t and "Rows = 2" in t, t)
# The index can finish a table much larger than the initial text sample.
# Check the complete count independently from a genuinely oversized record.
info = "action:info.toggle;wait:1000;info"
t, _, _, _ = show(write("wide.csv", "id,text\n" + "".join(f"{i},{'x' * 9000}\n" for i in range(1200))), info)
check("all rows indexed beyond the text sample",
      re.search(r"Rows = 1[^0-9\r\n]?200 rows\b", t) and "Source sample =" in t and "Shown = Complete rows within" not in t, t)
t, _, _, _ = show(write("oversize.csv", "id,text\n1,a\n2,b\n3," + "x" * (2 * 1024 * 1024) + "\n4,end\n"), info)
check("a table read in part says so",
      "Rows = First 2 rows" in t and "Shown = Complete rows within the preview limit" in t, t)

# Links: another computer is named before anything opens; the keyboard reaches them.
links = write("links.md", "[here](code.md)\n\n[web](https://example.com/a)\n\n[share](file://127.0.0.1/none/x.txt)\n")
t, _, _, _ = show(links, "key:f6;key:down;key:enter;key:down;key:enter;key:esc;key:f6")
check("links by keyboard", "Link: https://example.com/a" in t, t)
check("a link to another computer asks first", "Asks before opening \\\\127.0.0.1\\none\\x.txt" in t, t)

# The vertical thumb must stay the same size and move forward over mixed-height blocks.
table = "| A | B |\n|---|---|\n" + "".join(f"| {i} | value |\n" for i in range(27))
mixed = write("sections.md", "# Title\n\n" + table + "\n## Short\n\nHello\n\n## Next\n\n" + table + "\nEnd\n")
shots = [os.path.join(out, f"thumb{i}.png") for i in range(7)]
script = "snap:" + shots[0] + "".join(f";wheel:25%,25%,-480;wait:460;snap:{name}" for name in shots[1:])
show(mixed, script)
thumbs = []
for shot in shots:
    with Image.open(shot) as image:
        im = image.convert("RGB")
        ys = [y for y in range(49, im.height - 2) if im.getpixel((im.width - 11, y))[0] > 100]
        if ys: thumbs.append((min(ys), len(ys)))
check("stable Markdown thumb", len(thumbs) == len(shots) and max(h for _, h in thumbs) - min(h for _, h in thumbs) <= 2, thumbs)
tops = [t for t, _ in thumbs]
check("scrolling forward never moves the thumb back", tops and tops == sorted(tops) and tops[-1] > tops[0], tops)

def views(log):
    return [line.split()[1:] for line in log.splitlines() if line.strip().startswith("view ")]

t, _, _, _ = show(mixed, "view;drag:-10,20,-10,-4;wait:200;view;key:end;view;drag:-10,-20,-10,1;wait:200;view")
v = views(t)
check("thumb drag reaches both ends", len(v) == 4 and v[0] == v[3] and v[1] == v[2] and v[0] != v[1], v)
# Test mode prints Copy instead of touching the desktop clipboard.
for ext, body in [("md", "# Heading\n\n**bold**\n\n" + table), ("csv", 'a,b\n1,"two, three"\n'), ("tsv", "a\tb\n1\t2\n")]:
    path = write("switch." + ext, body)
    t, _, _, _ = show(path, "wheel:25%,25%,-360;wait:470;view;poke;wait:160;click:452,-43;click:50%,-43;wait:600;"
                            "view;click:452,-43;click:248,-43;wait:600;view")
    v = views(t)
    check(ext + " source and preview preserve the reading position", len(v) == 3 and len(v[1]) == 5 and len(v[0]) == 3 and v[0] == v[2], v)
    check(ext + " copies the original text in both views", t.replace("\r\n", "\n").count("copied = " + body) == 2)

for ext, body in [("txt", "Example"), ("cpp", "int n = 2;"), ("json", '{"a":[1,2,3]}')]:
    t, _, _, _ = show(write("plain." + ext, body), "poke;wait:160;click:401,-43")
    check(ext + " copy from text bar", "copied = " + body in t)

# Lists by keyboard: F6, arrows, Enter, Esc.
tree = os.path.join(out, "tree.zip")
with zipfile.ZipFile(tree, "w") as z:
    for n in ("docs/a.txt", "docs/deep/b.txt", "photo.txt", "read.txt"): z.writestr(n, n)
t, _, _, _ = show(tree, "key:f6;key:right;key:down;key:left;key:left;key:down;key:down;key:enter;wait:300")
check("archive list by keyboard", "Extracting read.txt" in t, t)
folder = os.path.join(out, "folder")
os.makedirs(folder, exist_ok=True)
for n in ("a.csv", "b.txt"): write(os.path.join("folder", n), "one,two\n1,2\n")
t, _, _, _ = show(folder, "wait:600;key:f6;key:down;key:enter;wait:900;key:home")
check("folder list by keyboard", "lain text" in t, t)

# PDF.
def pdf(name, objects):
    b, at = b"%PDF-1.4\n", {}
    for n, o in sorted(objects.items()): at[n] = len(b); b += b"%d 0 obj\n%s\nendobj\n" % (n, o)
    x, count = len(b), max(objects) + 1
    b += b"xref\n0 %d\n0000000000 65535 f \n" % count + b"".join(b"%010d 00000 %s \n" % (at.get(n, 0), b"n" if n in at else b"f") for n in range(1, count))
    return write(name, b + b"trailer<</Size %d/Root 1 0 R>>\nstartxref\n%d\n%%%%EOF" % (count, x))
def stream(s): return b"<</Length %d>>stream\n%s\nendstream" % (len(s), s)
def page(w, h, content, more=b""): return b"<</Type/Page/Parent 2 0 R/MediaBox[0 0 %d %d]/Contents %d 0 R/Resources<</Font<</F1 4 0 R>>>>%s>>" % (w, h, content, more)
FONT, ROOT = b"<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>", b"<</Type/Catalog/Pages 2 0 R>>"

mixed = pdf("mixed.pdf", {1: ROOT, 2: b"<</Type/Pages/Kids[3 0 R 6 0 R]/Count 2>>", 3: page(500, 250, 5), 4: FONT, 5: stream(b"BT /F1 24 Tf 40 190 Td (Alpha) Tj ET"),
                          6: page(300, 600, 7), 7: stream(b"BT /F1 24 Tf 40 540 Td (Bravo) Tj ET")})
_, pic, _, _ = show(mixed, "wait:500;" + find("Bravo"))
box = pic and area(pic, (255, 192, 129))
dark = box and sum(sum(box[0].getpixel((x, y))) < 420 for y in range(box[2], box[4]) for x in range(box[1], box[3]))
check("PDF: the mark lies on the found word", dark and dark > 60, f"{box and box[1:]} {dark}")

bad = pdf("bad.pdf", {1: ROOT, 2: b"<</Type/Pages/Kids[3 0 R 6 0 R]/Count 2>>", 3: page(500, 250, 5), 4: FONT, 5: stream(b"BT /F1 24 Tf 40 190 Td (Alpha) Tj ET"), 6: b"<</Type/None>>"})
_, _, _, s = show(bad, "wait:6000")
check("PDF: a page that can't be read is asked for once", s < 3, f"{s:.1f} s")

to = b"/Annots[<</Type/Annot/Subtype/Link/Rect[0 0 600 800]/Dest[6 0 R/XYZ 300 100 0]>>]"
turned = pdf("turned.pdf", {1: ROOT, 2: b"<</Type/Pages/Kids[3 0 R 6 0 R 8 0 R]/Count 3>>", 3: page(600, 800, 5, to), 4: FONT, 5: stream(b"BT /F1 24 Tf 60 720 Td (link) Tj ET"),
                            6: page(600, 800, 7, b"/Rotate 90"), 7: stream(b"1 0 0 rg 300 0 20 800 re f"), 8: page(600, 800, 5)})
_, pic, _, _ = show(turned, "wait:600;click:300,100;wait:900;@")
red = pic and [y for y in range(48, 250) if pic.getpixel((350, y)) == (255, 0, 0)]
check("PDF: a link to a turned page leads to its place", red and min(red) < 110, red)

# Bars fit a narrow window: the last button of the find bar can still be pressed.
for w in (360, 420, 480):
    _, pic, _, _ = show(code, find("line 7"), f"{w},460")
    _, shut, _, _ = show(code, f"ckey:f;type:line 7;wait:700;click:{w - 34},34;wait:400;@", f"{w},460")
    check(f"find bar at {w}: its close button works", pic and shut and area(pic, HIT) and not area(shut, HIT))

# What Office files say about themselves, with characters beyond the first 65,536.
word = os.path.join(out, "title.docx")
with zipfile.ZipFile(word, "w") as z:
    z.writestr("[Content_Types].xml", '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="xml" ContentType="application/xml"/></Types>')
    z.writestr("word/document.xml", '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p><w:r><w:t>x</w:t></w:r></w:p></w:body></w:document>')
    z.writestr("docProps/core.xml", '<cp:coreProperties xmlns:cp="c" xmlns:dc="d"><dc:title>Moon &#x1F319; &#X41;</dc:title></cp:coreProperties>')
t, _, _, _ = show(word, "action:info.toggle;wait:500;info")
check("Office title with an emoji", "Title = Moon \U0001F319 A" in t, t)

print("all view checks passed" if not fails else f"{len(fails)} failed")
sys.exit(bool(fails))
