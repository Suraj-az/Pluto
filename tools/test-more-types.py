"""Previews of the types added in 1.2.0: tracker music, Flic, IFF, Illustrator, saved previews of design files and camera RAW, plain-text mail.

    python tools/test-more-types.py <Pluto.exe> <new work folder>

Samples come from type_samples.py and the ffmpeg.exe beside Pluto. For every type: a good file opens in the right view, other content under
the same name ends in the details card (never an error or a hang), and no source file changes. The good files, and older pictures that need
the media engine, also open in the protected viewer for downloads (--isolation-test: 0 = shown, 46 = details card only).
"""
import argparse, concurrent.futures, hashlib, os, re, struct, subprocess, sys, zipfile, zlib
from pathlib import Path
import numpy as np
from PIL import Image
import type_samples as ts

CORNERS = ((220, 40, 40), (40, 180, 60), (40, 70, 220), (230, 200, 40))
a = np.zeros((200, 320, 3), np.uint8)
a[:100, :160], a[:100, 160:], a[100:, :160], a[100:, 160:] = CORNERS
PIC = Image.fromarray(a)
VIDEO = {"3gpp": ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-f", "3gp"], "3gp2": ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-f", "3g2"], "wm": ["-c:v", "wmv2", "-f", "asf"],
         **{e: ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-f", "mp4"] for e in ("mp4v", "lrv", "insv")}}


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("--only", default="")
    o = ap.parse_args(); exe = o.exe.resolve(strict=True); d = o.work.resolve() / "files"; out = o.work.resolve() / "out"
    d.mkdir(parents=True); out.mkdir(); sys.stdout.reconfigure(encoding="utf-8")
    cases = []   # name, viewer, words in the report
    def add(ext, viewer, words=(), make=None):
        p = d / ("good." + ext)
        if make: make(p)
        elif not ts.make(ext, p, PIC): raise SystemExit("no sample for " + ext)
        cases.append((p.name, viewer, words))
        bad = d / ("other." + ext); bad.write_bytes((bytes(16) + bytes(range(256))) * 12); cases.append((bad.name, "info", ()))
    PIC.save(o.work / "src.png")
    def film(args): return lambda p: subprocess.run([str(exe.parent / "ffmpeg.exe"), "-v", "error", "-nostdin", "-loop", "1", "-r", "25", "-i", str(o.work / "src.png"), "-t", "1", *args, str(p)], check=True, timeout=60)
    for e in ts.TRACKERS: add(e, "media.audio")
    for e in ("flc", "fli"): add(e, "media.video")
    for e, args in VIDEO.items(): add(e, "media.video", (), film(args))
    for e in ("iff", "lbm", "ilbm"): add(e, "media.still")
    for e in ("jfi", "jif", "pjp", "pjpeg", "insp"): add(e, "image.wic", (), lambda p: p.write_bytes(ts.jpeg(PIC)))
    add("ai", "docs.pdf")
    for e in ts.PACKAGE:
        if e in ("ods", "odp", "odg", "vsdx"): add(e, "image.saved_office", ("saved preview",))
        else: add(e, "image.saved", ("320 × 200", "saved preview"))
    for e in ("dwg", "skp", *ts.SAVED, "max", "sldprt", "sldasm", "slddrw"): add(e, "image.saved", ("saved preview",))
    for e in ("doc", "xls", "ppt", "pps", "vsd"): add(e, "image.saved_office", ("saved preview",))
    # icons, cursors, metafiles
    three = [PIC.resize((48, 48), 0).convert("RGBA"), Image.new("RGBA", (48, 48), (9, 200, 30, 255)), Image.new("RGBA", (32, 32), (250, 10, 10, 255))]
    add("icns", "image.wic", ("256 × 256", "3 pictures", "JPEG 2000, not shown"), lambda p: p.write_bytes(ts.icns(PIC)))
    add("ani", "image.wic", ("48 × 48", "4 frames"), lambda p: p.write_bytes(ts.ani(three)))
    add("emf", "image.metafile", ("605 × 378",), lambda p: p.write_bytes(ts.emf(PIC)))
    add("wmf", "image.metafile", ("320 × 200",), lambda p: p.write_bytes(ts.placed(PIC)))
    (d / "small.icns").write_bytes(ts.icns(PIC, True)); cases.append(("small.icns", "image.wic", ("32 × 32",)))
    (d / "bare.wmf").write_bytes(ts.wmf(PIC)); cases.append(("bare.wmf", "image.metafile", ("800 × 500",)))
    b = bytearray(b"\0\0\0\x1cftypavis\0\0\0\0avifmif1miaf") + bytes(400); (d / "film.avif").write_bytes(b); cases.append(("film.avif", "info", ()))
    b = ts.ani(three); (d / "one.ani").write_bytes(ts.ani(three[:1], (0,), (6,))); cases.append(("one.ani", "image.wic", ("48 × 48",)))
    (d / "cut.ani").write_bytes(b[:300]); cases.append(("cut.ani", "info", ()))
    b = ts.emf(PIC); (d / "cut.emf").write_bytes(b[:len(b) // 2]); cases.append(("cut.emf", "info", ()))
    b = ts.icns(PIC); (d / "cut.icns").write_bytes(b[:200]); cases.append(("cut.icns", "info", ()))
    for e in ("x3f", "mos", "ori", "cr2", "cr3", "nef", "raf", "rw2"): add(e, "image.wic", ("640 × 400",))
    (d / "nopdf.ai").write_bytes(ts.ai_without_pdf(PIC)); cases.append(("nopdf.ai", "image.saved", ("saved preview",)))
    # the name alone doesn't decide
    (d / "old.ai").write_bytes(b"%!PS-Adobe-3.0 EPSF-3.0\n%%Creator: Adobe Illustrator\n" * 40); cases.append(("old.ai", "info", ()))
    # SolidWorks since 2015: chunks with swapped names, a stand-in with a wrong size first
    def chunk(name, data, wrong=0):
        z = zlib.compressobj(9, zlib.DEFLATED, -15); z = z.compress(data) + z.flush(); n = bytes((b >> 4 | b << 4) & 255 for b in name)
        return b"\x14\0\x06\0\x08\0" + struct.pack("<IIIII", 0, zlib.crc32(data), len(z), len(data) + wrong, len(n)) + n + z
    for e, name, data in (("sldprt", b"PreviewPNG", ts.png(PIC)), ("slddrw", b"Preview", struct.pack("<I", len(ts.dib(PIC))) + ts.dib(PIC))):
        (d / ("new." + e)).write_bytes(b"\x17\x3a\xdc\x0b" + bytes(60) + chunk(b"Contents/Config", b"x" * 900) + chunk(name, data, 7) + chunk(name, data) + bytes(40)); cases.append(("new." + e, "image.saved", ("saved preview",)))
    b = ts.dib(PIC); (d / "riff.cdr").write_bytes(b"RIFF" + struct.pack("<I", len(b) + 26) + b"CDR9vrsn\2\0\0\0\x84\3DISP" + struct.pack("<II", len(b) + 4, 8) + b); cases.append(("riff.cdr", "image.saved", ("saved preview",)))
    # other files with these names: text goes to the text viewer, sound to the player
    for n, t in (("list.db", "one,two\n"), ("genes.vcf", "##fileformat=VCFv4.2\n#CHROM\tPOS\n1\t100\n"), ("log.msg", "a plain note\n"), ("flow.max", "p max 9 14\nn 1 s\n"),
                 ("drawing.fig", "#FIG 3.2\nLandscape\n"), ("names.contact", "Ann, Ben\n"), ("rules.xd", "rule one\n"), ("notes.sqlite", "select 1;\n"), ("curl.clip", "curl [url]\n"), ("strings.af", "af_ZA hello\n")):
        (d / n).write_text(t * 20); cases.append((n, "docs.sniff", ()))
    pcm = bytes((i * 5) & 127 for i in range(8000)); body = b"8SVXVHDR" + struct.pack(">IIIIHBBI", 20, 8000, 0, 32, 8000, 1, 0, 65536) + b"BODY" + struct.pack(">I", 8000) + pcm
    (d / "sound.iff").write_bytes(b"FORM" + struct.pack(">I", len(body)) + body); cases.append(("sound.iff", "media.audio", ()))
    # names outside this PC's code page: tar.exe leaves them out, all of them must be listed
    ts.seven(d / "names.cb7", {n: b"hello " + bytes([65 + i]) for i, n in enumerate(("漫画/一.png", "漫画/二.png", "Книга.txt", "plain.txt"))})
    cases.append(("names.cb7", "files.archive", ("5 items",)))
    (d / "go.mod").write_text("module example.com/x\n\ngo 1.22\n"); cases.append(("go.mod", "docs.sniff", ()))
    (d / "id.key").write_text("-----BEGIN PUBLIC KEY-----\nAAAA\n-----END PUBLIC KEY-----\n"); cases.append(("id.key", "files.key", ()))
    (d / "mail.eml").write_text("From: a@example.com\nSubject: Hi\n\nBody\n"); cases.append(("mail.eml", "files.message", ()))
    with zipfile.ZipFile(d / "nothing.kra", "w") as z: z.writestr("mimetype", "x")
    cases.append(("nothing.kra", "info", ()))
    with zipfile.ZipFile(d / "bomb.kra", "w", zipfile.ZIP_DEFLATED) as z: z.writestr("mergedimage.png", bytes(200 << 20))
    cases.append(("bomb.kra", "info", ()))
    # nothing in them can be decoded: the details, not an empty window
    noise = b"".join(hashlib.sha256(bytes([i])).digest() for i in range(100))
    for e in ("tga", "png", "jxl", "exr", "mj2", "mp4", "heic"): (d / ("noise." + e)).write_bytes(noise); cases.append(("noise." + e, "info", ()))
    state = lambda: {f.name: (hashlib.sha256(f.read_bytes()).hexdigest(), f.stat().st_mtime_ns) for f in d.iterdir()}
    before = state()

    env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1"}
    def corners(name):   # the four colours of the sample, each where it belongs: cropped, turned or swapped shows here
        t = out / (name + ".thumb.png"); subprocess.run([str(exe), "--thumb", str(d / name), str(t), "--px", "128"], timeout=60, capture_output=True)
        if not t.exists(): return ["no thumbnail"]
        p = np.asarray(Image.open(t).convert("RGB"), int); h, w = p.shape[:2]
        off = [i for i, (y, x) in enumerate(((h // 4, w // 4), (h // 4, w * 3 // 4), (h * 3 // 4, w // 4), (h * 3 // 4, w * 3 // 4))) if abs(p[y, x] - CORNERS[i]).max() > 24]
        return ["wrong colours at corner %s" % off] if off else []
    def run(c):
        name, viewer, words = c; rep = out / (name + ".txt")
        try: p = subprocess.run([str(exe), "--snap", str(d / name), str(out / (name + ".png")), "--out", str(rep), "--log", "--script", "wait:50;action:info.toggle;wait:300;info" if words else "wait:50"], timeout=60, capture_output=True, env=env)
        except subprocess.TimeoutExpired: return c, ["hang"], ""
        text = p.stdout.decode("utf-8", "replace") + (rep.read_text("utf-8-sig") if rep.exists() else "")
        m = re.search(r"previewer=(\S+)", text); seen = m[1] if m else "none"
        bad = [] if (seen.endswith(".info") if viewer == "info" else seen == viewer) else ["viewer " + seen]
        if p.returncode: bad.append("exit %d" % p.returncode)
        # A missing thumbnail helper once left unreadable RAWs waiting for
        # the full 23-second Explorer timeout. Allow ample time on busy PCs.
        if name in ("other.x3f", "other.mos", "other.ori", "other.cr2", "other.cr3", "other.nef", "other.raf", "other.rw2"):
            timing = re.search(r"ready_ms=(-?[\d.]+)", text)
            if not timing or not 0 <= float(timing[1]) < 10000: bad.append("slow RAW fallback")
        if words and (out / (name + ".png")).exists() is False: bad.append("no picture")
        missing = [w for w in words if w not in text]
        if missing: bad.append("not in the report: %s" % missing)
        if name.startswith("good.") and viewer in ("image.wic", "image.metafile") or name in ("small.icns", "bare.wmf", "one.ani"): bad += corners(name)
        if name == "names.cb7" and "entries with Windows' archive library" not in text: bad.append("names left out")
        return c, bad, text
    failed = 0
    todo = [c for c in cases if not o.only or c[0].rsplit(".")[-1] in o.only.split(",")]
    with concurrent.futures.ThreadPoolExecutor(10) as ex:
        for c, bad, text in ex.map(run, todo):
            failed += bool(bad); print("FAIL" if bad else "PASS", c[0], c[1], "; ".join(bad), text[-200:] if bad else "")
    for e in ("tga", "pcx", "jp2", "ppm", "sgi"):
        subprocess.run([str(exe.parent / "ffmpeg.exe"), "-v", "error", "-nostdin", "-i", str(o.work / "src.png"), "-frames:v", "1", "-pix_fmt", "gray" if e == "pcx" else "rgb24", str(o.work / ("old." + e))], check=True, timeout=60)
    def shield(p):
        try: return p, subprocess.run([str(exe), "--isolation-test", str(p)], timeout=60).returncode & 0xFFFFFFFF
        except subprocess.TimeoutExpired: return p, "hang"
    marked = [d / c[0] for c in todo if c[0].startswith("good.") or c[0] == "nopdf.ai"] + ([] if o.only else [o.work / ("old." + e) for e in ("tga", "pcx", "jp2", "ppm", "sgi")])
    with concurrent.futures.ThreadPoolExecutor(4) as ex:
        for p, code in ex.map(shield, marked):
            todo.append(p)
            if code == 0xC0000142: print("skip protected viewer: app containers can't use this desktop", p.name); continue
            failed += code != 0; print("PASS" if code == 0 else "FAIL", "protected viewer", p.name, "" if code == 0 else code)
    same = state() == before; failed += not same
    print("PASS sources unchanged" if same else "FAIL sources changed"); print("%d of %d" % (len(todo) + 1 - failed, len(todo) + 1))
    return failed


if __name__ == "__main__":
    sys.exit(main())
