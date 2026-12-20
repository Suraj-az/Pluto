"""Pass Pluto.exe and a fresh output directory. Requires Pillow."""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

from PIL import Image, ImageDraw, ImageChops

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
print("Pluto SHA-256", hashlib.sha256(exe.read_bytes()).hexdigest(), flush=True)


def session(name, source, steps, scale=None):
    folder = root / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1120,760", "theme:dark", "wait:300"] + steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_TEST_IMAGE_DUMP="1", PLUTO_EDITS_DIR=str(folder / "recovery"), TEMP=str(folder), TMP=str(folder))
    for key in ("PLUTO_TEST_CLIPBOARD_FAIL", "PLUTO_TEST_IMAGE_DIB"):
        env.pop(key, None)
    if scale:
        env["PLUTO_TEST_SCALE"] = str(scale)
    before = hashlib.sha256(source.read_bytes()).digest()
    proc = subprocess.run([exe, "--snap", source, folder / "host.png", "--wait", "55000", "--timeout", "55000"],
                          cwd=folder, env=env, timeout=60)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert hashlib.sha256(source.read_bytes()).digest() == before
    assert proc.returncode == 0 and "done: 0 failure(s)" in log, (name, proc.returncode, log[-1500:])
    assert not re.search("FAIL|TIMEOUT|unknown command", log), log
    print("session passed", name, flush=True)
    return log


def save(file):
    return [f"saveas:{root / file}", "waitjob"]


def objects(log):
    result = []
    for line in log.splitlines():
        match = re.search(r"selection (\d+) \| (\d+:.*)", line)
        if match:
            items = {}
            for obj in match[2].split(" | "):
                key, kind, step, rest = obj.split(":")
                lock, bounds = rest.split(" [")
                items[int(key)] = (kind, int(step), int(lock), tuple(float(n) for n in bounds.rstrip("]").split(",")))
            result.append((int(match[1]), items))
    return result


def rgba(path):
    with Image.open(root / path) as im:
        return im.convert("RGBA")


def compare(name, output):
    im = rgba(output)
    png = rgba(f"{name}/clipboard.png")
    assert png.size == im.size and png.tobytes() == im.tobytes()
    raw = (root / name / "clipboard.dib").read_bytes()
    assert struct.unpack_from("<IiiHHI", raw) == (124, im.width, -im.height, 1, 32, 3)
    assert struct.unpack_from("<4I", raw, 40) == (0xff0000, 0xff00, 0xff, 0xff000000)
    assert raw[124:] == im.tobytes("raw", "BGRA")
    print("both clipboard formats match", output, im.size, flush=True)


source = root / "screen.png"
image = Image.new("RGB", (1000, 700), "#eef1f6")
draw = ImageDraw.Draw(image)
for y in (100, 275, 450):
    draw.rounded_rectangle((60, y, 940, y+140), 14, fill="white")
    draw.rounded_rectangle((195, y+91, 405, y+103), 6, fill="#d5ddea")
    draw.rounded_rectangle((790, y+48, 910, y+92), 6, fill="#0067c0")
image.save(source)
label = "Choose the destination · 日本語 · Καλημέρα · résumé"
log = session("steps", source, [
    "tool:Numbered step", "click:0.14,0.22", "set:Label=Open a photo", "set:Label size=22",
    "click:0.14,0.47", f"set:Label={label}", "click:0.14,0.72", "set:Label=Save a copy",
    "x:objects", "snap:steps.png", "tool:Resize", "set:Width=500", *save("labels.png"),
    "tool:Select", "x:select:0", "press:Bring to front", "x:objects", "x:select:0", "press:Delete",
    "x:objects", "press:Draw", "set:Mark up=Numbered step", "press:Renumber steps", "x:objects",
    "undo", "x:objects", "undo", "undo", "x:objects", "x:select:2", "set:Step number=12",
    "ckey:D", "x:objects", "undo", "x:objects"])
records = [items for count, items in objects(log)]
assert [[item[1] for item in record.values()] for record in records] == [
    [1, 2, 3], [2, 3, 1], [3, 1], [1, 2], [3, 1], [1, 2, 3], [1, 2, 12, 13], [1, 2, 12]], records
assert list(records[0]) == list(records[5]) == list(records[-1])
im = rgba("labels.png")
assert im.size == (500, 350)
for key, (_, _, _, (l, t, r, b)) in records[0].items():
    # Include the wrapped label in the saved bounds, not only the badge.
    assert 0 < l < r < 1000 and 0 < t < b < 700
    if key == 2:
        assert b-t > 50
    red = [(x, y) for y in range(int(t/2)-4, int(b/2)+5) for x in range(500)
           if im.getpixel((x, y))[0] > 175 and im.getpixel((x, y))[1] < 85]
    assert red and abs(min(x for x, y in red)-l/2) < 3 and abs(max(x for x, y in red)-r/2) < 3
    assert abs(min(y for x, y in red)-t/2) < 3 and abs(max(y for x, y in red)-b/2) < 3

