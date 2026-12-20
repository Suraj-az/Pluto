"""Isolated Quick Edit tests. Pass a local Pluto.exe and a fresh output directory."""
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import sys

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)


def session(name, data, steps, ext="txt"):
    work = root / name
    work.mkdir()
    source = work / ("source." + ext)
    source.write_bytes(data)
    script = work / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1140,760", "theme:dark", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work/"edits"),
               TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                   env=env, cwd=work, timeout=60, check=True)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and not any(s in log for s in ("unknown command", "FAIL", "TIMEOUT")), log[-2200:]
    assert data == source.read_bytes()
    assert not list(work.rglob(".pluto-save-*"))
    print("pass", name, sha256(data).hexdigest(), log.splitlines()[-1], flush=True)
    return log


def save(name, path):
    return ["saveas:" + str(root/name/path), "waitjob"]
