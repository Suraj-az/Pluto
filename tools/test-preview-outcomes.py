"""Check fallback reasons, edit eligibility and visible title hit targets in a development build."""
import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("testdata", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    data = args.testdata.resolve(strict=True)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    unknown = out / ("long-preview-filename-" * 4 + ".plutotest")
    unknown.write_bytes(bytes(range(256)))
    offline = out / "offline.pdf"
    shutil.copyfile(data / "docs/sample.pdf", offline)
    if not ctypes.windll.kernel32.SetFileAttributesW(str(offline), 0x1020):
        raise ctypes.WinError()

    def snap(name, path, script, scale=1, binary=exe):
        report = out / (name + ".txt")
        subprocess.run([str(binary), "--snap", str(path), str(out / (name + ".png")),
                        "--wait", "350", "--out", str(report), "--script", script],
                       check=True, timeout=45, env=dict(os.environ, PLUTO_TEST_SCALE=str(scale)))
        text = report.read_text(encoding="utf-8-sig")
        if ": FAIL" in text or "saved=1" not in text:
            raise AssertionError(text)
        return text

    cases = [
        ("good", data / "docs/sample.pdf", "Page 1", "docs.pdf"),
        ("password", data / "docs/password.pdf", "Password required", "files.info"),
        ("damaged", data / "docs/broken.pdf", "Damaged PDF", "files.info"),
        ("missing", out / "missing.plutotest", "File unavailable", "files.info"),
        ("offline", offline, "File is offline", "files.info"),
        ("unknown", unknown, "File details", "files.info"),
    ]
    for name, file, reason, provider in cases:
        text = snap(name, file, "expect:" + reason + ";action:quick_edit")
        if "previewer=" + provider not in text or (name != "good" and "quick_edit -> not handled" not in text):
            raise AssertionError(text)
        print("PASS", name, reason)

    engines = out / "without-engines"
    engines.mkdir()
    shutil.copyfile(exe, engines / exe.name)
    text = snap("missing-engine", data / "docs/sample.pdf", "expect:Preview engine unavailable;action:quick_edit",
                binary=engines / exe.name)
    if "quick_edit -> not handled" not in text:
        raise AssertionError(text)
    for scale in (1, 1.5, 2):
        for width in (360, 920):
            name = f"title-{width}-{scale}"
            text = snap(name, unknown, f"size:{width},370;wait:200;title_layout", scale)
            hit = re.search(r"title width=(\d+) ready=1 hits=(\d+)/(\d+) close=1 more=1", text)
            if not hit or int(hit[1]) != round(width * scale) or hit[2] != hit[3]:
                raise AssertionError(text)
            print("PASS", name, hit.group(0))
    text = snap("sequence", data / "sequence/png/shot_0001.png", "size:920,480;wait:600;title_layout")
    if "sequence=1" not in text:
        raise AssertionError(text)


if __name__ == "__main__":
    main()
