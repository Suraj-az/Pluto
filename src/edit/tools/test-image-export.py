"""Use a development Pluto.exe and a new scratch directory."""
from pathlib import Path
import hashlib
import os
import random
import re
import struct
import subprocess
import sys
import time

from PIL import Image, ImageDraw, PngImagePlugin

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
print("Pluto SHA-256", hashlib.sha256(exe.read_bytes()).hexdigest(), flush=True)


def run(name, original, steps, change=None, replace=False, **options):
    folder = root / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(["waitjob", "theme:dark", "testsize:1120,810", "wait:350"] + steps),
                      encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{original}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_TEST_IMAGE_DUMP="1", PLUTO_EDITS_DIR=str(folder / "recovery"), TEMP=str(folder), TMP=str(folder))
    env.update(options)
    before = original.read_bytes()
    deadline = time.monotonic() + 60
    with subprocess.Popen([exe, "--snap", original, folder / "host.png", "--wait", "55000", "--timeout", "55000"],
                          cwd=folder, env=env) as proc:
        try:
            if change:
                while not (folder / "ready.png").exists():
                    assert time.monotonic() < deadline-10 and proc.poll() is None
                    time.sleep(.03)
                change()
            proc.wait(timeout=max(.01, deadline-time.monotonic()))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert proc.returncode == 0 and "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command", log), (name, log[-1500:])
    if not change and not replace:
        assert before == original.read_bytes()
    assert not list(root.rglob(".pluto-save-*"))
    print("pass", name, flush=True)
    return log


def save(filename):
    return [f"saveas:{root / filename}", "waitjob"]


def read(filename):
    with Image.open(root / filename) as img:
        return img.convert("RGBA")


photo = root / "tones.png"
tones = Image.new("RGB", (640, 360))
draw = ImageDraw.Draw(tones)
for i, rgb in enumerate([(0, 0, 0), (48, 48, 48), (128, 128, 128), (208, 208, 208), (255, 255, 255),
                         (184, 121, 88), (236, 191, 152), (45, 121, 171)]):
    draw.rectangle([80*i, 0, 80*i+79, 259], fill=rgb)
