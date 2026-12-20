"""Exercise the private Windows transfer harness and/or the ZIP preview of a development build."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile


def fixture(path, preview):
    with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("folder/café.txt", b"payload")
        prefix = "folder/" if preview else ""
        archive.writestr(prefix + "empty/", b"")
        archive.writestr(prefix + "zero.txt", b"")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--harness", type=Path)
    parser.add_argument("--pluto", type=Path, help="development Pluto.exe for the --snap row interaction")
    args = parser.parse_args()
    if not args.harness and not args.pluto:
        parser.error("supply --harness, --pluto, or both")
    with tempfile.TemporaryDirectory(prefix="pluto-transfer-") as temp:
        work = Path(temp)
        env = dict(os.environ, TEMP=temp, TMP=temp)
        env.pop("PLUTO_TEST_DRAG_DIR", None)
        if args.harness:
            archive, dest = work / "native.zip", work / "copied"
            fixture(archive, False)
            dest.mkdir()
            subprocess.run([args.harness.resolve(), dest, archive], env=env, check=True, timeout=60)
        if args.pluto:
            archive, dest = work / "preview.zip", work / "from-row"
            fixture(archive, True)
            dest.mkdir()
            env["PLUTO_TEST_DRAG_DIR"] = str(dest)
            report = work / "status.txt"
            subprocess.run([args.pluto.resolve(), "--snap", archive, work / "preview.png",
                            "--wait", "800", "--out", report, "--script",
                            "title_drag;drag:240,184,320,184;wait:3000;expect:hdrop 1 path(s)"],
                           env=env, timeout=60, check=True)
            status = report.read_text(encoding="utf-8-sig", errors="replace")
            if "title caption=1 existing capture preserved=1 cancel released=1" not in status:
                raise RuntimeError("Native caption/capture regression\n" + status)
            if ("hdrop 1 path(s)" not in status or (dest / "folder/café.txt").read_bytes() != b"payload"
                    or not (dest / "folder/empty").is_dir() or (dest / "folder/zero.txt").read_bytes() != b""):
                raise RuntimeError("ZIP preview row did not deliver the expected hierarchy and bytes\n" + status)
            print("PASS ZIP preview row and transferred bytes")


if __name__ == "__main__":
    main()
