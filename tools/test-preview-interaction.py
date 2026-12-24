"""Exercise the preview window, sequence retry and post-zoom navigation on disposable files."""
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

from PIL import Image

exe, data, out = [Path(a).resolve() for a in sys.argv[1:4]]
out.mkdir(parents=True, exist_ok=True)
image = data / "image/alpha.png"
model = data / "model/cube_ascii.fbx"
pdf = data / "docs/sample.pdf"
psd, _ = runpy.run_path(str(Path(__file__).with_name("test-features.py")))["make_psds"](out)


def snap(name, files, script, **options):
    target, report = out / (name + ".png"), out / (name + ".txt")
    args = [exe, "--snap", files[0], target, *files[1:], "--script", script,
            "--wait", "400", "--out", report]
    subprocess.run(args, env=dict(os.environ, TEMP=str(out), TMP=str(out), **options),
                   check=True, timeout=40, capture_output=True)
    return report.read_text(encoding="utf-8-sig"), target


for scale, maximize in (("1", False), ("1.25", False), ("1.5", False), ("2", False), ("1.25", True)):
    title = "caption" + scale + ("-max" if maximize else "")
    script = "window:maximize;wait:250;window" if maximize else "wait:180"
    text, png = snap(title, [pdf], script, PLUTO_TEST_ACCENT_TITLE="801E2D", PLUTO_TEST_SCALE=scale)
    if maximize:
        assert "max=1" in text and "title=1 gap=0" in text, text
    assert "previewer=docs.pdf" in text, text
    with Image.open(png) as shot:
        rgb = shot.convert("RGB")
        for y in (4, 39, 44):
            colors = rgb.crop((0, int(float(scale)*y), rgb.width, int(float(scale)*y)+1))
            pixels = sum(colors.getpixel((x, 0)) == (128, 30, 45) for x in range(rgb.width))
            assert pixels > .45*rgb.width, (scale, y, pixels, rgb.width)
print("PASS caption colour above and below the Windows caption across four scales and maximized")

for direction, dest in [("right", "image.psd"), ("right;wait:600;key:right", "image.wic"),
                        ("right;wait:600;key:left", "model.d3d")]:
    text, _ = snap(dest, [model, psd, image], "wheel:50%,50%,120;click:50%,50%;key:" +
                   direction.replace(";key:", ";wheel:50%,50%,120;key:") + ";wait:750;action:info.toggle;info")
    provider = "image.wic" if dest == "image.psd" else dest
    expected = {"image.psd": psd, "image.wic": image, "model.d3d": model}[dest]
    assert "previewer=" + provider in text and "Name = " + expected.name in text, text
print("PASS FBX, PSD and PNG after zoom and pointer input")

with tempfile.TemporaryDirectory(dir=out) as tmp:
    folder = Path(tmp)
    frame = folder / "shot_0002_beauty.png"
    shutil.copyfile(image, frame)
    play = "menu:Play image sequence;rclick:50%,50%;wait:1250"
    text, _ = snap("missing", [frame], play)
    assert "No sequence found" in text and "play sequence:" not in text, text
    text, _ = snap("unnumbered", [image], play)
    assert "|Play image sequence" not in text and "|Quick Edit|" in text, text   # offered for numbered frames only
    text, _ = snap("unnumbered-key", [image], "action:sequence_play")
    assert "Choose a numbered frame" in text, text   # the shortcut says why
    for n in (1, 4):
        shutil.copyfile(image, folder / f"shot_{n:04}_beauty.png")
    shutil.copyfile(image, folder / "shot_0003_depth.png")
    text, _ = snap("sequence", [frame], play)
    assert "previewer=media.sequence" in text and "Play 3 frames (1 missing)" in text, text
    first = Path(text.split("play sequence: ", 1)[1].splitlines()[0])
    manifest = first.read_text(encoding="utf-8")
    assert "index=1\n" in manifest and "_depth" not in manifest, manifest
    subprocess.run([exe, "--isolation-test", frame, "--sequence-test"], env=dict(os.environ, TEMP=str(out), TMP=str(out)),
                   check=True, timeout=55, capture_output=True)
    other = folder / "other"
    other.mkdir()
    for n in (1, 2, 4):
        shutil.copyfile(image, other / f"shot_{n:04}_beauty.png")
        (folder / f"external{n}.exr").touch()
    again, _ = snap("other", [other / frame.name], play)
    second = Path(again.split("play sequence: ", 1)[1].splitlines()[0])
    assert str(other) in second.read_text(encoding="utf-8")
    assert first.read_text(encoding="utf-8") == manifest
    unsupported = subprocess.run([exe, "--isolation-test", folder / "external1.exr", "--sequence-test"],
                                 env=dict(os.environ, TEMP=str(out), TMP=str(out)), timeout=30)
    assert unsupported.returncode == 775, unsupported.returncode  # ERROR_NOT_CAPABLE
    for n in (12, 13, 14):
        shutil.copyfile(image, folder / f"image{n}.png")
    text, _ = snap("keyboard", [folder / "image12.png"], "action:sequence_play;wait:1100")
    assert "previewer=media.sequence" in text, text
print("PASS More menu, keyboard playback, suffix matching, gaps, start index and missing frames")