for x in range(640):
    draw.line([x, 260, x, 359], fill=(x*255//639,)*3)
tones.save(photo)
idle = ["wait:650", "waitjob", "x:inspection"]
log = run("light", photo, ["tool:Adjust", "set:Shadows=25", "set:Shadows=60", "set:Highlights=-60",
    *idle, "snap:adjust.png", *save("light.png"), "tool:Adjust", "press:Reset light", *save("neutral.png")])
assert re.search(r"inspection 1 bins 64", log), log[-1500:]
light = read("light.png")
# The centre row crosses all eight flat swatches. Ignore their antialiased edges.
preview = read("light/adjust.png")
row = [preview.getpixel((x, preview.height//2))[:3] for x in range(preview.width)]
cursor = 0
for idx in range(8):
    swatch = light.getpixel((80*idx+40, 100))[:3]
    def near(pixel):
        return max(abs(x-y) for x, y in zip(pixel, swatch)) <= 2
    while cursor+12 <= len(row) and not all(near(pixel) for pixel in row[cursor:cursor+12]):
        cursor += 1
    assert cursor+12 <= len(row), (idx, swatch)
    cursor += 12
assert light.getpixel((120, 100))[0] > 54 and light.getpixel((280, 100))[0] < 202
assert read("neutral.png").tobytes() == read("tones.png").tobytes()
ramp = [light.getpixel((x, 301))[0] for x in range(640)]
assert ramp[0] <= 1 and ramp[-1] >= 254 and all(a <= b+1 for a, b in zip(ramp, ramp[1:]))
run("colour", photo, ["tool:Adjust", "set:Starting point=Warm portrait", "set:Temperature=50", "set:Tint=20",
    *save("warm.png"), "press:Reset colour", *save("plain.png"), "set:Sharpen=30", "press:Reset detail",
    "set:Starting point=Brighten", "press:Reset all", *save("reset.png")])
r, g, b, a = read("warm.png").getpixel((200, 100))
assert r > g > b and a == 255
for path in ("plain.png", "reset.png"):
    assert read(path).tobytes() == read("tones.png").tobytes()

portrait = root / "portrait.png"
base = Image.new("RGBA", (200, 400), (12, 164, 88, 255))
ImageDraw.Draw(base).rectangle([60, 100, 139, 180], fill=(0, 0, 0, 0))
base.save(portrait)
canvas = ["tool:Background", "set:Canvas width=601", "set:Canvas height=401", "set:Horizontal=Right",
          "set:Background=Transparent", "expect:size=601x401"]
run("align", portrait, canvas + [*save("right.png"), "set:Horizontal=Left", *save("left.png"),
    "set:Canvas height=601", "expect:size=601x601", "set:Margin=5", "set:Corner radius=30",
    "set:Soft shadow=1", *save("square.png"), "undo", *save("clear.png")])
right, left = read("right.png"), read("left.png")
assert right.size == left.size == (601, 401)
assert right.getpixel((20, 60))[3] == left.getpixel((580, 60))[3] == 0
assert right.getpixel((580, 60)) == left.getpixel((20, 60)) == (12, 164, 88, 255)
assert read("square.png").size == (601, 601)
assert read("square.png").tobytes() != read("clear.png").tobytes()
assert read("clear.png").getpixel((0, 0))[3] == 0
mixed = root / "mixed.plutoimage"
log = run("mixed", portrait, canvas + ["set:Margin=8", "set:Background=Gradient", "x:pad:color=113355",
    "x:pad:end=EDCAA8", "set:Corner radius=18", "set:Soft shadow=1", "wait:450", "snap:canvas.png",
    "tool:Adjust", "set:Starting point=Soft contrast", "set:Temperature=14", "set:Tint=-8",
    f"x:project_write:{mixed}", "waitjob", "expect:dirty=0", *save("mixed.png"), "ckey:C", "waitjob"])
assert struct.unpack_from("<I", mixed.read_bytes(), 4)[0] == 3
run("restore", portrait, [f"x:project_read:{mixed}", "waitjob", "expect:size=601x401", *save("restored.png"),
    "tool:Save options", "set:Width=1202", "expect:size=1202x802", "undo", "expect:size=601x401"])
original = read("mixed.png")
for path in ("mixed/clipboard.png", "restored.png"):
    assert original.tobytes() == read(path).tobytes(), path
assert original.getpixel((2, 2))[0] < 25 and original.getpixel((598, 398))[0] > 230
run("tiles", portrait, canvas + ["set:Canvas width=4201", "set:Canvas height=2111", "set:Horizontal=Centre",
    "set:Background=Gradient", "x:pad:color=000000", "x:pad:end=FFFFFF", "set:Soft shadow=1", *save("tiles.png")])
large = read("tiles.png")
assert large.size == (4201, 2111)
for x, y in [(4096, 500), (15, 1996), (10, 2048)]:
    assert max(abs(large.getpixel((x, y))[c] - large.getpixel((x-1, y-1))[c]) for c in range(3)) <= 2

# The sample estimate is approximate. Check size uses the actual full encoder.
noise = root / "noise.png"
Image.frombytes("RGB", (640, 480), random.Random(75).randbytes(640*480*3)).save(noise)
jpeg = ["tool:Save options", "set:Format=JPEG image", "set:Quality=92", "set:Fit in=100 KB"]
log = run("fit", noise, jpeg + [*idle, "press:Check size", "waitjob", "x:inspection", "snap:export.png",
    "expect:dirty=0", *save("fit.jpg")])
measured = re.search(r"Measured · ([\d.]+) KB", log)
assert measured and abs(float(measured[1]) - (size := (root / "fit.jpg").stat().st_size) / 1024) < .51 and size <= 102400, log[-1250:]
assert read("fit.jpg").size == (640, 480)
log = run("miss", noise, jpeg + ["set:Fit in=Custom size", "set:Largest size=10", "press:Check size",
    "waitjob", "x:inspection", *save("too-big.jpg"), "expect:dirty=0"])
assert log.count("Target missed") >= 2 and not (root / "too-big.jpg").exists(), log[-1300:]
log = run("alpha", portrait, canvas + ["tool:Save options", "set:Format=JPEG image", *idle, "snap:opaque.png",
    *save("white.jpg"), "set:Format=PNG image", "press:Check size", "waitjob", *save("alpha.png")])
assert min(read("white.jpg").getpixel((100, 200))[:3]) > 249
assert read("alpha.png").tobytes() == right.tobytes()
log = run("webp", noise, ["tool:Save options", "set:Format=WebP image", "set:Fit in=100 KB",
    "press:Check size", "waitjob", *save("fit.webp")])
assert (root / "fit.webp").stat().st_size <= 102400 and read("fit.webp").size == (640, 480)
log = run("missing-encoder", photo, ["tool:Save options", "set:Format=JPEG image", *save("missing.jpg")],
          PLUTO_TEST_IMAGE_NO_ENCODER="1")
assert "Encoder unavailable" in log and not (root / "missing.jpg").exists()
log = run("cancel", noise, jpeg + ["set:Width=480", *save("cancel.jpg"), "expect:dirty=1"],
          PLUTO_TEST_IMAGE_CANCEL_FINAL="1")
assert "save cancelled" in log.lower() and not (root / "cancel.jpg").exists()
collision = root / "other.png"
collision.write_bytes(b"keep me")
run("collision", photo, ["tool:Save options", "answer:cancel", *save("other.png")])
assert collision.read_bytes() == b"keep me"
changed = root / "changed.png"
changed.write_bytes(photo.read_bytes())
log = run("changed", changed, ["tool:Save options", "snap:ready.png", "wait:1600", "waitjob",
    *save("stale.png")], change=lambda: changed.write_bytes(portrait.read_bytes()))
assert "Original changed" in log and not (root / "stale.png").exists()
# Check the shared copy, not only the staging input and clipboard.
run("share", portrait, [f"x:project_read:{mixed}", "waitjob", "tool:Select",
    f"nextsaveas:{root / 'handoff.png'}", "answer:ok", "tool:Save options", "press:Share-ready copy",
    "waitjob", "expect:windows=2", "save", "waitjob", "x:result"])
shared = read(next(root.glob("handoff (share).*")))
assert shared.size == original.size
for pt in [(2, 2), (598, 398), (500, 260), (100, 160)]:
    assert max(abs(a-b) for a, b in zip(original.getpixel(pt), shared.getpixel(pt))) <= 6

tagged = root / "tagged.png"
meta = PngImagePlugin.PngInfo()
meta.add_text("Comment", "SOURCE_PRIVATE_FIELD")
tones.save(tagged, pnginfo=meta)
log = run("metadata", tagged, ["tool:Save options", "set:Remove location and camera data=on",
    "set:Author=StudioExample", "press:Check size", "waitjob", *save("stripped.png")])
raw = (root / "stripped.png").read_bytes()
assert b"SOURCE_PRIVATE_FIELD" not in raw and b"StudioExample" in raw
measured = float(re.search(r"Measured · ([\d.]+) KB", log)[1])
assert abs(measured - len(raw) / 1024) < 0.01, (measured, len(raw))
run("vertical", photo, ["tool:Background", "set:Canvas width=501", "set:Canvas height=501",
    "set:Background=Transparent", "set:Vertical=Bottom", *save("bottom.png"), "set:Vertical=Top",
    *save("top.png"), "set:Canvas height=1", "expect:size=501x501"])
assert read("bottom.png").getpixel((250, 3))[3] == read("top.png").getpixel((250, 498))[3] == 0
assert read("bottom.png").getpixel((250, 498))[3] == read("top.png").getpixel((250, 3))[3] == 255
# A hidden or abandoned inspector must never poll. On return a single
# fresh sample is sufficient, regardless of the time spent idle.
log = run("idle", photo, ["tool:Adjust", "set:Contrast=14", "key:F4", "expect:inspector=0",
    *idle, "key:F4", "expect:inspector=1", *idle, *idle, "tool:Save options", "tool:Select", *idle])
assert re.findall(r"inspection (\d+) bins (\d+)", log) == [("0", "0"), ("1", "64"), ("1", "64"), ("1", "0")]

# Overwrite only this disposable PNG. Subsequent saves still render from the
# private original, avoiding double application of the first quarter turn.
replace = root / "replace.png"
replace.write_bytes(photo.read_bytes())
log = run("overwrite", replace, ["x:rotate_right", "answer:ok", "save", "waitjob", "expect:dirty=0",
    "x:rotate_right", "answer:ok", "save", "waitjob", "expect:dirty=0"], replace=True)
assert read("replace.png").tobytes() == read("tones.png").transpose(Image.Transpose.ROTATE_180).tobytes()
assert not list((root / "overwrite").rglob("original-*.png"))
print("PASS colour, canvas, project compatibility, file sizes and safe publication")
