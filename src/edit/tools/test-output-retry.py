"""Stop between actual commits. Use an isolated build and fresh folder."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
movie = root / "source.mp4"
subprocess.run([exe.with_name("ffmpeg.exe"), "-v", "error", "-f", "lavfi", "-i",
                "testsrc2=size=192x128:rate=12:duration=3", "-c:v", "libx264", "-g", "12", movie],
               timeout=30, check=True)


def run(name, mode, frames=False):
    work = root / name
    work.mkdir()
    source = work / "input.mp4"
    shutil.copyfile(movie, source)
    steps = work / "steps.txt"
    export = "14 still.png fps=2" if frames else "1 part.mp4 gpu=0 split=every:1"
    steps.write_text("\n".join(["waitjob", "wait:850", "x:export " + export, "waitjob", "x:output_report",
                                "snap:paused.png", "wait:1200", "x:retry_export", "waitjob", "x:output_report"]),
                     encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_TEST_OUTPUT_STOP=mode, PLUTO_EDIT_TEST=f"{source}|@{steps}|{work}",
               PLUTO_EDITS_DIR=str(work/"autosave"), PLUTO_TEST_CLIPBOARD="1", TEMP=str(work), TMP=str(work))
    deadline = time.monotonic()+60
    with subprocess.Popen([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                          cwd=work, env=env) as p:
        try:
            while not (work/"paused.png").is_file():
                assert p.poll() is None and time.monotonic() < deadline-5, name
                time.sleep(.02)
            first = work / ("still_0001.png" if frames else "part_01.mp4")
            other = work / ("still_0002.png" if frames else "part_02.mp4")
            def identity():
                return first.stat().st_mtime_ns, hashlib.sha256(first.read_bytes()).digest()
            before = identity()
            assert not other.exists()
            if name == "collision":
                other.write_bytes(b"other writer")
            if name == "changed":
                t = source.stat().st_mtime_ns
                os.utime(source, ns=(t, t+2000000000))
            p.wait(timeout=max(.01, deadline-time.monotonic()))
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(5)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert p.returncode == 0 and "done: 0 failure(s)" in log and "FAIL" not in log, log[-1000:]
    assert before == identity() and not list(work.glob(".pluto-*"))
    reports = re.findall(r"(\d+) of (\d+) saved", log)
    assert reports and reports[0][0] == "1", log[-1200:]
    total = reports[0][1]
    if name == "collision":
        assert other.read_bytes() == b"other writer" and "occupied" in log
    elif name == "changed":
        assert not other.exists() and "changed or is unavailable" in log
    else:
        assert reports[-1] == (total, total) and int(total) > 1 and other.is_file(), log[-1000:]
        assert len(list(work.glob("still_*.png" if frames else "part_*.mp4"))) == int(total)
    print("pass", name, reports[-1], flush=True)


run("split", "c1")
run("pictures", "f1", True)
run("collision", "c1", True)
run("changed", "c1")
