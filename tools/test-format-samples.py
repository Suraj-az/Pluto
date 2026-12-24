"""Regression checks for representative preview content and ambiguous inputs."""
import argparse
import hashlib
import json
import re
import shutil
import struct
import subprocess
from pathlib import Path

import docx
import openpyxl
import pptx
from odf.opendocument import OpenDocumentText
from odf.text import P
from PIL import Image, ImageStat


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def content(image):
    # Ignore chrome, edge shadows, and centered overlays. Catch solid fallback frames.
    w, h = image.size
    roi = image.convert("RGB").crop((w // 8, h // 4, w * 7 // 8, h * 3 // 4))
    return max(ImageStat.Stat(roi).stddev) > 2


def first_page(image):
    r, g, b = image.convert("RGB").getpixel((image.width // 2, image.height // 2))
    return content(image) and g > 140 and r < 80 and b < 120


def generate(root, data):
    first = Image.new("RGB", (720, 820), (201, 28, 47))
    first.paste((20, 190, 75), (100, 100, 620, 720))
    first.save(root / "colors.pdf", save_all=True, append_images=[Image.new("RGB", first.size, "blue")])
    header = b"8BPS" + struct.pack(">H6xHIIHHIIIH", 1, 3, first.height, first.width, 8, 3, 0, 0, 0, 0)
    (root / "composite.psd").write_bytes(header + b"".join(c.tobytes() for c in first.split()))
    doc = docx.Document()
    doc.add_heading("Sample review", 1)
    for i in range(20):
        doc.add_paragraph("Review row %d for checking the native document reader." % i)
    doc.save(root / "review.docx")
    odt = OpenDocumentText()
    for i in range(25):
        odt.text.addElement(P(text="OpenDocument reading view, paragraph %d." % i))
    odt.save(str(root / "review.odt"))
    wb = openpyxl.Workbook()
    for sheet in [wb.active, wb.create_sheet("Second")]:
        for i in range(24):
            sheet.append([sheet.title, "Pluto", i, i + 10, "Check"])
    wb.create_sheet("Private").sheet_state = "hidden"
    wb.save(root / "book.xlsx")
    deck = pptx.Presentation()
    for name in ["First page", "Second page"]:
        slide = deck.slides.add_slide(deck.slide_layouts[0])
        slide.shapes.title.text = name
        slide.placeholders[1].text = "A preview of the sample slide"
    deck.save(root / "slides.pptx")
    for ext, size in [("ts", 188), ("mts", 192)]:
        (root / ("code." + ext)).write_bytes((b"export const answer = 42;".ljust(size - 1) + b"\n") * 42)
    # Three apparent sync bytes spaced 188 apart in ordinary text.
    (root / "aligned.ts").write_bytes((b"Grid.move(123);".ljust(187) + b"\n") * 42)
    (root / "table.tsv").write_text("month\tvalue\n" + "April\t120\n" * 30, encoding="utf8")
    (root / "unicode.tsv").write_text("city\tprice\n" + "Tokyo\t125\n" * 20, encoding="utf16")
    for ext in ["ts", "mts", "tsv"]:
        shutil.copyfile(data / "video/mpeg2.ts", root / ("stream." + ext))
    packets = (root / "stream.ts").read_bytes()
    assert packets[0] == 0x47 and len(packets) % 188 == 0
    (root / "stream.mts").write_bytes(b"".join(b"\0" * 4 + packets[i:i + 188] for i in range(0, len(packets), 188)))
    (root / "empty.ts").touch()
    (root / "bad.mts").write_bytes(bytes(range(256)) * 4)
    shutil.copyfile(data / "image/alpha.png", root / "alpha-\u6771\u4eac.png")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("data", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--baseline", action="store_true")
    args = parser.parse_args()
    root, data, exe = args.out.resolve(), args.data.resolve(), args.exe.resolve()
    root.mkdir(parents=True, exist_ok=False)
    generate(root, data)
    cases = {
        "alpha-\u6771\u4eac.png": "image.", "image/huge_12000x8000.jpg": "image.",
        "image/vector.svg": "image.", "colors.pdf": "docs.pdf",
        "model/cube_ascii.fbx": "model.", "misc/archive.zip": "files.archive",
        "review.docx": "files.word", "book.xlsx": "files.sheet", "slides.pptx": "files.slides",
        "code.ts": "docs.text", "code.mts": "docs.text", "table.tsv": "docs.csv", "unicode.tsv": "docs.csv",
        "stream.ts": "media.", "stream.mts": "media.", "stream.tsv": "media.",
        "video/h264.mp4": "media.", "video/prores_422hq_1080p.mov": "media.",
        "image/image.exr": ("image.", "media."), "docs/broken.pdf": ("core.info", "files.info"),
    }
    cases.update({"composite.psd": "image.", "review.odt": "files.word", "aligned.ts": "docs.text"})
    for key in ("image/camera.dng",):
        if (data / key).is_file():
            cases[key] = "image."
        else:
            print("UNSAMPLED", key)
    failures = []
    records = []
    assert not content(Image.new("RGB", (512, 384), "gray"))
    assert not first_page(Image.new("RGB", (720, 820), "blue"))
    # Confirm the input guard detects a changed fixture.
    control = root / "guard"
    control.write_bytes(b"original")
    expected_digest = digest(control)
    control.write_bytes(b"changed")
    assert expected_digest != digest(control)
    for i, (name, expected) in enumerate(cases.items()):
        path = (data if "/" in name else root) / name
        before = digest(path)
        report, snap = root / f"{i}.txt", root / f"{i}.png"
        run = subprocess.run([exe, "--snap", path, snap, "--wait", "420", "--timeout", "9500",
                              "--out", report], timeout=25)
        log = report.read_text(encoding="utf-8-sig") if report.exists() else ""
        provider = re.search(r"previewer=(\S+)", log)
        actual = provider[1] if provider else "missing"
        visual = False
        if snap.exists():
            with Image.open(snap) as im:
                visual = content(im)
                if name == "colors.pdf":
                    visual = first_page(im)
        unchanged = before == digest(path)
        # DirectComposition child windows and video overlays can be absent from offscreen captures.
        needs_pixels = actual.startswith(("image.", "docs.", "files.word", "files.sheet", "files.slides"))
        passed = run.returncode == 0 and actual.startswith(expected) and unchanged and (visual or not needs_pixels)
        records.append(dict(sample=name, bytes=path.stat().st_size, revision=1, sha256=before, expected=expected, actual=actual, nonblank=visual,
                            unchanged=unchanged, success=passed, source="generated" if "/" not in name else "fixture"))
        print("PASS" if passed else "FAIL", ascii(name), actual, "pixels" if visual else "no-canvas", flush=True)
        if not passed:
            failures.append(name)
        (root / "results.json").write_text(json.dumps(records, indent=2), encoding="utf8")
    if not args.baseline:
        # Exercise clean, explicitly disabled, and enabled profiles without
        # changing the developer's ini or starting an installed handler.
        portable = root / "profiles"
        portable.mkdir()
        binary = portable / "Pluto.exe"
        shutil.copyfile(exe, binary)
        cap = root / "routing.txt"
        for value in ("", "type_office=0", "type_office=1"):
            (portable / "pluto.ini").write_text("[Pluto]\n" + value + "\n", encoding="ascii")
            subprocess.run([binary, "--capabilities", root / "review.docx", root / "book.xlsx",
                            root / "slides.pptx", "sample.msg", "--out", cap], check=True, timeout=12)
            listing = cap.read_text("utf-8-sig")
            assert all((f"candidates=files.{n}" in listing) == (not value.endswith("0")) for n in ("word", "sheet", "slides")), listing
            assert "files.handler" not in listing, listing
        (portable / "pluto.ini").write_text("[Pluto]\ntype_video=0\n", encoding="ascii")
        subprocess.run([binary, "--capabilities", root / "code.ts", root / "stream.ts", "--out", cap],
                       check=True, timeout=12)
        source, stream = cap.read_text("utf-8-sig").splitlines()
        assert "candidates=docs.text" in source and "media.video" not in stream and "docs.text" not in stream
        print("PASS native Office default, explicit choices and disabled video")
        workbook = root / "book.xlsx"
        before = digest(workbook)
        log = root / "worksheets.txt"
        subprocess.run([exe, "--snap", workbook, root / "second.png", "--out", log, "--script",
                        "menu:Second;rclick:280,200;wait:600;expect:Second;selection_status"], check=True, timeout=18)
        switched = log.read_text("utf-8-sig")
        assert "Private" not in switched and "Second" in switched and "FAIL" not in switched, switched
        assert digest(workbook) == before
        print("PASS workbook switching and hidden worksheet omission")
        names = ["code.ts", "code.mts", "table.tsv", "unicode.tsv", "stream.ts", "stream.mts", "stream.tsv",
                 "empty.ts", "bad.mts"]
        subprocess.run([exe, "--capabilities", *[root / p for p in names], "--out", cap], check=True, timeout=15)
        rows = cap.read_text("utf-8-sig").splitlines()
        assert len(rows) == len(names), rows
        for line, kind in zip(rows, ("text", "text", "csv", "csv", "video", "video", "video")):
            assert "editor=edit." + kind + " " in line, line
        # Navigate by keys after interacting with the canvas. Each result must
        # belong to the last selection even while the previous provider tears down.
        nav = root / "keys.txt"
        files = [data / "image/alpha.png", data / "model/cube_ascii.fbx", root / "colors.pdf",
                 root / "review.docx", root / "table.tsv"]
        script = ["wheel:250,200,120;key:" + key + ";wait:950;selection_status"
                  for key in ["right"] * 4 + ["left"] * 4]
        subprocess.run([exe, "--snap", files[0], root / "keys.png", *files[1:], "--out", nav,
                        "--script", ";".join(script), "--timeout", "30000"], check=True, timeout=42)
        resolved = re.findall(r"resolved=([^\r\n]+?) ready=1", nav.read_text("utf-8-sig"))
        assert resolved == [p.name for p in files[1:] + files[-2::-1]], resolved
        print("PASS mixed navigation after wheel interaction")
        # Lose the first 900 ms metadata request. Reversals must never replace
        # the selected file after its final viewer has become ready.
        burst = ["slow_metadata:" + files[1].name, "key:right", "wait:100", "key:right"]
        burst += ["key:right", "key:left"] * 18
        burst += ["wait:1600", "selection_status", "wait:650", "selection_status"]
        stress = root / "burst.txt"
        subprocess.run([exe, "--snap", files[0], root / "burst.png", *files[1:], "--out", stress,
                        "--script", ";".join(burst), "--timeout", "15000"], check=True, timeout=24)
        log = stress.read_text("utf-8-sig")
        assert log.count("resolved=colors.pdf ready=1") == 2, log
        with Image.open(root / "burst.png") as im:
            assert first_page(im), "wrong page or stale content after navigation"
        print("PASS delayed metadata and rapid reversals")
        if failures:
            raise SystemExit("Failed samples: " + ", ".join(failures))


if __name__ == "__main__":
    main()
