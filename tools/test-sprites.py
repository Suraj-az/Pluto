"""Aseprite sprites: every frame, its time, tags, stepping, and damaged files.

    python tools/test-sprites.py <Pluto.exe> <new work folder> [folder with *.aseprite and Aseprite's own exports next to them]

The sprites are written here from the published file description, and what each frame must look like is worked out here too. With the third
argument, frames are also compared with pictures that Aseprite exported: name.png or name_02.png for the second frame.
"""
import argparse, concurrent.futures, os, re, struct, subprocess, sys, zlib
from pathlib import Path
import numpy as np
from PIL import Image
import type_samples as ts

R, G, B, W, N = (255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 255, 255), (0, 0, 0, 0)
fill = lambda w, h, c: (w, h, bytes(c) * (w * h))


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("real", nargs="?", type=Path)
    o = ap.parse_args(); exe = o.exe.resolve(strict=True); d = o.work.resolve(); d.mkdir(parents=True); sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    def check(ok, what, more=""):
        nonlocal failed
        failed += not ok; print("PASS" if ok else "FAIL", what, "" if ok else more)
    def frame(p, i, px):
        t = d / f"{p.stem}-{i}.png"; subprocess.run([str(exe), "--thumb", str(p), str(t), "--px", str(px)], env={**os.environ, "PLUTO_TEST_FRAME": str(i)}, timeout=60, capture_output=True)
        return np.asarray(Image.open(t).convert("RGBA"), int) if t.exists() else None
    def view(p, script):
        r = subprocess.run([str(exe), "--snap", str(p), str(d / (p.stem + ".view.png")), "--out", str(d / (p.name + ".txt")), "--log", "--script", script], env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1"}, timeout=60, capture_output=True)
        return r.stdout.decode("utf-8", "replace") + ((d / (p.name + ".txt")).read_text("utf-8-sig") if (d / (p.name + ".txt")).exists() else "")

    # a trimmed picture that moves, a linked frame, a hidden layer, one frame with another order
    layers = (("Below", 1, 0, 255, 0), ("Group", 1, 0, 255, 0), ("Above", 1, 0, 128, 1), ("Hidden", 0, 0, 255, 0))
    fr = [(50, [(0, 0, 0, 255, 0, fill(4, 4, R)), (2, 1, 1, 255, 0, fill(2, 2, B)), (3, 0, 0, 255, 0, fill(8, 8, W))]), (120, [(0, 0, 0, 255, 0, 0), (2, 3, 3, 255, 0, fill(2, 2, B))]),
          (200, [(0, 0, 0, 255, 0, 1), (2, 1, 1, 255, -5, fill(2, 2, B))]), (30, [(0, -2, -2, 255, 0, fill(4, 4, G))])]
    p = d / "moves.aseprite"; p.write_bytes(ts.ase((8, 6), fr, layers, tags=(("walk", 1, 2, 0), ("back", 0, 2, 1), ("swing", 0, 3, 2))))
    want = [np.zeros((6, 8, 4), int) for _ in range(4)]
    want[0][:4, :4] = R; want[0][1:3, 1:3] = (127, 0, 128, 255)
    want[1][:4, :4] = R; want[1][3:5, 3:5] = (0, 0, 255, 128); want[1][3, 3] = (127, 0, 128, 255)
    want[2][:4, :4] = R
    want[3][:2, :2] = G
    for i in range(4):
        got = frame(p, i, 8); check(got is not None and got.shape == want[i].shape and abs(got - want[i]).max() <= 1, f"frame {i + 1} of a moving sprite", str(None if got is None else got[:5, :5].tolist()))
    t = view(p, "wait:100;action:info.toggle;wait:200;info;key:K;wait:60")
    for w in ("8 × 6 · Aseprite", "4 frames", "Frames = 4", "Length = 0.40 s", "30 to 200 ms", "walk = Frames 2 to 3, 0.32 s", "back = Frames 1 to 3, backwards", "swing = Frames 1 to 4, there and back", "Hidden = Pixels · hidden", "Above = Pixels · 50%"):
        check(w in t, "the panel says " + w, t[-900:])
    ms = lambda p: re.findall(r"key \d+ -> status \"[^\"]*paused · (\d+) ms frame", (d / (p.name + ".txt")).read_text("utf-8-sig"))
    t = view(p, "wait:50;menu:back;rclick:100,100;key:PERIOD;key:PERIOD;key:PERIOD;key:PERIOD"); m = ms(p)
    check(m in (["120", "50", "200", "120"], ["50", "200", "120", "50"], ["200", "120", "50", "200"]), "a backwards tag steps backwards", str(m) + t[-900:])
    t = view(p, "wait:50;menu:walk;rclick:100,100;key:COMMA;key:COMMA;key:COMMA"); m = ms(p)
    check(len(m) == 3 and set(m) == {"120", "200"} and m[0] == m[2], "a tag stays within its frames", str(m) + t[-900:])
    # palettes, a background, oblong pixels
    pal = [(9, 9, 9, 255), (200, 0, 0, 255), (0, 0, 200, 255)]
    p = d / "indexed.aseprite"; p.write_bytes(ts.ase((4, 2), [(100, [(0, 0, 0, 255, 0, (4, 2, bytes([0, 1, 2, 0] * 2)))])], depth=8, colours=pal, ratio=(1, 2)))
    got = frame(p, 0, 4); check(got is not None and got.shape == (4, 4, 4) and tuple(got[3, 1]) == (200, 0, 0, 255) and got[0, 0, 3] == 0, "indexed colours, see-through index, tall pixels", str(got))
    p = d / "back.aseprite"; p.write_bytes(ts.ase((4, 2), [(100, [(0, 0, 0, 255, 0, (4, 2, bytes([0, 1, 2, 0] * 2)))])], (("Background", 9, 0, 255, 0),), depth=8, colours=pal))
    got = frame(p, 0, 4); check(got is not None and tuple(got[0, 0]) == (9, 9, 9, 255), "a background has no see-through index", str(got))
    p = d / "grey.aseprite"; p.write_bytes(ts.ase((2, 1), [(100, [(0, 0, 0, 255, 0, (2, 1, bytes([80, 255, 200, 128])))])], depth=16))
    got = frame(p, 0, 2); check(got is not None and tuple(got[0, 0]) == (80, 80, 80, 255) and got[0, 1, 3] == 128, "grey with transparency", str(got))
    one = d / "one.aseprite.ase"; one.write_bytes(ts.ase((3, 3), [(100, [(0, 0, 0, 255, 0, fill(3, 3, G))])])); t = view(one, "wait:50;action:image.zoom_in;key:K")
    check("previewer=image.sprite" in t and "3 × 3" in t and "frames" not in t, "one frame, two suffixes", t[-300:])
    # tiles, and tile sets of a size that doesn't fit in the file
    ck = lambda t, b: struct.pack("<IH", 6 + len(b), t) + b
    def tiles(w, h, n, data):
        layer = ck(0x2004, struct.pack("<HHHHHHB3xH", 1, 2, 0, 0, 0, 0, 255, 1) + b"T" + struct.pack("<I", 0)); z = zlib.compress(data)
        tileset = ck(0x2023, struct.pack("<IIIHHh14xH", 0, 2, n, w, h, 1, 1) + b"S" + struct.pack("<I", len(z)) + z)
        cel = ck(0x2005, struct.pack("<HhhBHh5xHHHIIII10x", 0, 0, 0, 255, 3, 0, 1, 1, 32, 0x1FFFFFFF, 1 << 29, 1 << 30, 1 << 31) + zlib.compress(struct.pack("<I", 1)))
        body = layer + tileset + cel; head = struct.pack("<IHHHHHIH", 144 + len(body), 0xA5E0, 1, 32, 32, 32, 1, 100).ljust(128, b"\0")
        return head + struct.pack("<IHHH2xI", 16 + len(body), 0xF1FA, 3, 100, 3) + body
    p = d / "tiles.aseprite"; p.write_bytes(tiles(16, 16, 2, bytes(R) * 256 + bytes(G) * 256)); got = frame(p, 0, 32)
    check(got is not None and tuple(got[8, 8]) == G and got[8, 20, 3] == 0, "a tile", str(None if got is None else got[8, 8]))
    for name, w, h, n in (("wide tiles", 65320, 65535, 1077308909), ("many tiles", 16, 16, 0xFFFFFFFF)):
        p = d / (name + ".aseprite"); p.write_bytes(tiles(w, h, n, bytes(R) * 1024)); got = frame(p, 0, 32); t = view(p, "wait:100")
        check("previewer=image.sprite" in t and got is not None and not got[..., 3].any(), name + " are left out", t[-300:])
    # not sprites, or broken ones
    pal = b"ASEF\0\1\0\0\0\0\0\1" + b"\0\1" + struct.pack(">I", 2 + 4 + 4 + 12 + 2) + struct.pack(">H", 2) + "R".encode("utf-16-be") + b"\0\0" + b"RGB " + struct.pack(">3f", 1, 0, 0) + b"\0\0"
    good = ts.ase((8, 6), fr, layers); many = ts.ase((2, 2), [(1, [(0, 0, 0, 255, 0, fill(2, 2, R) if i == 0 else 0)]) for i in range(3000)])
    huge = bytearray(good); huge[8:12] = struct.pack("<HH", 65535, 65535)
    bomb = ts.ase((8, 8), [(100, [(0, 0, 0, 255, 0, (60000, 60000, bytes(1 << 20)))])]); loop = ts.ase((8, 6), [(100, [(0, 0, 0, 255, 0, 1)]), (100, [(0, 0, 0, 255, 0, 0)])])
    for name, data, viewer in (("palette.ase", pal, "docs.palette"), ("cut.aseprite", good[:200], "image.sprite"), ("head.aseprite", good[:100], "files.info"), ("huge.aseprite", bytes(huge), "files.info"),
                               ("bomb.aseprite", bomb, "image.sprite"), ("loop.aseprite", loop, "image.sprite"), ("many.aseprite", many, "image.sprite"), ("noise.aseprite", bytes(range(256)) * 20, "files.info")):
        p = d / name; p.write_bytes(data); t = view(p, "wait:100"); m = re.search(r"previewer=(\S+)", t); check(m and m[1] == viewer, f"{name} opens as {viewer}", t[-300:])
    check((d / "moves.aseprite").read_bytes() == ts.ase((8, 6), fr, layers, tags=(("walk", 1, 2, 0), ("back", 0, 2, 1), ("swing", 0, 3, 2))), "the file is as it was")
    code = subprocess.run([str(exe), "--isolation-test", str(d / "moves.aseprite")], timeout=60).returncode & 0xFFFFFFFF
    check(code in (0, 0xC0000142), "protected viewer", str(code))
    if o.real:
        def compare(ref):
            n = ref.stem; m = re.fullmatch(r"(.+)_(\d+)", n)
            src, i = (ref.with_suffix(".aseprite"), 0) if ref.with_suffix(".aseprite").exists() else (ref.with_name(m[1] + ".aseprite"), int(m[2]) - 1) if m else (None, 0)
            if not src or not src.exists(): return None
            a = np.asarray(Image.open(ref).convert("RGBA"), int); (d / "real").mkdir(exist_ok=True); t = d / "real" / (n + ".png")
            subprocess.run([str(exe), "--thumb", str(src), str(t), "--px", str(max(a.shape[:2]))], env={**os.environ, "PLUTO_TEST_FRAME": str(i)}, timeout=60, capture_output=True)
            b = np.asarray(Image.open(t).convert("RGBA"), int) if t.exists() else None
            if b is None or a.shape != b.shape: return n, "another size"   # a sheet of all frames, a tile set
            return n, float(np.abs(a[..., :3] * a[..., 3:] - b[..., :3] * b[..., 3:]).max() / 255)
        with concurrent.futures.ThreadPoolExecutor(6) as ex: got = [r for r in ex.map(compare, sorted(o.real.glob("*.png"))) if r]
        same = [r for r in got if r[1] != "another size"]; check(len(same) > 0 and all(r[1] <= 2.5 for r in same if r[0] != "tileset_1"), f"{len(same)} frames as Aseprite exported them", str(same))
    print("%d failed" % failed); return failed


if __name__ == "__main__":
    sys.exit(main())
