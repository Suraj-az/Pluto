"""Run with Python 3, Pillow and an all-module dev build.

    python tools/test-vfx-previews.py --pluto build/preview-test/Pluto.exe
    python tools/test-vfx-previews.py --pluto ... --samples <folder>

Optional samples are read-only. The strict sample check expects every EXR,
HIP or PUR in the folder to have a native preview and thumbnail. No Explorer
registration, installed copy, external applications or network required.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import sqlite3
import struct
import subprocess
import tempfile
import zipfile

from PIL import Image


def raster():
    out = io.BytesIO()
    Image.new("RGB", (128, 96), (42, 115, 224)).save(out, "PNG")
    return out.getvalue()


def exr(extra=False, no_glow=False):
    """A nonzero data window, two display layers and two ranks of the same ID."""
    width, height = 521, 295
    data = {"R": 1., "G": 0., "B": 0., "Z": 5.,
            "Glow.R": 0., "Glow.G": 1., "Glow.B": 0.}
    if extra:
        data.update({"Bounce.R": 0., "Bounce.G": 0., "Bounce.B": 1.})
    if no_glow:
        data = {k: v for k, v in data.items() if not k.startswith("Glow.")}
    for suffix in ("00", "01"):
        for channel, value in zip("RGBA", (1., .25, 2., .75)):
            data["CryptoTree" + suffix + "." + channel] = value
    channels = b"".join(name.encode() + b"\0" + struct.pack("<iB3xii", 2, 0, 1, 1)
                        for name in sorted(data)) + b"\0"
    window = struct.pack("<iiii", -9, 17, width - 10, height + 16)
    head = struct.pack("<II", 20000630, 2)
    for name, kind, value in [
        ("channels", "chlist", channels), ("compression", "compression", b"\0"),
        ("dataWindow", "box2i", window), ("displayWindow", "box2i", window),
        ("lineOrder", "lineOrder", b"\0"), ("pixelAspectRatio", "float", struct.pack("<f", 1.)),
        ("screenWindowCenter", "v2f", bytes(8)), ("screenWindowWidth", "float", struct.pack("<f", 1.)),
        ("cryptomatte/ab12345/name", "string", b"CryptoTree"),
        ("cryptomatte/ab12345/manifest", "string", b'{"Canopy":"3f800000"}'),
    ]:
        head += name.encode() + b"\0" + kind.encode() + b"\0" + struct.pack("<I", len(value)) + value
    head += b"\0"
    row = b"".join(struct.pack("<f", data[name]) * width for name in sorted(data))
    offsets = b"".join(struct.pack("<Q", len(head) + height * 8 + y * (len(row) + 8))
                       for y in range(height))
    return head + offsets + b"".join(struct.pack("<iI", y + 17, len(row)) + row for y in range(height))


def scene(art=None):
    records = [(".start", b"\nfps 30\nfrange 1 150\n"), (".variables", b"HIP_SAVEVERSION = 20.0.1\n"),
               ("obj/a.init", b"type = geo\n"), ("obj/b.init", b"type = cam\n")]
    if art:
        records.append((".thumbnail", art))
    result = b""
    for key, data in records + [("TRAILER!!!", b"")]:
        name = key.encode() + b"\0"
        if art:
            fields = [0] * 13
            fields[6], fields[11] = len(data), len(name)
            result += b"070701" + b"".join(b"%08x" % n for n in fields) + name
            result += bytes(-len(result) % 4) + data
            result += bytes(-len(result) % 4)
        else:
            result += b"070707" + b"0" * 53 + b"%06o%011o" % (len(name), len(data)) + name + data
    return result


def qstring(text):
    encoded = text.encode("utf-16-be")
    return struct.pack(">I", len(encoded)) + encoded


def board(work, png):
    path = work / "embedded.sqlite"
    db = sqlite3.connect(path)
    try:
        db.execute("CREATE TABLE images(id INTEGER PRIMARY KEY, data BLOB)")
        db.executemany("INSERT INTO images(data) VALUES(?)", [(png,)] * 13)
        db.commit()
    finally:
        db.close()
    body = path.read_bytes()
    header = (qstring("2.1") + bytes(4) + struct.pack(">Q", len(body)) +
              qstring("2.1.2") + qstring("0" * 32) + struct.pack(">I", len(png)) + png)
    return header + body[len(header):] + body[:len(header)]


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            h.update(block)
    return h.digest()


def centre(path):
    with Image.open(path) as image:
        return image.convert("RGB").getpixel((image.width // 2, image.height // 2))


def reference_checks(work, snap, thumb, panel):
    """Optional independent encoder and decoder. The application never needs these packages."""
    import numpy as np
    import OpenEXR as ref

    for index, codec in enumerate([ref.NO_COMPRESSION, ref.RLE_COMPRESSION, ref.ZIPS_COMPRESSION,
                                   ref.ZIP_COMPRESSION, ref.PIZ_COMPRESSION, ref.PXR24_COMPRESSION]):
        # Odd dimensions include incomplete compression blocks and PIZ wavelet boundaries.
        rng = np.random.default_rng(543)
        channels = {key: np.clip(rng.normal(.3, .1, (173, 363)), 0, 1).astype(np.float16)
                    for key in ["R", "G", "B", "light.B", "light.G", "light.R"]}
        channels["Z"] = rng.random((173, 363), dtype="f")
        channels["A"] = np.ones((173, 363), dtype=np.float16)
        path = work / f"odd{index}.exr"
        ref.File(dict(compression=codec), channels).write(str(path))
        snap(path, panel, "previewer=image.exr", "Showing = Beauty", "light = ", "Z = Z")
        with Image.open(thumb(path)) as image:
            actual = np.asarray(image.convert("RGB")).astype("i")
        f = ref.File(str(path), separate_channels=True)
        ch = f.channels()
        h, w = actual.shape[:2]
        y, x = np.mgrid[:h, :w]
        rgb = np.stack([ch[k].pixels[y * 173 // h, x * 363 // w].astype("f") for k in "RGB"], axis=-1)
        srgb = np.where(rgb <= .0031308, 12.92 * rgb, 1.055 * rgb ** (1 / 2.4) - .055)
        assert np.abs(255 * srgb - actual).max() <= .501, codec

    path = work / "parts.exr"
    a = np.ones((180, 360), dtype="f")
    ref.File([ref.Part(dict(compression=ref.PIZ_COMPRESSION), {"R": a, "G": 0*a, "B": 0*a}, "First"),
              ref.Part(dict(compression=ref.ZIP_COMPRESSION), {"R": 0*a, "G": a, "B": 0*a}, "Other")]).write(str(path))
    snap(path, "menu:Other / Beauty;click:79,26;wait:650;" + panel, "Showing = Other / Beauty")


def check(exe, work, samples, reference):
    env = dict(os.environ, TMP=str(work), TEMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    transfer = work / "drop"
    transfer.mkdir()
    env["PLUTO_TEST_DRAG_DIR"] = str(transfer)
    panel = "action:info.toggle;wait:250;info"
    count = 0

    def run(*args):
        subprocess.run([exe, *args], env=env, cwd=work, check=True, timeout=50)

    def snap(path, script, *expected, reject=None):
        nonlocal count
        count += 1
        image, log = work / f"s{count}.png", work / f"s{count}.txt"
        run("--snap", path, image, "--wait", "700", "--timeout", "30000", "--script", script, "--out", log)
        text = log.read_text("utf-8-sig", errors="replace")
        for item in expected:
            if item not in text:
                raise AssertionError(f"{path.name} lacks {item}\n{text[-1800:]}")
        if reject and reject in text:
            raise AssertionError(f"{path.name} unexpectedly matched {reject}")
        print("PASS", count, path.name, *expected, flush=True)
        return image

    def thumb(path):
        nonlocal count
        count += 1
        image = work / f"t{count}.png"
        run("--thumb", path, image, "--px", "256")
        with Image.open(image) as result:
            assert max(result.size) <= 256 and min(result.size) > 0
            result.verify()
        print("PASS", count, path.name, "thumbnail", flush=True)
        return image

    def file(name, payload):
        path = work / name
        path.write_bytes(payload)
        return path

    layered = file("passes.exr", exr())
    assert centre(thumb(layered)) == (255, 0, 0)
    glow = snap(layered, "menu:Glow;click:65,25;wait:700;" + panel,
                "previewer=image.exr", "Showing = Glow")
    assert centre(glow) == (0, 255, 0)
    # The added Bounce pass changes the sorted ordinals on the second frame.
    # A wrong ordinal shows blue, a flattened frame red, and only the chosen pass green.
    start = file("layered_0001.exr", layered.read_bytes())
    file("layered_0002.exr", exr(extra=True))
    file("layered_0003.exr", layered.read_bytes())
    play = "menu:Glow;click:65,25;wait:600;action:sequence_play;wait:1500;"
    snap(start, play + "snap:seq-glow.png;" + panel, "previewer=media.sequence", "EXR layer = Glow")
    assert centre(work / "seq-glow.png") == (0, 255, 0)
    snap(start, play + "menu:Beauty;click:65,25;wait:850;snap:seq-beauty.png;" + panel,
         "previewer=media.sequence", "EXR layer = Beauty")
    assert centre(work / "seq-beauty.png") == (255, 0, 0)
    # Rapid switches, including multiple changes before old callbacks drain.
    soak = os.environ.get("PLUTO_TEST_SEQUENCE_SOAK") == "1"
    switches = "menu:Beauty;click:65,25;menu:Glow;click:65,25;" * (50 if soak else 10)
    for cycle in range(5 if soak else 1):
        shot = f"seq-last-{cycle}.png"
        snap(start, play + switches + f"wait:650;snap:{shot};" + panel,
             "previewer=media.sequence", "EXR layer = Glow")
        assert centre(work / shot) == (0, 255, 0)
    pick = "menu:CryptoTree;rclick:50%,50%;wait:600;click:50%,50%;wait:650;"
    snap(layered, pick + "snap:matte.png;" + panel, "Showing = Canopy", "4 ranks")
    assert centre(work / "matte.png") == (128, 128, 128)
    snap(layered, pick + "menu:Show all IDs;rclick:50%,50%;wait:500;" + panel, "Showing = CryptoTree")
    snap(layered, "menu:Glow;rclick:50%,50%;wait:400;menu:Glow.G;rclick:50%,50%;wait:500;" + panel,
         "Showing = Glow.G")
    png = raster()
    for ext, art in [("hip", None), ("hiplc", png), ("hipnc", png)]:
        path = file("scene." + ext, scene(art))
        snap(path, panel, "previewer=project.houdini", "Directory = 2 nodes", "Frame rate = 30", "Frame range = 1 150")
        colour = centre(thumb(path))
        if art:
            assert colour == (42, 115, 224)
    modern = file("scene.pur", board(work, png))
    old = file("legacy.pur", qstring("1.10") + bytes(256) + png)
    for path in (old, modern):
        assert centre(thumb(path)) == (42, 115, 224)
    snap(old, panel, "previewer=project.pureref", "Decoded on page = 1")
    browse = "click:64,26;wait:600;"
    snap(modern, browse + "click:-45,26;wait:600;" + panel,
         "Images = 13", "First shown = 13", "Decoded on page = 1")
    snap(modern, browse + "click:100,100;wait:400;click:-45,26;wait:500;" + panel,
         "First shown = 2", "Decoded on page = 1")
    for suffix, handler, body in ((".pur", "project.pureref", modern.read_bytes()[:80]),
                                  (".hip", "project.houdini", scene()[:90]),
                                  (".exr", "image.exr", layered.read_bytes()[:2000])):
        snap(file("broken" + suffix, body), "wait:250", "saved=1", reject="previewer=" + handler)

    folder = work / "Folder"
    folder.mkdir()
    (folder / "A.txt").write_text("Notebook", encoding="utf-8")
    (folder / "B.png").write_bytes(png)
    with zipfile.ZipFile(folder / "C.zip", "w") as archive:
        archive.writestr("small.txt", b"test")
    (folder / "D.hip").write_bytes(scene())
    (folder / "E.bin").write_bytes(bytes(100))
    snap(folder, "click:100,180;wait:550;" + panel, "Selected item = A.txt", "Pane = Text excerpt")
    # Pluto routes ordinary pictures through the shared thumbnail path. The pane
    # now says Preview. Check the rendered fixture too, before Info narrows it.
    snap(folder, "click:100,180;key:down;wait:500;snap:side.png;" + panel, "Selected item = B.png", "Pane = Preview")
    with Image.open(work / "side.png") as side:
        picture = side.convert("RGB")
        pane = picture.crop((picture.width // 2, 0, picture.width, picture.height))
        colours = pane.getcolors(pane.width * pane.height)
        assert any(n > 1000 and c == (42, 115, 224) for n, c in colours), "missing blue picture in the folder pane"
    snap(folder, "click:100,244;wait:600;" + panel, "Selected item = C.zip", "1 entry")
    snap(folder, "click:100,180;click:100,212;click:100,276;wait:800;" + panel, "Selected item = D.hip", "Pane = Preview")
    snap(folder, "click:100,308;wait:600;" + panel, "Selected item = E.bin", "Pane = File details")
    snap(folder, "dblclick:100,180;wait:650", "previewer=docs.text")
    # The simulated target receives original file paths for a directory drag.
    # Only virtual files (such as ZIP entries) get materialized in the drop folder.
    snap(folder, "drag:100,180,230,180;wait:850;" + panel, "previewer=files.folder", "hdrop 1 path(s)")
    snap(folder, "click:100,180;wait:300;sdrag:100,212,230,212;wait:850;" + panel,
         "previewer=files.folder", "hdrop 2 path(s)")
    assert (folder / "A.txt").read_bytes() == b"Notebook"

    if reference:
        reference_checks(work, snap, thumb, panel)
    if samples:
        handlers = {".exr": "image.exr", ".pur": "project.pureref",
                    **{ext: "project.houdini" for ext in (".hip", ".hiplc", ".hipnc")}}
        files = [p for p in samples.rglob("*") if p.is_file() and p.suffix.lower() in handlers]
        if not files:
            raise ValueError("No samples found")
        for path in files:
            before = digest(path)
            snap(path, "wait:250", "previewer=" + handlers[path.suffix.lower()])
            thumb(path)
            assert digest(path) == before
    print(f"PASS {count} preview and thumbnail checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pluto", type=Path, required=True)
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--reference", action="store_true", help="compare six codecs with OpenEXR 3.5 and NumPy")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pluto-vfx-") as temp:
        check(args.pluto.resolve(), Path(temp), args.samples.resolve() if args.samples else None, args.reference)
