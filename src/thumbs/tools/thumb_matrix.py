"""Thumbnail coverage: makes a small sample of every type in core/thumb_types.h, a damaged copy of one per family, draws them
with "Pluto.exe --thumb" and writes the table. Nothing is registered and no Pluto process is left behind.

    python thumb_matrix.py <Pluto.exe> <work folder> [--testdata DIR] [--extra DIR] [--report FILE.md] [--only ext,ext]

The generated picture has a coloured quarter in each corner (red, green / blue, yellow) so a wrong rotation, mirrored rows or swapped
colours show up as a failure and not just as "something was drawn". Samples from --testdata / --extra are checked for success only.
Needs Pillow, numpy; ffmpeg.exe next to Pluto.exe.
"""
import argparse, base64, concurrent.futures as cf, io, os, random, re, shutil, struct, subprocess, sys, time, zipfile
import numpy as np
from PIL import Image, ImageCms
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools"))
import type_samples

Image.MAX_IMAGE_PIXELS = None
ap = argparse.ArgumentParser()
ap.add_argument("exe"); ap.add_argument("work"); ap.add_argument("--testdata", default=""); ap.add_argument("--extra", action="append", default=[])
ap.add_argument("--report", default=""); ap.add_argument("--only", default="")
A = ap.parse_args()
EXE = os.path.abspath(A.exe); W = os.path.abspath(A.work); FF = os.path.join(os.path.dirname(EXE), "ffmpeg.exe")
SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "core", "thumb_types.h")
good, bad, outd = (os.path.join(W, d) for d in ("good", "damaged", "out"))
for d in (good, bad, outd): os.makedirs(d, exist_ok=True)

sys.stdout.reconfigure(encoding="utf-8")
TYPES = []   # (ext, family, group)
for g, how, exts in re.findall(r'\{(L"[^"]*"|nullptr), Draw::(\w+), L"([^"]+)"\}', open(SRC, encoding="utf-8").read()):
    TYPES += [(e, how, g.strip('L"') if g != "nullptr" else "") for e in exts.split()]
how_of = {e: h for e, h, g in TYPES}
only = set(filter(None, A.only.split(",")))

