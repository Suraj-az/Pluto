"""Pluto ends in the middle of replacing a file (a crash, a power cut): after its next start the file is there, the old one or the finished new one,
and nothing else is left beside it, in every editor.
Usage: python test-killed-save.py <private Pluto.exe> <testdata> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

exe, data, root = (Path(p).resolve() for p in sys.argv[1:4]); sys.path.insert(0, str(Path(__file__).parent))
every = __import__("test-every-editor")
DELAYS = (-1, 0, 2, 5, 9, 14, 20, 30, 45, 70, 110, 170, 260)   # ms after the save began; -1 = exactly between moving the old file away and moving the new one in


def ended(name, ms):
    """(what the file is afterwards, what lies beside it)"""
    original, change, ext = every.EDITORS[name]; home = root / f"{name}-{ms}"; home.mkdir(); src = home / f"file.{original.suffix[1:]}"; shutil.copy2(original, src); before = every.digest(src)
    work = home / "run"; work.mkdir(); script = work / "steps.txt"; log = work / "edit-test.txt"
    script.write_text("\n".join(["waitjob", *change, "waitjob", "answer:replace", "log:now", "save", "waitjob", "wait:3000"]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{work}", PLUTO_EDITS_DIR=str(work / "edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_NOLAUNCH="1", **({"PLUTO_TEST_DIE_IN_SAVE": "1"} if ms < 0 else {}))
    p = subprocess.Popen([str(exe), "--snap", str(src), str(work / "host.png"), "--wait", "50000", "--timeout", "50000"], cwd=work, env=env); end = time.time() + 40
    try:
        while p.poll() is None and time.time() < end and not (log.exists() and b"log: now" in log.read_bytes()): time.sleep(.001)
        assert ms < 0 or p.poll() is None and time.time() < end, "never reached the save"
        if ms < 0: assert p.wait(30) == 3, "went on"
        else: time.sleep(ms / 1000)
    finally: p.kill(); p.wait()
    beside = [q for q in home.iterdir() if q != src and q != work]
    if not src.exists(): return "MISSING", beside, src
    return ("old" if every.digest(src) == before else "new"), beside, src


def start_again(other, home, name="later"):
    """Any later editor, with any other file"""
    work = home / name; work.mkdir(); script = work / "steps.txt"; script.write_text("waitjob", encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{other}|@{script}|{work}", PLUTO_EDITS_DIR=str(home / "run/edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_NOLAUNCH="1")
    subprocess.run([str(exe), "--snap", str(other), str(work / "host.png"), "--wait", "50000", "--timeout", "50000"], cwd=work, env=env, timeout=60, check=True)


def editor(name):
    seen, checked = {}, False
    for ms in DELAYS:
        state, beside, src = ended(name, ms); assert ms >= 0 or state == "MISSING", state; seen[state] = seen.get(state, 0) + 1
        if state == "MISSING" or beside or any((src.parent / "run/edits/saves").glob("*")):
            seen["pieces"] = seen.get("pieces", 0) + 1; before = src.read_bytes() if src.exists() else None
            start_again(root / "made.srt", src.parent); assert src.exists(), f"{ms} ms: the file is still gone, beside it: {[p.name for p in beside]}"
            assert before in (None, src.read_bytes()), f"{ms} ms: the file changed afterwards"
        left = [p.name for p in src.parent.iterdir() if p.name.startswith(".pluto")] + [p.name for p in (src.parent / "run/edits/saves").glob("*")]
        assert not left, f"{ms} ms: {left}"
        if (state == "new" and not checked) or state == "MISSING": every.run(src, src.parent / "again", ["expect:dirty=0"]); checked = True
    return seen


def busy_stage():
    """A helper still releasing its output must not orphan an interrupted save."""
    home = root / "busy-stage"
    stage_id = "{043DE901-EE34-4609-89F9-E9EFC0DF3D24}"
    dest = home / "file.wav"
    partial = home / (".pluto-save-" + stage_id) / "edited.wav"
    note = home / "run/edits/saves" / stage_id
    note.parent.mkdir(parents=True)
    partial.parent.mkdir()
    dest.write_bytes(b"original")
    partial.write_bytes(b"partial")
    note.write_bytes(str(dest).encode("utf-16le"))
    with partial.open("rb"):
        start_again(root / "made.srt", home)
        assert note.is_file() and partial.is_file() and dest.read_bytes() == b"original"
    start_again(root / "made.srt", home, "unlocked")
    assert not note.exists() and not partial.parent.exists() and dest.read_bytes() == b"original"
    print("PASS busy stage retained then removed after unlock", flush=True)


if __name__ == "__main__":
    only = sys.argv[4:]; failed = 0
    with ThreadPoolExecutor(5) as pool:
        for name, job in [(n, pool.submit(editor, n)) for n in every.EDITORS if not only or n in only]:
            try: print("PASS", name, job.result(), flush=True)
            except Exception as e: failed += 1; print("FAIL", name, type(e).__name__, str(e)[-900:], flush=True)
    if not only: busy_stage()
    sys.exit(bool(failed))
