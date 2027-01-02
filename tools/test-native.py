"""Use private fixtures, a private registry file and a DLL with no installed resident."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import zipfile

out, build, data = map(Path, sys.argv[1:])


def run(name, *args):
    print("Running", name, flush=True)
    subprocess.run([out / (name + "_test.exe"), *args], check=True, timeout=70, cwd=out)


run("setup_paths")
# PLUTO_TEST_CLIPBOARD selects simulated clipboard operations elsewhere.
# Only this separate, explicit opt-in may replace the Windows clipboard.
run("clipboard", "--session-clipboard" if os.environ.get("PLUTO_ALLOW_SESSION_CLIPBOARD") == "1" else "--attribution")
os.environ["PLUTO_EDITS_DIR"] = str(out / "recovery")
run("edit_save", out / "saves")
run("thumb_reg", out / "reg.hiv")
photo = data / "image/photo.jpg"
dll = build / "PlutoThumbs64.dll"
# The fallback test must have no Pluto.exe alongside its DLL.
copy = out / dll.name
shutil.copyfile(dll, copy)
run("thumb_fallback", copy, photo, out / "fallback.hiv")
run("thumb", dll, out, "256", "2", photo, data / "image/alpha.png")
dest = out / "target"
dest.mkdir()
archive = out / "fixture.zip"
with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("folder/caf\u00e9.txt", b"payload")
    z.writestr("zero.txt", b"")
run("file_drag", dest, archive)
