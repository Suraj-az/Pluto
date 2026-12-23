"""Colour palettes (.aco, .ase) and LUTs (.cube): what is read, what is refused, and that a LUT gives the right colours.

    python tools/test-palettes.py <Pluto.exe> <new work folder>
"""
import argparse, os, re, struct, subprocess, sys
from pathlib import Path
from PIL import Image

sys.stdout.reconfigure(encoding="utf8")
W = lambda s: s.encode("utf-16-be")


def aco(colors, named=True, tail=b""):      # (space, four numbers, name)
    one = struct.pack(">HH", 1, len(colors)) + b"".join(struct.pack(">H4H", s, *(x & 65535 for x in v)) for s, v, _ in colors)
    two = struct.pack(">HH", 2, len(colors)) + b"".join(struct.pack(">H4HI", s, *(x & 65535 for x in v), len(n) + 1) + W(n) + b"\0\0" for s, v, n in colors)
    return one + (two if named else b"") + tail


def ase(blocks, count=None):
    o = b""
    for b in blocks:
        if isinstance(b, str): d = struct.pack(">H", len(b) + 1) + W(b) + b"\0\0"; o += struct.pack(">HI", 0xC001, len(d)) + d
        elif b is None: o += struct.pack(">HI", 0xC002, 0)
        else:
            name, model, v = b
            d = struct.pack(">H", len(name) + 1) + W(name) + b"\0\0" + model + b"".join(struct.pack(">f", x) for x in v) + b"\0\2"
            o += struct.pack(">HI", 1, len(d)) + d
    return b"ASEF" + struct.pack(">HHI", 1, 0, len(blocks) if count is None else count) + o


def cube(n, f, head="", lo=(0, 0, 0), hi=(1, 1, 1)):
    at = lambda i, k: lo[k] + (hi[k] - lo[k]) * i / (n - 1)
    return (head + f"LUT_3D_SIZE {n}\n" + "".join("%.6f %.6f %.6f\n" % f(at(r, 0), at(g, 1), at(b, 2)) for b in range(n) for g in range(n) for r in range(n))).encode()


