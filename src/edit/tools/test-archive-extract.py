"""Extract into disposable directories with no shell, drag or clipboard automation."""
import ctypes
import os
import subprocess
import sys
from io import BytesIO
import tarfile
import threading
import time
import zipfile
from pathlib import Path
from text_checks import root, session, save


def packed(files, use64=False):
    buf = BytesIO()
    original = zipfile.ZIP64_LIMIT
    try:
        if use64:
            zipfile.ZIP64_LIMIT = 64
        with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
            for path, contents in files.items():
                z.writestr(path, contents)
    finally:
        zipfile.ZIP64_LIMIT = original
    return buf.getvalue()


def review(dest, all_files=True):
    return [("x:extract_all " if all_files else "x:extract_selected ") + str(dest), "waitjob", "x:outputs"]


confirm = ["press:Extract now", "waitjob", "x:outputs"]
skip = ["set:Name conflicts=Skip existing items", "x:outputs"]
files = {"one/note.txt": b"first", "two/note.txt": b"second", "two/blank/": b"",
         "two/sub/deep.bin": b"123456", "root.txt": b"top"}
data = packed(files)
pair = [r"x:select one\note.txt", r"x:also two\note.txt"]
out = root/"twins"
out.mkdir()
(out/"note.txt").write_bytes(b"untouched")
(out/"note (2).txt").write_bytes(b"reserved")
log = session("number", data, [*pair, *review(out, False), "x:expect:staged 0", "set:Output item=2",
    "snap:conflict.png", *skip, "theme:light", "testsize:820,550", "snap:skipped.png", "press:Cancel",
    "x:outputs", *review(out, False), *confirm, "x:expect:staged 0", "expect:dirty=0"], "zip")
assert "plan items=2 files=2 bytes=11 renamed=2 skipped=0" in log and "plan items=0 files=0 bytes=0" in log
assert "published items=2 files=2 skipped=0" in log
assert {p.name: p.read_bytes() for p in out.iterdir()} == {
    "note.txt": b"untouched", "note (2).txt": b"reserved", "note (3).txt": b"first", "note (4).txt": b"second"}

out = root/"skip-out"
out.mkdir()
(out/"two").mkdir()
(out/"two/protected").write_bytes(b"stay")
(out/"root.txt").write_bytes(b"existing")
kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.CreateFileW.restype = ctypes.c_void_p
lock = kernel.CreateFileW(str(out/"root.txt"), 0x80000000, 0, None, 3, 0, None)
assert lock != ctypes.c_void_p(-1).value
try:
    log = session("skip", data, [*review(out), *skip, "snap:skip.png", *confirm, "x:expect:staged 0"], "zip")
finally:
    kernel.CloseHandle(ctypes.c_void_p(lock))
assert "published items=1 files=1 skipped=2" in log, log[-1200:]
assert (out/"one/note.txt").read_bytes() == b"first" and (out/"root.txt").read_bytes() == b"existing"
assert [p.name for p in (out/"two").iterdir()] == ["protected"]

out = root/"large-out"
large = packed({**files, "sample.bin": b"0123456789" * 1200000}, True)
assert b"PK\x06\x06" in large
log = session("zip64", large, [*review(out), "snap:zip64.png", "presscancel:Extract now", "waitjob",
    "x:outputs", "x:expect:staged 0", *review(out), *confirm, "x:expect:staged 0"], "zip")
assert "published items=0 files=0" in log and "published items=4 files=5" in log, log[-1600:]
assert (out/"sample.bin").read_bytes() == b"0123456789"*1200000
assert (out/"two/blank").is_dir() and (out/"two/sub/deep.bin").read_bytes() == b"123456"
assert {p.name for p in out.iterdir()} == {"one", "two", "sample.bin", "root.txt"}

out = root/"mixed-out"
log = session("mixed", data, [r"x:select two\note.txt", "x:rename updated.txt", "waitjob",
    "x:select two", *review(out, False), *confirm, "x:expect:staged 1", "expect:dirty=1"], "zip")
