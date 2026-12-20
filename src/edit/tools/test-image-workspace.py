"""Run with a local Pluto.exe and a fresh output folder (Pillow)."""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys

from PIL import Image, ImageChops, ImageDraw, ImageOps

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
print("Pluto SHA-256", hashlib.sha256(exe.read_bytes()).hexdigest(), flush=True)


def session(source, name, steps):
    folder = root / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(["waitjob", "wait:300"] + steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_EDITS_DIR=str(folder / "recovery"), TEMP=str(folder), TMP=str(folder))
    before = hashlib.sha256(source.read_bytes()).digest()
    proc = subprocess.run([exe, "--snap", source, folder / "host.png", "--wait", "55000", "--timeout", "55000"],
                          cwd=folder, env=env, timeout=60)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert hashlib.sha256(source.read_bytes()).digest() == before, name
    assert proc.returncode == 0 and "done: 0 failure(s)" in log, (name, proc.returncode, log[-1000:])
    assert not re.search("FAIL|TIMEOUT|unknown command", log), log
    print("pass", name, flush=True)
    return log


def save(file):
    return [f"saveas:{root / file}", "waitjob"]


def pixels(file):
    with Image.open(file) as im:
        return im.convert("RGB")


def chart(w, h):
    im = Image.new("RGB", (w, h), "#b24225")
    draw = ImageDraw.Draw(im)
    draw.rectangle((w // 2, 0, w, h // 2), fill="#377fbe")
    draw.rectangle((0, h // 2, w // 2, h), fill="#39a058")
    draw.rectangle((w // 2, h // 2, w, h), fill="#ffd132")
    return im


photo = root / "photo.png"
chart(1201, 803).save(photo)
tools = ["Select and move", "Crop and rotate", "Adjust colours", "Pen", "Highlighter", "Line", "Arrow",
         "Rectangle", "Ellipse", "Text", "Redact", "Resize", "Background and padding", "Save options"]
steps = []
for theme in ("light", "dark"):
    for width, height in ((720, 480), (900, 620), (1440, 900)):
        steps += [f"theme:{theme}", f"testsize:{width},{height}", "tool:Select", "x:fit", "expect:overflow",
                  f"snap:{theme}-{width}.png"]
for i, name in enumerate(tools):
    steps += ["menu:" + name, "skey:F10", "expect:tool=" + name, "expect:overflow"]
    if name in ("Highlighter", "Line", "Arrow", "Rectangle", "Ellipse", "Text", "Background and padding"):
        steps += ["menu:" + name, "rail:More"]
    else:
        steps += ["rail:" + name]
    steps += ["expect:tool=" + name]
steps += ["rail:Resize", "focus:Width", "type:73", "expect:field=Width=73", "key:F4", "expect:inspector=0",
          "expect:dirty=0", "snap:collapsed.png", "statusclick:Properties", "expect:inspector=1",
          "expect:field=Width=73", "expect:dirty=0", "key:escape", "rail:Pen", "set:Mark up=Arrow",
          "expect:tool=Arrow", "drag:0.32,0.34,0.58,0.47", "expect:objects=1", "x:info", "key:F4",
          "key:F4", "expect:objects=1", "x:info", "key:Z", "wait:300", "x:info", "snap:selection.png"]
log = session(photo, "workspace", steps)
views = re.findall(r"sel (\d+) \| zoom ([\d.]+)", log)
assert len(views) == 3 and views[0] == views[1] and views[1][0] != "0" and float(views[2][1]) > float(views[1][1]), views

large = root / "large.jpg"
chart(8000, 6000).save(large, quality=94)
steps = ["testsize:900,620", "x:rotate_right", "x:adj:saturation=-100", "wait:300", "x:info"]
for i, key in enumerate(("0", "1", "minus")):
    steps += [f"key:{key}", "wait:350", "x:info", f"snap:edit{i}.png", "keydown:Y", "expect:original=1",
              f"snap:raw{i}.png", "keyup:Y", "expect:original=0", "wait:100", f"snap:again{i}.png", "x:info"]
steps += ["statusdown:Original", "expect:original=1", "statusrelease", "expect:original=0",
          "statusdown:Original", "viewcapturelost", "expect:original=0", "keydown:Y", "viewblur",
          "expect:original=0", "keydown:Y", "key:escape", "expect:original=0", "expect:dirty=1",
          "undo", "undo", "expect:dirty=0", "x:info"]
log = session(large, "original", steps)
proxies = [float(p) for p in re.findall(r"proxy ([\d.]+) \| out", log)]
zooms = [float(z) for z in re.findall(r"sel \d+ \| zoom ([\d.]+)", log)]
assert proxies and max(proxies) <= 3072 / 8000 + .001, proxies
assert len(zooms) == 8 and len(set(zooms[1:7:2])) == 3 and zooms[1:7:2] == zooms[2:7:2], zooms
for i in range(3):
    def sample(tag):
        im = pixels(root / "original" / f"{tag}{i}.png")
        return im.crop((int(im.width * .18), int(im.height * .3), int(im.width * .57), int(im.height * .7)))
    assert ImageChops.difference(sample("edit"), sample("raw")).getbbox(), i
    assert not ImageChops.difference(sample("edit"), sample("again")).getbbox(), i
print("pass view pixels and zoom", zooms, "proxy", proxies, flush=True)

# Verify both the displayed source dimensions and the actual saved image.
for orient in range(1, 9):
    source = root / f"exif{orient}.jpg"
    meta = Image.Exif()
    meta[274] = orient
    chart(127, 103).save(source, quality=100, subsampling=0, exif=meta)
    name = f"oriented{orient}.png"
    with Image.open(source) as raw:
        upright = ImageOps.exif_transpose(raw)
    expected = upright.crop((11, 7, 96, 80))
    log = session(source, f"orient-{orient}", ["tool:Crop", "set:Left=11", "set:Top=7", "set:Width=85",
                  "set:Height=73", "x:crop_box", "press:Apply", "expect:size=85x73", "undo", "expect:dirty=0",
                  f"expect:size={upright.width}x{upright.height}", "redo", "expect:size=85x73", *save(name)])
    assert "box 11,7 85x73 output 85x73" in log, log
    actual = pixels(root / name)
    assert actual.size == expected.size
    for xy in ((3, 3), (81, 3), (3, 69), (81, 69)):
        error = max(abs(a - b) for a, b in zip(expected.getpixel(xy), actual.getpixel(xy)))
        assert error <= 6, (orient, xy, expected.getpixel(xy), actual.getpixel(xy))

log = session(photo, "ratio", ["testsize:900,620", "rail:Crop and rotate", "set:Aspect ratio=Custom",
              "set:Ratio width=9", "set:Ratio height=16", "set:Width=360", "x:crop_box", "snap:ratio.png",
              "key:Z", "wait:300", "x:info", "press:Swap orientation", "set:Height=360", "x:crop_box",
              "press:Right", "x:crop_box", "set:Height=480", "x:crop_box", "press:Apply",
              "expect:size=270x480", "undo", "expect:size=803x1201", "undo", "expect:dirty=0",
              "redo", "redo", "expect:size=270x480", *save("ratio.png")])
sizes = re.findall(r"box \d+,\d+ (\d+x\d+) output", log)
assert sizes == ["360x640", "640x360", "360x640", "270x480"], sizes
assert pixels(root / "ratio.png").size == (270, 480)

border = root / "border.png"
im = Image.new("RGBA", (103, 79))
im.paste(chart(101, 77), (1, 1))
im.save(border)
log = session(border, "trim", ["tool:Crop", "press:Trim transparent edges", "waitjob", "x:crop_box",
              "expect:dirty=0", "snap:trim.png", "press:Right", "x:crop_box", "press:Apply",
              "expect:size=77x101", "undo", "expect:size=79x103", "undo", "expect:dirty=0", "redo", "redo",
              *save("trimmed.png")])
assert "box 1,1 101x77" in log and "box 1,1 77x101" in log, log
expect = chart(101, 77).transpose(Image.Transpose.ROTATE_270)
trimmed = pixels(root / "trimmed.png")
assert trimmed.size == expect.size
for xy in [(0, 0), (0, 100), (76, 0), (76, 100)]:
    assert expect.getpixel(xy) == trimmed.getpixel(xy), (xy, expect.getpixel(xy), trimmed.getpixel(xy))

blank = root / "blank.png"
Image.new("RGBA", (31, 55)).save(blank)
log = session(blank, "empty", ["tool:Crop", "press:Trim transparent edges", "waitjob", "x:crop_box",
              "press:Apply", "expect:dirty=0", "expect:size=31x55"])
assert "fully transparent" in log and "box 0,0 31x55" in log, log

sparse = root / "sparse.png"
im = Image.new("RGBA", (617, 391))
im.putpixel((102, 134), (255, 0, 0, 1))
im.putpixel((180, 240), (0, 255, 0, 255))
im.save(sparse)
log = session(sparse, "sparse", ["tool:Crop", "press:Right", "x:flip_h", "press:Trim transparent edges",
              "waitjob", "x:crop_box", "key:escape", "x:crop_box", "press:Apply", "expect:size=391x617"])
assert "box 134,102 107x79" in log and "box 0,0 391x617" in log, log

log = session(photo, "padded", ["x:pad:margin=10", "tool:Crop", "set:Angle=7", "set:Width=301",
              "set:Height=203", "x:crop_box", "press:Apply", "expect:size=361x263",
              *save("padded.png"), "keydown:Y", "expect:original=1", "keyup:Y", *save("same.png")])
assert "output 361x263" in log, log
a, b = pixels(root / "padded.png"), pixels(root / "same.png")
assert a.size == (361, 263) and not ImageChops.difference(a, b).getbbox()

# Rotate an off-centre chart crop, zoom to source pixels and hold Original.
# The viewport should still be over the blue region (upper right before rotation).
log = session(photo, "focal", ["testsize:900,620", "tool:Crop", "press:Right", "set:Left=510",
              "set:Top=700", "set:Width=240", "set:Height=300", "press:Apply", "expect:size=240x300",
              "x:adj:saturation=-100", "wait:250", "key:1", "wait:300", "keydown:Y", "snap:focal.png",
              "keyup:Y", "expect:original=0", "expect:size=240x300"])
focal = pixels(root / "focal" / "focal.png")
rgb = focal.getpixel((round(focal.width * .385), round(focal.height * .55)))
assert max(abs(x - y) for x, y in zip(rgb, (55, 127, 190))) <= 2, rgb

log = session(photo, "preset", ["tool:Crop", "set:Aspect ratio=9:16", "set:Width=225",
              "x:crop_box", "press:Reset", "x:crop_box", "expect:dirty=0",
              "set:Width=1", "set:Height=1", "set:Left=1200", "set:Top=802", "x:crop_box",
              "press:Apply", "expect:size=1x1", *save("pixel.png")])
assert "225x400 output 225x400" in log and "box 0,0 1201x803" in log and "box 1200,802 1x1" in log, log
assert pixels(root / "pixel.png").getpixel((0, 0)) == (255, 209, 50)

# Send Escape before job completion is dispatched, even on a fast decoder.
sheet = root / "sheet.png"
im = Image.new("RGBA", (4096, 3072))
im.putpixel((3000, 2700), (0, 255, 0, 255))
im.save(sheet)
del im
log = session(sheet, "cancel-scan", ["tool:Crop", "presscancel:Trim transparent edges", "waitjob",
              "x:crop_box", "expect:dirty=0", "press:Trim transparent edges", "waitjob", "x:crop_box",
              "press:Apply", "expect:size=1x1", "undo", "expect:dirty=0"])
assert "cancel requested" in log and "box 0,0 4096x3072" in log and "box 3000,2700 1x1" in log, log

print("PASS image workspace, comparison, orientation, numeric crop, rotation, alpha and save checks")
