"""Generate image-only OCR fixtures. Pass --exe to drive a development build on Windows."""
import argparse
import hashlib
from pathlib import Path
import random
import subprocess

from PIL import Image, ImageDraw, ImageFont


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--exe", type=Path)
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    font = ImageFont.truetype("arial.ttf", 68)
    clean = Image.new("RGB", (1440, 800), "white")
    ImageDraw.Draw(clean).text((120, 300), "PLUTO ORBIT CHECK", font=font, fill="black")
    noisy = clean.copy()
    rng = random.Random(32)
    draw = ImageDraw.Draw(noisy)
    for _ in range(14000):
        draw.point((rng.randrange(noisy.width), rng.randrange(noisy.height)), fill="gray")
    pages = {"clean": clean, "rotated": clean.transpose(Image.Transpose.ROTATE_90), "noisy": noisy,
             "high-dpi": clean.resize((4320, 2400)), "blank": Image.new("RGB", clean.size, "white")}
    for name, picture in pages.items():
        picture.save(root / (name + ".pdf"), resolution=216 if name == "high-dpi" else 72)
    clean.save(root / "scan-and-blank.pdf", save_all=True, append_images=[pages["blank"]], resolution=72)
    if not args.exe:
        print("Generated five single-page PDFs and one page-change fixture")
        return
    exe = args.exe.resolve(strict=True)
    for name in pages:
        source = root / (name + ".pdf")
        before = hashlib.sha256(source.read_bytes()).digest()
        report = root / (name + ".txt")
        script = "menu:Recognize text on current page;rclick:50%,50%;wait:6500;when_ready:info;info"
        subprocess.run([str(exe), "--snap", str(source), str(root / (name + ".png")), "--script", script,
                        "--wait", "250", "--timeout", "20000", "--out", str(report)], timeout=25, check=True)
        result = report.read_text(encoding="utf-8-sig")
        assert "Page text recognition" in result, result
        if name in ("clean", "high-dpi"):
            assert "ORBIT CHECK" in result.upper(), result
        if name == "blank":
            assert "No readable text" in result, result
        assert hashlib.sha256(source.read_bytes()).digest() == before
    print("Clean, high-DPI and blank assertions passed. Review rotated/noisy transcripts against PLUTO ORBIT CHECK.")


if __name__ == "__main__":
    main()
