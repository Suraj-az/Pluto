"""Krita and OpenRaster files: the merged picture, the list of layers and single layers, by known colours.

    python tools/test-layers.py <Pluto.exe> <new work folder>
"""
import argparse, io, os, re, subprocess, sys, zipfile
from pathlib import Path
from PIL import Image

W, H = 200, 130


def png(w, h, c):
    b = io.BytesIO(); Image.new("RGBA", (w, h), c).save(b, "PNG"); return b.getvalue()


def package(path, files):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for k, v in files.items(): z.writestr(k, v)


def lzf(b):     # literals and one kind of repeat, enough to exercise both
    o, i = b"", 0
    while i < len(b):
        n = 1
        while i + n < len(b) and b[i + n] == b[i] and n < 264: n += 1
        if n > 4: o += b"\0" + b[i:i + 1] + (bytes([(n - 3) << 5, 0]) if n - 3 < 7 else bytes([224, n - 3 - 7, 0])); i += n
        else: o += b"\0" + b[i:i + 1]; i += 1
    return o


def tiles(color, spots, packed=True, wide=1):     # color: bytes of one pixel; spots: (x, y) of whole tiles
    o = f"VERSION 2\nTILEWIDTH 64\nTILEHEIGHT 64\nPIXELSIZE {len(color)}\nDATA {len(spots)}\n".encode()
    for x, y in spots:
        d = b"\1" + lzf(b"".join(bytes([c]) * 4096 for c in color)) if packed else b"\0" + color * 4096
        o += f"{x},{y},LZF,{len(d)}\n".encode() + d
    return o


