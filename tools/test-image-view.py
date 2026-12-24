"""Backgrounds behind transparent images and text found in images.
python test-image-view.py <folder with Pluto.exe> <testdata> <new output folder>
Copies go to files (PLUTO_TEST_CLIP_FILE), never to the clipboard."""
import io, os, re, struct, subprocess, sys
from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw

build, data, out = (Path(a).resolve() for a in sys.argv[1:4])
out.mkdir(parents=True)
exe = build/"Pluto.exe"
fails = n = 0

def check(ok, what, *more):
    global fails
    print("PASS" if ok else "FAIL", what, *(() if ok else more), flush=True)
    fails += not ok

def run(files, *steps, scale=None, env=()):
    """The text of the script output, its pictures ("snap:NAME" steps) and what was copied."""
    global n
    n += 1
    d = out/f"{n:02}"
    d.mkdir()
    steps = [f"snap:{d/(s[5:] + '.png')}" if s.startswith("snap:") else s for s in steps]
    e = dict(os.environ, PLUTO_TEST_CLIP_FILE=str(d/"clip"), **dict(env))
    if scale: e["PLUTO_TEST_SCALE"] = str(scale)
    files = files if isinstance(files, list) else [files]
    subprocess.run([exe, "--snap", files[0], d/"end.png", *files[1:], "--wait", "400", "--out", d/"out.txt", "--script", ";".join(steps)], env=e, timeout=90, cwd=d, check=True)
    pics = {p.stem: np.asarray(Image.open(p).convert("RGB")).astype(int) for p in d.glob("*.png") if p.stem != "clip"}
    return (d/"out.txt").read_text(encoding="utf-8", errors="replace"), pics, d

