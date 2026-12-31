"""fixtures and scripted Quick Edit checks. A new folder is required.
Fixture generation needs Pillow. Checking a Pluto build also needs pypdf.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess

from PIL import Image


def fixtures(root):
    photo, alpha, pages = (root / name for name in ("wide.jpg", "transparent.png", "pages.pdf"))
    exif = Image.Exif()
    exif[271] = "Pluto Test Camera"
    exif[272] = "Review Fixture"
    Image.new("RGB", (3000, 1500), "blue").save(photo, exif=exif)
    Image.new("RGBA", (32, 16), (255, 0, 0, 96)).save(alpha)
    Image.new("RGB", (180, 240), "yellow").save(
        pages, "PDF", resolution=72, save_all=True, append_images=[Image.new("RGB", (320, 200), "green")])
    return photo, alpha, pages


def session(exe, source, root, steps):
    root.mkdir()
    script = root / "steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{root}")
    subprocess.run([str(exe), "--snap", str(source), str(root / "preview.png"), "--wait", "60000",
                    "--timeout", "60000"], env=env, check=True, timeout=75)
    log = (root / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert "FAIL" not in log and "TIMEOUT" not in log and "unknown command" not in log, log
    return log


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--exe", type=Path)
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    photo, alpha, pages = fixtures(root)
    original = {f: digest(f) for f in (photo, alpha, pages)}
    print("Source SHA-256:", original)
    if not args.exe:
        return
    from pypdf import PdfReader
    exe = args.exe.resolve()
    # The review reads files on disk. Never feed it the pre-edit file when a
    # user just covered part of an image or removed a page.
    redact = ["tool:Redact", "press:Black box", "drag:0.32,0.32,0.68,0.68",
              "tool:Select", "expect:dirty=1"]
    session(exe, photo, root / "cancel-review", redact + [
        "answer:cancel", "tool:Save options", "press:Share-ready copy", "expect:windows=1", "expect:dirty=1",
        "answer:ok", "tool:Save options", "press:Create ordered PDF", "waitjob", "expect:windows=1", "expect:dirty=1"])
    session(exe, photo, root / "review-existing", redact + [
        f"nextsaveas:{alpha}", "answer:ok", "tool:Save options", "press:Share-ready copy", "waitjob",
        "expect:windows=1", "expect:dirty=1"])
    session(exe, photo, root / "edited-review", redact + [
        "tool:Crop", "press:Right", "tool:Select", f"nextsaveas:{root / 'masked.jpg'}",
        "answer:ok", "tool:Save options", "press:Share-ready copy", "waitjob", "expect:windows=2",
        "save", "waitjob", "x:result"])
    with Image.open(root / "masked (share).jpg") as im:
        assert im.size == (1024, 2048)
        assert max(im.getpixel((512, 1024))) < 10 and im.getpixel((128, 128))[2] > 230
    assert not (root / "wide (share).jpg").exists()
    session(exe, pages, root / "edited-pack", [
        "x:select:1", "press:Delete", "expect:pages=1", "expect:dirty=1",
        f"nextsaveas:{root / 'short.pdf'}", "answer:ok", "set:Task=Export", "press:Create ordered PDF",
        "waitjob", "expect:windows=2", "save", "waitjob", "x:result"])
    short = PdfReader(root / "short (pack).pdf").pages
    assert len(short) == 1 and abs(float(short[0].mediabox.width) - 320) < 1
    assert not (root / "pages (pack).pdf").exists()
    collision = root / "wide (share).jpg"
    collision.write_bytes(b"existing file")
    session(exe, photo, root / "share", ["tool:Save options", "press:Share-ready copy…", "waitjob", f"x:add={alpha}",
            "save", "waitjob", "x:result"])
    assert collision.read_bytes() == b"existing file"
    with Image.open(root / "wide (share 2).jpg") as im:
        assert im.size == (2048, 1024)
        assert not ({271, 272, 34853} & set(im.getexif()))
    with Image.open(root / "transparent (share).png") as im:
        assert im.size == (32, 16) and im.convert("RGBA").getpixel((8, 8))[3] == 96

    session(exe, pages, root / "pack", ["set:Task=Export", "press:Create ordered PDF…", "waitjob", f"x:add={alpha}", "set:Pages=2,1",
            "set:Rotate selected input=90° clockwise", "press:Move down", "save", "waitjob", "x:result"])
    result = PdfReader(root / "transparent (pack).pdf").pages
    assert len(result) == 3
    assert abs(float(result[0].mediabox.width) - 841.89) < 1 and result[0].images
    expected = [(320, 200), (180, 240)]
    for page, (w, h) in zip(result[1:], expected):
        assert abs(float(page.mediabox.width) - w) < 1 and abs(float(page.mediabox.height) - h) < 1
        assert page.rotation == 90
    session(exe, pages, root / "range", ["set:Task=Export", "press:Create ordered PDF…", "waitjob", "set:Pages=999",
            "save", "waitjob", "x:result"])
    assert not (root / "pages (pack).pdf").exists()
    bad = root / "damaged.pdf"
    bad.write_bytes(b"Unreadable PDF fixture")
    log = session(exe, pages, root / "bad", ["set:Task=Export", "press:Create ordered PDF…", "waitjob", f"x:add={bad}", "save", "waitjob", "x:result"])
    assert "damaged.pdf" in log and not (root / "pages (pack).pdf").exists()
    assert all(digest(f) == h for f, h in original.items())
    assert not list(root.rglob(".pluto-save-*")) and not list(root.rglob("*.part"))
    print("Passed share-copy and ordered-pack checks.")


if __name__ == "__main__":
    main()
