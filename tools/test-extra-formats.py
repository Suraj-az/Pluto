"""Exercise the new preview routes with offline, generated files. No external apps or user certificates."""
import io
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import zipapp
import zipfile

from PIL import Image


exe, work = map(lambda x: Path(x).resolve(), sys.argv[1:3])
work.mkdir(parents=True, exist_ok=True)
env = dict(os.environ, PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_NO_RAW_CODEC="1")
checks = 0
failures = []


def view(name, data, reader, *terms, script="view"):
    global checks
    checks += 1
    path, png = work / name, work / (name + ".png")
    path.write_bytes(data)
    cmd = [exe, "--snap", path, png, "--wait", "180", "--timeout", "7000", "--script", script]
    proc = subprocess.run(cmd, env=env, cwd=work, capture_output=True, timeout=18)
    trace = proc.stdout.decode("utf8", "replace").replace("\r", "")
    (work / (name + ".txt")).write_text(trace, encoding="utf8")
    match = re.search(r"previewer=([^ ]+) ready_ms=([0-9.]+)", trace)
    good = match and (match[1] == reader if isinstance(reader, str) else match[1] not in reader)
    if not good or proc.returncode or not png.exists() or not all(t in trace for t in terms) or path.read_bytes() != data:
        failures.append(name)
        print("FAIL", name, reader, terms, trace[-750:], flush=True)
    else:
        print("OK", name, match[1], match[2], flush=True)
    return trace


def zipped(items, prefix=b""):
    buf = io.BytesIO()
    buf.write(prefix)
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in items.items():
            z.writestr(name, data)
    return buf.getvalue()


def packages():
    apk = zipped({"AndroidManifest.xml": b"placeholder"})
    manifest = zipped({"manifest.json": b'{"name":"Offline"}', "data.txt": b"hello"})
    crx2 = b"Cr24" + struct.pack("<III", 2, 4, 4) + b"key!sig!"
    crx3 = b"Cr24" + struct.pack("<II", 3, 5) + b"abcde"
    shebang = b"#!/usr/bin/env python3\n"
    program = {"__main__.py": b"raise RuntimeError('never run')"}
    with tempfile.TemporaryDirectory(dir=work) as folder:
        (Path(folder) / "__main__.py").write_bytes(program["__main__.py"])
        python = io.BytesIO()
        zipapp.create_archive(folder, python, interpreter="/usr/bin/python3")
    for name, content, expected in [
        ("server.ear", zipped({"META-INF/application.xml": b"<app/>"}), "application.xml"),
        ("web.war", zipped({"WEB-INF/web.xml": b"<web/>"}), "web.xml"),
        ("pkg.egg", zipped({"EGG-INFO/PKG-INFO": b"Name: Demo"}), "PKG-INFO"),
        ("symbols.snupkg", zipped({"demo.nuspec": b"<package/>"}), "demo.nuspec"),
        ("absolute.pyz", python.getvalue(), "__main__.py"),
        ("prefixed.pyz", shebang + zipped(program), "__main__.py"),
        ("plain.pyz", zipped(program), "__main__.py"),
        ("mobile.ipa", zipped({"Payload/Demo.app/Info.plist": b"<plist/>"}), "Info.plist"),
        ("nested.xapk", zipped({"manifest.json": b"{}", "base.apk": apk}), "base.apk"),
        ("legacy.crx", crx2 + manifest, "manifest.json"),
        ("extension.crx", crx3 + manifest, "manifest.json"),
    ]:
        view(name, content, "files.archive", expected)
        view("cut-" + name, content[:-17], {"files.archive"})
        # Opening an item uses a new archive handle. Verify its offset correction
        # with the actual list UI, including an APK inside an XAPK.
        if name.endswith((".crx", ".xapk")) or name in ("absolute.pyz", "prefixed.pyz"):
            nested = name.endswith(".xapk")
            first = "base.apk" if nested else "data.txt" if name.endswith(".crx") else "__main__.py"
            view("inside-" + name, content, "files.archive" if nested else "docs.text",
                 "Extracting " + first, "Format = Android package" if nested else "previewer=docs.text",
                 script="size:900,560;wait:350;dblclick:200,185;wait:1200;action:info.toggle;wait:300;info;view")
    for name in ["app.ipa", "phone.xapk", "missing.pyz", "fake.crx", "empty.snupkg"]:
        view(name, zipped({"notes.txt": b"not an app"}), {"files.archive"})
    view("offset.crx", b"Cr24" + struct.pack("<II", 3, 0xffffffff) + manifest, {"files.archive"})
    view("header.pyz", b"#!" + b"x" * 4096 + b"\n" + zipped(program), {"files.archive"})
    view("wrong.egg", b"this egg is plain text" * 8, {"files.archive"})
    big = bytearray(zipped({"test": b"ok"}))
    big[-10:-6] = struct.pack("<I", 0xffffff00)
    view("large.war", big, {"files.archive"})


