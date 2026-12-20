"""Exercise Quick Edit in an isolated folder. Requires Python, Pillow and pypdf.
Usage: python test-editor-preservation.py path/to/Pluto.exe path/to/testdata new-output-dir
"""
import csv
import hashlib
import io
import os
import re
from pathlib import Path
import subprocess
import sys

from PIL import Image, ImageCms
from pypdf import PdfReader, PdfWriter
from pypdf.generic import DecodedStreamObject, NameObject


exe, fixtures, out = (Path(p).resolve() for p in sys.argv[1:4])
out.mkdir(parents=True, exist_ok=False)


def session(source, label, steps, reject=False, clipboard_failure=False):
    root = out / label
    root.mkdir()
    script = root / "steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{root}", PLUTO_TEST_CLIPBOARD="1")
    if clipboard_failure:
        env["PLUTO_TEST_CLIPBOARD_FAIL"] = "1"
    else:
        env.pop("PLUTO_TEST_CLIPBOARD_FAIL", None)
    before = hashlib.sha256(source.read_bytes()).hexdigest()
    result = subprocess.run([str(exe), "--snap", str(source), str(root / "host.png"),
                             "--wait", "60000", "--timeout", "60000"], env=env, timeout=75)
    log = (root / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert hashlib.sha256(source.read_bytes()).hexdigest() == before, label
    assert result.returncode == 0 or reject, (label, result.returncode)
    if reject:
        assert not (root / ("copy" + source.suffix)).exists(), label
        assert "nothing to save" in log.lower() or "couldn't open" in log.lower(), log
    else:
        assert "FAIL" not in log and "unknown command" not in log and "TIMEOUT" not in log, log
    print(f"{label}: source SHA-256 {before}", flush=True)
    return log


def save(dest):
    return [f"saveas:{dest}", "waitjob"]


text = "alpha שלום\r\nalpha العالم\nlast\rend"
for name, encoding, bom in [("utf8", "utf-8", b""), ("utf8bom", "utf-8", b"\xef\xbb\xbf"),
                            ("utf16be", "utf-16-be", b"\xfe\xff"), ("utf16le", "utf-16-le", b"\xff\xfe"),
                            ("bomless16", "utf-16-le", b"")]:
    src = out / (name + ".txt")
    src.write_bytes(bom + text.encode(encoding))
    copy = out / (name + "-copy.txt")
    changed = out / (name + "-changed.txt")
    session(src, name, ["x:review_all:alpha=beta", "waitjob", "press:Cancel review", "expect:dirty=0",
                        "x:review_all:alpha=beta", "waitjob", "press:Apply selected", "waitjob", "undo", *save(copy),
                        "x:review_all:alpha=beta", "waitjob", "press:Apply selected", "waitjob", *save(changed)])
    assert copy.read_bytes() == src.read_bytes(), name
    assert changed.read_bytes() == bom + text.replace("alpha", "beta").encode(encoding), name

# A file from before Unicode: accents survive an unrelated change (2.6.4 and earlier wrote U+FFFD for each of them).
import ctypes
locale_page = ctypes.create_unicode_buffer(16)
ctypes.windll.kernel32.GetLocaleInfoEx("!x-sys-default-locale", 0x1004, locale_page, 16)
if locale_page.value == "1252":
    src = out / "ansi.txt"
    src.write_bytes("alpha Café crème\r\nbrûlée – ½".encode("cp1252"))
    copy, changed = out / "ansi-copy.txt", out / "ansi-changed.txt"
    session(src, "ansi", [*save(copy), "x:review_all:alpha=beta", "waitjob", "press:Apply selected", "waitjob", *save(changed)])
    assert copy.read_bytes() == src.read_bytes()
    assert changed.read_bytes() == src.read_bytes().replace(b"alpha", b"beta"), changed.read_bytes()

src = out / "table.csv"
data = 'id,note,other\r\n"001","a\r\nb",\n\n002,"x""y"\r\n003, tail'
src.write_bytes(data.encode())
copy = out / "table-copy.csv"
changed = out / "table-changed.csv"
session(src, "csv", [*save(copy), "x:cell:1,0", "x:paste_cells:bad\tvalue\textra\toverflow", "waitjob",
                     "x:expect:cell:1,0=001", "press:Cancel paste", "expect:dirty=0",
                     "x:paste_cells:005\ttemporary", "waitjob", "press:Paste block", "expect:dirty=1",
                     "x:expect:cell:1,0=005", "undo",
                     "x:expect:cell:1,0=001", "x:cell:1,0", "x:paste_cells:009", *save(changed)])
assert copy.read_bytes() == src.read_bytes()
assert changed.read_bytes() == data.replace('"001"', '"009"').encode()
assert list(csv.reader(io.StringIO(changed.read_bytes().decode(), newline="")))[1] == ["009", "a\r\nb", ""]

session(src, "grid-undo", ["x:cell:1,0", "x:paste_cells:009", "expect:dirty=1",
                           "set:View as text=1", "waitjob", "set:View as text=0", "waitjob",
                           "undo", "expect:cell:1,0=001", "expect:dirty=0",
                           "redo", "expect:cell:1,0=009", "expect:dirty=1"])
session(src, "cut-failed-grid", ["x:cell:1,0", "ckey:x", "expect:dirty=0", "expect:cell:1,0=001"],
        clipboard_failure=True)
session(src, "raw-grid-undo", ["x:cell:1,0", "x:paste_cells:009", "set:View as text=1", "waitjob",
                               "ckey:a", "type:new,value", "set:View as text=0", "waitjob",
                               "expect:cell:0,0=new", "undo", "expect:cell:1,0=009",
                               "undo", "expect:cell:1,0=001", "expect:dirty=0",
                               "redo", "redo", "expect:cell:0,1=value"])
cut = out / "cut.txt"
cut.write_bytes(b"keep this selection")
session(cut, "cut-failed-text", ["ckey:a", "ckey:x", "skey:Delete", "expect:dirty=0",
                                  "expect:text~keep this selection"], clipboard_failure=True)
session(cut, "cut-and-undo", ["ckey:a", "ckey:x", "expect:dirty=1", "undo", "expect:dirty=0",
                               "expect:text~keep this selection"])

large = out / "sorting.csv"
with large.open("w", encoding="utf-8", newline="") as f:
    f.write("serial,name,kind,city,number,status\r\n")
    for i in range(100000, 0, -1):
        f.write(f"{i},Parcel{i:06d},Item,Mumbai,{i*17},Open\r\n")
log = session(large, "sort-memory", [
    "x:cell:1,0", "wait:400", "mem:initial", "press:Sort ascending", "waitjob",
    "expect:cell:1,0=1", "mem:sorted", "press:Sort descending", "waitjob",
    "expect:cell:1,0=100000", "mem:sorted2", "undo", "expect:cell:1,0=1",
    "undo", "expect:dirty=0", "redo", "expect:cell:1,0=1", "expect:cell:1,1=Parcel000001"])
memory = {k: float(v) for k, v in re.findall(r"mem (\w+): private ([0-9.]+) MB", log)}
print("sort private MB", memory, "delta", memory["sorted2"] - memory["initial"], flush=True)
assert memory["sorted2"] - memory["initial"] < 10, memory

ties = out / "stable.csv"
ties.write_bytes(b"rank,id\r\n3,A\r\n1,B\r\n3,C\r\n2,D\r\n,E\r\n")
stable = out / "stable-sorted.csv"
session(ties, "sort-stable", ["x:cell:1,0", "press:Sort ascending", "waitjob", "undo", "redo", *save(stable)])
assert stable.read_bytes() == b"rank,id\r\n1,B\r\n2,D\r\n3,A\r\n3,C\r\n,E\r\n"

for name, payload in [("invalid-utf", b"\xff\xfeA"), ("invalid-csv", b'id,"unfinished')]:
    src = out / (name + (".csv" if name.endswith("csv") else ".txt"))
    src.write_bytes(payload)
    session(src, name, save(out / name / ("copy" + src.suffix)), reject=True)

src = out / "oversize.csv"
with src.open("wb") as handle:
    handle.truncate((64 << 20) + 1)
session(src, "oversize", save(out / "oversize" / "copy.csv"), reject=True)

for ext, prefix, start, end in [("srt", "1", "00:00:01,000", "00:00:02,000"),
                                ("vtt", "WEBVTT\r\n\ncue-id", "00:00:01.000", "00:00:02.000")]:
    src = out / ("captions." + ext)
    copy = out / ("shifted." + ext)
    timing = start + " --> " + end
    original = prefix + "\r\n" + timing + "\nשלום\r\n"
    src.write_bytes(original.encode())
    session(src, ext, ["x:sub_shift=2", *save(copy)])
    shifted = start.replace("01", "03") + " --> " + end.replace("02", "04")
    assert copy.read_bytes() == original.replace(timing, shifted).encode(), ext

image = out / "oriented.jpg"
profile = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
im = Image.new("RGB", (400, 240), "orange")
exif = Image.Exif()
exif[274] = 6
im.save(image, icc_profile=profile, exif=exif)
session(image, "compact-tools", ["testsize:900,620", "expect:overflow", "snap:compact.png",
    "menu:Save options", "skey:F10", "expect:tool=Save options", "expect:overflow",
    "testsize:720,480", "menu:Background and padding", "skey:F10",
    "expect:tool=Background and padding", "expect:overflow", "snap:minimum.png"])
oriented = out / "oriented-copy.jpg"
annotated = out / "annotated.png"
cropped = out / "cropped.png"
session(image, "photo", [*save(oriented), "press:Draw", "drag:0.3,0.3,0.6,0.6",
                         *save(annotated), "tool:Select", "click:0.1,0.1", "press:Crop", "drag:0.01,0.01,0.25,0.25",
                         "key:Enter", *save(cropped)])
with Image.open(oriented) as im:
    assert im.size == (240, 400) and im.getexif().get(274, 1) == 1
    assert im.info.get("icc_profile") == profile
with Image.open(annotated) as im:
    assert im.size == (240, 400) and len(im.convert("RGB").getcolors(240 * 400)) > 1
with Image.open(cropped) as im:
    assert im.width < 240 or im.height < 400, im.size

writer = PdfWriter()
for i in range(120):
    writer.add_blank_page(width=300+i, height=600)
mixed = out / "mixed.pdf"
writer.write(mixed)
session(mixed, "render-budget", [
    step for i in range(1, 120, 3) for step in (f"x:page:{i}", "expect:render-budget")
] + ["wait:500", "expect:render-budget", "snap:after-jumps.png"])
arranged = out / "arranged.pdf"
session(mixed, "organize", ["x:page:118", "skey:End", "skey:Left", "x:rotate_right",
                            "x:move:1,3", *save(arranged)])
pages = PdfReader(arranged).pages
assert [int(p.mediabox.width) for p in pages] == [301, 302, 300, *range(303, 420)]
assert [i for i,p in enumerate(pages) if p.rotation == 90] == [117,118]

scan = out / "scan.pdf"
Image.new("RGB", (160, 90), "orange").save(scan, "PDF")
copy = out / "scan-copy.pdf"
session(scan, "scan", ["x:rotate_right", *save(copy)])
assert len(PdfReader(copy).pages[0].images) == 1 and PdfReader(copy).pages[0].rotation == 90
sample = fixtures / "docs" / "sample.pdf"
cover = out / "visual-cover.pdf"
log = session(sample, "cover", ["tool:Cover box", "drag:0.1,0.1,0.8,0.7", *save(cover)])
assert cover.exists() and "Couldn't save" not in log, log
expected = PdfReader(sample).pages[0].extract_text()
assert expected.strip() and PdfReader(cover).pages[0].extract_text() == expected

for name in ["password", "broken"]:
    session(fixtures / "docs" / (name + ".pdf"), name, save(out / name / "copy.pdf"), reject=True)
if len(sys.argv) > 4:
    signed = Path(sys.argv[4]).resolve()
    assert any(f.get("/FT") == "/Sig" and f.get("/V") for f in PdfReader(signed).get_fields().values())
    copy = out / "signed-copy.pdf"
    session(signed, "signed", ["x:rotate_right", *save(copy)])
    assert PdfReader(copy).pages[0].rotation == 90
def page_metadata(path):
    writer = PdfWriter()
    page = writer.add_blank_page(width=400, height=400)
    writer.add_metadata({"/Author": "QE-INFO-AUTHOR"})
    xmp = DecodedStreamObject()
    xmp.set_data(b'<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">'
                 b'<rdf:Description xmlns:pdf="http://ns.adobe.com/pdf/1.3/" pdf:Keywords="QE-PAGE-KEYWORD"/>'
                 b'</rdf:RDF></x:xmpmeta>')
    xmp[NameObject("/Type")] = NameObject("/Metadata")
    xmp[NameObject("/Subtype")] = NameObject("/XML")
    page[NameObject("/Metadata")] = writer._add_object(xmp)
    content = DecodedStreamObject()
    content.set_data(b"0 0 1 rg 20 20 50 50 re f\n")
    page[NameObject("/Contents")] = writer._add_object(content)
    writer.write(path)


tagged = out / "tagged.pdf"
cleared = out / "cleared.pdf"
preserved = out / "preserved.pdf"
page_metadata(tagged)
session(tagged, "preserve-properties", save(preserved))
session(tagged, "clear-properties", ["x:meta:remove=1", "expect:dirty=1", *save(cleared)])
for path, keep in ((tagged, True), (preserved, True), (cleared, False)):
    reader = PdfReader(path, strict=True)
    assert len(reader.pages) == 1
    page = reader.pages[0]
    assert (bool(reader.metadata) and reader.metadata.author == "QE-INFO-AUTHOR") == keep
    xml = page["/Metadata"].get_data() if "/Metadata" in page else b""
    assert (b"QE-PAGE-KEYWORD" in xml) == keep
    assert b"20 20 50 50 re f" in page.get_contents().get_data()
    if not keep:
        assert b"QE-PAGE-KEYWORD" not in path.read_bytes()
print("PASS editor preservation")
