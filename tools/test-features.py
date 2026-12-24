"""Several features against a development build: PSD / PSB layers, the colour picker, copy view as image, native
title-bar hit testing, mouse capture and the music spectrogram.

    python tools/test-features.py <Pluto.exe> <testdata> <output folder>

The PSD files are written here (no Photoshop needed): a layered 8-bit RGB document with an RLE merged image, a folder
with a hidden layer and a Unicode layer name, and a 16-bit PSB with raw channels. Writes only inside the output folder
and beside the exe (pluto.ini of the development build); touches no registry key. Uses the clipboard (copy tests).
"""
import argparse
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import struct
import shutil
import tempfile
import subprocess
import time

from PIL import Image


# ---------------------------------------------------------------- PSD writer (just enough of the format)
def packbits(row: bytes) -> bytes:
    out, i, n = bytearray(), 0, len(row)
    while i < n:
        j = i
        while j < n and j - i < 128 and row[j] == row[i]:
            j += 1
        if j - i >= 3:
            out += bytes([257 - (j - i), row[i]])
            i = j
            continue
        j = i
        while j < n and j - i < 128 and not (j + 2 < n and row[j] == row[j + 1] == row[j + 2]):
            j += 1
        out += bytes([j - i - 1]) + row[i:j]
        i = j
    return bytes(out)


def pascal(name: str) -> bytes:
    raw = name.encode("ascii", "replace")[:255]
    b = bytes([len(raw)]) + raw
    return b + b"\0" * ((4 - len(b) % 4) % 4)


def block(key: bytes, data: bytes, psb=False) -> bytes:
    long_keys = {b"LMsk", b"Lr16", b"Lr32", b"Layr", b"Mt16", b"Mt32", b"Mtrn", b"Alph", b"FMsk", b"lnk2", b"FEid", b"FXid", b"PxSD"}
    if len(data) % 2:
        data += b"\0"
    size = struct.pack(">Q", len(data)) if psb and key in long_keys else struct.pack(">I", len(data))
    return b"8BIM" + key + size + data


def luni(name: str) -> bytes:
    u = name.encode("utf-16-be")
    return block(b"luni", struct.pack(">I", len(name)) + u)


def write_psd(path: Path, w, h, layers, merged, depth=8, psb=False, rle=True):
    """layers: bottom first, dicts with name, rect (t, l, b, r), planes {id: 2-D list rows of samples}, hidden, opacity,
    section (0 none, 1 open folder, 3 folder end). merged: planes R, G, B, A (full document)."""
    bps = depth // 8

    def row_bytes(row):
        if depth == 8:
            return bytes(row)
        return b"".join(struct.pack(">H", v) for v in row)

    def channel_data(rows, use_rle):
        if not use_rle:
            return struct.pack(">H", 0) + b"".join(row_bytes(r) for r in rows)
        packed = [packbits(row_bytes(r)) for r in rows]
        fmt = ">I" if psb else ">H"
        return struct.pack(">H", 1) + b"".join(struct.pack(fmt, len(p)) for p in packed) + b"".join(packed)

    recs, chans = bytearray(), bytearray()
    for L in layers:
        t, l, b, r = L["rect"]
        datas = []
        for cid, rows in L["planes"].items():
            d = channel_data(rows, rle) if rows else struct.pack(">H", 0)
            datas.append((cid, d))
        recs += struct.pack(">iiiiH", t, l, b, r, len(datas))
        for cid, d in datas:
            recs += struct.pack(">h", cid) + (struct.pack(">Q", len(d)) if psb else struct.pack(">I", len(d)))
        flags = 2 if L.get("hidden") else 0
        extra = struct.pack(">I", 0) + struct.pack(">I", 0) + pascal(L["name"]) + luni(L["name"])
        if L.get("section"):
            extra += block(b"lsct", struct.pack(">I", L["section"]))
        recs += b"8BIM" + b"norm" + bytes([L.get("opacity", 255), 0, flags, 0]) + struct.pack(">I", len(extra)) + extra
        for _, d in datas:
            chans += d
    li = struct.pack(">h", -len(layers)) + recs + chans
    if len(li) % 2:
        li += b"\0"
    if depth == 8:
        layer_info = (struct.pack(">Q", len(li)) if psb else struct.pack(">I", len(li))) + li
        tagged = b""
    else:  # 16-bit: an empty layer info, the layers in an Lr16 block
        layer_info = struct.pack(">Q", 0) if psb else struct.pack(">I", 0)
        tagged = block(b"Lr16", li, psb)
    lm = layer_info + struct.pack(">I", 0) + tagged
    out = bytearray(b"8BPS" + struct.pack(">H", 2 if psb else 1) + b"\0" * 6)
    out += struct.pack(">HIIHH", 4, h, w, depth, 3)
    out += struct.pack(">I", 0) + struct.pack(">I", 0)
    out += (struct.pack(">Q", len(lm)) if psb else struct.pack(">I", len(lm))) + lm
    planes = merged
    if rle:
        packed = [[packbits(row_bytes(r)) for r in p] for p in planes]
        fmt = ">I" if psb else ">H"
        out += struct.pack(">H", 1)
        for p in packed:
            for r in p:
                out += struct.pack(fmt, len(r))
        for p in packed:
            for r in p:
                out += r
    else:
        out += struct.pack(">H", 0)
        for p in planes:
            for r in p:
                out += row_bytes(r)
    path.write_bytes(bytes(out))