# ---------------------------------------------------------------- the picture
CORNERS = {"tl": (220, 40, 40), "tr": (40, 180, 60), "bl": (40, 70, 220), "br": (230, 200, 40)}
def picture(w=320, h=200):
    a = np.zeros((h, w, 3), np.uint8)
    a[:h//2, :w//2] = CORNERS["tl"]; a[:h//2, w//2:] = CORNERS["tr"]; a[h//2:, :w//2] = CORNERS["bl"]; a[h//2:, w//2:] = CORNERS["br"]
    return Image.fromarray(a)
PIC = picture(); PNG = os.path.join(W, "src.png"); PIC.save(PNG)
def jpeg(im=PIC, **k): b = io.BytesIO(); im.save(b, "JPEG", quality=95, subsampling=0, **k); return b.getvalue()
def ff(*a):
    r = subprocess.run([FF, "-hide_banner", "-v", "error", "-nostdin", "-y", *a], capture_output=True, timeout=60, creationflags=0x08000000)
    return r.returncode == 0
def put(name, data): open(os.path.join(good, name), "wb").write(data)

# ---------------------------------------------------------------- samples
made = {}
def sample(ext):
    p = os.path.join(good, "s." + ext)
    if os.path.exists(p) and os.path.getsize(p) > 0: return p
    if ext in ("cbz", "zip", "cbr"): pages(p, [PIC, Image.new("RGB", (320, 200))]); return p   # a .cbr is often a ZIP
    if ext == "epub":
        with zipfile.ZipFile(p, "w") as z:
            z.writestr("META-INF/container.xml", '<container><rootfiles><rootfile full-path="o/b.opf"/></rootfiles></container>')
            z.writestr("o/b.opf", '<package><metadata/><manifest><item id="c" href="c.jpg" media-type="image/jpeg" properties="cover-image"/><item id="t" href="t.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="t"/></spine></package>')
            z.writestr("o/t.xhtml", "<html><body><p>Words</p></body></html>"); z.writestr("o/a.jpg", jpeg(Image.new("RGB", (320, 200)))); z.writestr("o/c.jpg", jpeg())
        return p
    if ext in ("cb7", "cbt"):   # by Windows' own tar.exe; the cover isn't the first entry
        d = os.path.join(good, "src-" + ext); os.makedirs(d, exist_ok=True)
        open(os.path.join(d, "2.jpg"), "wb").write(jpeg(Image.new("RGB", (320, 200)))); open(os.path.join(d, "10.jpg"), "wb").write(jpeg(Image.new("RGB", (320, 200)))); open(os.path.join(d, "1.jpg"), "wb").write(jpeg())
        r = subprocess.run([os.path.join(os.environ["SystemRoot"], "System32", "tar.exe"), *(["--format=7zip"] if ext == "cb7" else []), "-cf", p, "-C", d, "10.jpg", "2.jpg", "1.jpg"], timeout=60)
        return p if not r.returncode else ""
    if ext in ("tta", "wv"): return p if ff(*TONE, p) else ""
    pil = {"jpg": "JPEG", "jpeg": "JPEG", "jpe": "JPEG", "jfif": "JPEG", "jfi": "JPEG", "jif": "JPEG", "pjp": "JPEG", "pjpeg": "JPEG", "insp": "JPEG", "png": "PNG", "apng": "PNG", "bmp": "BMP", "dib": "BMP", "gif": "GIF",
           "tif": "TIFF", "tiff": "TIFF", "webp": "WEBP", "avif": "AVIF", "jp2": "JPEG2000", "j2k": "JPEG2000", "j2c": "JPEG2000", "jpc": "JPEG2000",
           "jpx": "JPEG2000", "jpf": "JPEG2000", "dds": "DDS", "icb": "TGA", "vda": "TGA", "vst": "TGA", "tga": "TGA", "ppm": "PPM", "pcx": "PCX", "sgi": "SGI", "rgb": "SGI"}
    img = {"qoi": "qoi", "dpx": "dpx", "hdr": "hdr", "exr": "exr", "pam": "pam", "pnm": "ppm", "pfm": "pfm", "phm": "phm", "sun": "sunrast", "ras": "sunrast",
           "im1": "sunrast", "im8": "sunrast", "im24": "sunrast", "im32": "sunrast", "xbm": "xbm", "xwd": "xwd", "fits": "fits", "fit": "fits", "fts": "fits",
           "wbmp": "wbmp", "pgm": "pgm", "pbm": "pbm", "rgba": "sgi", "bw": "sgi"}
    v264 = ["-c:v", "libx264", "-pix_fmt", "yuv420p"]; mp2 = ["-c:v", "mpeg2video", "-q:v", "2"]; mp4v = ["-c:v", "mpeg4", "-q:v", "2"]
    vid = {"mp4": v264, "m4v": v264 + ["-f", "mp4"], "f4v": v264 + ["-f", "mp4"], "mkv": v264, "mk3d": v264 + ["-f", "matroska"], "webm": ["-c:v", "libvpx-vp9"],
           "avi": mp4v, "divx": mp4v + ["-f", "avi"], "xvid": mp4v + ["-f", "avi"], "wmv": ["-c:v", "wmv2", "-q:v", "2"], "asf": ["-c:v", "wmv2", "-q:v", "2"],
           "mpg": mp2, "mpeg": mp2, "mpe": mp2 + ["-f", "mpeg"], "mod": mp2 + ["-f", "mpeg"], "vob": mp2 + ["-f", "vob"], "m2v": mp2 + ["-f", "mpeg2video"],
           "m1v": ["-c:v", "mpeg1video", "-q:v", "2", "-f", "mpeg1video"], "tsv": v264 + ["-f", "mpegts"], "tod": v264 + ["-f", "mpegts"],
           "m2ts": v264, "mts": v264 + ["-f", "mpegts"], "m2t": mp2 + ["-f", "mpegts"], "ts": v264, "3gp": v264, "3g2": v264, "3gpp": v264 + ["-f", "3gp"], "3gp2": v264 + ["-f", "3g2"], "mp4v": v264 + ["-f", "mp4"], "lrv": v264 + ["-f", "mp4"], "insv": v264 + ["-f", "mp4"], "wm": ["-c:v", "wmv2", "-q:v", "2", "-f", "asf"], "ogm": ["-c:v", "libtheora", "-q:v", "9", "-f", "ogg"],
           "ogv": ["-c:v", "libtheora", "-q:v", "9"], "y4m": ["-pix_fmt", "yuv420p", "-t", "0.2"], "nut": v264, "ivf": ["-c:v", "libvpx"], "hevc": ["-c:v", "libx265", "-x265-params", "log-level=none"],
           "h265": ["-c:v", "libx265", "-x265-params", "log-level=none", "-f", "hevc"], "265": ["-c:v", "libx265", "-x265-params", "log-level=none", "-f", "hevc"],
           "h264": v264, "264": v264 + ["-f", "h264"], "mjpeg": ["-c:v", "mjpeg", "-q:v", "2", "-pix_fmt", "yuvj420p"], "mjpg": ["-c:v", "mjpeg", "-q:v", "2", "-pix_fmt", "yuvj420p", "-f", "mjpeg"],
           "av1": ["-c:v", "libaom-av1", "-cpu-used", "8", "-t", "0.5", "-f", "obu"], "obu": ["-c:v", "libaom-av1", "-cpu-used", "8", "-t", "0.5"], "rm": ["-c:v", "rv20", "-s", "352x288", "-f", "rm"],
           "mov": ["-c:v", "prores_ks", "-profile:v", "3"], "qt": v264 + ["-f", "mov"], "flv": ["-c:v", "flv1", "-q:v", "2"], "mxf": ["-c:v", "mpeg2video", "-q:v", "2"],
           "dv": ["-s", "720x576", "-r", "25", "-pix_fmt", "yuv420p", "-c:v", "dvvideo"]}
    ok = False
    if ext in pil:
        im = PIC
        if ext == "rgb": PIC.save(p, "SGI"); return p
        if ext == "apng": im.save(p, "PNG", save_all=True, append_images=[im.rotate(180)], duration=200); return p
        im.save(p, pil[ext], **({"quality": 95} if pil[ext] in ("JPEG", "WEBP", "AVIF") else {"quality_mode": "dB", "quality_layers": [50]} if pil[ext] == "JPEG2000" else {})); ok = True
    elif ext == "pbm": Image.fromarray(np.where(np.indices((200, 320))[1] < 160, 0, 255).astype(np.uint8)).convert("1").save(p, "PPM"); ok = True
    elif ext in img:
        fmt = {"gray": ("wbmp", "xbm")}
        one = ["-pix_fmt", "monowhite" if img[ext] == "xbm" else "monoblack"] if img[ext] in ("xbm", "wbmp") else []
        codec = {"sunrast": "sunrast", "fits": "fits", "phm": "phm"}.get(img[ext])
        if img[ext] in ("hdr", "exr", "pfm", "phm"): one = ["-vf", "zscale=transferin=iec61966-2-1:transfer=linear"]   # linear light, as these are
        ok = ff("-i", PNG, *(["-c:v", codec] if codec else []), *one, "-f", *(["fits"] if img[ext] == "fits" else ["image2", "-c:v", {"ppm": "ppm", "hdr": "hdr"}.get(img[ext], img[ext])]), p)
    elif ext in vid:
        ok = ff("-loop", "1", "-r", "25", "-i", PNG, "-t", "1.6", "-an", *vid[ext], p)
    elif ext in type_samples.RAWS or how_of[ext] == "Saved" or ext in ("flc", "fli", "iff", "lbm", "ilbm", "ai", "vsdx"): ok = type_samples.make(ext, p, PIC)
    elif ext in ("ico", "cur"):
        n = [16, 32, 48, 256]; blobs = []
        for s in n: b = io.BytesIO(); PIC.resize((s, s)).convert("RGBA").save(b, "PNG"); blobs.append(b.getvalue())
        o = struct.pack("<HHH", 0, 1 if ext == "ico" else 2, len(n)); at = 6 + 16 * len(n)
        for s, b in zip(n, blobs): o += struct.pack("<BBBBHHII", s & 255, s & 255, 0, 0, 1 if ext == "ico" else 0, 32 if ext == "ico" else 0, len(b), at); at += len(b)
        open(p, "wb").write(o + b"".join(blobs)); ok = True
    elif ext in ("jxr", "wdp", "hdp"):
        ps = ("Add-Type -AssemblyName PresentationCore; $f=[Windows.Media.Imaging.BitmapFrame]::Create([Uri]'%s'); $e=New-Object Windows.Media.Imaging.WmpBitmapEncoder;"
              "$e.ImageQualityLevel=0.95; $e.Frames.Add($f); $s=[IO.File]::Create('%s'); $e.Save($s); $s.Close()") % (PNG, p)
        ok = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, timeout=60, creationflags=0x08000000).returncode == 0
    elif ext == "mogrt":
        j = os.path.join(W, "definition.json"); txt = '{"capsuleName":"Title","sourceInfoLocalized":{"en_US":{"name":"Title"}},"clientControls":[]}'
        with zipfile.ZipFile(p, "w") as z: z.writestr("definition.json", txt); z.writestr("thumb.png", open(PNG, "rb").read())
        ok = True
    elif ext in ("psd", "psb"): open(p, "wb").write(psd(ext == "psb")); ok = True
    elif ext == "svg":
        hx = {k: "#%02x%02x%02x" % v for k, v in CORNERS.items()}
        open(p, "w").write('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 200">' + "".join('<rect x="%d" y="%d" width="160" height="100" fill="%s"/>' % (160 * (k[1] == "r"), 100 * (k[0] == "b"), hx[k]) for k in hx) + "</svg>"); ok = True
    elif ext in COVERS: ok = COVERS[ext](p)
    elif ext in OFFICE:
        with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("[Content_Types].xml", "<Types/>"); z.writestr("word/document.xml", "<x>private text</x>" * 50)
            z.writestr("Thumbnails/thumbnail.png" if ext.startswith("od") else "docProps/thumbnail." + ("emf" if ext in ("xlsx", "docm") else "jpeg"),
                       open(PNG, "rb").read() if ext.startswith("od") else emf() if ext in ("xlsx", "docm") else jpeg())
        ok = True
    return p if ok and os.path.exists(p) and os.path.getsize(p) else ""