log = session("arrange", source, [
    "tool:Numbered step", "click:0.15,0.2", "click:0.42,0.47", "click:0.71,0.79", "tool:Select",
    "cclick:0.15,0.2", "x:objects", "canceldrag:0.15,0.2,0.25,0.29", "x:objects",
    "drag:0.15,0.2,0.25,0.29", "x:objects", "undo", "x:objects", "redo", "press:Top",
    "x:objects", "snap:arrange.png", "press:Duplicate", "x:objects", "undo", "expect:objects=3",
    "x:select:1", "press:Lock", "x:objects", "drag:0.42,0.47,0.15,0.9", "key:Delete", "x:objects",
    "press:Unlock", "key:Right", "x:objects", "undo", "press:Delete", "expect:objects=2", "undo",
    "expect:objects=3", "tool:Crop", "set:Width=900", "press:Apply", "x:objects", "undo", "x:objects"])
rec = objects(log)
a, cancel, move, undone, aligned, copies, locked, still, unlocked, cropped, restored = rec
assert a[0] == 2 and a == cancel == undone
for key in (1, 3):
    dx, dy = (move[1][key][3][i] - a[1][key][3][i] for i in (0, 1))
    assert abs(dx-100) < 3 and abs(dy-63) < 3
assert move[1][2] == a[1][2] and aligned[1][1][3][1] == aligned[1][3][3][1]
assert copies[0] == 2 and len(copies[1]) == 5
assert locked == still and locked[1][2][2] == 1 and unlocked[1][2][2] == 0
assert abs(unlocked[1][2][3][0] - locked[1][2][3][0] - 1) < .2
assert list(cropped[1]) == list(restored[1]) == [1, 2, 3]

log = session("privacy", source, [
    "tool:Redact", "set:Style=Black box", "drag:0.3,0.3,0.7,0.7", "tool:Rectangle", "set:Fill=Filled",
    "drag:0.2,0.2,0.8,0.8", "tool:Select", "x:deselect", "click:0.5,0.5", "x:info", "press:Send to back",
    *save("back.png"), "x:select:1", "press:Bring to front", *save("front.png"),
    "tool:Redact", "x:deselect", "set:Style=Blur", "drag:0.36,0.36,0.68,0.68", "tool:Select",
    "click:0.50,0.50", "x:info", "ckey:C", "waitjob", *save("overlap.png")])
assert re.findall(r"objs \d+ sel (\d+)", log) == ["1", "1"]
for name in ("back.png", "front.png", "overlap.png"):
    assert rgba(name).getpixel((500, 350)) == (0, 0, 0, 255)
compare("privacy", "overlap.png")

log = session("spotlight", source, [
    "tool:Spotlight", "drag:0.1,0.12,0.45,0.35", "drag:0.61,0.62,0.93,0.89",
    "tool:Callout", "drag:0.79,0.74,0.55,0.52", "set:Label=Choose this button",
    "x:objects", "snap:callout.png", "tool:Select", "press:Copy image", "waitjob", *save("focus.png")])
focus = rgba("focus.png")
assert focus.getpixel((240, 152))[:3] == image.getpixel((240, 152))
assert focus.getpixel((700, 510))[:3] == image.getpixel((700, 510))
assert focus.getpixel((30, 30))[0] < 140 and focus.getpixel((550, 370))[1] < 150
compare("spotlight", "focus.png")

stamp = root / "stamp.png"
logo = Image.new("RGBA", (160, 100))
d = ImageDraw.Draw(logo)
d.rectangle((25, 15, 134, 84), fill=(0, 200, 0, 128))
d.rectangle((65, 40, 94, 59), fill=(255, 80, 0, 255))
logo.save(stamp)
empty = root / "empty.png"
Image.new("RGBA", (400, 300)).save(empty)
log = session("alpha", empty, [
    "x:rotate_right", "wait:350", f"dropfile:{stamp}", "waitjob", "x:objects", "expect:objects=1",
    "tool:Text", "click:0.1,0.18", "type:Logo", "key:escape", "tool:Select", "ckey:C", "waitjob",
    "expect:dirty=1", *save("alpha.png"), "x:select:0", "press:Delete", "x:select:0", "press:Delete",
    "expect:objects=0", "x:clip_test:busy", "ckey:C", "waitjob", "x:clip_test:png", "ckey:V", "waitjob",
    "expect:objects=1", *save("paste.png"), "undo", "expect:objects=0", "x:clip_test:dib", "press:Paste image",
    "waitjob", "expect:objects=1", *save("dib.png"), "undo", "expect:objects=0", "redo", "expect:objects=1"])
