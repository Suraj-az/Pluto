"""Disposable ZIP edits. Validate members independently with the Python ZIP reader."""
from io import BytesIO
import os
import struct
import threading
import time
import zipfile
from text_checks import root, session, save

files = {"one/note.txt": b"first", "two/note.txt": b"other",
         "docs/nested/keep.txt": b"abc" * 1500, "root.txt": b"start"}
buf = BytesIO()
with zipfile.ZipFile(buf, "w") as z:
    for path, contents in files.items():
        info = zipfile.ZipInfo(path, (2023, 6, 20, 12, 4, 30))
        info.comment = b"entry metadata"
        z.writestr(info, contents, zipfile.ZIP_DEFLATED, compresslevel=9)
data = buf.getvalue()
incoming = root/"updated.txt"
incoming.write_bytes(b"other data")


def compressed(raw, info):
    offset = info.header_offset
    n, e = struct.unpack_from("<HH", raw, offset + 26)
    offset += 30 + n + e
    return raw[offset:offset + info.compress_size]


def check(name, result, edits):
    raw = (root/name/result).read_bytes()
    expected = dict(files)
    expected.update(edits)
    expected = {k: v for k, v in expected.items() if v is not None}
    with zipfile.ZipFile(BytesIO(data)) as src, zipfile.ZipFile(BytesIO(raw)) as z:
        assert z.testzip() is None
        assert len({p.casefold() for p in z.namelist()}) == len(z.namelist())
        actual = {p: z.read(p) for p in z.namelist() if not p.endswith("/")}
        assert actual == expected, list(actual)
        for p in files.keys() - edits.keys():
            before, after = src.getinfo(p), z.getinfo(p)
            assert (before.CRC, before.date_time, before.compress_type) == (after.CRC, after.date_time, after.compress_type)
            assert compressed(raw, after) == compressed(data, before), p


replace = [r"x:select one\note.txt", "x:replace " + str(incoming), "waitjob"]
remove = ["x:select docs", "x:delete", "waitjob"]
rename = ["x:select root.txt", "x:rename memo.txt", "waitjob"]
revert = ["press:Revert this change", "waitjob", "x:review"]
log = session("edits", data, [*replace, *remove, *rename, "x:review", "snap:changes.png",
    *save("edits", "changes.zip"), r"set:Changed items=2 · Delete · docs", *revert, *save("edits", "keep.zip"),
    "undo", "waitjob", *save("edits", "undo.zip"), "redo", "waitjob", r"set:Changed items=1 · Replace · one\note.txt ← updated.txt",
    *revert, *save("edits", "rename.zip"), *revert, *save("edits", "original.zip")], "zip")
assert r"Replace · one\note.txt ← updated.txt" in log and "Delete · docs" in log and "Rename · root.txt → memo.txt" in log, log[-2000:]
assert "changes=0" in log
renamed = {"root.txt": None, "memo.txt": b"start"}
modified = {**renamed, "one/note.txt": incoming.read_bytes()}
for dest in ("changes.zip", "undo.zip"):
    check("edits", dest, {**modified, "docs/nested/keep.txt": None})
check("edits", "keep.zip", modified)
check("edits", "rename.zip", renamed)
check("edits", "original.zip", {})

log = session("chain", data, [*replace, "x:select one", "x:rename moved", "waitjob", r"set:Changed items=1 · Replace · one\note.txt ← updated.txt",
    "snap:dependent.png", "press:Review change 2 first", *revert, *revert, *save("chain", "result.zip")], "zip")
assert "changes=0" in log
check("chain", "result.zip", {})

log = session("group", data, [r"x:select one\note.txt", r"x:also two\note.txt", "x:delete", "waitjob",
    r"set:Changed items=1 · Delete · one\note.txt", *revert, *save("group", "one.zip"), "undo", "waitjob", "undo", "waitjob",
    "x:review", *save("group", "result.zip")], "zip")
assert "changes=0" in log
check("group", "one.zip", {"two/note.txt": None})
check("group", "result.zip", {})

extra = root/"root.txt"
extra.write_bytes(b"another")
log = session("add", data, ["x:add " + str(extra), "waitjob", "x:review", "theme:light",
    "testsize:800,540", "snap:small.png", *save("add", "both.zip"), *revert, *save("add", "result.zip")], "zip")
assert "Add · root (2).txt" in log
check("add", "both.zip", {"root (2).txt": b"another"})
check("add", "result.zip", {})

session("case", data, ["x:select root.txt", "x:rename Root.txt", "waitjob", *save("case", "result.zip")], "zip")
check("case", "result.zip", {"root.txt": None, "Root.txt": b"start"})

log = session("collision", data, ["x:select root.txt", "x:rename one", "waitjob", "key:esc", "x:review",
    *save("collision", "same.zip")], "zip")
assert "changes=0" in log and "already in use" in log, log[-1500:]
check("collision", "same.zip", {})

# Replace the source with a different file ID but identical content, size and mtime.
changed = threading.Event()


def replace_parent():
    source = root/"changed/source.zip"
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        if (source.parent/"ready.png").exists():
            stat = source.stat()
            temp = root/"other.zip"
            temp.write_bytes(data)
            os.utime(temp, ns=(stat.st_atime_ns, stat.st_mtime_ns))
            # Windows keeps the original ZIP open for lazy reads. Move that
            # handle-backed file away first, then put its twin at the old path.
            source.rename(root/"previous.zip")
            temp.rename(source)
            assert stat.st_ino != source.stat().st_ino
            changed.set()
            return
        time.sleep(.01)


thread = threading.Thread(target=replace_parent, daemon=True)
thread.start()
log = session("changed", data, [*replace, "snap:ready.png", "wait:950",
    *save("changed", "rejected.zip"), "expect:dirty=1"], "zip")
thread.join(2)
assert changed.is_set() and "changed outside Pluto" in log and not (root/"changed/rejected.zip").exists(), log[-1300:]

session("package", data, [*rename, "snap:package.png", *save("package", "copy.jar")], "jar")
check("package", "copy.jar", renamed)
print("PASS member restore, dependencies, group undo, collisions, replacement, raw ZIP bytes, external revision and package copy")
