"""A file that can't be read says so and can't be saved; a save that fails names the folder with the edited copy; a font asks before it loses its family name.
Usage: python test-save-failures.py <private Pluto.exe> <new output folder>"""
from pathlib import Path
import os
import subprocess

from fontTools.ttLib import TTFont

from text_checks import exe, root, save, session

# Every kind that reads its file whole. Nothing opens, nothing is written, and no key or click reaches an editor without content.
broken = {"pdf": b"%PDF-1.7\nnothing", "xlsx": b"PK\x03\x04 broken", "docx": b"PK\x03\x04 broken", "ttf": b"\0\1\0\0broken",
          "lnk": b"not a shortcut", "zip": b"PK\x03\x04 broken", "txt": b"a\0b\0\0\0" * 40}
for ext, data in broken.items():
    if ext == "txt": continue   # a text file with zeros opens; see the encoding suite
    name = "broken-" + ext
    log = session(name, data, ["snap:dark.png", "key:a", "ckey:a", "key:delete", "key:f2", "expect:dirty=0", "save", *save(name, "copy." + ext),
                               "theme:light", "snap:light.png", "describe:all", "close", "wait:300", "expect:windows=0"], ext)
    assert "error: Couldn't open source." + ext in log, log[-1500:]
    assert not (root/name/("copy." + ext)).exists(), name

# Another program holds the original: the edited copy stays, and the message says where.
work = root/"kept"
work.mkdir()
source = work/"source.csv"
source.write_bytes(b"a,b\r\n1,2\r\n")
(work/"steps.txt").write_text("\n".join(["waitjob", "x:cell:1,0", "type:9", "answer:replace", "save", "waitjob", "expect:dirty=1", "snap:kept.png"]), encoding="utf-8-sig")
env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{work/'steps.txt'}|{work}", PLUTO_EDITS_DIR=str(work/"edits"), TEMP=str(work), TMP=str(work))
with source.open("rb"):
    subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"], env=env, cwd=work, timeout=60, check=True)
log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
kept = list(work.glob(".pluto-save-*"))
assert "done: 0 failure(s)" in log and len(kept) == 1, log[-1500:]
assert (kept[0]/"edited.csv").read_bytes() == b"a,b\r\n9,2\r\n" and source.read_bytes() == b"a,b\r\n1,2\r\n"
line = next(s for s in log.splitlines() if "dialog: \"Couldn't save\"" in s)
assert str(kept[0]).lower() in line.lower(), line
print("pass kept")

# Only the English family name is cleared
font = (Path(os.environ["WINDIR"])/"Fonts/arial.ttf").read_bytes()
clear = ["x:Family=", "expect:dirty=1"]
for name, answer in (("font-asks", "cancel"), ("font-goes", "saveanyway")):
    log = session(name, font, [*clear, "answer:" + answer, *save(name, "copy.ttf")], "ttf")
    assert "Save without a family name?" in log, log[-1200:]
    copy = root/name/"copy.ttf"
    assert copy.exists() == (answer != "cancel")
    if copy.exists(): assert TTFont(copy)["name"].getName(1, 3, 1, 0x409) is None
print("PASS unreadable files, a kept copy and an empty family name")