def bencode(obj):
    if isinstance(obj, dict):
        return b"d" + b"".join(bencode(k) + bencode(obj[k]) for k in sorted(obj)) + b"e"
    if isinstance(obj, list):
        return b"l" + b"".join(map(bencode, obj)) + b"e"
    if isinstance(obj, int):
        return b"i%d" % obj + b"e"
    if isinstance(obj, str):
        obj = obj.encode()
    return b"%d:" % len(obj) + obj


def torrents():
    base = {"name": "album", "piece length": 16384}
    one = dict(base, length=5, pieces=b"x" * 20)
    many = dict(base, files=[{"length": 3, "path": ["A"]}, {"length": 2, "path": ["B", "Ž"]}], pieces=b"x" * 20)
    tree = {"file tree": {"A": {"": {"length": 3, "pieces root": b"x" * 32}},
                          "B": {"Ž": {"": {"length": 2, "pieces root": b"z" * 32}}}}, "meta version": 2}
    padding = {"length": 16381, "path": [".pad", "16381"], "attr": "p"}
    hybrid = dict(many, **tree)
    hybrid.update(files=[many["files"][0], padding, many["files"][1]], pieces=b"x" * 40)
    for name, info in [("one", one), ("many", many), ("tree", {**base, **tree}), ("hybrid", hybrid)]:
        doc = bencode({"announce": "https://example.invalid/announce", "info": info})
        trace = view(name + ".torrent", doc, "files.torrent", "Bytes = 5", "Offline listing",
                     "Contents = 1 file" if name == "one" else "Contents = 2 files", "album" if name == "one" else "B/Ž")
        if ".pad/" in trace or "example.invalid" in trace:
            failures.append(name + " padding or URL shown")
    for name, data in [
        ("limit", b"d4:info99999999999999999999999:x"),
        ("nested", b"d4:info" + b"l" * 1000 + b"e" * 1001),
        ("overflow", bencode({"info": dict(one, length=2**65)})),
        ("unicode", bencode({"info": dict(one, name=b"\xff")})),
        ("mismatch", bencode({"info": dict(hybrid, files=many["files"][:1], pieces=b"x" * 20)})),
        ("traversal", bencode({"info": dict(many, files=[{"length": 3, "path": [".."]}])})),
    ]:
        view(name + ".torrent", data, {"files.torrent"})


