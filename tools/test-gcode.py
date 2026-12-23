"""G-code: extents, layers, units, arcs, drilling, Prusa's binary form, and what isn't followed.

    python tools/test-gcode.py <Pluto.exe> <new work folder> [folder with *.gcode and *.bgcode of real slicers]

The third argument compares real files with a second, much simpler reader in this script: the box around everything that is laid down and
the number of layers the slicer itself noted.
"""
import argparse, concurrent.futures, math, os, re, struct, subprocess, sys, zlib
from pathlib import Path


def simple(text):
    """Box around the extruded moves (after G0/G1 only), kinds of line that belong to no part left out; layers by comment."""
    lo, hi, p, e, rel, erel, kind, layers, off = [1e9] * 3, [-1e9] * 3, [0.0] * 3, 0.0, False, False, "", 0, [0.0] * 3
    num = re.compile(r"([A-Z])\s*(-?\d*\.?\d+)")
    for ln in text.split("\n"):
        code, _, com = ln.partition(";"); com = com.strip()
        if com.startswith("TYPE:"): kind = com[5:]
        if com == "LAYER_CHANGE" or re.match(r"LAYER:-?\d", com): layers += 1
        w = num.findall(code.upper())
        if not w: continue
        g = w[0][0] + w[0][1]; d = {k: float(v) for k, v in w[1:]}
        if g in ("G90", "G91"): rel = g == "G91"
        elif g in ("M82", "M83"): erel = g == "M83"
        elif g == "G92":
            for i, k in enumerate("XYZ"):
                if k in d: off[i] = p[i] - d[k]
            if "E" in d or len(w) == 1: e = d.get("E", 0.0)
        elif g == "G28": p = [0.0] * 3; off = [0.0] * 3
        elif g in ("G0", "G1", "G00", "G01"):
            n = [(p[i] + d[k] if rel else d[k] + off[i]) if k in d else p[i] for i, k in enumerate("XYZ")]
            de = 0
            if "E" in d:
                de = d["E"] if rel or erel else d["E"] - e; e = e + d["E"] if rel or erel else d["E"]
            if de > 1e-9 and n[:2] != p[:2] and kind != "Custom" and "kirt" not in kind and kind != "SKIRT":
                for q in (p, n):
                    for i in range(3): lo[i] = min(lo[i], q[i]); hi[i] = max(hi[i], q[i])
            p = n
    return lo, hi, layers


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("real", nargs="?", type=Path)
    o = ap.parse_args(); exe = o.exe.resolve(strict=True); d = o.work.resolve(); d.mkdir(parents=True); sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    def check(ok, what, more=""):
        nonlocal failed
        failed += not ok; print("PASS" if ok else "FAIL", what, "" if ok else more)
    def view(p, script="wait:100;action:info.toggle;wait:150;info", tag=""):
        t = d / (p.name + tag + ".txt")
        r = subprocess.run([str(exe), "--snap", str(p), str(d / (p.name + tag + ".png")), "--out", str(t), "--log", "--script", script], env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1"}, timeout=90, capture_output=True)
        return (t.read_text("utf-8-sig") if t.exists() else "") + r.stdout.decode("utf-8", "replace")
    def rows(t): return {k: v.strip() for k, v in re.findall(r"^  info   (.*?) = (.*)$", t, re.M)}
    def near(got, want, tol=0.02):
        n = [float(x) for x in re.findall(r"-?\d+(?:\.\d+)?(?:e-?\d+)?", (got or "").replace(",", ""))]
        return len(n) >= len(want) and all(abs(a - b) <= tol + abs(b) * 1e-3 for a, b in zip(n, want))
    def box(r, x, y, wide=.8):   # the lines, and the same half width of material on both sides
        a = [float(v) for k in "XY" for v in re.findall(r"-?\d+(?:\.\d+)?", r.get(k, ""))]
        if len(a) != 4: return False
        e = [x[0] - a[0], a[1] - x[1], y[0] - a[2], a[3] - y[1]]
        return all(-.06 <= v <= wide for v in e)
    def file(name, text): p = d / name; p.write_bytes(text if isinstance(text, bytes) else text.encode()); return p

    # ---- a print: two layers with a hop between them, relative filament, no comments
    square = lambda z, x=0: f"G1 Z{z} F600\nG0 X{10 + x} Y10\nG1 X{30 + x} Y10 E1\nG1 X{30 + x} Y25 E.75\nG1 X{10 + x} Y25 E1\nG1 X{10 + x} Y10 E.75\n"
    r = rows(view(file("plain.gcode", "G21\nG90\nM83\nG28\nM201 X9000 Y9000 Z500\n" + square(.2) + "G1 E-1\nG1 Z5\nG0 X20\nG1 Z.2\nG1 E1\nG1 X21 E.05\n" + square(.4) + square(.6))))
    check(box(r, (10, 30), (10, 25)) and near(r.get("Z"), (0, .6)) and r.get("Layers") == "3", "a plain print: box and three layers", str(r))
    r = rows(view(file("inch.gcode", "G20\nG91\nM82\nG1 X1 Y1 Z.01 E0.1\nG1 X2 E0.1\nG1 Y1.5 E0.1\nG90\nG92 X0 Y0 E0\nG1 X-1 E.1\n")))
    check(box(r, (0, 3), (0, 2.5), .06) and "inches" in r.get("Size (X × Y × Z)", ""), "inches, relative moves and a new origin", str(r))
    r = rows(view(file("cura.gcode", ";FLAVOR:Marlin\n;TIME:3725\n;Filament used: 1.5m\n;Layer height: 0.2\nG28\nM82\nG92 E0\nG1 X0 Y5 Z0.2 F3000\nG1 X0 Y100 E10\n;LAYER_COUNT:2\n;LAYER:0\n;TYPE:SKIRT\nG0 X5 Y5\nG1 X50 E12\n;TYPE:WALL-OUTER\nG0 X10 Y10\nG1 X30 E13\nG1 Y20 E14\n;LAYER:1\nG0 Z0.4 X10 Y10\nG1 X30 E15\n;TYPE:FILL\nG1 Y20 E16\n")))
    check(r.get("Printing time") == "1h 2m" and r.get("Filament") == "1.5m" and r.get("Layer height") == "0.2 mm" and r.get("Layers") == "2" and box(r, (10, 30), (10, 20)) and "Outer wall" in r and "Infill" in r, "Cura's comments; the first line and the skirt don't count for the size", str(r))
    r = rows(view(file("bambu.gcode", "; HEADER_BLOCK_START\n; BambuStudio 01.10.01.50\n; model printing time: 10m 2s; total estimated time: 16m 36s\n; HEADER_BLOCK_END\nG90\nM83\n; CHANGE_LAYER\n; Z_HEIGHT: 0.2\n; LAYER_HEIGHT: 0.2\n; FEATURE: Outer wall\n; LINE_WIDTH: 0.42\nG1 X10 Y10 Z.2\nG1 X30 E1\nG2 X30 Y30 I0 J10 E2\n; CHANGE_LAYER\n; FEATURE: Sparse infill\nG1 Z.4\nG3 X10 Y30 R10 E1\n")))
    check(r.get("Printing time") == "16m 36s" and "BambuStudio" in r.get("Made by", "") and r.get("Layers") == "2" and box(r, (10, 30), (10, 40)), "Bambu's comments, arcs by centre and by radius", str(r))
    # ---- milling
    r = rows(view(file("mill.nc", "%\nO1000 (A PART)\nN10 G21 G17 G90 G54\nN20 M3 S8000\nN30 G0 X0 Y0 Z5\nN40 G1 Z-2 F100\nN50 G2 X0 Y0 I10 J0 (circle)\nN60 G0 Z5\nN70 G18\nN80 G0 X40 Y0 Z0\nN90 G3 X60 Z0 I10 K0\nN100 M30\nN110 G1 X999\n")))
    check(near(r.get("X"), (0, 60), .05) and near(r.get("Y"), (-10, 10), .05) and near(r.get("Z"), (-2, 10)) and "999" not in str(r) and "Cutting" in r, "circles in two planes, and the end of the program", str(r))
    r = rows(view(file("drill.ngc", "G21 G90 G0 X0 Y0 Z10\nG99 G81 X10 Y10 Z-5 R2 F50\nX20\nX30 Y20\nG80\nG0 Z10\nM2\n")))
    check(near(r.get("X"), (10, 30)) and near(r.get("Y"), (10, 20)) and near(r.get("Z"), (-5, 2)) and r.get("Cutting", "").startswith("3"), "three drilled holes", str(r))
    t = view(file("partly.tap", "G20 G90\nG41 D1\nG0 X0 Y0 Z0\nG5 X1 Y1 I0 J1 P0 Q1\nG1 X2 F10\nG1 A90\n#1=5\nG55\nG1 Y2\nG1 X0\nG1 Y0\nG1 X1\nG1 Y1\nG1 X2\nG1 Y2\nG1 X0\n")); r = rows(t)
    check(all(any(w in k for k in r) for w in ("Cutter radius", "Curves (G5)", "Turning axes", "Variables", "work offsets")) and "Not all of it is followed" in t, "what isn't followed is named", str(r))
    for name, data in (("loops.ngc", "o100 sub\nG0 X#1 Y[#2+1]\no100 endsub\no100 call [1] [2]\nG0 X0\n"), ("nothing.gcode", "M104 S200\nM117 G1 X10 Y20\nG28\n"), ("data.nc", b"CDF\x01" + bytes(400)), ("notes.nc", "Just a few words about the machine.\nExtra words, and G1 of course.\n"), ("empty.gcode", b"")):
        t = view(file(name, data), "wait:50"); check("previewer=model" not in t, f"{name} is no tool path", t[-300:])
    # ---- going through it
    p = d / "plain.gcode"; key = lambda k: f"key:{k};wait:60"
    t = view(p, ";".join(["wait:100", key("COMMA"), key("COMMA"), key("X"), key("W"), key("PERIOD")]), ".keys"); say = re.findall(r'key \d+ -> status "([^"]*)"', t)[:5]
    check(len(say) == 5 and "Layer 2 of 3 · 0.40 mm" in say[0] and "Layer 1 of 3 · 0.20 mm" in say[1] and "Only this layer" in say[2] and "Travel moves on" in say[3] and "Layer 2 of 3" in say[4], "layer by layer, one on its own, travel", str(say) + t[-300:])
    t = view(p, "wait:100;menu:Show as text;rclick:200,120;wait:500", ".text"); check("Show as text" in t, "the text is one click away", t[-400:])
    # ---- binary: the same program in blocks
    def block(kind, data, pack=0, head=b"\0\0"):
        z = zlib.compress(data) if pack else data; b = struct.pack("<HHI", kind, pack, len(data)) + (struct.pack("<I", len(z)) if pack else b"") + head + z
        return b + struct.pack("<I", zlib.crc32(b))
    prog = (d / "plain.gcode").read_bytes(); half = prog.index(b"G1 Z0.4")
    data = b"GCDE" + struct.pack("<IH", 1, 1) + block(0, b"Producer=TestSlicer 1.0\n") + block(4, b"estimated printing time (normal mode)=5m 3s\n", 1) + block(5, b"\x89PNG", 0, struct.pack("<HHH", 0, 16, 16)) + block(1, prog[:half], 1) + block(1, prog[half:])
    r = rows(view(file("pack.bgcode", data)))
    check(box(r, (10, 30), (10, 25)) and r.get("Layers") == "3" and r.get("Printing time") == "5m 3s" and "TestSlicer" in r.get("Made by", ""), "binary G-code", str(r))
    for n in (60, len(data) // 2):
        t = view(file(f"cut{n}.bgcode", data[:n]), "wait:50"); check("previewer=" in t, "a cut binary file still opens as something", t[-300:])
    t = view(file("bad.bgcode", data[:10] + bytes(b ^ 0x5A for b in data[10:])), "wait:50"); check("previewer=" in t and "previewer=model" not in t, "a damaged binary file is no tool path", t[-300:])
    pic = d / "thumb.png"; subprocess.run([str(exe), "--thumb", str(p), str(pic), "--px", "256"], timeout=60, capture_output=True); check(pic.exists() and pic.stat().st_size > 2000, "thumbnail")
    check(p.read_bytes() == prog, "the file is as it was")
    code = subprocess.run([str(exe), "--isolation-test", str(p)], timeout=60).returncode & 0xFFFFFFFF; check(code in (0, 0xC0000142), "protected viewer", str(code))
    if o.real:
        def real(p):
            text = p.read_text("utf-8", "replace"); lo, hi, layers = simple(text)
            if hi[0] < lo[0]: return p.name, None, ""
            r = rows(view(p, tag=".real")); ok = box(r, (lo[0], hi[0]), (lo[1], hi[1])) and (not layers or r.get("Layers") == str(layers))
            return p.name, ok, f"{lo} {hi} {layers} / {r.get('X')} | {r.get('Y')} | {r.get('Layers')}"
        with concurrent.futures.ThreadPoolExecutor(5) as ex: got = list(ex.map(real, sorted(o.real.glob("*.gcode"))))
        for n, ok, more in got:
            if ok is not None: check(ok, "real print " + n, more)
        for b in sorted(o.real.glob("*.bgcode")):
            t = b.with_name(b.stem + "_ref.gcode")
            if not t.exists(): continue
            x, y = rows(view(b, tag=".real")), rows(view(t, tag=".real")); keys = ("X", "Y", "Z", "Layers", "Printing time", "Filament", "Travel", "Perimeter", "External perimeter")
            check(all(x.get(k) == y.get(k) for k in keys), "binary and text say the same: " + b.name, str([(k, x.get(k), y.get(k)) for k in keys]))
    print("%d failed" % failed); return failed


if __name__ == "__main__":
    sys.exit(main())
