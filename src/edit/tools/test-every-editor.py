"""The same promises in every editor: undo returns to clean, a copy leaves the original alone, a file changed meanwhile isn't overwritten,
a refused save keeps the work, Cancel keeps the window. Usage: python test-every-editor.py <private Pluto.exe> <testdata> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import time

from docx import Document
from openpyxl import Workbook

exe, data, root = (Path(p).resolve() for p in sys.argv[1:4]); root.mkdir(parents=True)
doc = Document(); doc.add_paragraph("alpha text"); doc.save(root / "made.docx"); book = Workbook(); book.active.append(["alpha", 1]); book.save(root / "made.xlsx")
(root / "made.srt").write_text("1\n00:00:01,000 --> 00:00:02,000\nHello\n"); (root / "made.url").write_text("[InternetShortcut]\nURL=https://example.com/\n")

# name: (file, the smallest change, extension of the copy)
EDITORS = {
    "text": (data / "docs/code_sample.cpp", ["type:changed"], "cpp"), "markdown": (data / "docs/notes.md", ["type:changed"], "md"), "subtitles": (root / "made.srt", ["x:sub_shift=2"], "srt"),
    "table": (data / "docs/table.csv", ["x:cell:1,0", "x:paste_cells:changed"], "csv"), "workbook": (root / "made.xlsx", ["x:go=A1", "x:enter=changed"], "xlsx"), "word": (root / "made.docx", ["x:title=Changed"], "docx"),
    "picture": (data / "image/image.png", ["x:rotate_right"], "png"), "pdf": (data / "docs/sample.pdf", ["x:rotate_right"], "pdf"), "font": (data / "misc/font.ttf", ["x:Family=Changed"], "ttf"),
    "model": (data / "model/textured.glb", ["x:mirrorx"], "glb"), "zip": (data / "misc/archive.zip", ["x:newfolder Changed"], "zip"), "shortcut": (root / "made.url", ["x:Web address=https://example.com/changed"], "url"),
    "audio": (data / "audio/tone.wav", ["x:trim 0 0.2 0.8"], "wav"), "video": (data / "video/h264.mp4", ["x:trim 0 0.5 1.5"], "mp4")}
digest = lambda p: sha256(p.read_bytes()).hexdigest()


def run(source, work, steps, during=None, reject=False):
    work.mkdir(); script = work / "steps.txt"; script.write_text("\n".join(["waitjob", *steps]), encoding="utf-8-sig"); log = work / "edit-test.txt"
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work / "edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_NOLAUNCH="1")
    # --snap opens a second decoder. Preview a harmless stand-in while
    # exercising video replacement so it doesn't keep the fixture locked.
    preview = root / "made.srt" if source.suffix.lower() == ".mp4" else source
    p = subprocess.Popen([str(exe), "--snap", str(preview), str(work / "host.png"), "--wait", "50000", "--timeout", "50000"], cwd=work, env=env); end = time.time() + 55
    try:
        while p.poll() is None and time.time() < end:
            if during and log.exists() and "log: now" in log.read_text(encoding="utf-8-sig", errors="replace"): during(); during = None
            time.sleep(.02)
        assert p.poll() == 0, "didn't finish"
    finally:
        if p.poll() is None: p.kill(); p.wait()
    text = log.read_text(encoding="utf-8-sig"); assert during is None, "never reached the outside change"
    assert "done: 0 failure(s)" in text and "unknown command" not in text and "TIMEOUT" not in text, text[-1800:]; return text


def pieces(folder): return [p for p in folder.rglob(".pluto-save-*")]


def editor(name):
    original, change, ext = EDITORS[name]; home = root / name; home.mkdir(); row = {"file": original.name}
    def fresh(label): p = home / f"{label}.{original.suffix[1:]}"; shutil.copy2(original, p); return p
    # 1: change, undo, redo, copy, and open the copy
    src = fresh("copy"); before, out = digest(src), home / f"saved.{ext}"
    # Video renders cannot preserve an editable timeline. Only a draft or
    # explicit source replacement should clear the project's dirty flag.
    after_copy = "expect:dirty=1" if name == "video" else "expect:dirty=0"
    log = run(src, home / "1", [*change, "waitjob", "expect:dirty=1", "undo", "waitjob", "expect:dirty=0", "redo", "waitjob", "expect:dirty=1", "mem:edited", f"saveas:{out}", "waitjob", after_copy])
    assert digest(src) == before and out.exists() and digest(out) != before and not pieces(home), "copy"
    row |= {"ready ms": float(re.search(r"content ready ([\d.]+) ms", log)[1]), "MB": float(re.search(r"mem edited: private ([\d.]+)", log)[1])}; run(out, home / "1b", ["expect:dirty=0"])
    if name == "video":
        src = fresh("replaced")
        log = run(src, home / "1c", [*change, "waitjob", "answer:cancel", "save", "waitjob",
                                      "expect:dirty=1", "answer:replace", "save", "waitjob", "expect:dirty=0"])
        assert "Replace the original?" in log and digest(src) != before, "explicit replacement"
        run(src, home / "1d", ["expect:dirty=0"])
    # 2: another program changes the file while the edit is open
    src = fresh("changed"); other = original.read_bytes() + (b"" if ext in ("glb",) else b"\n")
    held = []
    def outside():
        try: src.write_bytes(other); os.utime(src, (time.time() + 5,) * 2)
        except PermissionError: held.append(1)   # Pluto reads from it while it is open, so Windows refuses the other program
    log = run(src, home / "2", [*change, "waitjob", "log:now", "wait:900", "answer:replace", f"nextsaveas:{home / ('kept.' + ext)}", "save", "waitjob"], outside)
    assert held or src.read_bytes() == other, "the newer file was overwritten"; row["changed file"] = "held while open" if held else "refused" if "changed" in log.lower().split("log: now")[1] else "saved elsewhere"; assert not (home / f"kept.{ext}").exists() or digest(home / f"kept.{ext}") != before
    # 3: the target can't be replaced: the bytes stay and the edited version is kept beside it
    src = fresh("source"); locked = home / f"locked.{ext}"; shutil.copy2(original, locked); os.chmod(locked, stat.S_IREAD)
    try: log = run(src, home / "3", [*change, "waitjob", "answer:replace", f"saveas:{locked}", "waitjob", "expect:dirty=1"]); assert digest(locked) == digest(original) and digest(src) == digest(original), "read-only target"
    finally: os.chmod(locked, stat.S_IWRITE)
    row["refused save"] = "kept in a recovery folder" if [p for d in pieces(home) for p in d.rglob("*") if p.is_file()] else "refused before writing"; [shutil.rmtree(p) for p in pieces(home)]
    # 4: Cancel in the close question keeps the window and the edit; Don't save leaves the file alone
    src = fresh("close"); log = run(src, home / "4", [*change, "waitjob", "answer:cancel", "close", "wait:200", "expect:windows=1", "expect:dirty=1", "answer:dontsave", "close", "wait:200"]); assert digest(src) == digest(original), "closing changed the file"
    assert not pieces(home); return row


if __name__ == "__main__":
    only = sys.argv[4:]; failed, rows = 0, {}
    with ThreadPoolExecutor(3) as pool:
        for name, job in [(n, pool.submit(editor, n)) for n in EDITORS if not only or n in only]:
            try: rows[name] = job.result(); print("PASS", name, json.dumps(rows[name]), flush=True)
            except Exception as e: failed += 1; print("FAIL", name, type(e).__name__, str(e)[-1100:], flush=True)
    (root / "results.json").write_text(json.dumps(rows, indent=1)); print(f"{len(rows)} editors passed, {failed} failed"); sys.exit(bool(failed))
