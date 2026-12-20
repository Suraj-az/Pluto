"""Inspect the exact prepared set after close. Never use the system clipboard or mouse."""
from hashlib import sha256
from io import BytesIO
import os
import shutil
import zipfile
from text_checks import root, session


a, b = b"one" * 12000, b"different" * 16384
data = BytesIO()
with zipfile.ZipFile(data, "w", zipfile.ZIP_DEFLATED) as z:
    for name, body in [("first/bill.txt", a), ("second/BILL.txt", b), ("first/empty/", b""),
                       ("first/sub/note.txt", b"note"), ("other/bill (2).txt", b"existing"),
                       ("文档/文件.txt", b"unicode")]:
        z.writestr(name, body)
data = data.getvalue()


def run(name, steps, expected=None, archive=data):
    log = session(name, archive, [*steps, "waitjob", "wait:200"], "zip")
    folders = list((root/name/"Pluto/drag").glob("*/h"))
    if expected is None:
        assert not folders, folders
        return log
    assert len(folders) == 1, (folders, log)
    staged = folders[0]
    actual = {p.relative_to(staged).as_posix(): (None if p.is_dir() else sha256(p.read_bytes()).digest())
              for p in staged.rglob("*")}
    assert actual == {k:(sha256(v).digest() if v is not None else None) for k,v in expected.items()}, actual
    assert not (staged.parent/".active").exists()
    return staged


one = [r"x:select first\bill.txt"]
pair = [*one, r"x:also second\BILL.txt"]
copies = {"bill.txt":a, "BILL (2).txt":b}
staged = run("single", [*one, "ckey:c", "waitjob", "x:expect:staged 0", "expect:dirty=0"], {"bill.txt":a})
# Simulate a recipient reading the published paths only after Pluto exited.
parent = root/"single"
shutil.copyfile(staged/"bill.txt", parent/"bill.txt")
assert (parent/"bill.txt").read_bytes() == a and (parent/"source.zip").read_bytes() == data
run("duplicate", ["press:Browse and search", "waitjob", "set:Search folder=bill", "set:Include subfolders=1",
    "press:Search", "waitjob", *pair, "snap:copy.png", "press:Copy"], copies)
run("menu", [r"x:browse first\sub", "waitjob", "menu:Copy", "rclick:0.30,0.067"], {"note.txt":b"note"})
run("suffix", [*pair, r"x:also other\bill (2).txt", "press:Copy"],
    {"bill.txt":a, "bill (2).txt":b"existing", "BILL (3).txt":b})
run("drag", [*pair, "x:drag_selection", "waitjob", "wait:250", *one, "x:delete", "waitjob",
    "x:expect:staged 1", "undo"], copies)
run("tree", ["x:select first", r"x:also first\bill.txt", r"x:also 文档\文件.txt", "press:Copy"],
    {"first":None, "first/empty":None, "first/sub":None, "first/sub/note.txt":b"note", "first/bill.txt":a,
     "文件.txt":b"unicode"})
run("renamed", [*one,"x:rename rev.txt","waitjob",r"x:select first\rev.txt","ckey:c","waitjob",
    "undo","x:expect:files 5"], {"rev.txt":a})
run("mixed", [*one,"x:rename rev.txt","waitjob","x:select first","press:Copy"],
    {"first":None,"first/empty":None,"first/sub":None,"first/sub/note.txt":b"note","first/rev.txt":a})
run("cancel", [*pair, "presscancel:Copy", "waitjob", "x:expect:staged 0", "expect:dirty=0"])
os.environ["PLUTO_TEST_CLIPBOARD_FAIL"] = "1"
try:
    run("busy", [*pair, "press:Copy", "waitjob", "expect:dirty=0"])
finally:
    del os.environ["PLUTO_TEST_CLIPBOARD_FAIL"]
# Damage one selected member, after the other has been written to the private stage.
damaged = bytearray(data)
with zipfile.ZipFile(BytesIO(data)) as z:
    entry = z.getinfo("second/BILL.txt")
    damaged[entry.header_offset + 30 + len(entry.filename) + entry.compress_size//2] ^= 0x10
run("corrupt", [*pair, "press:Copy", "waitjob", "expect:dirty=0"], archive=bytes(damaged))
print("PASS exact outgoing copies and drag preparation, collision names, mixed edits and failed sets")
