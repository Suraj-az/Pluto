"""Run with a private development Pluto.exe and a new scratch folder."""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time
import zlib
from PIL import Image, ImageDraw, ImageFont, PngImagePlugin

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
print("Pluto SHA-256", hashlib.sha256(exe.read_bytes()).hexdigest(), flush=True)


def session(name, source, steps, after_ready=None, **options):
    folder = root / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1060,740", "wait:300"] + steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_TEST_IMAGE_DUMP="1", PLUTO_EDITS_DIR=str(folder / "recovery"), TEMP=str(folder), TMP=str(folder))
    env.update(options)
    before = hashlib.sha256(source.read_bytes()).digest()
    cmd = [exe, "--snap", source, folder / "host.png", "--wait", "55000", "--timeout", "55000"]
    deadline = time.monotonic() + 60
    with subprocess.Popen(cmd, cwd=folder, env=env) as proc:
        try:
            if after_ready:
                while not (folder / "ready.png").exists():
                    assert proc.poll() is None and time.monotonic() < deadline - 10, name
                    time.sleep(.04)
                after_ready()
            proc.wait(timeout=max(.01, deadline - time.monotonic()))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    if name == "source-missing":
        assert not source.exists() and hashlib.sha256((root / "away.png").read_bytes()).digest() == before
    else:
        assert hashlib.sha256(source.read_bytes()).digest() == before
    assert proc.returncode == 0 and "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command", log), (name, log[-2100:])
    assert "DUMMY" not in log.upper() and "ORCHARD" not in log.upper()
    print("pass", name, flush=True)
    return log


def save(file):
    return [f"saveas:{root / file}", "waitjob"]


def rgba(path):
    with Image.open(root / path) as im:
        return im.convert("RGBA")


image = Image.new("RGBA", (1000, 640), "white")
d = ImageDraw.Draw(image)
font = ImageFont.truetype(os.path.join(os.environ["WINDIR"], "Fonts", "arial.ttf"), 48)
d.text((180, 140), "DUMMY PERSON", font=font, fill="black")
d.text((180, 350), "123 ORCHARD ROAD", font=font, fill="black")
meta = PngImagePlugin.PngInfo()
meta.add_text("Comment", "TEST_ORIGINAL_METADATA")
src = root / "document.png"
image.transpose(Image.Transpose.ROTATE_90).save(src, pnginfo=meta)

rotate = ["tool:Crop", "press:Right", "set:Left=60", "set:Top=40", "set:Width=860", "set:Height=530",
          "press:Apply", "wait:350", "tool:Redact", "key:1", "wait:300"]
scan = ["press:Find text", "waitjob", "wait:300", "x:review"]
log = session("unavailable", src, rotate + scan + ["expect:objects=0", "press:Black box", "drag:0.1,0.1,0.3,0.4",
                                                    "expect:objects=1"], PLUTO_TEST_NO_OCR="1")
assert "recognition unavailable" in log
log = session("ocr", src, rotate + scan + ["snap:line.png", "press:Cover line", "expect:objects=1", "undo", "x:review",
    "expect:objects=0", "key:0", "wait:350", *scan, "press:Cover line", "press:Skip", "expect:objects=1",
    "press:Preview output", "waitjob", "x:review", "snap:preview.png", "press:Copy image", "waitjob",
    "key:escape", "tool:Select", f"nextsaveas:{root / 'masked.png'}", "answer:ok", "tool:Save options", "press:Share-ready copy",
    "waitjob", "expect:windows=2", "save", "waitjob", "x:result"])
assert "review 0 lines 0" in log and "review 1 lines 0" in log
boxes = re.findall(r"review 0 lines 2 box ([\d.,]+)", log)
assert len(boxes) == 2 and boxes[0] == boxes[1], boxes
for path in ["masked.png", "ocr/clipboard.png", next(root.glob("masked (share).*"))]:
    im = rgba(path)
    assert im.size == (860, 530)
    assert im.getpixel((280, 130)) == (0, 0, 0, 255) and im.getpixel((280, 310)) == (255, 255, 255, 255)
    assert b"TEST_ORIGINAL_METADATA" not in (root / path).read_bytes()
assert rgba("masked.png").tobytes() == rgba("ocr/clipboard.png").tobytes()


