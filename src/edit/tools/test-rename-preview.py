"""Use a local Pluto.exe and a fresh evidence folder. Only generated inputs are renamed."""
from datetime import datetime
from hashlib import sha256
from pathlib import Path
import os
import re
import subprocess
import sys
import threading
import time

exe, root = map(lambda a: Path(a).resolve(), sys.argv[1:3])
root.mkdir(parents=True)


def snapshot(folder):
    entries = {}
    for f in folder.iterdir():
        st = f.stat()
        entries[f.name] = st.st_ino, st.st_mtime_ns, sha256(f.read_bytes()).hexdigest()
    return entries


def session(name, entries, steps, mode="preview"):
    work = root/name
    source = work/"samples"
    source.mkdir(parents=True)
    for file in entries:
        (source/file).write_bytes(file.encode())
    before = snapshot(source)
    timestamp = source.stat().st_mtime_ns
    script = work/"steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1100,760", "theme:dark", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work/"edits"),
               TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    if mode == "race":
        def occupy():
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                if (work/"ready.png").is_file():
                    (source/"new.txt").write_bytes(b"external")
                    return
                time.sleep(.01)
        task = threading.Thread(target=occupy, daemon=True)
        task.start()
    subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                   env=env, cwd=work, timeout=60, check=True)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and not any(s in log for s in ("unknown command", "FAIL", "TIMEOUT")), log[-2600:]
    after = snapshot(source)
    if mode == "race":
        task.join(2)
        assert (source/"new.txt").read_bytes() == b"external"
        after.pop("new.txt")
        assert "no longer available" in log
    if mode == "preview":
        assert timestamp == source.stat().st_mtime_ns
    if mode == "swap":
        assert after["AB.txt"] == before["BA.txt"] and after["BA.txt"] == before["AB.txt"]
        assert len(after) == 2
    else:
        assert before == after, (name, len(before), len(after))
    print("pass", name, len(before), log.strip().splitlines()[-1], flush=True)
    return log


preview = ["waitjob", "x:preview", "x:info"]
apply = ["answer:ok", "save", "waitjob"]
log = session("blocked", ["a.txt", "b.txt", "猫.txt", "d.png"], [
    "x:find=a", "x:replace=b", *preview, "x:expect:conflicts=1", "set:Show=Conflicts only", "press:Next conflict",
    "x:preview", "snap:one.png", "save", "waitjob", "x:find=", "x:pattern=CON", *preview,
    "x:expect:conflicts=4", "press:Next conflict", "x:preview", "press:Next conflict", "x:preview", "press:Next conflict", "x:preview",
    "x:pattern=same", *preview, "x:expect:conflicts=3", "snap:conflicts.png",
    "set:Show=Changed only", "x:preview", "key:home", "key:space", *preview, "x:expect:changes=3",
    "undo", *preview, "x:expect:changes=4", "set:Show=All items", "theme:light", "testsize:780,510", "snap:small.png"])
for s in ["blocked=1 shown=1 chosen=a.txt", "reserved Windows device name", "duplicate name",
          "shown=4 chosen=b.txt", "shown=4 chosen=d.png", "shown=3 chosen=-"]:
    assert s in log, (s, log[-2600:])
log = session("rules", ["Photo1.jpg", "Photo2.jpg", "Photo3.jpg"], [
    "set:Order=Date modified", "set:Start at=8", "set:Digits=4", "x:ext=.png", "x:pattern={parent}_{date}_#_*",
    *preview, "x:expect:changes=3", "x:expect:conflicts=0", "x:find=(", "set:Regular expression=1", *preview,
    "save", "waitjob", "x:find=Photo", *preview, "x:expect:conflicts=0"])
assert "isn't valid" in log and re.search(r"samples_\d{4}-\d\d-\d\d_0008_Photo\d\.png", log)
log = session("swap", ["AB.txt", "BA.txt"], ["x:find=(.)(.)", "x:replace=$2$1", "set:Regular expression=1",
    *preview, "x:expect:changes=2", "x:expect:conflicts=0", *apply], "swap")
log = session("case", ["one.txt", "two.txt"], ["set:Letter case=UPPER CASE", *preview,
    "x:expect:changes=2", "x:expect:conflicts=0", *apply, "x:undo_rename", "waitjob"], "undo")
assert "Restored 2 names" in log
session("race", ["old.txt"], ["x:pattern=new", *preview, "x:expect:conflicts=0", "snap:ready.png", "wait:900", *apply], "race")
log = session("large", [f"file{i:05d}.txt" for i in range(10000)], ["mem:before", "x:burst", *preview,
    "x:expect:changes=10000", "x:expect:conflicts=0", "set:Show=Changed only", "key:end", "x:preview", "snap:last.png",
    "mem:after", "x:pattern=same", *preview, "x:expect:conflicts=10000", "set:Show=Conflicts only",
    "press:Next conflict", "x:preview", "x:pattern=final_##", *preview, "x:expect:conflicts=0"])
assert "batch39_00001.txt" in log and "shown=10000 chosen=file09999.txt" in log and "blocked=0 shown=0" in log
assert all(a == b for a, b in re.findall(r"revision=(\d+) displayed=(\d+)", log))
assert "ms blocked=1" in log
for line in log.splitlines():
    if "rule dispatch" in line or "mem " in line:
        print(line)
print("PASS rename filters, rapid revisions, numbering, extension, dates, conflict navigation, swap, case, undo and late collision")