def main():
    a = argparse.ArgumentParser(); a.add_argument("exe"); a.add_argument("out"); a = a.parse_args()
    exe, out = Path(a.exe).resolve(), Path(a.out).resolve(); out.mkdir(parents=True)
    fails = 0

    def show(name, data, script=""):
        f = out / name; f.write_bytes(data)
        r = subprocess.run([str(exe), "--snap", str(f), str(f) + ".png"] + (["--script", script] if script else []), capture_output=True, timeout=60, env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1"})
        t = r.stdout.decode("utf8", "replace")
        m = re.search(r"previewer=(\S+)", t)
        return (m[1] if m else "none") if r.returncode == 0 else f"rc {r.returncode}", t

    def check(what, ok, more=""):
        nonlocal fails; fails += not ok
        print("PASS" if ok else "FAIL", what, "" if ok else more)

    def colours(t): return re.findall(r"palette (?:colour|group) = (.*?)\r?$", t, re.M)

    v, t = show("spaces.aco", aco([(0, (65535, 0, 0, 0), "Red"), (0, (0x8080, 0x4040, 0xC0C0, 0), "Más 色"), (1, (21845, 65535, 65535, 0), "Green"), (2, (0, 65535, 65535, 65535), "Cyan"),
                                   (7, (10000, 0, 0, 0), "White"), (7, (5000, 0, 0, 0), "Middle"), (8, (5000, 0, 0, 0), "Half"), (3, (1, 2, 3, 4), "PANTONE 185 C")]))
    want = ["Red | #FF0000 | ", "Más 色 | #8040C0 | ", "Green | #00FF00 | HSB  120°  100%  100%", "Cyan | #00FFFF | CMYK  100  0  0  0", "White | #FFFFFF | Lab  100  0  0",
            "Middle | #777777 | Lab  50  0  0", "Half | #808080 | Gray  50%", "PANTONE 185 C |  | Pantone"]
    check("swatches in every space", v == "docs.palette" and colours(t) == want, str(colours(t)))
    v, t = show("old.aco", aco([(0, (0, 0, 65535, 0), "x")] * 3, named=False))
    check("swatches without names", v == "docs.palette" and colours(t) == [" | #0000FF | "] * 3, str(colours(t)))
    v, t = show("cut.aco", aco([(0, (0, 0, 65535, 0), "Blue")] * 30)[:500], "wait:50;expect:the file is damaged")
    check("a cut file shows what is left and says so", v == "docs.palette" and "PASS" in t and len(colours(t)) == 30, t[-300:])
    check("no colours", show("none.aco", aco([]))[0] == "files.info")
    check("something else", show("zero.aco", bytes(range(255, -1, -1)) * 4)[0] != "docs.palette")

    v, t = show("groups.ase", ase([("Loose", b"RGB ", (1, .5, 0)), "Warm", ("A", b"RGB ", (1, 0, 0)), ("B", b"CMYK", (0, 1, 1, .5)), None, "Cold", ("C", b"LAB ", (1, 0, 0)), None, ("D", b"Gray", (.5,)), ("E", b"XYZ ", (1, 1, 1))]))
    want = ["Loose | #FF8000 | ", "Warm", "A | #FF0000 | ", "B | #800000 | CMYK  0  100  100  50", "Cold", "C | #FFFFFF | Lab  100  0  0", "D | #808080 | Gray  50%", "E |  | Unknown colour space"]
    check("groups, names and spaces", v == "docs.palette" and colours(t) == want, str(colours(t)))
    im = Image.open(str(out / "groups.ase.png")).convert("RGB"); seen = {c for n, c in im.getcolors(1 << 24) if n > 1000}
    check("the colours on screen", {(255, 128, 0), (255, 0, 0), (128, 0, 0)} <= seen, str(seen))
    v, t = show("keys.ase", ase([(f"Colour {i}", b"RGB ", (i / 40, 0, 1)) for i in range(40)]), "wait:100;click:80,60;wait:50;expect:Colour 0;key:right;wait:50;expect:Colour 1;key:down;wait:50;expect:Colour ;key:esc;wait:50;expect:40 colours")
    check("a click and the arrow keys", t.count("PASS") == 4 and "FAIL" not in t, t[-500:])
    check("an endless count", colours(show("many.ase", ase([("One", b"RGB ", (0, 0, 0))], 0xFFFFFFFF))[1]) == ["One | #000000 | "])
    v, t = show("nan.ase", ase([("Bad", b"RGB ", (float("nan"), 0, 0)), ("Good", b"RGB ", (0, 1, 0))])); check("a colour that is no number is left out", colours(t) == ["Good | #00FF00 | "], str(colours(t)))
    check("an Aseprite picture is no palette", show("sprite.ase", struct.pack("<IHHHHH", 5000, 0xA5E0, 1, 16, 16, 32) + bytes(4990))[0] == "files.info")
    show("3dsmax.ase", b"*3DSMAX_ASCIIEXPORT 200\r\n*COMMENT \"test\"\r\n"); check("a 3ds Max export is no palette", show("3dsmax.ase", b"*3DSMAX_ASCIIEXPORT 200\r\n")[0] == "docs.sniff")

    def tries(t): return [([float(x) for x in l.split(">")[0].split()], [float(x) for x in l.split(">")[1].split()]) for l in re.findall(r"lut try = (.*)", t)]

    def lut(what, data, f, *words):
        v, t = show(what.replace(" ", "-") + ".cube", data)
        got = tries(t); worst = max((abs(x - y) for i, o in got for x, y in zip(o, f(*i))), default=9)
        check("LUT: " + what, v == "docs.lut" and len(got) == 12 and worst < 2e-3 and all(w in t for w in words), f"{v} {worst} {t[-600:]}")

    same = lambda r, g, b: (r, g, b)
    lut("identity", cube(17, same, 'TITLE "Nothing at all"\n'), same, "Changes nothing", "Title = Nothing at all", "17 × 17 × 17")
    lut("channel swap", cube(2, lambda r, g, b: (b, r, g)), lambda r, g, b: (b, r, g), "0 to 1")
    im = Image.open(str(out / "channel-swap.cube.png")).convert("RGB"); w, h = im.size
    left, right = im.getpixel((w // 12, int(h * .93))), im.getpixel((w - 20, int(h * .5)))
    check("LUT: grey stays grey", max(left) - min(left) < 3, str(left))
    lut("domain", cube(5, lambda r, g, b: (r * .5, g * .5, b * .5), "DOMAIN_MIN -1 -1 -1\nDOMAIN_MAX 3 3 3\n", (-1,) * 3, (3,) * 3), lambda r, g, b: (r / 2, g / 2, b / 2), "Takes = -1 to 3", "Gives = -0.5 to 1.5")
    lut("small domain", cube(2, same, "DOMAIN_MAX 0.5 0.5 0.5\n", hi=(.5,) * 3), lambda *c: tuple(min(x, .5) for x in c))
    one = lambda f, n=11, head="": (head + f"LUT_1D_SIZE {n}\n" + "".join("%.6f %.6f %.6f\n" % f(i / (n - 1)) for i in range(n))).encode()
    lut("curves", b"\xef\xbb\xbf# made by hand\r\n" + one(lambda x: (1 - x, x, x * .5)).replace(b"\n", b"\r\n\r\n"), lambda r, g, b: (1 - r, g, b / 2), "1D LUT", "11 steps")
    both = one(lambda x: (x / 2,) * 3, 3)[len("LUT_1D_SIZE 3\n"):]; body = cube(3, lambda r, g, b: (g, r, b), hi=(.5,) * 3)[len("LUT_3D_SIZE 3\n"):]
    lut("curves and a cube", b"LUT_1D_SIZE 3\nLUT_1D_INPUT_RANGE 0.0 1.0\nLUT_3D_SIZE 3\nLUT_3D_INPUT_RANGE 0.0 0.5\n" + both + body, lambda r, g, b: (g / 2, r / 2, b / 2), "1D and 3D LUT")
    good = cube(3, same)
    for what, data in {"values missing": good[:-30], "values too many": good + b"0 0 0\n", "no size": good[14:], "size 1": b"LUT_3D_SIZE 1\n0 0 0\n", "size huge": b"LUT_3D_SIZE 100000\n" + b"0 0 0\n" * 50, "size 1e9": b"LUT_1D_SIZE 1e9\n0 0 0\n",
                       "unknown setting": b"LUT_IN_VIDEO_RANGE\n" + good, "two numbers": good.replace(b"0.500000 0.500000 0.500000", b"0.5 0.5"), "no numbers": good.replace(b"0.500000 0.500000 0.500000", b"nan 0 0"),
                       "empty range": b"DOMAIN_MIN 1 1 1\n" + good, "a molecule": b"water\ncube file\n 3 -6.0 -6.0 -6.0\n 80 0.16 0 0\n"}.items():
        check("LUT refused, shown as text: " + what, show(what.replace(" ", "-") + ".cube", data)[0] == "docs.sniff")
    print(f"{fails} failed"); sys.exit(1 if fails else 0)


main()