def plane(w, h, f):
    return [[f(x, y) for x in range(w)] for y in range(h)]


def make_psds(out: Path):
    W, H = 96, 64
    sq = (16, 32, 48, 64)  # t, l, b, r of the blue square
    full = 255
    bg = {"name": "Background", "rect": (0, 0, H, W),
          "planes": {-1: plane(W, H, lambda x, y: full), 0: plane(W, H, lambda x, y: 220), 1: plane(W, H, lambda x, y: 30),
                     2: plane(W, H, lambda x, y: 40)}}
    sw, sh = sq[3] - sq[1], sq[2] - sq[0]
    blue = {"name": "Blue square", "rect": sq,
            "planes": {-1: plane(sw, sh, lambda x, y: full), 0: plane(sw, sh, lambda x, y: 20), 1: plane(sw, sh, lambda x, y: 60),
                       2: plane(sw, sh, lambda x, y: 230)}, "opacity": 255}
    folder_end = {"name": "</Layer group>", "rect": (0, 0, 0, 0), "planes": {-1: [], 0: [], 1: [], 2: []}, "section": 3}
    green = {"name": "Grün Text", "rect": (2, 2, 12, 20), "hidden": True,
             "planes": {-1: plane(18, 10, lambda x, y: full), 0: plane(18, 10, lambda x, y: 0), 1: plane(18, 10, lambda x, y: 200),
                        2: plane(18, 10, lambda x, y: 0)}}
    folder = {"name": "Folder", "rect": (0, 0, 0, 0), "planes": {-1: [], 0: [], 1: [], 2: []}, "section": 1}
    layers = [bg, blue, folder_end, green, folder]

    def merged_px(x, y):
        inside = sq[1] <= x < sq[3] and sq[0] <= y < sq[2]
        return (20, 60, 230) if inside else (220, 30, 40)
    merged = [plane(W, H, lambda x, y, c=c: merged_px(x, y)[c]) for c in range(3)] + [plane(W, H, lambda x, y: full)]
    psd = out / "layers.psd"
    write_psd(psd, W, H, layers, merged)
    # 16-bit PSB, raw channels: samples scaled to 16 bits.
    to16 = lambda p: [[v * 257 for v in r] for r in p]
    layers16 = []
    for L in layers:
        L2 = dict(L)
        L2["planes"] = {k: to16(v) if v else v for k, v in L["planes"].items()}
        layers16.append(L2)
    psb = out / "deep.psb"
    write_psd(psb, W, H, layers16, [to16(p) for p in merged], depth=16, psb=True, rle=False)
    return psd, psb