assert "clipboard busy" in log.lower()
compare("alpha", "alpha.png")
alpha = rgba("alpha.png")
assert alpha.size == (300, 400)
assert alpha.getpixel((150, 200)) == (255, 80, 0, 255)
assert alpha.getpixel((115, 200))[3] == 128 and alpha.getpixel((20, 200))[3] == 0
assert alpha.crop((25, 45, 125, 100)).getbbox()
for name in ("paste.png", "dib.png"):
    # Reimport converts straight alpha back to 8-bit premultiplied BGRA.
    # Both raw clipboard payloads were already checked byte for byte above.
    diff = ImageChops.difference(rgba(name), alpha).getextrema()
    assert diff[3] == (0, 0) and all(peak <= 1 for _, peak in diff[:3]), (name, diff)
assert rgba("paste.png").tobytes() == rgba("dib.png").tobytes()

huge = root / "oversize.png"
Image.new("RGBA", (4097, 1)).save(huge)
bad = root / "bad.png"
bad.write_bytes(b"not an image")
log = session("rejected", source, [
    "ckey:V", "waitjob", "expect:objects=0", f"dropfile:{bad}", "waitjob", "expect:objects=0",
    f"dropfile:{huge}", "waitjob", "expect:objects=0", "expect:dirty=0", "tool:Crop", "set:Width=980",
    "ckey:C", "expect:dirty=0", "key:escape", "tool:Select", f"dropfile:{stamp}", "waitjob",
    "expect:objects=1", "x:objects", "drag:0.50,0.50,0.30,0.40", "x:objects", "undo", "x:objects",
    "undo", "expect:dirty=0", "tool:Resize", "set:Width=5000", "ckey:C", "waitjob", "undo", "expect:dirty=0"])
a, b, c = objects(log)
assert a == c and a != b and "Artwork limit" in log and "Copy supports" in log
assert not (root / "rejected" / "clipboard.png").exists()

log = session("caption", source, [
    "tool:Numbered step", "click:0.15,0.24", "set:Label=Private", "focus:Label", "ckey:C", "key:Enter",
    "tool:Text", "click:0.1,0.7", "ckey:V", "key:escape", "expect:text=Private", "expect:objects=2",
    "tool:Select", "ckey:C", "waitjob", "tool:Text", "click:0.1,0.9", "ckey:V", "key:escape",
    "expect:objects=3", "tool:Select", "presscancel:Copy image", "waitjob", "expect:objects=3"])
assert "cancel requested" in log
for scale in (1, 1.5, 2):
    tag = f"dpi-{int(100*scale)}"
    log = session(tag, source, [
        "testsize:900,620", "theme:light", "tool:Numbered step", "click:0.13,0.24", "set:Label=Start",
        "click:0.12,0.72", "set:Label=Finish", "tool:Select", "cclick:0.13,0.24", "x:objects",
        "press:Left", "drag:0.12,0.72,0.32,0.72", "x:objects", "snap:aligned.png", "tool:Crop",
        "set:Left=35", "set:Width=950", "press:Apply", "wait:350", "x:objects", "undo", "x:objects"], scale)
    initial, moved, crop, reverted = objects(log)
    assert initial[0] == moved[0] == 2 and moved[1] == reverted[1]
    for key in (1, 2):
        assert abs(moved[1][key][3][0] - crop[1][key][3][0] - 35) < .25
        assert abs(moved[1][key][3][0] - initial[1][2][3][0] - 200) < 4

# Duplicates share immutable pixels. Undo/Redo retains the two original buffers.
big = root / "budget.png"
Image.new("RGBA", (2048, 2048), (1, 2, 3, 80)).save(big)
log = session("budget", source, [
    f"dropfile:{big}", "waitjob", "expect:objects=1", "press:Duplicate", "expect:objects=2",
    f"dropfile:{big}", "waitjob", "expect:objects=3", "undo", "expect:objects=2",
    f"dropfile:{stamp}", "waitjob", "expect:objects=2", "redo", "expect:objects=3",
    "undo", "undo", "undo", "expect:dirty=0"])
assert "32 MiB limit" in log

photo = root / "oriented.jpg"
meta = Image.Exif()
meta[274] = 6
logo.convert("RGB").save(photo, exif=meta, quality=95)
log = session("oriented", source, [
    "tool:Redact", "set:Style=Black box", "drag:0.48,0.48,0.52,0.52",
    f"dropfile:{photo}", "waitjob", "x:objects", "press:Bring to front", "press:Copy image", "waitjob",
    *save("oriented.png")])
box = objects(log)[0][1][2][3]
assert abs(box[2] - box[0] - 100) < .5 and abs(box[3] - box[1] - 160) < .5
compare("oriented", "oriented.png")
assert rgba("oriented.png").getpixel((500, 350)) == (0, 0, 0, 255)
print("PASS numbered steps, arrangement, privacy ordering, artwork and clipboard")