# A project binds to the source by digest, even after an ordinary flattened save.
project = root / "review.plutoimage"
backup = root / "review.plutoimage.recovery"
stamp = root / "stamp.png"
Image.new("RGBA", (96, 72), (40, 164, 180, 136)).save(stamp)
edit = rotate + [
    "press:Black box", "drag:0.10,0.16,0.65,0.31", "tool:Numbered step", "click:0.17,0.8",
    "set:Label=Private ★ café", "set:Step number=8", "tool:Select", "press:Lock",
    f"dropfile:{stamp}", "waitjob", "expect:objects=3", "press:Duplicate",
    "tool:Adjust", "set:Contrast=6", "tool:Resize", "set:Width=688", "tool:Image project",
    f"x:project_write:{project}", "waitjob", "x:project_status", "expect:dirty=0", "snap:project.png"]
log = session("save", src, edit + [*save("flat.png"), "tool:Select", "x:select:2", "key:Right",
    *save("newer.png"), "expect:dirty=1", "undo", "expect:dirty=0", "x:objects"])
assert "Editable project saved" in log and "recovery 0 available 0" in log
saved = project.read_bytes()
assert saved[:4] == b"PIMG" and hashlib.sha256(saved[:-32]).digest() == saved[-32:]
assert not backup.exists() and not any(root.glob("*.recovery"))
assert b"TEST_ORIGINAL_METADATA" not in saved
for name in ["flat.png", "newer.png"]:
    pixels = (root / name).read_bytes()
    assert b"PIMG" not in pixels and "Private".encode("utf-16le") not in pixels
    assert b"TEST_ORIGINAL_METADATA" not in pixels

moved = root / "renamed.png"
moved.write_bytes(src.read_bytes())
read = [f"x:project_read:{project}", "waitjob", "x:project_status", "expect:dirty=0", "expect:objects=4"]
log = session("resume", moved, read + ["x:objects", "snap:resume.png", "ckey:C", "waitjob", "tool:Select",
    f"nextsaveas:{root / 'linked.png'}", "answer:ok", "tool:Save options", "press:Share-ready copy", "waitjob", "expect:windows=2",
    "save", "waitjob", "x:result"])
assert "Editable project opened" in log and ":Numbered step:8:1" in log
for out in ["resume/clipboard.png", "linked.png"]:
    assert rgba("flat.png").tobytes() == rgba(out).tobytes(), out
assert max(rgba(next(root.glob("linked (share).*"))).getpixel((220, 110))[:3]) < 10
assert project.read_bytes() == saved and not backup.exists()

changed = root / "changed.png"
bytes_in = bytearray(moved.read_bytes())
i = bytes_in.index(b"TEST_ORIGINAL_METADATA")
# Keep a decodable, same-size PNG with a different metadata field and valid CRC.
bytes_in[i] = ord("Z")
k = bytes_in.index(b"tEXt")
end = k + 4 + int.from_bytes(bytes_in[k-4:k], "big")
bytes_in[end:end+4] = zlib.crc32(bytes_in[k:end]).to_bytes(4, "big")
changed.write_bytes(bytes_in)
log = session("changed", changed, [*read[:3], "expect:objects=0", "expect:dirty=0"])
assert "unchanged original" in log and "project 0" in log
log = session("interrupt", src, read + ["tool:Select", "x:select:2", "key:Right", "save", "waitjob", "expect:dirty=1"],
              PLUTO_TEST_PROJECT_INTERRUPT="1")
assert "Interrupted before project publication" in log and project.read_bytes() == saved
assert not list(root.glob(".pluto-save-*"))

# The v1 fixture is synthetic. There was no previously shipped project format.
simple = root / "plain.plutoimage"
session("plain", src, ["x:rotate_right", f"x:project_write:{simple}", "waitjob", "expect:dirty=0", *save("plain.png")])
plain = simple.read_bytes()


def checked(data):
    return data + hashlib.sha256(data).digest()