def documents():
    contact = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Zoë Mar\r\n tin\r\nEMAIL:qa@example.invalid\r\nEND:VCARD\r\n".encode()
    for ext in ["vcf", "vcard"]:
        view("person." + ext, contact, "files.message", "Zoë Martin", "qa@example.invalid")
    view("wrong.vcard", b"BEGIN:VCALENDAR\nEND:VCALENDAR", {"files.message"})
    for ext in ["md", "mkdn"]:
        view("heading." + ext, "# Chapter α\n\n**Emphasis** and a list\n\n- item\n".encode(), "docs.markdown")
    calendar = b"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VFREEBUSY\r\n%sEND:VFREEBUSY\r\nEND:VCALENDAR\r\n"
    spans = (b"FREEBUSY;FBTYPE=FREE:20270502T123000Z/20270502T140000Z,\r\n 20270502T140000Z/PT30M\r\n"
             b"FREEBUSY;FBTYPE=BUSY-TENTATIVE:20270502T120000Z/PT1H\r\n"
             b"FREEBUSY;FBTYPE=BUSY-UNAVAILABLE:20270502T220000Z/PT3H\r\n"
             b"FREEBUSY:20270502T110000Z/PT1H30M\r\n"
             b"FREEBUSY:20270502T110000Z/PT0S,20270502T240000Z/PT1H\r\n")
    trace = view("overlap.ifb", calendar % spans, "files.calendar", "Availability | Your time | UTC", "Some intervals could not be read")
    if re.findall("^doc row = (Busy|Tentative|Free|Unavailable) ", trace, re.M) != ["Busy", "Tentative", "Free", "Free", "Unavailable"]:
        failures.append("sorted calendar periods")
    view("empty.ifb", calendar % b"", "files.calendar", "No intervals listed")
    view("wrong.ifb", b"not a calendar", {"files.calendar"})
    ppt = runpy.run_path(str(Path(__file__).with_name("test-old-office.py")))
    master = ppt["slide"](kind=0x3f8)
    def slide(text):
        return ppt["slide"](ppt["shape"](1, 200, 200, 4800, 900, text=ppt["words"](0, text)))
    template = ppt["deck"]([slide("Opening"), slide("Closing")], master)
    view("demo.pot", template, "files.slides", "PowerPoint template", "slides = 2", "Opening", "Closing")
    view("blank.pot", ppt["deck"]([ppt["slide"]()], master), "files.slides", "slides = 1")
    for name, data in [("other", ppt["container"]([("Other", b"not a template")])), ("truncated", template[:800]), ("translation", b'msgid "hello"\nmsgstr ""\n')]:
        view(name + ".pot", data, {"files.slides", "image.saved_office"})


def signatures():
    view("broken.p7s", b"\x30\x80\x00\x01", {"files.certificate"})
    openssl = shutil.which("openssl") or Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/usr/bin/openssl.exe"
    if not Path(openssl).exists():
        print("SKIP generated signatures (OpenSSL unavailable)")
        return
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        def call(*args):
            subprocess.run([openssl, *args], check=True, cwd=tmp, capture_output=True, timeout=20)
        signers = []
        for who in ("Alice", "Bob"):
            call("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", who+".key",
                 "-out", who+".pem", "-subj", "/CN=Pluto-"+who, "-days", "1")
            signers += ["-signer", who+".pem", "-inkey", who+".key"]
        (Path(tmp)/"payload").write_bytes(b"offline")
        for name, options, terms in [
            ("detached", [], ["No embedded content", "Pluto-Alice", "Pluto-Bob"]),
            ("attached", ["-nodetach"], ["Content included", "Pluto-Alice", "Pluto-Bob"]),
            ("absent", ["-nocerts"], ["Not included", "Issuer"]),
        ]:
            call("cms", "-sign", "-binary", "-in", "payload", *signers, *options, "-outform", "DER", "-out", "message")
            view(name+".p7s", (Path(tmp)/"message").read_bytes(), "files.certificate",
                 "Trust = Not checked", "Signers = 2", *terms)
        view("certificate.p7s", (Path(tmp)/"Alice.pem").read_bytes(), {"files.certificate"})


