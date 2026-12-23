"""Isolated Office editor sessions. Usage of callers: Pluto.exe fresh-output-folder."""
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import sys
import time

try:
    import psutil      # only for the memory figure
except ImportError:
    psutil = None

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)


def run(label, src, steps, alone=True):   # alone=False: other sessions save into the same folder right now
    d = root / label
    d.mkdir()
    script = d / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1120,740", "theme:dark", "wait:200",
                                 *steps]), encoding="utf-8-sig")
    before = sha256(src.read_bytes()).digest(), src.stat().st_mtime_ns
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{d}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_EDITS_DIR=str(d/"edits"), TEMP=str(d), TMP=str(d))
    deadline = time.monotonic() + 60
    peak = 0
    with subprocess.Popen([exe, "--snap", src, d/"host.png", "--wait", "55000",
                           "--timeout", "55000"], env=env, cwd=d) as proc:
        try:
            info = psutil and psutil.Process(proc.pid)
            while proc.poll() is None:
                if info:
                    try:
                        peak = max(peak, info.memory_info().peak_wset)
                    except psutil.NoSuchProcess:
                        break
                assert time.monotonic() < deadline
                time.sleep(.05)
            proc.wait(timeout=max(.01, deadline - time.monotonic()))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    log = (d / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert proc.returncode == 0 and "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command", log), log[-2200:]
    assert before == (sha256(src.read_bytes()).digest(), src.stat().st_mtime_ns), src
    assert not alone or not list(root.rglob(".pluto-save-*"))
    ready = re.search(r"content ready ([0-9.]+)", log)
    print(label, ready[1] if ready else "unavailable", "ms", round(peak / 1048576, 1), "MiB peak working set", flush=True)
    return log