legacy = root / "legacy.plutoimage"
legacy.write_bytes(checked(plain[:4] + struct.pack("<I", 1) + plain[8:12] + plain[44:-32]))
log = session("legacy", src, [f"x:project_read:{legacy}", "waitjob", "expect:size=1000x640", *save("legacy.png")])
assert "Editable project opened" in log and rgba("plain.png").tobytes() == rgba("legacy.png").tobytes()
bad = {"truncated": saved[:-20], "version": checked(saved[:4]+struct.pack("<I", 77)+saved[8:-32]),
       "flags": checked(saved[:8]+struct.pack("<I", 16)+saved[12:-32]), "trailing": checked(saved[:-32]+b"replace"),
       "checksum": saved[:-1]+bytes([saved[-1]^1])}
reject = []
for stem, payload in bad.items():
    filename = root / f"{stem}.plutoimage"
    filename.write_bytes(payload)
    reject += [f"x:project_read:{filename}", "waitjob", "expect:objects=0", "expect:dirty=0"]
large = root / "oversize.plutoimage"
with large.open("wb") as f:
    f.truncate((48 << 20) + 1)
reject.extend([f"x:project_read:{large}", "waitjob", "expect:objects=0"])
log = session("reject", src, reject + [f"x:project_read:{root / 'missing.plutoimage'}", "waitjob",
                                     f"x:project_write:{project}", "waitjob", "expect:dirty=0"])
assert log.count("unsupported image project") == len(bad) + 1 and "Project missing" in log
assert "existing file was kept" in log and project.read_bytes() == saved

recover_on = ["set:Recover this session=1", "tool:Select", "x:select:2", "key:Right", "expect:dirty=1"]
tick = ["x:project_tick", "waitjob", "x:project_status"]
log = session("clean-close", src, read + recover_on + tick)
assert "available 1 owned 1" in log and not backup.exists() and project.read_bytes() == saved
log = session("disable", src, read + recover_on + tick + ["tool:Image project", "set:Recover this session=0",
    "waitjob", "x:project_status"])
assert "Recovery discarded" in log and "recovery 0 available 0" in log and not backup.exists()
log = session("off", src, read + recover_on[1:] + tick)
assert "recovery 0 available 0" in log and not backup.exists()


# A close arriving while Save a copy checks the destination must still ask
# about the unsaved project, even after it finishes writing the flat PNG.
log = session("close-export", src, read + recover_on + tick + ["answer:cancel",
    f"saveasclose:{root / 'during-close.png'}", "waitjob", "expect:windows=1", "expect:dirty=1",
    "x:project_status", "answer:Discard changes", "close", "wait:450"])
assert "Save changes to the image project?" in log and "-> Cancel" in log and "-> Discard changes" in log
assert rgba("during-close.png").tobytes() == rgba("newer.png").tobytes()
assert project.read_bytes() == saved and not backup.exists()

# Two snapshots, then a real Ctrl+S replacement. Only the saved project changes.
copy = root / "replace.plutoimage"
copy.write_bytes(saved)
log = session("replace", src, [f"x:project_read:{copy}", "waitjob"] + recover_on + tick
    + ["key:Right", *tick, "ckey:S", "waitjob", "expect:dirty=0", "x:project_status"])
assert log.count("available 1 owned 1") == 2 and "recovery 1 available 0 owned 0" in log
assert saved != copy.read_bytes() and not list(root.glob("*.recovery"))


# Exercise real file changes during an open edit, using only disposable files.
paused = ["snap:ready.png", "wait:2000"]
missing = root / "removed.png"
missing.write_bytes(src.read_bytes())
away = root / "away.png"


def remove_source():
    missing.rename(away)


def replace_project():
    copy.write_bytes(b"saved elsewhere")


log = session("source-missing", missing, [*paused, *read[:3], "expect:objects=0", "expect:dirty=0"],
              after_ready=remove_source)
assert "Original missing or changed" in log and project.read_bytes() == saved
log = session("writer-conflict", src, [f"x:project_read:{copy}", "waitjob", "x:rotate_right",
    *paused, "save", "waitjob", "expect:dirty=1"], after_ready=replace_project)
assert "Project not published" in log and copy.read_bytes() == b"saved elsewhere"
assert not list(root.glob(".pluto-save-*"))