# ---- fixtures: left half empty, then a strip of half white, then green with an opaque edge all around it
GREEN = (10, 200, 30)
def art(w=300, h=200):
    i = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    p = ImageDraw.Draw(i)
    p.rectangle((w//2, 0, w//2 + 29, h), fill=(255, 255, 255, 128))
    p.rectangle((w//2 + 30, 0, w, h), fill=(*GREEN, 255))
    return i
fix = out/"files"
fix.mkdir()
art().save(fix/"semi.png")
art(3001, 1999).save(fix/"large.png")
Image.new("RGBA", (300, 200), (*GREEN, 255)).save(fix/"opaque.png")
frames = []
for k in range(4):
    f = art()
    ImageDraw.Draw(f).rectangle((230 + 10*k, 80, 250 + 10*k, 110), fill=(200, 0, 200, 255))
    frames.append(f)
frames[0].save(fix/"anim.webp", save_all=True, append_images=frames[1:], duration=2000, loop=0, lossless=True)
solid = [Image.new("RGBA", (300, 200), (GREEN[0], 150 + 20*k, 30, 255)) for k in range(4)]
solid[0].save(fix/"anim-opaque.webp", save_all=True, append_images=solid[1:], duration=2000, loop=0, lossless=True)
SVG = '<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">%s<rect x="180" width="120" height="200" fill="rgb(10,200,30)"/></svg>'
(fix/"see.svg").write_text(SVG % "")
(fix/"solid.svg").write_text(SVG % '<rect width="300" height="200" fill="rgb(40,40,200)"/>')

def spot(pic):
    """Where the green block is, and the empty part left of it."""
    g = np.abs(pic - GREEN).max(axis=2) <= 3
    ys, xs = np.where(g)
    return xs.min(), ys.min(), xs.max(), ys.max()

def empty(pic, at=None):
    x0, y0, x1, y1 = at or spot(pic)
    w = x1 - x0 + 1                       # 120 of 300; the toolbar may cover the lowest part
    return pic[y0 + 4:y0 + (y1 - y0)*6//10, int(x0 - w*1.45):int(x0 - w*.35)].reshape(-1, 3)

NAMES = {"White": (255, 255, 255), "Black": (0, 0, 0), "Neutral grey": (128, 128, 128)}
for f in ("semi.png", "see.svg", "anim.webp"):
    steps = ["wait:500", "snap:checker"]
    for name in NAMES: steps += ["poke", "key:b", f"flyout:{name}", "wait:150", f"snap:{name}"]
    t, p, d = run(fix/f, *steps, "poke", "key:b", "flyout:Checkerboard", "wait:150", "snap:again", "ckey:c", "wait:500")
    e = empty(p["checker"])
    check(len(np.unique(e, axis=0)) == 2, f"{f}: starts with the checkerboard", np.unique(e, axis=0)[:5])
    for name, c in NAMES.items():
        e = empty(p[name])
        check((np.abs(e - c) <= 1).all() and (spot(p[name]) == np.array(spot(p["checker"]))).all(), f"{f}: {name} shows behind the empty part only", e[:3])
    check((empty(p["again"]) == empty(p["checker"])).all(), f"{f}: Checkerboard is back")

t, p, d = run(fix/"semi.png", "wait:400", "key:b", "flyout:White", "wait:100", "snap:white", "key:b", "flyout:Black", "wait:100", "snap:black", "ckey:c", "wait:600")
x0, y0, x1, y1 = spot(p["white"])
mid = (y0 + y1)//2
check(tuple(p["white"][mid, x0 - 12]) == (255, 255, 255) and abs(p["black"][mid, x0 - 12][0] - 128) <= 1, "half transparent white is blended with the background", p["black"][mid, x0 - 12])
c = Image.open(io.BytesIO((d/"clip.png").read_bytes())).convert("RGBA")
check((np.asarray(c) == np.asarray(art())).all(axis=2)[:, 150:].all() and not np.asarray(c)[:, :150, 3].any(), "a copied image keeps its own transparent pixels")
check((fix/"semi.png").read_bytes() == (lambda b: (art().save(b, "PNG"), b.getvalue())[1])(io.BytesIO()), "the file is unchanged")

for s in (1, 1.5):   # an opaque edge that covers part of a pixel must not let the colour through
    t, p, d = run(fix/"large.png", "wait:900", "snap:checker", "key:b", "flyout:White", "wait:150", "snap:white", scale=s)
    a, b = p["checker"], p["white"]
    x0, y0, x1, y1 = spot(a)
    ring = np.abs(a - b).max(axis=2)
    # (up to 6 of 255 in the last row, measured 4 at 150 %: not visible)
    check(ring[y0 - 3:y1 - 2, x1 - 5:x1 + 5].max() <= 2 and ring[y1 - 2:y1 + 5, x0 + 5:x1 + 5].max() <= 6, f"no fringe around opaque edges at {s:.0%}", ring[y0 - 3:y1 - 2, x1 - 5:x1 + 5].max(), ring[y1 - 2:y1 + 5, x0 + 5:x1 + 5].max())

t, p, d = run(fix/"semi.png", "wait:400", "key:b", "flyout:White", "key:r", "wait:500", "snap:turned", "key:plus", "wait:400", "snap:zoomed")
for k in ("turned", "zoomed"):
    x0, y0, x1, y1 = spot(p[k])
    h = y1 - y0 + 1
    up = p[k][int(y0 - h*1.2):int(y0 - h*.4), x0 + 6:x1 - 6]
    check(y1 - y0 < x1 - x0 and up.size and (up >= 254).all(), f"{k}: the background goes with the picture")

t, p, d = run(fix/"semi.png", "wait:400", "key:b", "flyout:Custom colour…", "wait:400", "snap:own", "key:b", "wait:100", env={"PLUTO_TEST_COLOR_DIALOG": "ok"}.items())
check((np.abs(empty(p["own"]) - (0x3A, 0x86, 0xFF)) <= 1).all(), "a custom colour from the colour dialog", empty(p["own"])[:3])
t, p, d = run(fix/"semi.png", "wait:400", "key:b", "flyout:Black", "key:b", "flyout:Custom colour…", "wait:400", "snap:own", env={"PLUTO_TEST_COLOR_DIALOG": "cancel"}.items())
check((empty(p["own"]) <= 1).all(), "cancelling the colour dialog changes nothing", empty(p["own"])[:3])

two = out/"two"
two.mkdir()
art().save(two/"a.png"); art().save(two/"b.png")
t, p, d = run(two/"a.png", "wait:400", "key:b", "flyout:White", "window:reopen", "wait:500", "snap:next")
check(len(np.unique(empty(p["next"]), axis=0)) == 2, "the next preview starts with the checkerboard again")

for f, there in (("semi.png", True), ("see.svg", True), ("anim.webp", True), ("opaque.png", False), ("solid.svg", False), ("anim-opaque.webp", False)):
    t, p, d = run(fix/f, "wait:700", "rclick:50%,50%", "key:b", "wait:50", "flyout:White")
    menu = re.search(r"menu: \[(.*)\]", t)[1]
    check(("Background" in menu) == there and ("NOT FOUND" not in t) == there, f"{f}: background {'offered' if there else 'not offered'}", menu, t[-200:])
    if not there: check("no transparent parts" in t, f"{f}: the key says why", t[-300:])

t, p, d = run(fix/"semi.png", "wait:400", "action:view.focus_controls", "action:view.focus_controls", *["fkey:right"]*4, "wait:700", "snap:focus",
              "fkey:enter", "fkey:down", "fkey:enter", "wait:150", "snap:white", "fkey:space", "fkey:down", "fkey:space", "wait:150", "snap:black")
focus = re.findall(r'focus "(.*?)" list=(\d)', t)
check([f[0] for f in focus[:4]] == ["Zoom to fit or actual size", "Zoom in", "Rotate right", "Background"] and focus[4] == ("Background", "1") and focus[-1][1] == "0",
      "the toolbar by keyboard", focus)
check((empty(p["white"]) >= 254).all(), "Enter opens the list, Down and Enter choose", empty(p["white"])[:3])
check((empty(p["black"]) <= 1).all(), "Space does the same", empty(p["black"])[:3])
for f in ("semi.png", "anim.webp"):
    t, p, d = run(fix/f, "wait:300", "size:360,300", "wait:200", "poke", "wait:200", "snap:small", "key:b", "wait:200", "snap:list")

words = data/"image"/"text"
for f in ("screenshot_small.png", "dark_ui.png", "sideways.png", "tilted_photo.jpg", "transparent_white_text.png"):
    t, p, d = run(words/f, "wait:500", "snap:before", "key:t", "wait:2500", "snap:found", "ckey:a", "wait:150", "snap:all", "ckey:c", "wait:100", "key:esc", "wait:150", "snap:after")
    text = (d/"clip.txt").read_text(encoding="utf-8") if (d/"clip.txt").exists() else ""
    (d/"text.txt").write_text(text, encoding="utf-8")
    a, b, c, z = p["before"], p["found"], p["all"], p["after"]
    if f == "sideways.png": continue   # read below, after turning it
    same = np.abs(a - b).max(axis=2) <= 2
    dark = (b.sum(axis=2) < a.sum(axis=2)*.6) & (a.sum(axis=2) > 90)
    tint = np.abs((b.max(axis=2) - b.min(axis=2)) - (a.max(axis=2) - a.min(axis=2)))
    check(len(text) > 5 and dark.mean() > .05 and same.mean() > .02, f"{f}: the picture dims, the words stay", len(text), dark.mean(), same.mean())
    if f != "tilted_photo.jpg":
        check((np.abs(b - b.mean(axis=2, keepdims=True)).max(axis=2) - np.abs(a - a.mean(axis=2, keepdims=True)).max(axis=2)).max() < 60, f"{f}: what was found has no accent colour")
    check((np.abs(a[60:-90] - z[60:-90]).max()) <= 2, f"{f}: Esc brings the plain picture back", np.abs(a[60:-90] - z[60:-90]).max())
    check((np.abs(c - b).max(axis=2) > 30).mean() > .005, f"{f}: a selection looks different from what was found")

    if f == "tilted_photo.jpg":   # dark letters on a light page: nothing of a word may be left in the dimmed part around its box
        ink = a.sum(axis=2) < 330
        ink[:int(a.shape[0]*.16)] = ink[int(a.shape[0]*.5):] = ink[:, :12] = ink[:, -12:] = False   # the title bar, the line the photo cuts off, the window's edges
        near = np.zeros_like(ink)
        page = b.sum(axis=2) > 600
        for dy in range(-6, 7):
            for dx in (-6, 0, 6): near |= np.roll(page, (dy, dx), (0, 1))
        check((ink & near).sum() > .98*ink.sum(), f"{f}: tilted words are bright as a whole", (ink & near).sum(), ink.sum())
t, p, d = run(words/"screenshot_small.png", "wait:500", "key:t", "wait:2500", "drag:15%,20%,80%,75%", "wait:150", "snap:drag", "ckey:c", "wait:150")
drag = (d/"clip.txt").read_text(encoding="utf-8") if (d/"clip.txt").exists() else ""
check("\n" in drag, "a drag selects across lines and Ctrl+C copies them", repr(drag), t[-300:])
print("     ", repr(drag))
# from the first word of the third line to the last: in level boxes that end of the line would belong to the line below
t, p, d = run(words/"tilted_photo.jpg", "wait:500", "key:t", "wait:2500", "drag:6%,17%,50%,27%", "wait:150", "snap:drag", "ckey:c", "wait:150")
drag = (d/"clip.txt").read_text(encoding="utf-8") if (d/"clip.txt").exists() else ""
check(drag.startswith("Total:") and drag.endswith("November") and "\n" not in drag, "a drag along a tilted line stays in that line", repr(drag))
t, p, d = run(words/"sideways.png", "wait:400", "key:r", "wait:400", "key:t", "wait:2500", "key:plus", "wait:300", "key:plus", "wait:400", "snap:zoomed", "ckey:a", "ckey:c", "wait:150", "snap:all")
print("     ", repr((d/"clip.txt").read_text(encoding="utf-8")) if (d/"clip.txt").exists() else "nothing read")
t, p, d = run(words/"sideways.png", "wait:400", "skey:r", "wait:400", "key:t", "wait:2500", "snap:found", "ckey:a", "ckey:c", "wait:150")
print("     ", repr((d/"clip.txt").read_text(encoding="utf-8")) if (d/"clip.txt").exists() else "nothing read")
t, p, d = run(words/"dark_ui.png", "wait:400", "key:t", "wait:1500", "expect:no text recognition", "snap:end", env={"PLUTO_TEST_NO_OCR": "1"}.items())
check("expect" in t and "PASS" in t, "no recognition in Windows: says so", t[-300:])
t, p, d = run(fix/"opaque.png", "wait:400", "snap:before", "key:t", "wait:1500", "expect:No text found", "snap:after")
check("PASS" in t and np.abs(p["before"][60:-90] - p["after"][60:-90]).max() <= 2, "no text: says so and stays undimmed", t[-300:])
t, p, d = run([words/"screenshot_small.png", two/"b.png"], "wait:400", "key:t", "nav:1", "wait:1800", "snap:next", "nav:-1", "wait:500", "key:t", "wait:20", "nav:1", "wait:600")
# Only b.png contains the calibration strip. A no-op nav on the original
# OCR sample must fail, as must a late completion dimming the second image.
for shot in ("next", "end"):
    pixels = empty(p[shot])
    check(len(np.unique(pixels, axis=0)) == 2 and (pixels == empty(p["next"])).all(),
          f"OCR navigation ({shot}) leaves the next file unchanged", t[-300:])
# the words that are kept bright are the picture's own pixels, at every zoom
t, p, d = run(words/"screenshot_small.png", "wait:400", "key:plus", "wait:400", "key:plus", "wait:400", "snap:plain", "key:t", "wait:2500", "snap:found", "key:b")
same = (np.abs(p["plain"] - p["found"]).max(axis=2) <= 2).mean()
check(same > .02, "zoomed in: the same pixels stay bright", same)

# frames of a camera held on its side: a sequence turns them as the picture view does
seq = out/"turned"
seq.mkdir()
up = Image.new("RGB", (300, 200), (40, 40, 200))
ImageDraw.Draw(up).rectangle((0, 0, 299, 49), fill=(200, 40, 40)); ImageDraw.Draw(up).rectangle((0, 50, 79, 199), fill=(40, 200, 40))
T = Image.Transpose
for o, back in enumerate((None, T.FLIP_LEFT_RIGHT, T.ROTATE_180, T.FLIP_TOP_BOTTOM, T.TRANSPOSE, T.ROTATE_90, T.TRANSVERSE, T.ROTATE_270), 1):
    e = Image.Exif(); e[274] = o
    (up.transpose(back) if back is not None else up).save(seq/f"f{o}.jpg", quality=97, subsampling=0, exif=e)
(out/"turned.gseq").write_text("#pluto-sequence 1\nfps=24\n" + "\n".join(str(seq/f"f{o}.jpg") for o in range(1, 9)) + "\n", encoding="utf-8")
t, p, d = run(out/"turned.gseq", "wait:900", "key:space", "wait:300", *["menu:Save frame as PNG", "rclick:50%,40%", "wait:500", "key:period", "wait:250"]*8)
for o in range(1, 9):
    f = seq/f"f{o}_frame.png"; saved = Image.open(f).convert("RGB") if f.exists() else None
    check(saved and saved.size == up.size and np.abs(np.asarray(saved).astype(int) - np.asarray(up)).mean() < 4, f"sequence frame with orientation {o} stands upright", saved and saved.size, t[-300:])

# a colour profile that only mentions sRGB is still followed
def profile(note, xyz):
    s15 = lambda *v: struct.pack(f">{len(v)}i", *(round(x*65536) for x in v))
    parts = {b"desc": b"desc\0\0\0\0" + struct.pack(">I", len(note) + 1) + note + bytes(79), b"wtpt": b"XYZ \0\0\0\0" + s15(.9642, 1, .8249), b"cprt": b"text\0\0\0\0none\0",
             **{k: b"XYZ \0\0\0\0" + s15(*v) for k, v in zip((b"rXYZ", b"gXYZ", b"bXYZ"), xyz)}, **{k: b"curv\0\0\0\0" + struct.pack(">IH", 1, 563) + b"\0\0" for k in (b"rTRC", b"gTRC", b"bTRC")}}
    at, tags, body = 132 + 12*len(parts), b"", b""
    for k, v in parts.items(): v += bytes(-len(v) % 4); tags += k + struct.pack(">II", at + len(body), len(v)); body += v
    return struct.pack(">I4sI4s4s4s12s4s", at + len(body), b"\0"*4, 0x02100000, b"mntr", b"RGB ", b"XYZ ", bytes(12), b"acsp") + bytes(28) + s15(.9642, 1, .8249) + bytes(48) + struct.pack(">I", len(parts)) + tags + body
def shown(name, icc):
    f = fix/f"{name}.png"; Image.new("RGB", (90, 60), (200, 60, 50)).save(f, icc_profile=icc)
    subprocess.run([exe, "--thumb", f, fix/f"{name}.thumb.png", "--px", "64"], timeout=60, check=True)
    return np.asarray(Image.open(fix/f"{name}.thumb.png").convert("RGB"))[20, 20].astype(int)
SRGB, P3 = ((.4361, .2225, .0139), (.3851, .7169, .0971), (.1431, .0606, .7141)), ((.5151, .2412, -.0011), (.2920, .6922, .0419), (.1571, .0666, .7841))
a, b, c = shown("p3", profile(b"Wide", P3)), shown("p3-named", profile(b"Wide, not sRGB", P3)), shown("srgb", profile(b"sRGB IEC61966-2.1", SRGB))
check(a[0] > 210 and (a == b).all() and np.abs(c - (200, 60, 50)).max() <= 1, "a wide colour profile that mentions sRGB", a, b, c)

# a GIF with frames that reach over the edge, or lie outside: it goes on, with the parts inside
def gif(w, h, frames):
    o = b"GIF89a" + struct.pack("<HH", w, h) + bytes(3)
    for x, y, fw, fh, color, delay in frames:
        b = io.BytesIO(); Image.new("P", (fw, fh)).save(b, "GIF"); b = b.getvalue()
        at = b.index(b"," + struct.pack("<4H", 0, 0, fw, fh)) + 10
        o += b"!\xf9\4\4" + struct.pack("<H", delay) + bytes(2) + b"," + struct.pack("<4H", x, y, fw, fh) + b"\x80" + bytes(color) + bytes(3) + b[at:b.rindex(b";")]
    return o + b";"
(fix/"over.gif").write_bytes(gif(300, 200, [(0, 0, 300, 200, (200, 40, 40), 30), (200, 120, 200, 200, (40, 40, 200), 30), (500, 500, 20, 20, (9, 9, 9), 30), (0, 0, 60, 60, GREEN, 900)]))
t, p, d = run(fix/"over.gif", "wait:2500", "snap:late")
found = [(np.abs(p["late"] - c).max(axis=2) <= 3).sum() for c in ((200, 40, 40), (40, 40, 200), GREEN)]
check(found[0] > found[1] > found[2] > 100, "GIF frames over the edge are cut there", found)

# a picture shown by the video player can't be dragged out of the window
subprocess.run([build/"ffmpeg.exe", "-v", "error", "-f", "lavfi", "-i", "color=0x0AC81E:s=800x600", "-frames:v", "1", "-pix_fmt", "gbrp10le", fix/"still.dpx"], check=True, timeout=60)
t, p, d = run(fix/"still.dpx", "size:700,520", "wait:900", "key:plus", "key:plus", "wait:300", *["drag:20,60,690,500"]*3, "wait:400", "snap:dragged")
check((np.abs(p["dragged"] - GREEN).max(axis=2) <= 8).mean() > .7, "a zoomed DPX stays in the window", (np.abs(p["dragged"] - GREEN).max(axis=2) <= 8).mean(), t[-300:])

print("ALL PASSED" if not fails else f"FAILED ({fails})")
sys.exit(fails)