def pixel(name, dx, dy, expected):
    with Image.open(work / (name + ".png")) as image:
        rgb = image.convert("RGB").getpixel((image.width // 2 + dx, image.height // 2 + dy))
        if max(abs(c - d) for c, d in zip(rgb, expected)) > 5:
            failures.append((name, "pixel", rgb, expected))


def pictures():
    ps = b"%!PS-Adobe-3.0 EPSF-3.0\n%%BoundingBox: 0 0 160 160\n"
    tail = b"%%EOF\n"
    raw = io.BytesIO()
    image = Image.new("RGB", (160, 160), (188, 33, 45))
    image.save(raw, "TIFF")
    tiff = raw.getvalue()
    doc = ps + tail
    binary = struct.pack("<7IH", 0xc6d3d0c5, 30, len(doc), 0, 0, 30 + len(doc), len(tiff), 0xffff) + doc + tiff
    view("art.epsf", binary, "image.eps")
    pixel("art.epsf", 0, 0, (188, 33, 45))
    for depth in (1, 2, 4, 8):
        spec = b"%%%%BeginPreview: 161 160 %d 160\r\n" % depth
        row = b"% " + b"00" * (10 * depth) + b"ff" * (10 * depth + 1) + b"\r\n"
        epsi = ps + spec + row * 160 + b"%%EndPreview\n" + tail
        name = "gray%d.epsi" % depth
        view(name, epsi, "image.eps")
        pixel(name, -32, 0, (255, 255, 255))
        pixel(name, 32, 0, (0, 0, 0))
    view("spaced.epsi", epsi.replace(b"%%EndPreview", b"\r\n%%EndPreview"), "image.eps")
    view("end.epsi", epsi.replace(b"%%EndPreview", b"%%EndPreviewX"), {"image.eps"})
    view("absent.eps", doc, {"image.eps"})
    view("large.eps", ps + b"% " * 80000 + b"\n" + epsi, {"image.eps"})
    view("overlap.eps", binary[:20] + struct.pack("<I", 30) + binary[24:], {"image.eps"})
    view("short.eps", binary[:-1], {"image.eps"})
    view("hex.epsi", epsi.replace(b"% 00", b"% 0g", 1), {"image.eps"})
    view("size.epsi", epsi.replace(b"161 ", b"4294967295 "), {"image.eps"})
    photo = io.BytesIO()
    Image.new("RGB", (96, 160), (38, 167, 12)).save(photo, "TIFF", tiffinfo={274: 6})
    view("camera.mef", photo.getvalue(), "image.wic", "160.0000")
    pixel("camera.mef", 0, 0, (38, 167, 12))
    thumb = work / "mef-thumb.png"
    run = subprocess.run([exe, "--thumb", work / "camera.mef", thumb, "--px", "64"],
                         env=env, capture_output=True, timeout=15)
    if run.returncode or not thumb.exists():
        failures.append("MEF thumbnail missing")
    else:
        with Image.open(thumb) as im:
            if im.width != 64 or abs(im.height - 38) > 1:
                failures.append(("MEF thumbnail orientation", im.size))
    view("cut.mef", photo.getvalue()[:200], {"image.wic"})
    view("bad.mef", b"MM\0*\xff\xff\xff\xff" + bytes(2048), {"image.wic"})


def discs():
    # Tiny ISO 9660 primary volume, both path tables and a single file.
    def both(n, fmt):
        return struct.pack("<" + fmt, n) + struct.pack(">" + fmt, n)
    def record(extent, size, flag, name):
        n = (34 + len(name)) & ~1
        return (bytes([n, 0]) + both(extent, "I") + both(size, "I") + bytes([126, 1, 1, 0, 0, 0, 0, flag, 0, 0]) +
                both(1, "H") + bytes([len(name)]) + name).ljust(n, b"\0")
    size = 2048
    primary = bytearray(size)
    primary[:7] = b"\1CD001\1"
    primary[8:72] = b"PLUTO".ljust(64)
    primary[80:88] = both(24, "I")
    primary[120:140] = both(1, "H") * 2 + both(size, "H") + both(10, "I")
    primary[140:144], primary[148:152] = struct.pack("<I", 18), struct.pack(">I", 19)
    primary[156:190] = record(20, size, 2, b"\0")
    primary[881] = 1
    end = b"\xffCD001\1".ljust(size, b"\0")
    paths = b"".join(struct.pack(fmt + "BBIHBB", 1, 0, 20, 1, 0, 0).ljust(size, b"\0") for fmt in "<>")
    directory = primary[156:190] + record(20, size, 2, b"\1") + record(21, 3, 0, b"PLUTO.TXT;1")
    iso = bytes(size * 16) + primary + end + paths + directory.ljust(size, b"\0") + b"YES".ljust(3 * size, b"\0")
    view("optical.img", iso, "files.archive", "PLUTO.TXT")
    for name, data in [("blank", bytes(size * 32)), ("cut", iso[:-size]), ("partition", bytes(510) + b"\x55\xaa" + bytes(60000)),
                       ("udf", bytes(size * 16) + b"\0BEA01" + bytes(8000))]:
        view(name + ".img", data, {"files.archive"})


for group in (documents, packages, pictures, discs, torrents, signatures):
    group()
print(checks, "preview checks", failures or "passed")
sys.exit(bool(failures))
