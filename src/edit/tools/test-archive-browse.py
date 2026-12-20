"""Verify browsing, exact member identity, lazy Save As, and editing after a copy."""
from io import BytesIO
import zipfile
from text_checks import root, session, save


def packed(files):
    data = BytesIO()
    with zipfile.ZipFile(data, "w", zipfile.ZIP_DEFLATED) as z:
        for name, content in files:
            z.writestr(name, content)
    return data.getvalue()


def check(path, files):
    with zipfile.ZipFile(path) as z:
        assert z.testzip() is None
        assert len(z.namelist()) == len(set(z.namelist()))
        assert {name:z.read(name) for name in z.namelist() if not name.endswith("/")} == {
            name:content for name,content in files if not name.endswith("/")}, z.namelist()
        assert all(name in z.namelist() for name, _ in files if name.endswith("/"))


files = [("文档/one/note.txt", b"first"), ("two/NOTE.txt", b"second is longer"), ("blank/", b""),
         ("three/sub/data.bin", b"012345"*2000), ("top.txt", b"root"), ("two/readme.md", b"# title")]
data = packed(files)
browse = ["press:Browse and search", "waitjob", "x:browser"]
find = ["set:Search folder=note", "set:Include subfolders=1", "press:Search", "waitjob", "x:browser"]
log = session("browse", data, ["x:expect:staged 0", *browse, *find, "set:Order=Largest first", "waitjob",
    "x:browser", "snap:results.png", "x:expect:staged 0", r"x:select two\NOTE.txt",
    "x:extract_selected "+str(root/"browse/extract"), "waitjob", "press:Extract now", "waitjob", "x:expect:staged 0",
    *save("browse","copy.zip"), "x:expect:staged 0", "x:browse blank", "waitjob", "x:browser",
    "press:Up", "waitjob", "x:browser", r"x:browse 文档\one", "waitjob", "x:browser",
    "set:Search folder=note", "press:Search", "waitjob", "x:browser", "snap:nested.png",
    r"x:select 文档\one\note.txt", "x:rename memo.txt", "waitjob", "x:expect:staged 1",
    "x:browser", *save("browse", "edited.zip"), "x:expect:staged 1", "undo", "waitjob", *save("browse", "restored.zip"),
    "redo", "waitjob", *save("browse", "again.zip")], "zip")
assert "shown=2 changes=0 folder= | two\\NOTE.txt | 文档\\one\\note.txt" in log, log
assert "shown=0 changes=0 folder=blank" in log and "shown=1 changes=0 folder=文档\\one" in log
assert (root/"browse/extract/NOTE.txt").read_bytes() == b"second is longer"
for dest in ("copy", "restored"):
    check(root/"browse"/(dest+".zip"), files)
    with zipfile.ZipFile(root/"browse"/(dest+".zip")) as z:
        assert z.namelist() == [name for name,_ in files]
for dest in ("edited","again"):
    check(root/"browse"/(dest+".zip"), [("文档/one/memo.txt", b"first"), *files[1:]])

log = session("delete", data, [*browse, *find, r"x:select two\NOTE.txt", "x:delete", "waitjob",
    "x:expect:staged 1", "x:expect:files 4", "x:browser", *save("delete", "deleted.zip"),
    "undo", "waitjob", "x:expect:files 5", *save("delete","same.zip")], "zip")
assert "changes=1" in log
check(root/"delete/deleted.zip", [files[0], *files[2:]])
check(root/"delete/same.zip", files)
session("movefolder", data, ["x:select two", "x:rename moved", "waitjob", "x:expect:staged 2",
    *save("movefolder","renamed.zip"), "undo", "waitjob", *save("movefolder","restored.zip")], "zip")
check(root/"movefolder/renamed.zip", [(k.replace("two/","moved/"), v) for k,v in files])
check(root/"movefolder/restored.zip", files)

many = packed([(f"group{i//200:03}/file{i:06}.txt", b"small") for i in range(20000)])
log = session("large", many, ["mem:open", "x:expect:files 20000", "x:expect:staged 0",
    "presscancel:Browse and search", "waitjob", "x:expect:staged 0", *browse,
    "set:Search folder=file009999", "set:Include subfolders=1", "press:Search", "waitjob",
    "x:browser", "mem:result", "press:Tree view", "x:expect:staged 0", "expect:dirty=0"], "zip")
assert "shown=1 changes=0 folder= | group049\\file009999.txt" in log, log
print("\n".join(x for x in log.splitlines() if "mem " in x or "content ready" in x))
print("PASS archive browsing, search, empty folders, Unicode, duplicate names, exact edits and lazy saves")
