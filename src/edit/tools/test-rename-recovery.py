"""Run with a development Pluto.exe and a NEW output folder on a local NTFS volume."""
from pathlib import Path
from hashlib import sha256
import ctypes
import os
import subprocess
import sys
import threading
import time

exe, root = (Path(v).resolve() for v in sys.argv[1:3])
root.mkdir(parents=True)
report = ".pluto-rename-recovery.txt"
swap = ["x:find=(.)(.)", "x:replace=$2$1", "set:Regular expression=1", "waitjob",
        "x:expect:changes=2", "x:expect:conflicts=0", "answer:ok", "save", "waitjob"]
restore = ["answer:ok", "press:Restore original names…", "waitjob", "x:recovery"]


def snapshot(folder):
    def identity(f):
        s = f.stat()
        return s.st_ino, s.st_mtime_ns, sha256(f.read_bytes()).hexdigest()
    return {f.name: identity(f) for f in folder.iterdir()}


def session(folder, name, steps, stage=False, inject=None):
    work = folder.parent/name
    work.mkdir()
    script = work/"steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1100,720", "theme:dark", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{folder}|@{script}|{work}", PLUTO_EDITS_DIR=str(work/"edits"),
               PLUTO_TEST_STAGE_RENAME=str(folder) if stage else "", TEMP=str(work), TMP=str(work),
               PLUTO_TEST_RENAME_HISTORY=str(folder.parent), PLUTO_TEST_CLIPBOARD="1")
    if inject:
        done = threading.Event()

        def after_review():
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                if (work/"ready.png").exists():
                    inject()
                    done.set()
                    return
                time.sleep(.01)
        task = threading.Thread(target=after_review, daemon=True)
        task.start()
    subprocess.run([exe, "--snap", folder, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                   env=env, cwd=work, timeout=60, check=True)
    if inject:
        task.join(2)
        assert done.is_set()
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and not any(s in log for s in ("unknown command", "FAIL", "TIMEOUT")), log[-1900:]
    print("pass", folder.parent.name, name, log.strip().splitlines()[-1], flush=True)
    return log


def fixture(name):
    folder = root/name/"samples"
    folder.mkdir(parents=True)
    for leaf in ("AB.txt", "BA.txt"):
        (folder/leaf).write_bytes(leaf.encode())
    return folder, snapshot(folder)


def interrupt(name):
    folder, before = fixture(name)
    log = session(folder, "stage", swap, stage=True)
    assert "Test interruption after staging" in log, log[-1200:]
    raw = (folder/report).read_text(encoding="utf-8-sig")
    assert "V2\t2\n" in raw and raw.count("STAMP\t") == 2 and "\nREADY\n" in raw and raw.count("MOVED\t") == 2
    plan = [s.split("\t")[3:] for s in raw.splitlines() if s.startswith("PLAN\t")]
    staged = snapshot(folder)
    assert len(staged) == 3 and len(plan) == 2
    for old, temp, new in plan:
        assert temp.startswith(".pluto-rn-") and before[old] == staged[temp] and old != new
    return folder, before, plan


folder, before, plan = interrupt("staged")
staged = snapshot(folder)
log = session(folder, "review", ["x:recovery", "snap:staged.png", "key:end", "x:recovery",
                                 "theme:light", "testsize:790,525", "snap:small.png",
                                 "answer:cancel", "press:Restore original names…", "waitjob", "x:recovery"])
assert "items=2 originals=0 staged=2 final=0 blocked=0 legacy=0 row=2 Temporary" in log, log[-1650:]
assert snapshot(folder) == staged
log = session(folder, "confirm", restore)
assert snapshot(folder) == before, log[-1300:]

for count in (1, 2):
    folder, before, plan = interrupt("final" + str(count))
    # Move without updating the hints, just as if the process had exited between move and log.
    for old, temp, new in plan[:count]:
        (folder/temp).rename(folder/new)
    log = session(folder, "confirm", ["x:recovery", "snap:mixed.png", *restore])
    assert f"staged={2-count} final={count} blocked=0" in log and snapshot(folder) == before, log[-1350:]

folder, before, plan = interrupt("collision")
staged = snapshot(folder)
occupied = folder/plan[0][0]
log = session(folder, "race", ["x:recovery", "snap:ready.png", "wait:900", *restore, "snap:blocked.png"],
              inject=lambda: occupied.write_bytes(b"external"))
after = snapshot(folder)
assert occupied.read_bytes() == b"external" and "Original name occupied" in log, log[-1500:]
del after[occupied.name]
assert after == staged
occupied.rename(folder.parent/"external")
session(folder, "retry", ["press:Check again", "waitjob", *restore])
assert snapshot(folder) == before

folder, before, plan = interrupt("locked")
staged = snapshot(folder)
kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.CreateFileW.restype = ctypes.c_void_p
h = kernel.CreateFileW(str(folder/plan[0][1]), 0x80000000, 0, None, 3, 0, None)
assert h != ctypes.c_void_p(-1).value
try:
    log = session(folder, "locked", ["x:recovery", "key:end", "press:Next blocked", "x:recovery", "snap:locked.png"])
    assert "blocked=1 legacy=0 row=1 Missing, replaced or locked" in log, log[-1100:]
finally:
    kernel.CloseHandle(ctypes.c_void_p(h))
assert snapshot(folder) == staged
session(folder, "retry", restore)
assert snapshot(folder) == before

for kind in ("changed", "replaced", "missing", "malformed", "truncated"):
    folder, before, plan = interrupt(kind)
    temp = folder/plan[0][1]
    journal = folder/report
    if kind == "changed":
        temp.write_bytes(b"changed!")
    elif kind in ("replaced", "missing"):
        moved = folder.parent/"moved"
        temp.rename(moved)
        if kind == "replaced":
            temp.write_bytes(moved.read_bytes())
            assert temp.stat().st_ino != moved.stat().st_ino
    elif kind == "malformed":
        journal.write_bytes(journal.read_bytes().replace(b"\tAB.txt\t", b"\t..\\outside.txt\t", 1))
    else:
        journal.write_bytes(journal.read_bytes().split(b"READY")[0])
    staged = snapshot(folder)
    log = session(folder, "inspect", ["x:recovery", "snap:blocked.png"])
    assert snapshot(folder) == staged and not (folder.parent/"outside.txt").exists()
    if kind in ("malformed", "truncated"):
        assert "no recovery Unrecognised or incomplete rename report" in log, log[-1100:]
    else:
        assert "blocked=1" in log and ("File changed" if kind == "changed" else "Missing, replaced or locked") in log

folder, before, plan = interrupt("legacy")
journal = folder/report
journal.write_bytes(b"".join(line for line in journal.read_bytes().splitlines(True)
                             if not line.startswith((b"V2\t", b"STAMP\t", b"READY"))))
log = session(folder, "restore", ["x:recovery", "snap:old.png", *restore])
assert "legacy=1" in log and snapshot(folder) == before, log[-1100:]

folder, before, plan = interrupt("finished")
for old, temp, new in plan:
    (folder/temp).rename(folder/old)
log = session(folder, "finish", ["x:recovery", "answer:ok", "press:Finish recovery…", "waitjob"])
assert "originals=2" in log and snapshot(folder) == before, log[-1100:]

folder, before = fixture("swap-undo")
session(folder, "apply", [*swap, "set:Result=2", "snap:result.png", "x:undo_rename", "waitjob"])
assert snapshot(folder) == before
folder, before = fixture("changed-undo")
dest = folder/"BA.txt"
log = session(folder, "apply", [*swap, "snap:ready.png", "wait:900", "x:undo_rename", "waitjob"],
              inject=lambda: dest.write_bytes(b"changed after review"))
assert dest.read_bytes() == b"changed after review" and "File changed since the rename" in log, log[-1250:]
assert (folder/"AB.txt").read_bytes() == b"BA.txt" and not (folder/report).exists()
# Closing the editor loses the in-memory undo stack. Only an explicit opt-in
# should carry it to a new process. Keep private storage in the fixture.
for mode in ("undo", "replace", "corrupt", "forget", "off"):
    folder, before = fixture("history-" + mode)
    opts = [] if mode == "off" else ["set:Remember this batch=1"]
    session(folder, "first", [*opts, *swap, "waitjob"])
    saved = folder.parent/"last-rename.bin"
    if mode == "off":
        assert not saved.exists()
        continue
    secret = saved.read_bytes()
    assert b"AB.txt" not in secret and "AB.txt".encode("utf-16le") not in secret
    if mode == "replace":
        (folder/"AB.txt").rename(folder.parent/"moved")
        (folder/"AB.txt").write_bytes(b"replacement")
    if mode == "corrupt":
        saved.write_bytes(secret[:31])
    expected = snapshot(folder)
    steps = ["x:saved_rename", "press:Forget saved rename" if mode == "forget" else "x:undo_rename", "waitjob"]
    log = session(folder, "second", steps)
    assert ("remembered=0" if mode == "corrupt" else "remembered=1 items=2") in log, log[-1600:]
    assert snapshot(folder) == (before if mode == "undo" else expected)
    if mode in ("undo", "forget"):
        assert not saved.exists()

# Manufacture an expired encrypted record without changing the system clock.
class Blob(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint32), ("ptr", ctypes.c_void_p)]


folder, before = fixture("history-expired")
raw = ctypes.create_string_buffer(("PlutoRename1\n1\n" + str(folder) + "\n").encode("utf-16le"))
plain, protected = Blob(len(raw)-1, ctypes.addressof(raw)), Blob()
assert ctypes.windll.crypt32.CryptProtectData(ctypes.byref(plain), None, None, None, None, 1,
                                              ctypes.byref(protected))
saved = folder.parent/"last-rename.bin"
try:
    saved.write_bytes(ctypes.string_at(protected.ptr, protected.size))
finally:
    ctypes.windll.kernel32.LocalFree(ctypes.c_void_p(protected.ptr))
log = session(folder, "expired", ["x:saved_rename"])
assert "remembered=0" in log and not saved.exists() and snapshot(folder) == before
print("PASS staged, mixed, final, occupied, locked, replaced, changed, missing, malformed, legacy, finish, undo and expiry")
