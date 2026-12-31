"""Local dummy files and a private draft folder. Terminate only our own test child."""
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import sys
import time

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
store = root / "drafts"
source = root / "sample.txt"
source.write_bytes(b"base\r\n")
token = "private-fixture-741"
enable = ["set:Text tools=File", "set:Protect unsaved text=1", "waitjob", "x:recovery"]
dirty = ["type:" + token, "expect:dirty=1"]
tick = ["wait:1600", "waitjob", "x:recovery"]
clear = ["answer:ok", "set:Text tools=File", "press:Clear inactive drafts", "waitjob", "x:recovery"]
discard = ["answer:ok", "press:Discard draft", "waitjob", "x:recovery"]
copy = ["press:Recover as copy", "waitjob", "x:recovery"]
sessions = 0


def run(name, steps, path=source, stop=None, allow_save=False):
    global sessions
    work = root / name
    work.mkdir()
    before = sha256(path.read_bytes()).digest()
    script = work / "steps.txt"
    actions = ["waitjob", "testsize:1140,760", "theme:dark", "x:recovery", *steps]
    if stop:
        actions += ["snap:checkpoint.png", "wait:40000"]
    script.write_text("\n".join(actions), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{path}|@{script}|{work}", PLUTO_TEXT_RECOVERY_DIR=str(store),
               PLUTO_EDITS_DIR=str(work / "edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    proc = subprocess.Popen([exe, "--snap", path, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                            env=env, cwd=work)
    until = time.monotonic() + 55
    try:
        if stop:
            while time.monotonic() < until and proc.poll() is None and not (work/"checkpoint.png").exists():
                time.sleep(.05)
            assert (work/"checkpoint.png").exists(), name
            stop()
            assert proc.poll() is None, name
        else:
            proc.wait(timeout=55)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert (stop or (proc.returncode == 0 and "done: 0 failure(s)" in log)), log[-1700:]
    assert not any(s in log for s in ("unknown command", "FAIL", "TIMEOUT")), log[-1700:]
    assert allow_save or before == sha256(path.read_bytes()).digest()
    assert not list(root.glob(".pluto-save-*"))
    sessions += 1
    print("pass", name, [s.split("eligible=")[-1] for s in log.splitlines() if "eligible=" in s][-1:], flush=True)
    return log


def records():
    return list(store.glob("*.plutotext"))


def encrypted():
    assert len(records()) == 1
    data = records()[0].read_bytes()
    for phrase in (token, str(source), "base"):
        assert all(phrase.encode(codec) not in data for codec in ("utf-8", "utf-16le"))
    assert not list(store.glob("*.pending"))


def not_written():
    assert not records() and not list(store.glob("*.pending"))


def competing():
    encrypted()
    saved = records()[0].read_bytes()
    assert "busy=1" in run("second", clear)
    assert saved == records()[0].read_bytes()


log = run("disabled", dirty + tick)
assert "eligible=1 active=0" in log and not store.exists()
log = run("clean", enable + dirty + tick)
assert "Encrypted draft saved" in log and not list(store.iterdir())
run("crash", enable + dirty + tick, stop=competing)
encrypted()
occupied = root / "sample (recovered).txt"
occupied.write_bytes(b"existing")
source.write_bytes(b"other version\n")
blocked = root / "sample (recovered 2).txt"
blocked.mkdir()
assert "Could not create" in run("no-destination", copy)
encrypted()
blocked.rmdir()
log = run("inspect", ["press:Inspect draft", "x:recovery", "snap:draft.png", "type:oops", "expect:dirty=0",
                      *copy, "press:Back to file", "answer:cancel", "press:Discard draft", "x:recovery"])
assert "draft=1 valid=1 changed=1" in log and "inspect=1" in log
assert occupied.read_bytes() == b"existing" and len(records()) == 1
new = root / "sample (recovered 2).txt"
assert new.read_bytes() == (token+"base\n").encode()
run("reopen", ["x:expect:text~" + token], new)
run("discard", discard)
assert not records()

# Interrupted update, corruption and expiry. The encrypted revision remains
# available after a failed normal Save As and on a cancelled discard.
log = run("failed-save", enable + dirty + tick + ["saveas:" + str(root/"absent"/"copy.txt"),
          "waitjob", "expect:dirty=1", "x:recovery"], stop=encrypted)
assert not (root/"absent"/"copy.txt").exists() and "Couldn't save" in log
assert "draft=1 valid=1 changed=0" in run("same", [])
assert "draft=1 valid=1 changed=0" in run("case", [], root / "SAMPLE.TXT")
draft = records()[0]
good = draft.read_bytes()
draft.write_bytes(good[:len(good)//2])
assert "draft=1 valid=0" in run("corrupt", discard)
assert not records()
draft.write_bytes(good)
past = time.time() - 8*86400
os.utime(draft, (past, past))
assert "draft=0 valid=0" in run("expiry", []) and not records()
sentinel = store/"unrelated.plutotext"
sentinel.write_bytes(b"leave")
for i in range(8):
    (store/(f"{i:064x}"+".plutotext")).write_bytes(bytes(1 << 20))
assert "storage is full" in run("budget", enable + dirty + tick)
assert len(records()) == 9
run("clear", clear)
assert records() == [sentinel] and sentinel.read_bytes() == b"leave"
sentinel.unlink()
large = root/"large.txt"
large.write_bytes((b"123456789abcdef\n"*65536))
assert "exceeds 1 MiB" in run("limit", enable + dirty + tick, large)
large.write_bytes(large.read_bytes()+b"x")
assert "eligible=0" in run("huge", [], large)
code = root/"private.json"
code.write_bytes(b"{}")
assert "eligible=0" in run("excluded", [], code)
assert not list(store.iterdir())
log = run("debounce", enable + dirty + ["wait:250"], stop=not_written)
assert not list(store.iterdir())
log = run("off", enable + dirty + tick + ["answer:ok", "set:Text tools=File", "set:Protect unsaved text=0", "waitjob", "x:recovery",
          "expect:dirty=1"])
assert "active=0" in log.split("Turn off recovery?")[-1] and not list(store.iterdir())
log = run("undo", enable + dirty + tick + ["undo", "expect:dirty=0", *tick])
assert "Waiting for changes" in log and not list(store.iterdir())
log = run("save", enable + dirty + tick + ["answer:ok", "save", "waitjob", "wait:400", "waitjob",
          "expect:dirty=0", "x:recovery", *dirty, *tick], allow_save=True)
assert log.count("Encrypted draft saved") >= 2 and not list(store.iterdir())
assert source.read_bytes() == (token + "other version\n").encode()
print("PASS", sessions, "sessions, encrypted recovery, changed and busy sources, discard, failure, expiry and limits")
