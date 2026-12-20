"""A big mixed folder for thumb_bench: real-size pictures, video, music, documents, hard-linked under many names.
    python make_thumb_folder.py <Pluto folder with ffmpeg.exe> <testdata> <out> <count> [--pro]
--pro: only the types Pluto 2.7.1 could already draw."""
import io, os, random, shutil, subprocess, sys, zipfile
import numpy as np
from PIL import Image
pl, td, out, n = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3]), int(sys.argv[4]); pro = "--pro" in sys.argv
base = os.path.join(os.path.dirname(out), "thumb-base"); os.makedirs(base, exist_ok=True); os.makedirs(out, exist_ok=True)
ff = os.path.abspath(os.path.join(pl, "ffmpeg.exe")); rnd = random.Random(1); rng = np.random.default_rng(1)
def photo(w, h):
    s = rng.integers(0, 255, (h // 64, w // 64, 3), np.uint8); im = Image.fromarray(s).resize((w, h), Image.BICUBIC)
    a = np.asarray(im).astype(np.int16) + rng.integers(-9, 9, (h, w, 1)); return Image.fromarray(a.clip(0, 255).astype(np.uint8))
def run(*a): subprocess.run([ff, "-v", "error", "-y", *a], check=True, creationflags=0x08000000)
B = lambda f: os.path.join(base, f)
if not os.path.exists(B("done")):
    for i in range(4): photo(6000, 4000).save(B("p%d.jpg" % i), quality=90)
    for i in range(2): photo(1920, 1080).save(B("p%d.png" % i)); photo(3000, 2000).save(B("p%d.webp" % i), quality=85)
    run("-i", B("p0.jpg"), "-vf", "scale=3840:2160", B("f.exr")); run("-i", B("p1.jpg"), "-vf", "scale=3840:2160", B("f.tga"))
    for i, (w, h) in enumerate(((1920, 1080), (3840, 2160))):
        run("-f", "lavfi", "-i", "testsrc2=s=%dx%d:r=25:d=6" % (w, h), "-c:v", "libx264", "-pix_fmt", "yuv420p", B("v%d.mp4" % i))
    run("-f", "lavfi", "-i", "testsrc2=s=1920x1080:r=25:d=3", "-c:v", "prores_ks", "-profile:v", "3", B("v.mov"))
    c = io.BytesIO(); photo(1400, 1400).save(c, "JPEG"); open(B("c.jpg"), "wb").write(c.getvalue())
    run("-f", "lavfi", "-i", "sine=d=60", "-i", B("c.jpg"), "-map", "0", "-map", "1", "-c:v", "copy", "-disposition:v", "attached_pic", "-id3v2_version", "3", B("s.mp3"))
    with zipfile.ZipFile(B("d.docx"), "w") as z: z.writestr("word/document.xml", "<x/>"); t = io.BytesIO(); photo(640, 832).save(t, "JPEG"); z.writestr("docProps/thumbnail.jpeg", t.getvalue())
    w, h = 3000, 2000; a = np.asarray(photo(w, h)); import struct
    open(B("l.psd"), "wb").write(b"8BPS" + struct.pack(">H6xHIIHH", 1, 3, h, w, 8, 3) + struct.pack(">IIIH", 0, 0, 0, 0) + a.transpose(2, 0, 1).tobytes())
    shutil.copy(os.path.join(td, "docs", "sample.pdf"), B("d.pdf")); shutil.copy(os.path.join(td, "misc", "font.ttf"), B("t.ttf"))
    shutil.copy(os.path.join(td, "model", "textured.glb"), B("m.glb")); shutil.copy(os.path.join(td, "image", "vector.svg"), B("g.svg")); open(B("done"), "w").close()
mix = [("p%d.jpg", 4, 56), ("p%d.png", 2, 10), ("p%d.webp", 2, 4), ("v%d.mp4", 2, 10), ("v.mov", 1, 3), ("s.mp3", 1, 5), ("d.pdf", 1, 3), ("d.docx", 1, 2), ("l.psd", 1, 2), ("f.exr", 1, 1), ("f.tga", 1, 1), ("t.ttf", 1, 1), ("m.glb", 1, 1), ("g.svg", 1, 1)]
if pro: mix = [("v.mov", 1, 30), ("d.pdf", 1, 15), ("l.psd", 1, 20), ("f.exr", 1, 10), ("f.tga", 1, 10), ("m.glb", 1, 5), ("g.svg", 1, 10)]
names = [(f % rnd.randrange(k)) if "%d" in f else f for f, k, w in mix for _ in range(max(1, n * w // 100))]; rnd.shuffle(names)
for i, f in enumerate(names):   # hard links: thousands of names, one copy on disk (a file takes at most 1023)
    d = os.path.join(out, "%05d_%s" % (i, f)); src = B(f); k = B("link%d_%s" % (i // 900, f))
    if os.path.exists(d): continue
    if not os.path.exists(k): shutil.copy(src, k)
    os.link(k, d)
print(len(names), "files in", out)
