"""What an archive holds stays: ZIP comments and attributes, plain names, and a word about links and Unix permissions.
Usage: python test-archive-keeps.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
from io import BytesIO
import os
import subprocess
import tarfile
import zipfile

from text_checks import exe, root, save, session

pool, jobs = ThreadPoolExecutor(3), []


def go(name, data, steps, ext, *said, check=None, unsaid=()):
    def one():
        log = session(name, data, steps, ext)
        for line in said: assert line in log, (name, line, log[-2500:])
        for line in unsaid: assert line not in log, (name, line, log[-2500:])
        if check: check(root/name)
    jobs.append(pool.submit(one))


def entry(z, name, body, mode):
    info = zipfile.ZipInfo(name, (2024, 5, 6, 7, 8, 10))
    info.create_system, info.external_attr, info.comment = 3, mode << 16, b"about " + name.encode()
    z.writestr(info, body, zipfile.ZIP_DEFLATED)


def tar(*items):
    buf = BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as t:
        for name, mode, link in items:
            info = tarfile.TarInfo(name)
            info.mode = mode
            if link: info.type, info.linkname = tarfile.SYMTYPE, link
            else: info.size = 4
            t.addfile(info, None if link else BytesIO(b"text"))
    return buf.getvalue()


# ZIP: the archive's comment, and the attributes and comments of renamed, moved and replaced items
buf = BytesIO()
with zipfile.ZipFile(buf, "w") as z:
    z.comment = b"release 5"
    entry(z, "bin/", b"", 0o40755)
    entry(z, "bin/run.sh", b"#!/bin/sh\n", 0o100755)
    entry(z, "tool.sh", b"#!/bin/sh\n", 0o100755)
    entry(z, "swap.sh", b"old", 0o100750)
packed = buf.getvalue()
(root/"new.sh").write_bytes(b"new content")


def zipped(work):
    with zipfile.ZipFile(work/"copy.zip") as z:
        assert z.testzip() is None and z.comment == b"release 5", z.comment
        got = {i.filename: (i.external_attr >> 16, i.create_system, i.comment, z.read(i)) for i in z.infolist()}
    assert got == {"apps/": (0o40755, 3, b"about bin/", b""), "apps/run.sh": (0o100755, 3, b"about bin/run.sh", b"#!/bin/sh\n"),
                   "start.sh": (0o100755, 3, b"about tool.sh", b"#!/bin/sh\n"),
                   "swap.sh": (0o100750, 3, b"about swap.sh", b"new content")}, got


go("zip", packed, ["x:select tool.sh", "x:rename start.sh", "waitjob", "x:select bin", "x:rename apps", "waitjob", "x:select swap.sh",
                   "x:replace " + str(root/"new.sh"), "waitjob", *save("zip", "copy.zip")], "zip", check=zipped)

# tar: links and permissions don't survive a repack on Windows, so the original can't be replaced
ask = 'dialog: "Replace the original?"'
rename = ["x:select a.txt", "x:rename b.txt", "waitjob", "describe:all", "answer:cancel", "save", "waitjob"]
go("modes", tar(("a.txt", 0o644, ""), ("run.sh", 0o755, "")), rename, "tar.gz", "the Unix permissions of 1 item.", unsaid=[ask])
go("links", tar(("a.txt", 0o644, ""), ("now", 0o777, "a.txt")), rename, "tar.gz", "Copy only", unsaid=[ask])
go("plain", tar(("a.txt", 0o644, ""), ("c.txt", 0o644, "")), rename, "tar.gz", ask, unsaid=["Copy only"])

# Names that begin with @ are packed as they are
scoped = BytesIO()
with zipfile.ZipFile(scoped, "w") as z:
    for name in "@types/node/index.d.ts", "@solo.txt", "@\xe9t\xe9.txt", "plain/p.txt": z.writestr(name, name)
names = {"@types/node/index.d.ts", "@solo.txt", "@\xe9t\xe9.txt", "plain/p.txt"}


def listed(work):
    with tarfile.open(work/"copy.tar.gz") as t:
        assert {m.name for m in t if m.isfile()} == names, t.getnames()
        assert t.extractfile("@solo.txt").read() == b"@solo.txt"


go("names", scoped.getvalue(), save("names", "copy.tar.gz"), "zip", check=listed)

# A name that can't be used stays in the box
go("name", packed, ["x:select tool.sh", "key:F2", "waitjob", "type:a/b?", "key:enter", "wait:200", "describe:all", "expect:dirty=0",
                    "key:home", "key:right", "key:delete", "key:right", "key:delete", "key:enter", "waitjob", "expect:dirty=1", *save("name", "copy.zip")], "zip",
   check=lambda work: "ab.sh" in zipfile.ZipFile(work/"copy.zip").namelist() or exit("name lost"))

# Files keep the archive's mark for "from the internet"
mark = "[ZoneTransfer]\r\nZoneId=3\r\nHostUrl=https://example.com/\r\n"


def marked():
    for ext, data in ("zip", packed), ("tar.gz", tar(("a.txt", 0o644, ""))):
        work, out = root/("mark-" + ext), root/("mark-out-" + ext)
        work.mkdir()
        source = work/("source." + ext)
        source.write_bytes(data)
        with open(str(source) + ":Zone.Identifier", "w", newline="") as f: f.write(mark)
        (work/"steps.txt").write_text("\n".join(["waitjob", "ckey:a", "press:Copy", "waitjob", "x:extract_all " + str(out), "waitjob", "press:Extract now", "waitjob"]), encoding="utf-8-sig")

        env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{work/'steps.txt'}|{work}", PLUTO_EDITS_DIR=str(work/"edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
        subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"], env=env, cwd=work, timeout=60, check=True)
        files, copied = ([p for p in where.rglob("*") if p.is_file()] for where in (out, work/"Pluto/drag"))
        assert files and len(copied) >= len(files), (work/"edit-test.txt").read_text(encoding="utf-8-sig")[-1500:]
        for p in files + copied:
            with open(str(p) + ":Zone.Identifier", newline="") as f: assert f.read() == mark, p
    print("pass marks")


jobs.append(pool.submit(marked))
for job in jobs: job.result()
print("PASS comments, attributes, links, permissions, names and marks")
