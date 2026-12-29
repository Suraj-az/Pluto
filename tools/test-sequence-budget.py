"""Exercise real sequence decoders with a private settings file and small memory limits."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from PIL import Image

exe, work = (Path(p).resolve() for p in sys.argv[1:3])
app = work / "build" / "app"
app.mkdir(parents=True)
for name in ("Pluto.exe", "ffmpeg.exe", "ffprobe.exe"):
    other = app / name
    try:
        os.link(exe.with_name(name), other)
    except OSError:
        shutil.copyfile(exe.with_name(name), other)

def play(ext, size, limit, damaged):
    folder = work / f"{ext}-{limit}"
    folder.mkdir()
    image = Image.new("RGB", size, (19, 120, 200))
    first = folder / f"shot0000.{ext}"
    image.save(first)
    paths = [first]
    for i in range(1, 32):
        frame = folder / f"shot{i:04}.{ext}"
        if i == 4 and damaged:
            frame.write_bytes(b"damaged frame")
        else:
            shutil.copyfile(first, frame)
        paths.append(frame)
    seq = folder / "test.gseq"
    seq.write_text("#pluto-sequence 1\nfps=24\n" + "\n".join(map(str, paths)) + "\n", encoding="utf8")
    (app / "pluto.ini").write_text(f"[Pluto]\nsequence.ram_mb={limit}\nautoplay=1\nmute=1\nlog_level=2\n")
    env = dict(os.environ, TEMP=str(folder), TMP=str(folder), PLUTO_TEST_NOLAUNCH="1")
    result = subprocess.run([app / "Pluto.exe", "--snap", seq, folder / "out.png", "--log", "--wait", "2500",
                             "--timeout", "20000"], env=env, capture_output=True, timeout=30)
    log = result.stdout.decode("utf8", "replace") + result.stderr.decode("utf8", "replace")
    (folder / "sequence.log").write_text(log, encoding="utf8")
    assert result.returncode == 0 and "previewer=media.sequence" in log, log[-900:]
    budgets = re.findall(r"decoded at (\d+)x(\d+).*? -> (\d+) frames in RAM", log)
    assert budgets and all(int(w)*int(h)*4*int(n) <= limit*2**20 for w, h, n in budgets), budgets
    assert "seq: playing" in log and "seq: stats" in log, log[-900:]
    if damaged:
        assert "seq: stats (loop)" in log, log[-900:]
    assert not list(folder.rglob("*.ffconcat")), "abandoned decoder input"
    print("PASS", ext, size, limit, "MiB", budgets, "loop with damaged frame" if damaged else "playback")

play("png", (640, 360), 1, True)
play("png", (3840, 2160), 8, False)
play("tga", (400, 240), 16, False)