assert "published items=1 files=2" in log, log[-1100:]
assert (out/"two/updated.txt").read_bytes() == b"second" and not (out/"two/note.txt").exists()
assert (out/"two/sub/deep.bin").read_bytes() == b"123456"

out = root/"race-out"
inserted = threading.Event()


def late():
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        if (root/"race/ready.png").exists():
            (out/"root.txt").write_bytes(b"other app")
            inserted.set()
            return
        time.sleep(.01)


thread = threading.Thread(target=late, daemon=True)
thread.start()
log = session("race", data, [*review(out), "snap:ready.png", "wait:900", *confirm], "zip")
thread.join(2)
assert inserted.is_set() and "destination changed" in log and "published items=0 files=0" in log, log[-1100:]
assert {f.name: f.read_bytes() for f in out.iterdir()} == {"root.txt": b"other app"}

broken = bytearray(packed({"a.txt": b"valid", "b.txt": b"bad"}))
i = broken.rfind(b"PK\x01\x02")
broken[i+16] ^= 1  # mismatch the second member's central directory CRC
out = root/"bad-out"
log = session("bad", broken, [*review(out), *confirm], "zip")
assert "published items=0 files=0" in log and not list(out.iterdir()), log[-1100:]

encrypted = bytearray(packed({"hidden.txt": b"flagged"}))
for signature, offset in [(b"PK\x03\x04", 6), (b"PK\x01\x02", 8)]:
    encrypted[encrypted.index(signature)+offset] |= 1
log = session("encrypted", encrypted, ["x:outputs", "snap:blocked.png"], "zip")
assert "Encrypted ZIP entries" in log, log[-1200:]
log = session("unsafe", packed({"../escape.txt": b"never leave staging"}), ["x:outputs"], "zip")
assert "Couldn't open" in log and not list(root.rglob("escape.txt")), log[-1200:]

buf = BytesIO()
with tarfile.open(fileobj=buf, mode="w:gz") as t:
    member = tarfile.TarInfo("docs/what.txt")
    member.size = 4
    t.addfile(member, BytesIO(b"note"))
out = root/"tar-out"
log = session("tar", buf.getvalue(), ["snap:format.png", *review(out), *confirm, *save("tar", "converted.zip")], "tar.gz")
assert "published items=1 files=1" in log and (out/"docs/what.txt").read_bytes() == b"note", log[-1300:]
with zipfile.ZipFile(root/"tar/converted.zip") as z:
    assert z.read("docs/what.txt") == b"note"
sys.path.insert(0, str(Path(__file__).resolve().parents[3]/"tools"))
import type_samples
type_samples.seven(root/"names.7z", {"漫画/一.txt": b"one", "Книга.txt": b"two"})   # tar.exe leaves out names outside the code page
out = root/"names-out"
log = session("names", (root/"names.7z").read_bytes(), [*review(out), *confirm], "7z")
assert (out/"漫画/一.txt").read_bytes() == b"one" and (out/"Книга.txt").read_bytes() == b"two", log[-1100:]
cab = root/"example.cab"
(root/"label.txt").write_bytes(b"cab source")
subprocess.run([os.path.join(os.environ["SystemRoot"], "System32", "makecab.exe"), "label.txt", cab.name],
               cwd=root, timeout=15, capture_output=True, check=True)
out = root/"cab-out"
log = session("cab", cab.read_bytes(), ["snap:readonly.png", *review(out), *confirm, *save("cab", "copy.zip")], "cab")
assert "published items=1 files=1" in log and (out/"label.txt").read_bytes() == b"cab source", log[-1100:]
with zipfile.ZipFile(root/"cab/copy.zip") as z:
    assert z.read("label.txt") == b"cab source"
assert not list(root.rglob(".pluto-extract-*"))
print("PASS destination review, numbered and skipped conflicts, locked item, ZIP64, cancellation, mixed edits, races, CRC, unsupported flags and conversion")
