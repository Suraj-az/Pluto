"""Vector animations (Lottie, dotLottie, Telegram stickers): frames, controls, text and back, and files that ask for too much.

    python tools/test-lottie.py <Pluto.exe> <new work folder>

The animations are written here, and what a frame must look like is worked out here too: positions between keys, holds, masks, mattes, trims,
repeaters, gradients, nested compositions, time remapping and pictures.
"""
import argparse, base64, concurrent.futures, ctypes, gzip, io, json, os, re, subprocess, sys, time, zipfile
from pathlib import Path
import numpy as np
from PIL import Image

RED, GREEN, BLUE, NONE = (255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (0, 0, 0, 0)
v = lambda x: {"a": 0, "k": x}
def keys(*k):   # (frame, value, hold)
    out = []
    for i, (t, x, *h) in enumerate(k):
        q = {"t": t, "s": x if isinstance(x, list) else [x]}
        if h and h[0]: q["h"] = 1
        elif i + 1 < len(k): q |= {"i": {"x": [1], "y": [1]}, "o": {"x": [0], "y": [0]}}
        out.append(q)
    return {"a": 1, "k": out}
def tr(p=(0, 0), s=(100, 100), r=0, o=100, a=(0, 0)): return {n: x if isinstance(x, dict) else v(list(x) if isinstance(x, tuple) else x) for n, x in (("p", p), ("s", s), ("r", r), ("o", o), ("a", a))}
rect = lambda x, y, w, h, r=0: {"ty": "rc", "p": v([x + w / 2, y + h / 2]), "s": v([w, h]), "r": v(r)}
fill = lambda c, o=100: {"ty": "fl", "c": v([x / 255 for x in c[:3]] + [1]), "o": v(o), "r": 1}
group = lambda *it, **k: {"ty": "gr", "it": [*it, {"ty": "tr", **tr(**k)}]}
def layer(ind, *shapes, ty=4, ip=0, op=100, **k):
    t = {n: k.pop(n) for n in ("p", "s", "r", "o", "a") if n in k}
    return {"ty": ty, "ind": ind, "ip": ip, "op": op, "st": 0, "sr": 1, "ks": tr(**t), **({"shapes": list(shapes)} if ty == 4 else {}), **k}
def doc(*layers, w=40, h=40, op=20, fr=20, **k): return {"v": "5.9.0", "fr": fr, "ip": 0, "op": op, "w": w, "h": h, "assets": k.pop("assets", []), "layers": list(layers), **k}
path = lambda pts, closed=True: v({"c": closed, "v": [list(p) for p in pts], "i": [[0, 0]] * len(pts), "o": [[0, 0]] * len(pts)})
mask = lambda pts, mode="a", inv=False, o=100: {"mode": mode, "inv": inv, "pt": path(pts), "o": v(o), "x": v(0)}
box = lambda x, y, w, h: [(x, y), (x + w, y), (x + w, y + h), (x, y + h)]


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
    o = ap.parse_args(); exe = o.exe.resolve(strict=True); d = o.work.resolve(); d.mkdir(parents=True); sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    def check(ok, what, more=""):
        nonlocal failed
        failed += not ok; print("PASS" if ok else "FAIL", what, "" if ok else more, flush=True)
    def frame(p, i, px=40):
        t = d / f"{p.name}-{i}.png"; subprocess.run([str(exe), "--thumb", str(p), str(t), "--px", str(px)], env={**os.environ, "PLUTO_TEST_FRAME": str(i)}, timeout=60, capture_output=True)
        return np.asarray(Image.open(t).convert("RGBA"), int) if t.exists() else None
    def view(p, script, name="", limit=60, exe=exe):
        out = d / (p.name + name + ".txt")
        r = subprocess.run([str(exe), "--snap", str(p), str(d / (p.name + name + ".view.png")), "--out", str(out), "--log", "--script", script], env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1"}, timeout=limit, capture_output=True)
        return r.stdout.decode("utf-8", "replace") + (out.read_text("utf-8-sig") if out.exists() else "")

    # ---- frames: name, animation, frame, {point: colour}
    png = io.BytesIO(); Image.new("RGBA", (4, 2), GREEN).save(png, "png"); inline = "data:image/png;base64," + base64.b64encode(png.getvalue()).decode()
    left, right = box(0, 0, 20, 40), box(20, 0, 20, 40)
    whole = lambda c: (rect(0, 0, 40, 40), fill(c))
    comp = {"id": "c", "layers": [layer(1, rect(0, 0, 10, 10), fill(RED), p=keys((0, [0, 0]), (10, [20, 20])))]}
    cases = [
        ("moves", doc(layer(1, rect(0, 0, 10, 10), fill(RED), p=keys((0, [0, 0]), (10, [20, 0]), (20, [20, 20])))), {0: {(5, 5): RED, (25, 5): NONE}, 5: {(5, 5): NONE, (15, 5): RED}, 15: {(25, 15): RED, (25, 5): NONE}}),
        ("holds", doc(layer(1, rect(0, 0, 10, 10), fill(RED), p=keys((0, [0, 0], 1), (10, [20, 20])))), {9: {(5, 5): RED, (25, 25): NONE}, 10: {(5, 5): NONE, (25, 25): RED}}),
        ("order", doc(layer(1, rect(0, 0, 20, 20), fill(RED)), layer(2, rect(10, 10, 20, 20), fill(BLUE))), {0: {(15, 15): RED, (25, 25): BLUE}}),
        ("times", doc(layer(1, *whole(RED), ip=5, op=10)), {4: {(9, 9): NONE}, 5: {(9, 9): RED}, 9: {(9, 9): RED}, 10: {(9, 9): NONE}}),
        ("parent", doc(layer(1, rect(0, 0, 10, 10), fill(RED), parent=2), layer(2, ty=3, p=(20, 20), r=90)), {0: {(15, 25): RED, (25, 25): NONE}}),
        ("half", doc(layer(1, group(rect(0, 0, 20, 20), fill(RED)), group(rect(10, 0, 20, 20), fill(BLUE)), o=50)), {0: {(5, 5): (255, 0, 0, 128), (15, 5): (255, 0, 0, 128), (25, 5): (0, 0, 255, 128)}}),
        ("mask", doc(layer(1, *whole(RED), hasMask=True, masksProperties=[mask(left)])), {0: {(5, 5): RED, (30, 5): NONE}}),
        ("cut", doc(layer(1, *whole(RED), hasMask=True, masksProperties=[mask(left, "s")])), {0: {(5, 5): NONE, (30, 5): RED}}),
        ("both", doc(layer(1, *whole(RED), hasMask=True, masksProperties=[mask(left), mask(box(0, 0, 40, 20), "i")])), {0: {(5, 5): RED, (30, 5): NONE, (5, 30): NONE}}),
        ("veil", doc(layer(1, *whole(RED), hasMask=True, masksProperties=[mask(left, o=50), mask(box(0, 0, 40, 20), o=50)])), {0: {(5, 5): (255, 0, 0, 191), (5, 30): (255, 0, 0, 128), (30, 30): NONE}}),
        ("matte", doc(layer(1, rect(0, 0, 20, 40), fill(GREEN), td=1), layer(2, *whole(RED), tt=1)), {0: {(5, 5): RED, (30, 5): NONE}}),
        ("hole", doc(layer(1, rect(0, 0, 20, 40), fill(GREEN), td=1), layer(2, *whole(RED), tt=2)), {0: {(5, 5): NONE, (30, 5): RED}}),
        ("luma", doc(layer(1, group(rect(0, 0, 20, 40), fill((255, 255, 255))), group(rect(20, 0, 20, 40), fill((0, 0, 0))), td=1), layer(2, *whole(RED), tt=3)), {0: {(5, 5): RED, (30, 5): NONE}}),
        ("named", doc(layer(9, rect(0, 0, 20, 40), fill(GREEN), td=1), layer(3, *whole(BLUE), o=0), layer(2, *whole(RED), tt=1, tp=9)), {0: {(5, 5): RED, (30, 5): NONE}}),
        ("trim", doc(layer(1, {"ty": "sh", "ks": path([(0, 20), (40, 20)], False)}, {"ty": "tm", "s": v(25), "e": v(75), "o": v(0), "m": 1}, {"ty": "st", "c": v([1, 0, 0, 1]), "o": v(100), "w": v(8), "lc": 1, "lj": 1, "ml": 4})), {0: {(5, 20): NONE, (15, 20): RED, (25, 20): RED, (35, 20): NONE}}),
        ("row", doc(layer(1, rect(0, 0, 6, 6), fill(RED), {"ty": "rp", "c": v(3), "o": v(0), "m": 1, "tr": {"ty": "tr", **tr(p=(14, 0)), "so": v(100), "eo": v(100)}})), {0: {(3, 3): RED, (10, 3): NONE, (17, 3): RED, (31, 3): RED}}),
        ("shade", doc(layer(1, rect(0, 0, 40, 40), {"ty": "gf", "t": 1, "s": v([0, 0]), "e": v([40, 0]), "o": v(100), "r": 1, "g": {"p": 2, "k": v([0, 1, 0, 0, 1, 0, 0, 1])}})), {0: {(1, 5): (246, 0, 9, 255), (20, 5): (124, 0, 131, 255), (38, 5): (10, 0, 245, 255)}}),
        ("nested", doc(layer(1, ty=0, refId="c", w=40, h=40, p=(10, 0)), assets=[comp]), {0: {(15, 5): RED, (5, 5): NONE}, 5: {(25, 15): RED}}),
        ("remap", doc(layer(1, ty=0, refId="c", w=40, h=40, tm=keys((0, 0.5), (10, 0))), assets=[comp]), {0: {(25, 25): RED}, 10: {(5, 5): RED}}),
        ("photo", doc(layer(1, ty=2, refId="i", p=(8, 8), s=(400, 400)), assets=[{"id": "i", "w": 4, "h": 2, "e": 1, "u": "", "p": inline}]), {0: {(16, 12): GREEN, (30, 30): NONE}}),
        ("block", doc(layer(1, ty=1, sw=20, sh=20, sc="#0000ff")), {0: {(5, 5): BLUE, (25, 5): NONE}}),
        ("round", doc(layer(1, rect(0, 0, 40, 40, 20), fill(RED))), {0: {(1, 1): NONE, (20, 20): RED, (20, 1): RED}}),
        ("rule", doc(layer(1, rect(0, 0, 40, 40), rect(10, 10, 20, 20), {**fill(RED), "r": 2})), {0: {(5, 5): RED, (20, 20): NONE}}),
        ("turned", doc(layer(1, rect(0, 0, 40, 40), fill(RED), p=(20, 20), a=(20, 20), ddd=1)), {0: {(1, 20): RED}}),
    ]
    cases[-1][1]["layers"][0]["ks"]["ry"] = v(60)   # seen from the side: half as wide
    cases[-1][2][0] = {(5, 20): NONE, (15, 20): RED, (35, 20): NONE}
    def one(c):
        name, j, want = c; p = d / (name + ".tgs"); p.write_bytes(gzip.compress(json.dumps(j).encode())); bad = []
        for i, dots in want.items():
            got = frame(p, i)
            for (x, y), c in dots.items():
                g = None if got is None or got.shape != (40, 40, 4) else tuple(got[y, x].tolist())
                if g is None or (max(abs(a - b) for a, b in zip(g, c)) > 6 if c[3] else g[3] > 6): bad.append((i, x, y, g, c))
        return name, bad
    with concurrent.futures.ThreadPoolExecutor(6) as ex:
        for name, bad in ex.map(one, cases): check(not bad, "frames of " + name, str(bad[:4]))

    # ---- the window
    mv = cases[0][1]; calm = d / "calm"; calm.mkdir()   # a copy with its own pluto.ini
    for f in exe.parent.iterdir():
        if f.is_file() and f.suffix.lower() in (".exe", ".dll"): os.link(f, calm / f.name)
    (calm / "pluto.ini").write_text("[Pluto]\nlog=0\nanimations=off\n", encoding="ascii")
    p = d / "moves.json"; p.write_text(json.dumps(mv)); before = p.read_bytes()
    t = view(p, "wait:300;key:K;key:PERIOD;key:PERIOD;key:COMMA;wait:60;action:info.toggle;wait:200;info")
    at = [int(x) for x in re.findall(r"key \d+ -> status \"[^\"]*frame (\d+) of 20", (d / "moves.json.txt").read_text("utf-8-sig"))]
    moves = ctypes.c_int(1); ctypes.windll.user32.SystemParametersInfoW(0x1042, 0, ctypes.byref(moves), 0)   # with Windows' animations off it opens paused, and K plays it
    if not moves.value and len(at) == 3: at.insert(0, (at[0] - 2) % 20 + 1)
    check("previewer=image.lottie" in t and len(at) == 4 and at[1] == at[0] % 20 + 1 and at[2] == at[1] % 20 + 1 and at[3] == at[1], "pause and one frame on or back", str(at) + str(re.findall(r"key \d+ -> .*", (d / "moves.json.txt").read_text("utf-8-sig"))))
    for w in ("40 × 40 · Lottie · 1.0 s", "Frames = 20 at 20 per second", "Length = 1.00 s", "Layers = 1"): check(w in t, "the panel says " + w, t[-900:])
    t = view(p, "menu:Show as text;rclick:60,60;wait:700;menu:Show as animation;rclick:60,60;wait:500", "-text")
    check("Show as animation" in t and "armed" in t and "previewer=image.lottie" in t, "text and back", t[-900:])
    t = view(p, "wait:600;key:PERIOD;key:K;wait:60;action:info.toggle", "-calm", exe=calm / exe.name); at = re.findall(r"(?:key|action) \S+ -> [^\n]*?status \"([^\"]*)\"", (d / "moves.json-calm.txt").read_text("utf-8-sig"))
    check(len(at) == 3 and "frame 12 of 20" in at[0] and "frame" not in at[1] + at[2], "with animations off it waits in the middle, and K plays it", str(at) + t[-500:])
    odd = doc(layer(1, *whole(RED), ef=[{"ty": 29, "en": 1}], bm=3), layer(2, ty=6)); odd["layers"][0]["ks"]["r"]["x"] = "var $bm_rt; $bm_rt = time * 50;"
    q = d / "odd.lottie"
    with zipfile.ZipFile(q, "w") as z:
        z.writestr("manifest.json", json.dumps({"version": "1", "generator": "test", "animations": [{"id": "one"}, {"id": "two"}]})); z.writestr("animations/one.json", json.dumps(odd)); z.writestr("animations/two.json", json.dumps(doc(layer(1, *whole(BLUE)), w=30, h=20)))
    t = view(q, "wait:200;action:info.toggle;wait:200;info;menu:two;rclick:60,60;wait:500;key:K")
    for w in ("dotLottie", "some parts aren't shown", "Effects = 1", "Expressions = 1", "Blend modes = 1", "Sound = 1", "one, 1 of 2", "30 × 20"): check(w in t, "a package says " + w, t[-1500:])
    check(p.read_bytes() == before, "the file is as it was")
    code = subprocess.run([str(exe), "--isolation-test", str(q)], timeout=60).returncode & 0xFFFFFFFF; check(code in (0, 0xC0000142), "protected viewer", str(code))

    # ---- not animations, damaged, or asking for far too much
    text = json.dumps(mv); deep = layer(1, rect(0, 0, 9, 9), fill(RED))
    for _ in range(300): deep = {**deep, "shapes": [group(*deep["shapes"])]}
    loop = doc(layer(1, ty=0, refId="a", w=40, h=40), assets=[{"id": "a", "layers": [layer(i, ty=0, refId="a", w=40, h=40) for i in range(9)]}])
    many = {"ty": "rp", "c": v(1e9), "o": v(0), "m": 1, "tr": {"ty": "tr", **tr(p=(1, 1)), "so": v(100), "eo": v(100)}}
    crowd = doc(*[layer(i, group(rect(i % 7, 0, 30, 30), fill(RED), o=50), {**many, "c": v(900)}, o=50) for i in range(400)])
    wild = doc(layer(1, rect(0, 0, 10, 10), fill(RED), p=(1e300, -1e300), s=(1e30, 1e-30), r=1e20)); wild["layers"][0]["shapes"][0]["s"] = v([None, "x"])
    odds = [("cut.json", text[:len(text) // 2], "docs.text"), ("plain.json", '{"layers": [1, 2], "op": 3, "ks": 4}', "docs.text"), ("tiny.json", json.dumps({**mv, "w": 0}), "docs.text"), ("list.json", '[{"layers": [], "fr": 1, "op": 2}]', "docs.text"),
            ("noise.lottie", bytes(range(256)) * 20, ""), ("noise.tgs", b"\x1f\x8b" + bytes(range(200)), ""), ("bomb.tgs", gzip.compress(b"[" + b" " * (400 << 20), 9), ""), ("empty.tgs", b"", ""),
            ("deep.json", json.dumps(doc(deep)), ""), ("loop.json", json.dumps(loop), "image.lottie"), ("many.json", json.dumps(doc(layer(1, rect(0, 0, 9, 9), many, many, many, fill(RED)))), "image.lottie"),
            ("crowd.json", json.dumps(crowd), "image.lottie"), ("wild.json", json.dumps(wild), "image.lottie"), ("long.json", json.dumps({**mv, "op": 5e8}), "image.lottie"), ("fast.json", json.dumps({**mv, "fr": 1e9}), "image.lottie"), ("back.json", json.dumps({**mv, "op": -5}), "image.lottie")]
    def try_one(c):
        name, data, viewer = c; q = d / name; q.write_bytes(data if isinstance(data, bytes) else data.encode()); s = time.time()
        try: t = view(q, "wait:900;key:K;wait:50", limit=40)
        except subprocess.TimeoutExpired: return name, viewer, "timeout", 40, ""
        m = re.search(r"previewer=(\S+)", t); return name, viewer, m[1] if m else "none", time.time() - s, t[-400:]
    with concurrent.futures.ThreadPoolExecutor(4) as ex:
        for name, viewer, got, took, t in ex.map(try_one, odds): check(got not in ("none", "timeout") and (not viewer or got == viewer) and took < 15, f"{name} opens as {got} in {took:.1f} s", t)
    print("%d failed" % failed); return failed


if __name__ == "__main__":
    sys.exit(main())