def samples(d):
    ora = lambda body: f'<?xml version="1.0"?><image w="{W}" h="{H}" version="0.0.3"><stack>{body}</stack></image>'
    layers = ('<layer name="Rot &amp; más" src="data/a.png" x="-20" y="10" opacity="0.5"/><stack name="Folder" visibility="hidden"><layer name="Blue" src="data/b.png" x="100" y="40" composite-op="svg:multiply"/></stack>'
              '<layer name="Missing" src="data/none.png"/><layer name="Back" src="data/c.png" x="0" y="0" visibility="{}"/>')
    parts = {"data/a.png": png(60, 50, (255, 0, 0, 255)), "data/b.png": png(80, 80, (0, 0, 255, 255)), "data/c.png": png(W, H, (0, 200, 0, 255))}
    package(d / "merged.ora", {"mimetype": "image/openraster", "stack.xml": ora(layers.format("visible")), **parts, "mergedimage.png": png(W, H, (250, 200, 0, 255))})
    package(d / "plain.ora", {"stack.xml": ora('<layer name="A" src="data/a.png" x="50" y="10" opacity="0.5"/><layer name="H" src="data/b.png" visibility="hidden"/><layer name="Back" src="data/c.png"/>'), **parts, "Thumbnails/thumbnail.png": png(50, 32, (9, 9, 9, 255))})
    package(d / "blend.ora", {"stack.xml": ora(layers.format("visible")), **parts, "Thumbnails/thumbnail.png": png(50, 32, (90, 9, 200, 255))})
    kra = lambda body, wh=(W, H): f'<!DOCTYPE DOC><DOC xmlns="http://www.calligra.org/DTD/krita" kritaVersion="5.2.2"><IMAGE name="My art" width="{wh[0]}" height="{wh[1]}" colorspacename="RGBA"><layers>{body}</layers></IMAGE></DOC>'
    row = lambda name, file, more="", kind="paintlayer", inner="": f'<layer name="{name}" filename="{file}" nodetype="{kind}" compositeop="normal" opacity="255" visible="1" x="0" y="0" colorspacename="RGBA" {more}' .replace('x="0" y="0" colorspacename="RGBA" x=', "x=") + (f">{inner}</layer>" if inner else "/>")
    body = (row("Ink", "layer2").replace('opacity="255"', 'opacity="128"').replace('x="0" y="0"', 'x="-10" y="6"').replace("normal", "linear_dodge")
            + row("Group", "layer3", kind="grouplayer", inner="<layers>" + row("Deep", "layer4").replace('visible="1"', 'visible="0"') + row("Sixteen", "layer5").replace('"RGBA"', '"RGBA16"') + "</layers>")
            + row("Words", "layer6", kind="shapelayer") + row("Float", "layer7").replace('"RGBA"', '"RGBAF32"')
            + row("Paper", "layer8", inner='<masks><mask name="Cut" nodetype="transparencymask" filename="mask9" visible="1"/></masks>') + row("Broken", "layer10"))
    f = {"mimetype": "application/x-krita", "maindoc.xml": kra(body), "My art/layers/layer2": tiles(bytes([0, 0, 255, 255]), [(64, 64), (-64, -64), (1 << 28, 0), (0, -(1 << 28))]), "My art/layers/layer4": tiles(bytes([255, 0, 0, 255]), [(0, 0)], packed=False),
         "My art/layers/layer5": tiles(b"\0\0\0\x80\xff\xff\xff\xff", [(0, 0), (128, 0)]), "My art/layers/layer7": tiles(bytes(16), [(0, 0)]), "My art/layers/layer8": tiles(bytes(4), []), "My art/layers/layer8.defaultpixel": bytes([200, 220, 240, 255]),
         "My art/layers/layer10": tiles(bytes([0, 0, 255, 255]), [(0, 0)])[:-30], "preview.png": png(50, 32, (1, 1, 1, 255))}
    package(d / "merged.kra", {**f, "mergedimage.png": png(W, H, (0, 120, 250, 255))})
    package(d / "unmerged.kra", f)
    package(d / "small.kra", {**f, "mergedimage.png": png(20, 13, (0, 120, 250, 255))})
    package(d / "huge.kra", {**f, "maindoc.xml": kra(body, (90000, 90000)), "mergedimage.png": png(W, H, (0, 120, 250, 255))})
    package(d / "deep.kra", {"maindoc.xml": kra("".join(f'<layer name="g{i}" nodetype="grouplayer"><layers>' for i in range(30000))), "mergedimage.png": png(W, H, (0, 120, 250, 255))})
    package(d / "words.kra", {"maindoc.xml": "nothing", "preview.png": png(50, 32, (1, 200, 1, 255))})


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
    a = ap.parse_args(); exe = a.exe.resolve(strict=True); d = a.work.resolve() / "files"; out = a.work.resolve() / "out"
    d.mkdir(parents=True); out.mkdir(); sys.stdout.reconfigure(encoding="utf8", errors="replace"); samples(d)
    before = {f.name: f.read_bytes() for f in d.iterdir()}; bad = []

    def show(name, layer=""):
        pic, rep = out / f"{name}-{re.sub(r'[^A-Za-z]', '', layer)}.png", out / f"{name}-{re.sub(r'[^A-Za-z]', '', layer)}.txt"
        script = "info;wait:250" if not layer else f"menu:{layer};rclick:300,300;wait:500;wait:2500"
        r = subprocess.run([str(exe), "--snap", str(d / name), str(pic), "--out", str(rep), "--log", "--script", script], capture_output=True, timeout=60, env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1"})
        t = (r.stdout + r.stderr).decode("utf8", "replace") + (rep.read_text(encoding="utf-8-sig") if rep.exists() else "")
        return t, Image.open(pic).convert("RGB") if pic.exists() else None

    def check(what, good, more=""):
        print("PASS " if good else "FAIL ", what, "" if good else f" <- {more}", flush=True)
        if not good: bad.append(what)

    def has(im, c, least=200, off=6):       # so many pixels of about this colour
        px = im.tobytes(); return sum(abs(px[i] - c[0]) <= off and abs(px[i + 1] - c[1]) <= off and abs(px[i + 2] - c[2]) <= off for i in range(0, len(px), 3)) >= least

    t, im = show("merged.ora")
    check("ora: merged picture and layers", "previewer=image.saved" in t and has(im, (250, 200, 0), 15000) and "5 layers" in t, t[-1500:])
    for name, color, not_ in (("Rot + más", (255, 0, 0), (250, 200, 0)), ("  Blue", (0, 0, 255), (250, 200, 0)), ("Back", (0, 200, 0), (250, 200, 0))):
        t, im = show("merged.ora", name)
        check(f"ora: layer {name.strip()} alone", has(im, color, 1000) and not has(im, not_, 200), t[-900:])
    t, im = show("plain.ora")
    check("ora without a merged picture: layers over each other", has(im, (128, 100, 0), 2500) and has(im, (0, 200, 0), 15000) and not has(im, (0, 0, 255), 50), t[-900:])
    t, im = show("blend.ora")
    check("ora with blend modes and no merged picture: its small preview", has(im, (90, 9, 200), 500), t[-900:])
    t, im = show("merged.kra")
    check("kra: merged picture and layers", has(im, (0, 120, 250), 15000) and "9 layers" in t, t[-1500:])
    t, im = show("merged.kra", "Ink")
    check("kra: packed tiles, moved, cut at the edge", has(im, (255, 0, 0), 3000) and not has(im, (0, 120, 250), 200), t[-900:])
    t, im = show("merged.kra", "  Deep"); check("kra: plain tiles, in a group", has(im, (0, 0, 255), 3000), t[-900:])
    t, im = show("merged.kra", "  Sixteen"); check("kra: 16 bit", has(im, (255, 128, 0), 5000), t[-900:])
    t, im = show("merged.kra", "Paper"); check("kra: only a background colour", has(im, (240, 220, 200), 15000), t[-900:])
    t, im = show("merged.kra", "Broken"); check("kra: a damaged layer leaves the picture", has(im, (0, 120, 250), 15000), t[-900:])
    for n in ("Words", "Float"): t, im = show("merged.kra", n); check(f"kra: {n} can't be chosen", has(im, (0, 120, 250), 15000) and "show layer" not in t, t[-900:])
    for n in ("unmerged.kra", "small.kra", "huge.kra", "deep.kra", "words.kra"):
        t, im = show(n); check(f"{n} ends in a preview or the details", "previewer=" in t and im, t[-600:])
    check("sources unchanged", before == {f.name: f.read_bytes() for f in d.iterdir()})
    print(f"\n{len(bad)} failed")
    return bool(bad)


if __name__ == "__main__":
    sys.exit(main())
