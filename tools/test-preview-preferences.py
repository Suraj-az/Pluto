"""Run with <build folder> <testdata> <fresh output folder>.
Uses a private app, two paused short clips, and the alpha.png fixture.
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageChops

build, data, out = (Path(s).resolve() for s in sys.argv[1:])
out.mkdir(parents=True)
app = out / "app"
app.mkdir()
for name in ("Pluto.exe", "ffmpeg.exe", "ffprobe.exe", "libmpv-2.dll"):
    shutil.copyfile(build / name, app / name)
clips = out / "clips"
clips.mkdir()
for name in ("a.mp4", "b.mp4"):
    shutil.copyfile(data / "video/h264.mp4", clips / name)
ini = app / "pluto.ini"


def run(name, path, steps):
    args = [app / "Pluto.exe", "--snap", path, out / (name + ".png"), "--log", "--wait", "900",
            "--out", out / (name + ".txt"), "--script", steps]
    if "nav:1" in steps:
        args.append(clips / "b.mp4")
    env = dict(os.environ, TEMP=str(out), TMP=str(out), PLUTO_TEST_SCALE="1")
    with subprocess.Popen(args, env=env, cwd=out, creationflags=subprocess.CREATE_NO_WINDOW) as proc:
        try:
            assert proc.wait(timeout=60) == 0, name
        except subprocess.TimeoutExpired:
            proc.kill()
            raise
    return (out / "pluto-test-logs" / f"test-{proc.pid}.log").read_text(encoding="utf-8", errors="replace")


for enabled in (0, 1):
    cfg = ["[Pluto]", "animations=off", "autoplay=0", "mute=1", "volume=27", "volume.last=41",
           f"remember_volume={enabled}", f"title_details={enabled}"]
    if not enabled:
        cfg.append("loop_short=0")  # also exercise the default when omitted
    ini.write_text("\n".join(cfg) + "\n", encoding="ascii")
    run(f"title{enabled}", data / "image/alpha.png", "wait:100")
    log = run(f"warm{enabled}", clips / "a.mp4", "ckey:UP;wait:500;nav:1;wait:1500;ckey:UP;wait:500")
    levels = [int(v) for v in re.findall(r"media: volume (\d+)", log)]
    assert (46 if enabled else 32) in levels, levels
    assert levels[-1] == (51 if enabled else 32), levels
    assert "b.mp4" in log and f"loop {enabled}," in log, log[-800:]
    saved = ini.read_text(encoding="utf-8").splitlines()
    assert "volume=27" in saved and f"volume.last={51 if enabled else 41}" in saved, saved
    log = run(f"cold{enabled}", clips / "a.mp4", "ckey:UP;wait:500")
    assert f"media: volume {56 if enabled else 32}" in log, log[-800:]
    print(f"PASS remembered volume {enabled}, warm player and restart, short loop {enabled}")

# Same fixed-width fixture. The filename stays, details change independently of the image.
with Image.open(out / "title0.png") as off, Image.open(out / "title1.png") as on:
    diff = ImageChops.difference(off.convert("RGB"), on.convert("RGB"))
    assert diff.crop((120, 4, 250, 44)).getbbox()
    assert not diff.crop((30, 4, 110, 44)).getbbox()
    assert not diff.crop((30, 70, 400, 300)).getbbox()
    print("PASS title details toggle preserves filename and preview")
