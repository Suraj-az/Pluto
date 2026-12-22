"""Verify the media release archives together, offline, without running the binaries."""
import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TP = ROOT / "third_party"
MEDIA = TP / "media"


def digest(f):
    return hashlib.file_digest(f, "sha256").hexdigest()


def expect(actual, expected, label):
    if actual != expected:
        raise ValueError(f"Media mismatch in {label}")


def check(binary, source):
    pins = json.loads((MEDIA / "build.json").read_bytes())
    files = {f["path"]: f for f in json.loads((ROOT / "installer/release-inputs.json").read_bytes())}
    for file, field in ((binary, "binarySha256"), (source, "sourceSha256")):
        with file.open("rb") as f:
            expect(digest(f), pins[field], file)
    headers = ["include/mpv/" + h for h in ("client.h", "render.h", "render_gl.h", "stream_cb.h")]
    programs = ("ffmpeg.exe", "ffprobe.exe", "libmpv-2.dll")
    with zipfile.ZipFile(source) as s, zipfile.ZipFile(binary) as b:
        inventory = [*headers, *programs, "SHA256SUMS", "inputs.json", "imports.txt"]
        expect(sorted(b.namelist()), sorted(inventory), "binary file list")
        expect(b.read("inputs.json"), s.read("inputs.json"), "source and binary inventory")
        expect(hashlib.sha256(s.read("pluto/lock.json")).hexdigest(), pins["lockSha256"], "source lock")
        build = s.read("BUILD.txt").decode().splitlines()
        url = "https://github.com/Suraj-az/Pluto-media/"
        expect(build[1:3], [url + "tree/" + pins["commit"], url + "archive/" + pins["commit"] + ".zip"],
               "recipe commit")
        if b"vulkan-1.dll" in b.read("imports.txt").lower():
            raise ValueError("Unexpected mandatory Vulkan runtime")
        sums = []
        for member in programs:
            expected = files[member]
            expect(b.getinfo(member).file_size, expected["size"], member)
            with b.open(member) as f:
                total = digest(f)
            expect(total, expected["sha256"].lower(), member)
            sums.append(f"{total}  {member}")
        expect(sorted(b.read("SHA256SUMS").decode().splitlines()), sorted(sums), "binary checksums")
        for member in headers:
            expect(b.read(member).replace(b"\r\n", b"\n"),
                   (TP / "mpv" / member).read_bytes().replace(b"\r\n", b"\n"), member)

    notices = MEDIA / "NOTICES.txt"
    for key, file in [(r"licenses\Media-Notices.txt", notices),
                      (r"licenses\Draco-Apache-2.0.txt", TP / "draco/LICENSE"),
                      ("THIRD-PARTY.txt", ROOT / "installer/THIRD-PARTY.txt")]:
        expect(file.stat().st_size, files[key]["size"], key)
        with file.open("rb") as f:
            expect(digest(f), files[key]["sha256"].lower(), key)
    with tempfile.TemporaryDirectory() as folder:
        generated = Path(folder) / "notices.txt"
        subprocess.run([sys.executable, ROOT / "tools/media-notices.py", source, generated,
                        "--sha256", pins["sourceSha256"]], check=True)
        expect(generated.read_bytes(), notices.read_bytes(), "license notices")
    print("Verified media inputs and Windows archive for", pins["commit"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("binary", type=Path)
    cli.add_argument("source", type=Path)
    args = cli.parse_args()
    check(args.binary, args.source)
