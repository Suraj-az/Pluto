"""What a picture keeps when it is saved or converted: its format, colours, profile, pages and private data.
Editor (--snap with PLUTO_EDIT_TEST) and the quick actions (--job), on pictures made here. usage: test-image-preservation.py <Pluto.exe> <new folder>"""
import hashlib, io, os, re, struct, subprocess, sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageCms

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
failed = []


def check(name, ok, *more):
    print("pass" if ok else "FAIL", name, *([] if ok else more), flush=True)
    if not ok: failed.append(name)


def edit(name, source, steps, replace=False):
    folder = root / ("run " + name)
    folder.mkdir()
    (folder / "steps.txt").write_text("\n".join(["waitjob", "wait:300", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{folder / 'steps.txt'}|{folder}", PLUTO_EDITS_DIR=str(folder / "recovery"),
               PLUTO_TEST_CLIPBOARD="1", TEMP=str(folder), TMP=str(folder))
    before = source.read_bytes()
    # (it ends as soon as the steps are done; FFmpeg runs at low priority, so a busy PC can take long)
    p = subprocess.run([exe, "--snap", source, folder / "host.png", "--wait", "170000", "--timeout", "170000"], cwd=folder, env=env, timeout=180)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    check(name, p.returncode == 0 and "done: 0 failure(s)" in log and "unknown command" not in log and (replace or before == source.read_bytes()), log[-1500:])
    return log


def job(action, source):
    report = root / "job.txt"
    report.unlink(missing_ok=True)
    p = subprocess.run([exe, "--job", action, source, "--out", report], env=dict(os.environ, PLUTO_JOB_TEST="1"), timeout=60)
    text = report.read_text(encoding="utf-8")
    outs = [Path(x) for x in re.findall(r"^output: (.+)$", text, re.M)]
    return p.returncode, outs, text


def profile(space=b"RGB "):
    """Display P3 primaries (or one grey curve), gamma 2.2"""
    s15 = lambda *v: b"".join(struct.pack(">i", round(x * 65536)) for x in v)
    curve = b"curv\0\0\0\0" + struct.pack(">IH", 1, 563) + b"\0\0"
    tags = [(b"desc", b"desc\0\0\0\0" + struct.pack(">I", 5) + b"Test\0" + b"\0" * 79), (b"cprt", b"text\0\0\0\0none"), (b"wtpt", b"XYZ \0\0\0\0" + s15(.9642, 1, .8249))]
    if space == b"RGB ":
        for c, v in zip("rgb", ((.51512, .2412, -.00105), (.29198, .69225, .04189), (.1571, .06657, .78407))):
            tags += [(c.encode() + b"XYZ", b"XYZ \0\0\0\0" + s15(*v)), (c.encode() + b"TRC", curve)]
    else: tags.append((b"kTRC", curve))
    at, table, data = 132 + 12 * len(tags), b"", b""
    for name, d in tags:
        d += b"\0" * (-len(d) % 4)
        table += name + struct.pack(">II", at + len(data), len(d))
        data += d
    head = struct.pack(">I4xI4s4s4s6H4s", at + len(data), 0x02400000, b"mntr", space, b"XYZ ", 2024, 1, 1, 0, 0, 0, b"acsp") + b"MSFT" + b"\0" * 24 + s15(.9642, 1, .8249)
    return head.ljust(128, b"\0") + struct.pack(">I", len(tags)) + table + data


def seen(path, at=(300, 150)):
    """the colour a colour-managed viewer shows"""
    with Image.open(path) as im:
        icc, rgb = im.info.get("icc_profile"), im.convert("RGB")
    if icc: rgb = ImageCms.profileToProfile(rgb, ImageCms.ImageCmsProfile(io.BytesIO(icc)), ImageCms.createProfile("sRGB"))
    return rgb.getpixel(at)


near = lambda a, b, by=6: max(abs(x - y) for x, y in zip(a, b)) <= by
noise = Image.fromarray(np.random.default_rng(1).integers(0, 255, (30, 40, 3), dtype="uint8")).resize((800, 600), 3)
P3 = profile()

# Pictures without a profile whose files only name a colour space: WebP, AVIF and most camera JPEGs.
camera = Image.Exif()
camera[271], camera[316] = "Camera", "Owner's phone"
camera.get_ifd(0x8769).update({40961: 1, 40962: 800, 40963: 600})
camera.get_ifd(0x8825).update({1: "N", 2: (59., 20., 0.)})
plain = {"camera.jpg": dict(exif=camera, quality=95), "plain.webp": {}, "plain.avif": {}}
steps = []
for name, kw in plain.items():
    noise.save(root / name, **kw)
    steps += [f"quick:image|{root / name}|{root / (name + '.' + f)}|format={f}" for f in ("png", "webp", "avif", "jpg", "tif")]
edit("convert pictures without a profile", root / "camera.jpg", steps)
for name in plain:
    for f in ("png", "webp", "avif", "jpg", "tif"):
        with Image.open(root / f"{name}.{f}") as im: check(f"{name} to {f}", im.size == (800, 600))
for name in ("plain.webp", "plain.avif"):
    edit("replace " + name, root / name, ["x:rotate_right", "answer:replace", "save", "waitjob", "expect:dirty=0"], True)
    with Image.open(root / name) as im: check(name + " replaced", im.size == (600, 800) and im.format in ("WEBP", "AVIF"))

# A wide-gamut photo looks the same in every format, with or without a place for its profile.
wide = Image.new("RGB", (400, 300), (60, 170, 80))
steps = []
for name in ("wide.jpg", "wide.png"):
    wide.save(root / name, icc_profile=P3, **({"quality": 98} if name.endswith("jpg") else {}))
    steps += [f"quick:image|{root / name}|{root / (name + '.' + f)}|format={f}" for f in ("jpg", "png", "tif", "webp", "avif", "bmp", "jp2")]
edit("convert wide-gamut pictures", root / "wide.jpg", steps)
want = seen(root / "wide.png")
check("the fixture is wide-gamut", not near(want, (60, 170, 80), 12), want)
for name in ("wide.jpg", "wide.png"):
    for f in ("jpg", "png", "tif", "webp", "avif", "bmp", "jp2"):
        check(f"{name} colours in {f}", near(seen(root / f"{name}.{f}"), want), seen(root / f"{name}.{f}"), want)
    for f in ("jpg", "png", "tif"):
        with Image.open(root / f"{name}.{f}") as im: check(f"{name} keeps its profile in {f}", im.info.get("icc_profile") == P3)

# Correcting the perspective keeps the look too.
edit("perspective of a wide-gamut picture", root / "wide.png", ["tool:Crop", "press:Correct perspective", "waitjob", "expect:windows=2", "wait:300",
     "x:corner 0 40 30", "x:corner 1 360 30", "x:corner 2 390 290", "x:corner 3 10 290", "waitjob", f"saveas:{root / 'straight.png'}", "waitjob"])
check("perspective keeps the colours", near(seen(root / "straight.png", (100, 100)), want), seen(root / "straight.png", (100, 100)), want)

# A profile of another colour space never describes RGB pixels.
Image.new("L", (300, 200), 120).save(root / "grey.jpg", icc_profile=profile(b"GRAY"))
swop = Path(os.environ["SystemRoot"], "System32/spool/drivers/color/RSWOP.icm").read_bytes()   # part of Windows
Image.new("CMYK", (300, 200), (200, 40, 0, 30)).save(root / "print.jpg", icc_profile=swop)
edit("convert grey and print pictures", root / "grey.jpg",
     [f"quick:image|{root / n}.jpg|{root / n}.{f}|format={f}" for n in ("grey", "print") for f in ("png", "tif")])
for n in ("grey", "print"):
    for f in ("png", "tif"):
        with Image.open(root / f"{n}.{f}") as im: check(f"{n} {f} has no foreign profile", im.mode == "RGB" and not im.info.get("icc_profile"), im.mode)

# Private data goes, the size a camera wrote follows the picture.
edit("private data", root / "camera.jpg", [f"quick:image|{root / 'camera.jpg'}|{root / 'clean.jpg'}|format=jpg,strip=1,scale=0.5",
                                            f"quick:image|{root / 'camera.jpg'}|{root / 'half.jpg'}|format=jpg,scale=0.5"])
with Image.open(root / "clean.jpg") as im:
    x = im.getexif()
    check("no camera, phone or place", not x.get(271) and not x.get(316) and not x.get_ifd(0x8825) and b"Owner" not in (root / "clean.jpg").read_bytes(), dict(x))
with Image.open(root / "half.jpg") as im:
    x = im.getexif().get_ifd(0x8769)
    check("size in the EXIF", (x.get(40962), x.get(40963)) == im.size == (400, 300), x.get(40962), im.size)

# A file with several pages is only ever copied.
pages = [Image.new("RGB", (300, 200), c) for c in ("red", "green", "blue")]
pages[0].save(root / "pages.tif", save_all=True, append_images=pages[1:])
log = edit("several pages", root / "pages.tif", ["x:motion", "x:rotate_right", "answer:cancel", "save", "wait:200", f"saveas:{root / 'one.tif'}", "waitjob"])
check("it says so", "first of 3 pages" in log and "fresh=1" in log, log[-900:])
with Image.open(root / "one.tif") as im: check("the copy is the first page", im.size == (200, 300) and im.n_frames == 1)

# Quick actions: one result line instead of a silent loss, and nothing bigger called compressed.
frames = [Image.new("RGB", (200, 100), (i * 30, 80, 200)) for i in range(8)]
frames[0].save(root / "moving.gif", save_all=True, append_images=frames[1:], duration=100)
code, outs, text = job("image.half", root / "moving.gif")
check("animation: first picture only, and said", code == 0 and len(outs) == 1 and "It has 8 pictures. Only the first one was used." in text, text)
noise.save(root / "low.jpg", quality=20)
code, outs, text = job("image.compress", root / "low.jpg")
check("already small", code == 0 and not outs and "Already small" in text and not list(root.glob("low (*")), text)
noise.save(root / "high.jpg", quality=98)
code, outs, text = job("image.compress", root / "high.jpg")
check("compressed", code == 0 and len(outs) == 1 and outs[0].stat().st_size < (root / "high.jpg").stat().st_size, text)
mine = root / "high (resized).jpg.part"
mine.write_text("mine")
code, outs, text = job("image.half", root / "high.jpg")
check("a file named .part stays", code == 0 and mine.read_text() == "mine" and outs == [root / "high (resized).jpg"], text)
clip = root / "low.mp4"
subprocess.run([exe.with_name("ffmpeg.exe"), "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=6", "-f", "lavfi", "-i", "sine=d=6",
                "-c:v", "libx264", "-crf", "42", "-c:a", "aac", "-b:a", "48k", clip], check=True, timeout=60)
for level in ("high", "balanced", "small"):
    code, outs, text = job("video." + level, clip)
    check(f"video.{level}: smaller or said", code == 0 and (all(o.stat().st_size < clip.stat().st_size for o in outs) if outs else "Already small" in text), text)

# What a Replace loses is in the question.
Image.fromarray((np.arange(40000, dtype="uint16").reshape(200, 200) * 1)).save(root / "deep.png")
for name, said in (("deep.png", "8 bits per colour"), ("print.jpg", "become RGB"), ("wide.png", None)):
    log = edit("question " + name, root / name, ["x:question", "x:rotate_right", "answer:cancel", "save", "wait:200"])
    ask = re.search(r"question: (.*)", log)[1]
    check(name + ": the question", said in ask if said else not ask.strip(), ask)

print("FAILED: " + ", ".join(failed) if failed else "all passed")
sys.exit(bool(failed))