def psd(big):
    w, h = PIC.size; a = np.asarray(PIC)
    o = b"8BPS" + struct.pack(">H6xHIIHH", 2 if big else 1, 3, h, w, 8, 3) + struct.pack(">II", 0, 0) + struct.pack(">Q" if big else ">I", 0) + struct.pack(">H", 1)
    rows = [bytes(a[y, :, c]) for c in range(3) for y in range(h)]
    def pack(r):   # PackBits, runs of up to 128
        b = b""; i = 0
        while i < len(r):
            n = 1
            while i + n < len(r) and n < 128 and r[i + n] == r[i]: n += 1
            b += struct.pack("bB", 1 - n, r[i]) if n > 1 else struct.pack("bB", 0, r[i]); i += n
        return b
    k = [pack(r) for r in rows]
    return o + b"".join(struct.pack(">I" if big else ">H", len(x)) for x in k) + b"".join(k)

def emf():
    """An enhanced metafile with four filled rectangles (what Word and Excel store)."""
    w, h = PIC.size; rec = []
    R = lambda t, d=b"": rec.append(struct.pack("<II", t, 8 + len(d)) + d)
    R(17, struct.pack("<I", 8)); R(9, struct.pack("<ii", w, h)); R(11, struct.pack("<ii", w, h))      # anisotropic, window / viewport extent
    for i, k in enumerate(("tl", "tr", "bl", "br")):
        x, y = (w // 2) * (k[1] == "r"), (h // 2) * (k[0] == "b"); c = CORNERS[k]
        R(39, struct.pack("<IIII", i + 1, 0, c[0] | c[1] << 8 | c[2] << 16, 0)); R(37, struct.pack("<I", i + 1)); R(37, struct.pack("<I", 0x80000008))
        R(43, struct.pack("<iiii", x, y, x + w // 2 + 1, y + h // 2 + 1))
    R(14, struct.pack("<III", 0, 16, 20)); body = b"".join(rec)
    return struct.pack("<II4i4iIIIIHHIIIiiii", 1, 88, 0, 0, w, h, 0, 0, w * 26, h * 26, 0x464D4520, 0x10000, 88 + len(body), len(rec) + 1, 5, 0, 0, 0, 0, 1920, 1080, 508, 286) + body

# ---------------------------------------------------------------- music
def flacpic(kind=3): d = jpeg(); return struct.pack(">II", kind, 10) + b"image/jpeg" + struct.pack(">I", 0) + struct.pack(">IIIII", *PIC.size, 24, 0, len(d)) + d
def id3(ver, utf16=False):
    red = jpeg(Image.new("RGB", (320, 200), (120, 120, 120)))
    def frame(kind, d):
        b = (b"\x01image/jpeg\0" + bytes([kind]) + "Hülle\0".encode("utf-16") if utf16 else b"\0image/jpeg\0" + bytes([kind]) + b"c\0") + d
        if ver == 2: b = b"\0JPG" + bytes([kind]) + b"c\0" + d; return b"PIC" + struct.pack(">I", len(b))[1:] + b
        n = len(b); return b"APIC" + (struct.pack(">I", n) if ver == 3 else bytes([n >> 21 & 127, n >> 14 & 127, n >> 7 & 127, n & 127])) + b"\0\0" + b
    t = frame(4, red) + frame(3, jpeg()) + b"\0" * 300   # back cover first: the front one must win
    n = len(t); return b"ID3" + bytes([ver, 0, 0, n >> 21 & 127, n >> 14 & 127, n >> 7 & 127, n & 127]) + t
TONE = ["-f", "lavfi", "-i", "sine=duration=1"]
def tone(p, *a):
    ok = ff(*TONE, *a, p); d = open(p, "rb").read() if ok else b""; return d
def cover_mp3(p): d = tone(p, "-id3v2_version", "0", "-write_xing", "0"); open(p, "wb").write(id3(3) + d); return bool(d)
def cover_mp4(p, *a):
    return ff(*TONE, "-i", PNG, "-map", "0", "-map", "1", "-c:a", "aac", *a, "-c:v", "png", "-disposition:v:0", "attached_pic", "-f", "mp4", p)
def cover_flac(p): return ff(*TONE, "-i", PNG, "-map", "0", "-map", "1", "-c:v", "png", "-disposition:v:0", "attached_pic", p)
def cover_ogg(codec): return lambda p: ff(*TONE, "-c:a", codec, "-metadata:s:a:0", "METADATA_BLOCK_PICTURE=" + base64.b64encode(flacpic_small()).decode(), "-f", "ogg", p)
def flacpic_small():   # the command line holds 32 K characters
    d = jpeg(PIC.resize((160, 100))); return struct.pack(">II", 3, 10) + b"image/jpeg" + struct.pack(">I", 0) + struct.pack(">IIIII", 160, 100, 24, 0, len(d)) + d
def cover_chunk(p, fmt, big):
    d = tone(p, "-f", fmt)
    if not d: return False
    t = id3(4); t += b"\0" * (len(t) & 1); d += (b"ID3 " if big else b"id3 ") + struct.pack(">I" if big else "<I", len(t)) + t
    open(p, "wb").write(d[:4] + struct.pack(">I" if big else "<I", len(d) - 8) + d[8:]); return True
def cover_ff(*a): return lambda p: ff(*TONE, "-i", PNG, "-map", "0", "-map", "1", *a, p)
def cover_mka(p):
    j = os.path.join(W, "cover.jpg"); open(j, "wb").write(jpeg())
    return ff(*TONE, "-attach", j, "-metadata:s:t", "mimetype=image/jpeg", "-metadata:s:t", "filename=cover.jpg", "-c:a", "aac", "-f", "matroska", p)
COVERS = {"mp3": cover_mp3, "m4a": cover_mp4, "m4b": cover_mp4, "m4r": cover_mp4, "alac": lambda p: cover_mp4(p, "-c:a", "alac"), "flac": cover_flac,
          "ogg": cover_ogg("libvorbis"), "oga": cover_ogg("libvorbis"), "opus": cover_ogg("libopus"), "aif": lambda p: cover_chunk(p, "aiff", True),
          "aiff": lambda p: cover_chunk(p, "aiff", True), "aifc": lambda p: cover_chunk(p, "aiff", True), "wav": lambda p: cover_chunk(p, "wav", False),
          "wma": cover_ff("-c:a", "wmav2", "-c:v", "mjpeg", "-q:v", "2", "-pix_fmt", "yuvj444p", "-disposition:v:0", "attached_pic", "-f", "asf"), "mka": cover_mka}
COVERS.update({"wv": cover_ogg("wavpack")} and {})
OFFICE = {e for e, how, g in TYPES if how == "Office"}
def pages(p, ims, more=()):   # a comic book, or an archive of pictures
    with zipfile.ZipFile(p, "w") as z:
        for i, im in enumerate(ims): z.writestr("pages/%d.jpg" % (i + 1), jpeg(im))
        for n, d in more: z.writestr(n, d)
    return True
def woff(src, p):   # the same tables, each packed on its own
    import zlib
    d = open(src, "rb").read(); n = struct.unpack(">H", d[4:6])[0]; at = 44 + 20 * n; head = body = b""
    for i in range(n):
        tag, crc, off, ln = struct.unpack(">4sIII", d[12 + 16 * i:28 + 16 * i]); c = zlib.compress(d[off:off + ln]); c = c if len(c) < ln else d[off:off + ln]
        head += tag + struct.pack(">IIII", at + len(body), len(c), ln, crc); body += c + b"\0" * (-len(c) % 4)
    open(p, "wb").write(struct.pack(">4s4sIHHIHHIIIII", b"wOFF", d[:4], at + len(body), n, 0, len(d), 1, 0, 0, 0, 0, 0, 0) + head + body)

# ---------------------------------------------------------------- drawing and checking
def draw(path, px, name):
    png = os.path.join(outd, "%s_%d.png" % (name, px)); txt = png + ".txt"
    if os.path.exists(png): os.remove(png)
    t = time.perf_counter()
    try: rc = subprocess.run([EXE, "--thumb", path, png, "--px", str(px), "--out", txt], timeout=30, creationflags=0x08000000).returncode
    except subprocess.TimeoutExpired: return "timeout", None, 30000
    line = open(txt, encoding="utf-8", errors="replace").read() if os.path.exists(txt) else ""
    m = re.search(r"thumb (ok|none) (\d+)x(\d+) alpha (\d) (\d+) ms", line)
    if not m: return "crash %08X" % (rc & 0xFFFFFFFF), None, int((time.perf_counter() - t) * 1000)
    return m[1], (Image.open(png).convert("RGBA") if m[1] == "ok" else None), int(m[5])

def corners(im, tol=60, grey=False):
    a = np.asarray(im.convert("RGB")).astype(int); h, w = a.shape[:2]; err = []
    for k, c in CORNERS.items():
        y, x = h // 4 + (h // 2) * (k[0] == "b"), w // 4 + (w // 2) * (k[1] == "r")
        got = a[max(0, y - 1):y + 2, max(0, x - 1):x + 2].reshape(-1, 3).mean(0)
        if np.abs(got - c).max() > tol: err.append("%s %s" % (k, tuple(int(v) for v in got)))
    return err
NOCOLOUR = {"phm",   # ffmpeg writes these upside down
            "pgm", "pbm", "xbm", "wbmp", "bw", "fits", "fit", "fts"}; SQUARE = {"ico", "cur"}

CODEC = {"jxl", "heic", "heif", "hif"}   # drawn only where Windows has the extension from the Microsoft Store
find = {}
for root in [A.testdata] + A.extra:
    for dp, dn, fn in os.walk(root) if root else []:
        for f in fn:
            e = f.rsplit(".", 1)[-1].lower(); p = os.path.join(dp, f)
            if 0 < os.path.getsize(p) < 80 << 20 and "broken" not in f and "password" not in f and not f.startswith(("SW_", "BP_", "SK_")): find.setdefault(e, []).append(p)
SAME = {"heif": "heic", "hif": "heic", "blend1": "blend", "blend2": "blend", "hiplc": "hip", "hipnc": "hip"}   # one format, several names
for e, of in SAME.items():
    for i, f in enumerate(sorted(find.get(of, []), key=os.path.getsize)[:1]):
        p = os.path.join(good, "s." + e); shutil.copy(f, p); find.setdefault(e, []).append(p)
for v in find.values(): v.sort(key=os.path.getsize)

fonts = os.path.join(os.environ["WINDIR"], "Fonts")   # Windows' own collections, only read
find.setdefault("ttc", [q for q in (os.path.join(fonts, f) for f in ("msgothic.ttc", "cambria.ttc", "simsun.ttc")) if os.path.exists(q)][:1])
if not find["ttc"]: del find["ttc"]
if "ttf" in find and "woff" not in find: woff(find["ttf"][0], os.path.join(good, "s.woff")); find["woff"] = [os.path.join(good, "s.woff")]

rows, fails = [], []
def one(t):
    ext, how, group = t
    if only and ext not in only: return None
    gen = ext == "ai" or how not in ("Model", "Pdf", "Pur", "Hip", "Unreal", "Font")
    try: p = sample(ext) if gen else ""
    except Exception as x: print("  sample", ext, repr(x)); p = ""
    made = bool(p); src = [p] if p else find.get(ext, [])[:2]
    if not src: return (t, "no sample", "", 0, [])
    err, ms, note = [], 0, ""
    for px in (96, 256, 1024):
        for i, s in enumerate(src):
            r, im, ms1 = draw(s, px, ext + str(i))
            if px == 256: ms = max(ms, ms1)
            if r != "ok": err.append("%d px: %s" % (px, r)); continue
            if max(im.size) > px: err.append("%d px: drawn at %dx%d" % (px, *im.size))
            if made:
                if px == 1024 and max(im.size) > 360 and how not in ("Svg", "Office", "Raw", "Saved", "Pdf") and ext not in ("dv", "rm", "tta", "wv"): err.append("enlarged to %dx%d" % im.size)
                if ext not in SQUARE and ext not in ("dv", "rm") and abs(im.size[0] / im.size[1] - 1.6) > .06: err.append("%d px: shape %dx%d" % (px, *im.size))
                if ext not in NOCOLOUR and ext not in ("tta", "wv"): err += ["%d px: %s" % (px, e) for e in corners(im)]
            note = "%dx%d" % im.size if px == 256 else note
    if ext in CODEC and all(e.endswith("none") for e in err) and err: return (t, "needs a codec", "", ms, [])
    return (t, "ok" if not err else "FAIL", note, ms, err)
with cf.ThreadPoolExecutor(4) as ex: rows = [r for r in ex.map(one, TYPES) if r]
for (ext, how, g), st, note, ms, err in rows:
    print("%-6s %-7s %-14s %-9s %-9s %5d ms %s" % (ext, how, g or "(Pluto only)", st, note, ms, "; ".join(err[:4])))

# ---------------------------------------------------------------- damaged files, odd names, rotation, profile, transparency
extra = []
def check(name, ok, what=""):
    extra.append((name, ok, what)); print(("  ok    " if ok else "  FAIL  ") + name + ("  " + what if what else ""))
if not only:
    rnd = random.Random(7); jobs = []; seen = {}
    for (ext, how, g), st, *_ in rows:
        src = os.path.join(good, "s." + ext)
        src = src if os.path.exists(src) else (find.get(ext) or [""])[0]
        if st != "ok" or not src or seen.get(how, 0) >= (3 if how in ("Image", "Cover", "Video", "Still") else 1): continue
        seen[how] = seen.get(how, 0) + 1; d = open(src, "rb").read()
        n = bytearray(d)
        for i in range(64, len(n), max(1, len(n) // 400)): n[i] = rnd.randrange(256)
        for kind, b in (("cut", d[:max(40, len(d) * 2 // 5)]), ("noise", bytes(n)), ("head", d[:24]), ("empty", b""), ("other", b"not really a " + ext.encode() + b" file\r\n" * 40)):
            q = os.path.join(bad, "%s.%s" % (kind, ext)); open(q, "wb").write(b); jobs.append((ext, kind, q))
    def dmg(j):
        r, im, ms = draw(j[2], 256, "bad_%s_%s" % (j[0], j[1])); return j, r, ms
    with cf.ThreadPoolExecutor(4) as ex: res = list(ex.map(dmg, jobs))
    broke = ["%s.%s: %s" % (j[1], j[0], r) for j, r, ms in res if r not in ("ok", "none")]; slow = max(res, key=lambda r: r[2])
    wrong = ["%s.%s" % (j[1], j[0]) for j, r, ms in res if r == "ok" and j[1] in ("empty", "head")]
    check("damaged files: %d of %d families, no crash or hang" % (len(jobs), len(seen)), not broke, "; ".join(broke))
    check("damaged files: an empty file draws nothing", not wrong, " ".join(wrong)); check("damaged files: slowest %d ms (%s.%s)" % (slow[2], slow[0][1], slow[0][0]), slow[2] < 12000)
    T = Image.Transpose; inv = {1: None, 2: T.FLIP_LEFT_RIGHT, 3: T.ROTATE_180, 4: T.FLIP_TOP_BOTTOM, 5: T.TRANSPOSE, 6: T.ROTATE_90, 7: T.TRANSVERSE, 8: T.ROTATE_270}
    for o in range(1, 9):
        ex_ = Image.Exif(); ex_[274] = o; im = PIC.transpose(inv[o]) if inv[o] is not None else PIC
        p = os.path.join(good, "orient%d.jpg" % o); open(p, "wb").write(jpeg(im, exif=ex_)); r, got, _ = draw(p, 256, "orient%d" % o)
        check("camera rotation %d" % o, r == "ok" and got.size[0] > got.size[1] and not corners(got), "" if r == "ok" and not corners(got) else str(corners(got) if got else r))
    rot = os.path.join(good, "phone.mp4"); base = sample("mp4")
    if ff("-display_rotation", "90", "-i", base, "-c", "copy", rot): r, got, _ = draw(rot, 256, "phone"); check("phone video is turned upright", r == "ok" and got.size[0] < got.size[1], str(got.size if got else r))
    if ff("-i", base, "-vf", "setsar=2", "-c:v", "libx264", os.path.join(good, "anamorphic.mp4")): r, got, _ = draw(os.path.join(good, "anamorphic.mp4"), 256, "anamorphic"); check("anamorphic video has its playing shape", r == "ok" and abs(got.size[0] / got.size[1] - 3.2) < .1, str(got.size if got else r))
    p3 = [f for f in (os.path.join(os.environ["WINDIR"], r"System32\spool\drivers\color", n) for n in ("wscRGB.icc", "AdobeRGB1998.icc", "Display P3.icc")) if os.path.exists(f)]
    swap = ImageCms.ImageCmsProfile(p3[0]).tobytes() if p3 else b""
    alpha = np.zeros((200, 320, 4), np.uint8); alpha[:, :160] = (220, 40, 40, 255)
    for e, f in (("png", "PNG"), ("webp", "WEBP"), ("tif", "TIFF")):
        p = os.path.join(good, "alpha." + e); Image.fromarray(alpha).save(p, f, **({"lossless": True} if e == "webp" else {})); r, got, _ = draw(p, 256, "alpha_" + e)
        a = np.asarray(got)[:, :, 3] if got else None; check("transparency kept in ." + e, r == "ok" and a[100, 20] == 255 and a[100, 240 * got.size[0] // 320] == 0, r)
    for n in ("Ünïcödé 日本語 🎬.jpg", "two  spaces & 100% #1 'q' [x].png", "x" * 180 + ".webp"):
        p = os.path.join(good, n); shutil.copy(sample(n.rsplit(".")[-1]), p); r, got, _ = draw(p, 256, "name%d" % len(n)); check("name: " + n[:34], r == "ok" and not corners(got), r)
    deep = os.path.join(good, *(["a long folder name to pass two hundred and sixty"] * 6)); os.makedirs("\\\\?\\" + deep, exist_ok=True)
    for e in ("jpg", "mp4", "mp3", "docx", "psd"):
        p = os.path.join(deep, "deep." + e); shutil.copy(sample(e), "\\\\?\\" + p); r, got, _ = draw(p, 256, "deep_" + e); check("path of %d characters, .%s" % (len(p), e), r == "ok", r)
    for e, d in (("mp3", id3(4, True)), ("mp3", id3(2)), ("mp3", b"")):
        n = "id3_%d_%d.mp3" % (d[3] if d else 0, len(d)); q = os.path.join(good, n); raw = os.path.join(W, "t.mp3"); t = tone(raw, "-id3v2_version", "0"); open(q, "wb").write(d + t)
        r, got, ms = draw(q, 256, n); check("ID3v2.%s cover" % d[3] if d else "song without a cover shows its sound (%d ms)" % ms, r == "ok" and (not corners(got) if d else got.size == (256, 160) and got.getpixel((0, 0))[3] < 80), r)
    blues = lambda im: float((np.asarray(im.convert("RGB")).astype(int)[:, :, 2] > 200).mean())
    q = os.path.join(good, "burst.wav"); ff("-f", "lavfi", "-i", "sine=f=440:d=2", "-af", "volume='if(lt(t,1),0.02,1)':eval=frame", q); r, got, ms = draw(q, 256, "burst")
    check("sound: the loud half is the tall half (%d ms)" % ms, r == "ok" and blues(got.crop((128, 0, 256, 160))) > 2 * blues(got.crop((0, 0, 128, 160))), r)
    q = os.path.join(good, "silence.wav"); ff("-f", "lavfi", "-i", "anullsrc=d=1", q); check("silence keeps its icon", draw(q, 256, "silence")[0] == "none")
    def clip(n, a, b, secs, *more):   # one colour for a second, then the four corners
        q = os.path.join(good, n); return q if ff("-f", "lavfi", "-i", "color=%s:s=320x200:r=25:d=%s" % (a, secs), "-loop", "1", "-framerate", "25", "-t", str(b), "-i", PNG, "-filter_complex", "[0]format=yuv420p,setsar=1[a];[1]format=yuv420p,setsar=1[b];[a][b]concat", "-c:v", "libx264", "-g", "25", *more, q) else ""
    for n, a, s, b in (("black.mp4", "black", 6, 30), ("white.mkv", "white", 6, 30), ("leader.mov", "gray", 5, 4)):
        r, got, ms = draw(clip(n, a, b, s), 256, n); check("video that opens with a %s picture shows what follows (%d ms)" % (a, ms), r == "ok" and not corners(got), str(corners(got) if got else r))
    q = os.path.join(good, "dark.mp4"); ff("-f", "lavfi", "-i", "color=black:s=320x200:r=25:d=12", "-pix_fmt", "yuv420p", "-c:v", "libx264", q); r, got, ms = draw(q, 256, "dark"); check("video that stays black is black (%d ms)" % ms, r == "ok" and np.asarray(got)[:, :, :3].max() < 30, r)
    q = os.path.join(good, "short.mp4"); ff("-loop", "1", "-i", PNG, "-t", "0.2", "-pix_fmt", "yuv420p", "-c:v", "libx264", q); r, got, ms = draw(q, 256, "short"); check("video of a fifth of a second", r == "ok" and not corners(got), r)
    q = os.path.join(good, "onekey.mp4"); ff("-f", "lavfi", "-i", "color=black:s=320x200:r=25:d=0.2", "-loop", "1", "-t", "20", "-i", PNG, "-filter_complex", "[0]setsar=1[a];[1]setsar=1,fps=25[b];[a][b]concat,format=yuv420p", "-c:v", "libx264", "-g", "9999", "-sc_threshold", "0", q)
    r, got, ms = draw(q, 256, "onekey"); check("video with a single key frame draws (%d ms)" % ms, r == "ok", r)
    red = Image.new("RGB", (300, 450), (200, 20, 20)); j = os.path.join(W, "poster.jpg"); open(j, "wb").write(jpeg(red))
    q = os.path.join(good, "film.mkv"); ff("-i", base, "-c", "copy", "-attach", j, "-metadata:s:t", "mimetype=image/jpeg", "-metadata:s:t", "filename=cover.jpg", q); r, got, ms = draw(q, 256, "film_mkv")
    check("film with a poster, Matroska (%d ms)" % ms, r == "ok" and got.size == (171, 256) and got.getpixel((80, 100))[0] > 150, str(got.size if got else r))
    q = os.path.join(good, "font.mkv"); ff("-i", base, "-c", "copy", "-attach", j, "-metadata:s:t", "mimetype=image/jpeg", "-metadata:s:t", "filename=other.jpg", q); r, got, ms = draw(q, 256, "font_mkv"); check("another attachment is not a poster", r == "ok" and not corners(got), r)
    q = os.path.join(good, "film.mp4"); ff("-i", base, "-i", j, "-map", "0:v", "-map", "1", "-c", "copy", "-disposition:v:1", "attached_pic", q); r, got, ms = draw(q, 256, "film_mp4"); check("film with a poster, MP4 (%d ms)" % ms, r == "ok" and got.size == (171, 256), str(got.size if got else r))
    solid = [Image.new("RGB", (300, 200), c) for c in CORNERS.values()]; q = os.path.join(good, "four.zip"); pages(q, solid); r, got, ms = draw(q, 256, "four")
    check("archive of pictures: four in reading order (%d ms)" % ms, r == "ok" and not corners(got) and got.getpixel((got.size[0] // 2, 9))[3] == 0, str(corners(got) if got else r))
    for n, more, want in (("mixed.zip", [("letter.txt", b"private")], "none"), ("program.zip", [("a.exe", b"MZ")], "none"), ("mac.zip", [("__MACOSX/pages/._1.jpg", b"x"), ("Thumbs.db", b"x")], "ok")):
        q = os.path.join(good, n); pages(q, solid, more); r = draw(q, 256, n)[0]; check("archive with %s: %s" % (more[0][0], "icon" if want == "none" else "pictures"), r == want, r)
    q = os.path.join(good, "nopic.cbz"); pages(q, [], [("ComicInfo.xml", b"<x/>")]); check("comic without pages keeps its icon", draw(q, 256, "nopic")[0] == "none")
    q = os.path.join(good, "nopdf.ai"); open(q, "wb").write(type_samples.ai_without_pdf(PIC)); r, got, ms = draw(q, 256, "nopdf"); check("Illustrator file without PDF data shows its saved picture (%d ms)" % ms, r == "ok" and not corners(got), str(corners(got) if got else r))
    with zipfile.ZipFile(os.path.join(good, "plain.docx"), "w") as z: z.writestr("word/document.xml", "<x/>")
    r, got, ms = draw(os.path.join(good, "plain.docx"), 256, "plain"); check("document without a stored picture keeps its icon", r == "none", r)
    open(os.path.join(good, "locked.xlsx"), "wb").write(b"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1" + bytes(4000)); r, got, ms = draw(os.path.join(good, "locked.xlsx"), 256, "locked"); check("password-protected document keeps its icon", r == "none", r)

n = {s: sum(1 for r in rows if r[1] == s) for s in ("ok", "FAIL", "no sample", "needs a codec")}
print("\n%d types: %d drawn and checked, %d failed, %d without a sample, %d without a codec on this PC. Other checks: %d of %d" % (len(rows), n["ok"], n["FAIL"], n["no sample"], n["needs a codec"], sum(o for _, o, _ in extra), len(extra)))
if A.report:
    with open(A.report, "w", encoding="utf-8", newline="\n") as f:
        f.write("| Type | Explorer group | Drawn by | Result | 256 px | ms |\n|---|---|---|---|---|---|\n")
        for (ext, how, g), st, note, ms, err in rows: f.write("| .%s | %s | %s | %s | %s | %s |\n" % (ext, g.replace("thumbs_", "") or "Pluto only", how, st if not err else st + ": " + err[0], note, ms or ""))
        f.write("\n" + "".join("- %s: %s%s\n" % ("ok" if o else "FAIL", a, " (%s)" % b if b and not o else "") for a, o, b in extra))
sys.exit(1 if n["FAIL"] or not all(o for _, o, _ in extra) else 0)
