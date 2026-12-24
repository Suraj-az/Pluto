"""Files opened from inside an archive: what is copied or edited outlives the preview's own temporary copy. Usage: test-inner-files.py Pluto.exe <new folder>"""
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import zipfile

exe, out = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(); out.mkdir(parents=True)
TABLE = b"name,count\r\none,1\r\ntwo,2\r\n"
with zipfile.ZipFile(out / "archive.zip", "w") as z: z.writestr("table.csv", TABLE)
kept = out / "kept.csv"
env = dict(os.environ, TEMP=str(out), TMP=str(out), PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_SAVE_COPY=str(kept))
# The preview goes at once, its temporary files 15 seconds later.
script = "size:900,560;wait:500;dblclick:90,185;wait:1500;action:copy_path;action:quick_edit;action:close;wait:18000"
log = out / "log.txt"
subprocess.run([str(exe), "--snap", str(out / "archive.zip"), str(out / "a.png"), "--out", str(log), "--wait", "300", "--timeout", "60000", "--script", script],
               env=env, cwd=out, timeout=70)
text = log.read_text(encoding="utf-8-sig")
copied = re.search(r"clipboard: (.+)", text)
assert copied, text
copied = Path(copied[1].strip())
assert "\\preview\\" not in str(copied) and copied.read_bytes() == TABLE, (copied, text)
print("PASS the copied path still leads to the file")
assert f"quick edit: copy {kept}" in text and kept.read_bytes() == TABLE, text
print("PASS Quick Edit works on a copy the user chose a place for")
left = [p for p in (out / "Pluto/preview").rglob("*") if p.is_file()] if (out / "Pluto/preview").exists() else []
assert not left, left
print("PASS the preview's own copy is gone")

# "Extract here" passes the archive's internet mark on to every file, as Explorer does, and leaves unmarked archives alone.
MARK = b"[ZoneTransfer]\r\nZoneId=3\r\n"
for marked in (True, False):
    place = out / f"extract-{marked}"; place.mkdir()
    with zipfile.ZipFile(place / "pack.zip", "w") as z: z.writestr("deep/er/note.txt", "hello"); z.writestr("top.txt", "hi")
    if marked: open(f"{place / 'pack.zip'}:Zone.Identifier", "wb").write(MARK)
    subprocess.run([exe, "--job", "archive.here", place / "pack.zip", "--out", place / "result.log"], env=dict(env, PLUTO_JOB_TEST="1"), timeout=60)
    for name in ("deep/er/note.txt", "top.txt"):
        file = place / name
        assert file.exists(), (name, "not extracted")
        try: found = open(f"{file}:Zone.Identifier", "rb").read()
        except FileNotFoundError: found = None
        assert found == (MARK if marked else None), (marked, name, found)
print("PASS extracted files keep the archive's internet mark")
