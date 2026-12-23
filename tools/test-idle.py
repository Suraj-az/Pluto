"""Nothing moves, so next to nothing is computed (a window that keeps drawing itself takes 60 ms and more): processor time of previews and editors that are only open. Usage: python test-idle.py <private Pluto.exe> <testdata> <new output folder>"""
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

exe, data, root = (Path(p).resolve() for p in sys.argv[1:4]); root.mkdir(parents=True)
PREVIEWS = {"picture": "image/photo.jpg", "pdf": "docs/sample.pdf", "text": "docs/code_sample.cpp", "table": "docs/table.csv", "3D": "model/textured.glb", "archive": "misc/archive.zip", "font": "misc/font.ttf"}
EDITORS = {"picture": "image/image.png", "text": "docs/code_sample.cpp", "pdf": "docs/sample.pdf", "3D": "model/textured.glb", "video": "video/h264.mp4", "audio": "audio/tone.wav"}


def cpu(handle):
    t = [wintypes.FILETIME() for _ in range(4)]; assert ctypes.windll.kernel32.GetProcessTimes(wintypes.HANDLE(handle), *map(ctypes.byref, t))
    return sum((x.dwHighDateTime << 32 | x.dwLowDateTime) / 1e4 for x in t[2:])   # ms


def start(kind, name, file):
    work = root / f"{kind}-{name}"; work.mkdir(); src = work / file.name; shutil.copy2(file, src)
    env = dict(os.environ, TEMP=str(work), TMP=str(work), PLUTO_TEST_NOLAUNCH="1", PLUTO_EDITS_DIR=str(work / "edits"))
    shown = src
    if kind == "editor":   # the preview of the same process shows something else, or it would play the video
        shown = work / "beside.txt"; shown.write_text("beside")
        (work / "s.txt").write_text("waitjob" + ("\nx:pause" if name in ("video", "audio") else "") + "\nwait:15000", encoding="utf-8-sig"); env["PLUTO_EDIT_TEST"] = f"{src}|@{work / 's.txt'}|{work}"
    return subprocess.Popen([str(exe), "--snap", str(shown), str(work / "a.png"), "--wait", "15000", "--timeout", "40000"], env=env, cwd=work)


jobs = [(k, n, start(k, n, data / f)) for k, files in (("preview", PREVIEWS), ("editor", EDITORS)) for n, f in files.items()]
try:
    time.sleep(8); before = [cpu(p._handle) for *_, p in jobs]; time.sleep(5); used = [(cpu(p._handle) - b) / 5 for (*_, p), b in zip(jobs, before)]
    assert all(p.poll() is None for *_, p in jobs), "one ended early"
finally:
    for *_, p in jobs: p.kill(); p.wait()
bad = 0
for (kind, name, _), ms in zip(jobs, used): slow = ms > 40; bad += slow; print("FAIL" if slow else "PASS", kind, name, f"{ms:.1f} ms of processor time a second")
sys.exit(bool(bad))
