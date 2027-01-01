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

    broken = {}
    for ext in ("jpg", "mp4", "docx", "xlsx", "zip", "glb", "ttf", "psd", "sqlite", "json"):
        for state, bytes_ in (("empty", b""), ("broken", b"\x00\x01not really a file of this kind" * 40)):
            broken[state, ext] = out / f"{state}.{ext}"
            broken[state, ext].write_bytes(bytes_)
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

    for (state, ext), file in broken.items():
        text = snap(f"{state}-{ext}", file, "wait:300;action:quick_edit")
        reason = "This file is empty" if state == "empty" else "couldn't show this file"
        if "previewer=files.info" in text:
            # Text that isn't valid yet can still be repaired as text.
            if reason not in text or (ext != "json" and "quick_edit -> not handled" not in text):
                raise AssertionError(text)
        elif ext not in ("json",):
            raise AssertionError(text)
        print("PASS", state, ext)
    text = snap("gone", out / "missing.jpg", "wait:300;action:open_default;action:copy_file")
    if text.count("note: This file is no longer here") != 2:
        raise AssertionError(text)
    print("PASS gone")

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
    # Drive the actual DPI handler, without changing system display settings.
    # The window keeps its physical size, so relying on WM_SIZE alone leaves
    # stale hit targets or a blank canvas after dropping old device objects.
    for kind, fixture in (("pdf", "docs/sample.pdf"), ("image", "sequence/png/shot_0001.png")):
        text = snap("dpi-" + kind, data / fixture, "size:900,560;action:info.toggle;wait:300;"
                    "display_dpi:144;wait:250;surface_state;title_layout;"
                    "display_dpi:96;wait:250;surface_state;title_layout;"
                    "action:info.toggle;size:720,430;wait:250;surface_state", scale=0)
        states = [s for s in text.splitlines() if "surfaces dpi=" in s]
        expected = ["dpi=144 title_px=72 title=1 canvas=1 info=1",
                    "dpi=96 title_px=48 title=1 canvas=1 info=1",
                    "dpi=96 title_px=48 title=1 canvas=1 info=-1"]
        if len(states) != len(expected) or any(e not in s for e, s in zip(expected, states)):
            raise AssertionError(text)
        hits = re.findall(r"title width=\d+ ready=1 hits=(\d+)/(\d+) close=1 more=1", text)
        if len(hits) != 2 or any(a != b or a == "0" for a, b in hits):
            raise AssertionError(text)
        print("PASS display recreation", kind)

        # Exercise the worker's explicit device release independently of DPI.
        # Keep the file open long enough for a stale callback to be observable.
        provider = "docs.pdf" if kind == "pdf" else "image.wic"
        turn = "key:pgdn;wait:500;expect:Page 2;" if kind == "pdf" else ""
        text = snap("reopen-" + kind, data / fixture, "wait:300;device_reopen;wait:400;"
                    "surface_state;title_layout;" + turn + "device_reopen;wait:400;surface_state;title_layout")
        if (text.count("device_reopen: fresh factory") + text.count("device_reopen: software targets retired") != 2
                or text.count("title=1 canvas=1") != 2 or text.count("ready=1 hits=") != 2
                or "previewer=" + provider not in text):
            raise AssertionError(text)
        print("PASS device reopen", kind)

    text = snap("sequence", data / "sequence/png/shot_0001.png",
                "size:920,480;wait:600;title_layout;trim_reopen;wait:600;title_layout")
    if text.count("sequence=1") < 2 or "trim_reopen: retained then released" not in text:
        raise AssertionError(text)


if __name__ == "__main__":
    main()