def clipboard_dib():
    """(width, height, distinct colours in a sample) of the CF_DIB on the clipboard, or None."""
    u, k = ctypes.windll.user32, ctypes.windll.kernel32
    u.OpenClipboard.argtypes = [wintypes.HWND]
    u.GetClipboardData.restype = ctypes.c_void_p
    u.GetClipboardData.argtypes = [wintypes.UINT]
    k.GlobalLock.restype = ctypes.c_void_p
    k.GlobalLock.argtypes = [ctypes.c_void_p]
    k.GlobalUnlock.argtypes = [ctypes.c_void_p]
    k.GlobalSize.restype = ctypes.c_size_t
    k.GlobalSize.argtypes = [ctypes.c_void_p]
    for _ in range(20):
        if u.OpenClipboard(None):
            break
        time.sleep(0.05)
    else:
        return None
    try:
        h = u.GetClipboardData(8)  # CF_DIB
        if not h:
            return None
        ptr = k.GlobalLock(h)
        data = ctypes.string_at(ptr, k.GlobalSize(h))
        k.GlobalUnlock(h)
    finally:
        u.CloseClipboard()
    size, w, hgt, _, bits = struct.unpack_from("<IiiHH", data, 0)
    if bits != 24:
        return (w, hgt, 0)
    stride = (w * 3 + 3) & ~3
    seen = set()
    for y in range(0, abs(hgt), max(1, abs(hgt) // 40)):
        row = size + y * stride
        for x in range(0, w, max(1, w // 40)):
            seen.add(data[row + x * 3: row + x * 3 + 3])
    return (w, abs(hgt), len(seen))


def thumbnail_without_resident(exe, out):
    # Give the executable its own installation path. A running installed Pluto has a different lifetime.
    with tempfile.TemporaryDirectory(dir=out) as isolated:
        private = Path(isolated)
        copy = private / "Pluto.exe"
        shutil.copyfile(exe, copy)
        (private / "pluto.ini").write_text("[Pluto]\nlog=0\n", encoding="ascii")
        try:
            return subprocess.run([str(copy), "--thumbs"], cwd=private, timeout=10,
                                  creationflags=subprocess.CREATE_NO_WINDOW).returncode
        except subprocess.TimeoutExpired:
            # subprocess.run kills and waits for this test child on timeout.
            return None


def pixels(im):
    raw = im.tobytes()
    return zip(raw[0::3], raw[1::3], raw[2::3])


# ---------------------------------------------------------------- runs
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", type=Path)
    ap.add_argument("testdata", type=Path)
    ap.add_argument("output", type=Path)
    a = ap.parse_args()
    exe = a.exe.resolve(strict=True)
    data = a.testdata.resolve(strict=True)
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    failures = []

    def snap(name, path, script, wait=400, timeout=60):
        report = out / (name + ".txt")
        png = out / (name + ".png")
        subprocess.run([str(exe), "--snap", str(path), str(png), "--wait", str(wait), "--out", str(report), "--script", script],
                       check=True, timeout=timeout, env=dict(os.environ, PLUTO_TEST_SCALE="1"))
        text = report.read_text(encoding="utf-8-sig")
        return text, png

    def check(name, cond, text):
        if cond:
            print("PASS", name)
        else:
            print("FAIL", name)
            print(text)
            failures.append(name)

    thumb_exit = thumbnail_without_resident(exe, out)
    check("thumbnail service declines a request with the resident closed", thumb_exit == 3,
          f"expected exit code 3, got {thumb_exit}")

    def colours(png, part=1.0):
        """(red, blue) pixel counts: the document's red background and its blue square (the window around them is grey)."""
        im = Image.open(png).convert("RGB")
        im = im.crop((0, 0, int(im.width * part), im.height))
        red = blue = 0
        for r, g, b in pixels(im):
            if r > 180 and g < 80 and b < 90:
                red += 1
            elif b > 180 and r < 80 and g < 110:
                blue += 1
        return red, blue

    psd, psb = make_psds(out)

    # PSD: composite, the layer list, Show layer.
    text, png = snap("psd-layers", psd, "when_ready:info;info;menu:Background;rclick:50%,50%;wait:600;expect:layer: Background")
    check("psd opens with its own reader", "previewer=image.wic" in text and "saved=1" in text, text)
    check("psd layer list", all(s in text for s in ("info [Layers]", "Blue square = Pixels · 32 × 32", "Folder = Group",
                                                    "Grün Text = Pixels · 18 × 10 · hidden", "Document = RGB, 8-bit")), text)
    check("psd show layer", 'expect "layer: Background": PASS' in text, text)
    red, blue = colours(png, 0.6)   # without the info panel: its links are in the accent colour, often blue
    check("psd single layer pixels (the background only)", red > 3000 and blue == 0, f"{text}\nred {red} blue {blue}")
    text, png = snap("psd-composite", psd, "when_ready:info;info")
    red, blue = colours(png)
    check("psd composite pixels (red with the blue square)", red > 2000 and blue > 700, f"{text}\nred {red} blue {blue}")
    text, png = snap("psb-16bit", psb, "when_ready:info;info;menu:Blue square;rclick:50%,50%;wait:600;expect:layer: Blue square")
    red, blue = colours(png)
    check("psb 16-bit opens with layers", "Document = RGB, 16-bit" in text and "large document (PSB)" in text and
          'expect "layer: Blue square": PASS' in text and blue > 700 and red == 0, f"{text}\nred {red} blue {blue}")

    # A layer larger than any document, and blocks that end inside their own length field: listed as empty, the picture as before.
    data = psd.read_bytes(); at = data.index(struct.pack(">4i", 16, 32, 48, 64))
    (out / "wide.psd").write_bytes(data[:at] + struct.pack(">4i", 0, 0, 1, 2 ** 31 - 1) + data[at + 16:])
    text, png = snap("psd-wide-layer", out / "wide.psd", "when_ready:info;info")
    red, blue = colours(png)
    check("psd layer larger than any document", "Blue square = Empty" in text and red > 2000 and blue > 700, f"{text}\nred {red} blue {blue}")
    head = b"8BPS" + struct.pack(">H6xHIIHHII", 2, 3, 4, 4, 8, 3, 0, 0)
    for name, block in (("tail", bytes(12) + b"8BIMLr16" + bytes(4)), ("short", bytes(4))):
        (out / f"{name}.psb").write_bytes(head + struct.pack(">Q", len(block)) + block + b"\0\0\x7f\xff" + b"\xc8" * 46)
        text, png = snap("psb-" + name, out / f"{name}.psb", "when_ready:info;info")
        check(f"psb with a cut off block ({name})", "saved=1" in text and "4 × 4" in text, text)

    # Colour picker on a flat colour: the click copies its hex value; Shift+click the rgb() form.
    flat = out / "flat.png"
    Image.new("RGB", (400, 300), (0x33, 0x66, 0xCC)).save(flat)
    text, _ = snap("picker", flat, "wait:300;key:C;wait:700;move:50%,50%;click:50%,50%;expect:Copied #3366CC")
    check("colour picker copies the hex value", 'expect "Copied #3366CC": PASS' in text, text)
    text, _ = snap("picker-menu", flat, "wait:300;menu:Pick a colour;rclick:50%,50%;wait:700;move:50%,45%;click:50%,45%;expect:Copied #3366CC")
    check("colour picker from the menu", 'expect "Copied #3366CC": PASS' in text, text)

    # Copy view as image (any preview) and the title-bar drag.
    text, _ = snap("copy-view", data / "docs/sample.pdf", "wait:500;action:copy_view")
    clip = clipboard_dib()
    check("copy view as image (PDF page)", "note: View copied as an image" in text and clip and clip[0] > 200 and clip[2] > 2,
          f"{text}\nclipboard {clip}")
    text, _ = snap("copy-view-video", data / "video/h264.mp4", "wait:900;action:copy_view", wait=800)
    clip = clipboard_dib()
    check("copy view as image (video, composed by DWM)", "note: View copied as an image" in text and clip and clip[2] > 8,
          f"{text}\nclipboard {clip}")
    text, _ = snap("copy-view-key", data / "image/photo.jpg", "wait:300;skey:C")
    check("copy view as image (Shift+C)", "note: View copied as an image" in text, text)
    photo = data / "image/photo.jpg"
    text, _ = snap("title-drag", photo, "wait:300;title_drag")
    check("filename keeps native window dragging and respects capture ownership",
          "title caption=1 existing capture preserved=1 cancel released=1" in text, text)

    # Spectrogram of music: the card turns into the spectrogram, a tone is a bright line.
    tone = data / "audio/tone.flac"
    text, png = snap("spectrogram", tone, "wait:600;key:S;wait:3000", wait=600, timeout=90)
    im = Image.open(png).convert("RGB")
    # The tone is a line in the warm part of the colour ramp (the theme around it is grey).
    warm = sum(1 for r, g, b in pixels(im) if r > 110 and r > g + 50 and r > b + 20)
    check("spectrogram drawn (the tone as a warm line)", warm > 150, f"{text}\nwarm pixels {warm}")
    text, _ = snap("spectrogram-off", tone, "wait:600;key:S", wait=600, timeout=90)   # back off: the dev build's pluto.ini
    print()
    print("FAILED: " + ", ".join(failures) if failures else "all feature checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