def simulate_exit(name):
    # Kill only this disposable test process after its own debounced snapshot has been committed.
    folder = root / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(["waitjob", *read, *recover_on, "wait:40000"]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_EDITS_DIR=str(folder / "recovery"), TEMP=str(folder), TMP=str(folder))
    with subprocess.Popen([exe, "--snap", src, folder / "host.png", "--wait", "55000", "--timeout", "55000"],
                          cwd=folder, env=env) as proc:
        try:
            deadline = time.monotonic()+25
            while time.monotonic() < deadline and proc.poll() is None:
                if backup.exists():
                    time.sleep(.35)
                    break
                time.sleep(.05)
            assert backup.exists() and proc.poll() is None
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    assert backup.stat().st_size <= 48 << 20 and project.read_bytes() == saved


simulate_exit("exit-1")
snapshot = backup.read_bytes()
backup.write_bytes(checked(snapshot[:12] + bytes(32) + snapshot[44:-32]))
log = session("wrong-parent", src, read + ["press:Recover as copy", "waitjob", "expect:dirty=0", "x:project_status"])
assert "unsupported image project" in log and "restored 0" in log and backup.exists()
backup.write_bytes(snapshot)
restored = root / "recovered.plutoimage"
log = session("recover", src, read + ["snap:recovery.png", "press:Recover as copy", "waitjob", "x:project_status",
    "expect:dirty=1", "ckey:C", "waitjob", f"x:project_write:{restored}", "waitjob", "expect:dirty=0"])
assert "restored 1" in log and not backup.exists() and project.read_bytes() == saved and restored.exists()
assert rgba("recover/clipboard.png").tobytes() == rgba("newer.png").tobytes()
simulate_exit("exit-2")
log = session("discard", src, read + ["answer:ok", "press:Discard", "waitjob", "x:project_status"])
assert "Recovery discarded" in log and not backup.exists() and project.read_bytes() == saved

backup.write_bytes(b"unrelated file")
log = session("foreign", src, read + ["answer:ok", "press:Discard", "waitjob", "x:project_status"])
assert "unsupported image project" in log and backup.read_bytes() == b"unrelated file"
assert b"DUMMY PERSON" not in saved and "ORCHARD".encode("utf-16le") not in saved
assert bytes(str(src.parent), "utf-16le") not in saved
assert project.read_bytes() == saved and not list(root.glob(".pluto-save-*"))
# Exercise every annotation kind together. A reopened document must keep both
# its editable records and its composition, including transparent padding.
mixed = root / "layers.plutoimage"
layers = ["x:rotate_right", "wait:350"]
for i, tool in enumerate(["Pen", "Highlighter", "Line", "Arrow", "Rectangle", "Ellipse", "Spotlight", "Callout"]):
    y = .06 + .10*i
    layers += [f"tool:{tool}", f"drag:0.12,{y:.2f},0.63,{y+.08:.2f}"]
layers += ["set:Label=Check here", "tool:Text", "click:0.2,0.33", "type:Test", "key:escape",
           "tool:Numbered step", "click:0.84,0.8", "tool:Redact", "press:Black box",
           "drag:0.64,0.08,0.89,0.24", "tool:Select", f"dropfile:{stamp}", "waitjob",
           "x:flip_h", "x:adj:hue=18", "x:adj:vibrance=35", "x:adj:levels=1",
           "x:pad:margin=6", "x:pad:bg=none", "x:pad:radius=8", "expect:objects=12"]
log = session("layers", src, layers + [f"x:project_write:{mixed}", "waitjob", "expect:dirty=0",
                                       "x:objects", *save("layers.png")])
assert mixed.exists() and "Editable project saved" in log
log = session("layers-reopen", src, [f"x:project_read:{mixed}", "waitjob", "expect:objects=12",
              "expect:dirty=0", "x:objects", *save("reopened.png"), "tool:Select", "x:select:0",
              "key:Right", "expect:dirty=1", "undo", "expect:dirty=0", "x:select:6", "press:Delete",
              "expect:objects=11", *save("without-spotlight.png")])
# Spotlight draws its translucent veil over the canvas, including padding.
assert 0 < rgba("layers.png").getpixel((0, 0))[3] < 255
assert rgba("without-spotlight.png").getpixel((0, 0))[3] == 0
assert rgba("layers.png").tobytes() == rgba("reopened.png").tobytes()

print("PASS privacy, project revisions, migration, render parity, recovery and rejection checks")
