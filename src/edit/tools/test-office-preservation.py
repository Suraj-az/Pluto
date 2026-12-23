"""Run on Windows with python-docx, python-pptx, openpyxl, XlsxWriter and odfpy (test dependencies).
Usage: python test-office-preservation.py Pluto.exe new-output-folder [XlsxWriter-examples-vbaProject.bin]
"""
from hashlib import sha256
from pathlib import Path
import os
import struct
import subprocess
import sys
from xml.etree import ElementTree as ET
from zipfile import ZipFile

from docx import Document
from openpyxl import Workbook, load_workbook
from pptx import Presentation
from pptx.util import Inches
from odf.opendocument import OpenDocumentText, load
from odf.text import P, Span
from odf import teletype

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True, exist_ok=False)


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def run(label, src, steps):
    d = root / label
    d.mkdir()
    script = d / "steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    original = digest(src)
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{d}")
    subprocess.run([str(exe), "--snap", str(src), str(d / "host.png"), "--wait", "60000",
                    "--timeout", "60000"], env=env, timeout=60, check=True)
    log = (d / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert "FAIL" not in log and "unknown command" not in log, log
    assert digest(src) == original, src
    print(label, "source", original, flush=True)
    return log


def saved(path):
    return [f"saveas:{path}", "waitjob"]


def compressed(path, info):
    with path.open("rb") as f:
        f.seek(info.header_offset + 26)
        names, extras = struct.unpack("<HH", f.read(4))
        f.seek(names + extras, 1)
        return f.read(info.compress_size)


def compare(src, out, changed, added=()):
    with ZipFile(src) as original, ZipFile(out) as result:
        assert result.testzip() is None
        assert result.namelist() == original.namelist() + list(added)
        actual = {n for n in original.namelist() if original.read(n) != result.read(n)}
        assert actual == set(changed), (actual, changed)
        for n in set(original.namelist()) - actual:
            assert compressed(src, original.getinfo(n)) == compressed(out, result.getinfo(n)), n
        for n in actual | set(added):
            ET.fromstring(result.read(n))
        print(out.name, "changed", sorted(actual), "added", list(added))


def rewrite(src, dest, edits):
    with ZipFile(src) as original, ZipFile(dest, "w") as result:
        for info in original.infolist():
            data = edits.get(info.filename, original.read(info))
            if data is not None:
                result.writestr(info, data)
        for n, data in edits.items():
            if n not in original.namelist() and data is not None:
                result.writestr(n, data)


def edited(src, label, part, prop, count=1):
    target = root / (label + "-copy" + src.suffix)
    run(label, src, ["x:find=one two", "waitjob", f"expect:matches={count}", "x:replace=updated",
                     "x:replace_all", "waitjob", "x:Title=Example", *saved(target)])
    compare(src, target, [part, prop])
    return target


word = root / "word.docx"
doc = Document()
p = doc.add_paragraph()
p.add_run("one ").bold = True
p.add_run("two tail").italic = True
doc.save(word)
out = edited(word, "word", "word/document.xml", "docProps/core.xml")
doc = Document(out)
assert doc.core_properties.title == "Example"
assert doc.paragraphs[0].text == "updated tail"
assert doc.paragraphs[0].runs[0].bold and doc.paragraphs[0].runs[1].italic

excel = root / "sheet.xlsx"
book = Workbook()
book.active["A1"] = "one two"
book.active["A2"] = '="one two"'
book.save(excel)
out = edited(excel, "excel", "xl/worksheets/sheet1.xml", "docProps/core.xml", 2)
book = load_workbook(out)
assert book.properties.title == "Example" and book.active["A1"].value == "updated"
assert book.active["A2"].value == '="updated"'      # words in formulas are found too

slides = root / "slides.pptx"
deck = Presentation()
slide = deck.slides.add_slide(deck.slide_layouts[6])
p = slide.shapes.add_textbox(0, 0, Inches(3), Inches(1)).text_frame.paragraphs[0]
for text, bold in [("one ", True), ("two tail", False)]:
    r = p.add_run()
    r.text = text
    r.font.bold = bold
deck.save(slides)
out = edited(slides, "slides", "ppt/slides/slide1.xml", "docProps/core.xml")
deck = Presentation(out)
p = deck.slides[0].shapes[0].text_frame.paragraphs[0]
assert p.text == "updated tail" and p.runs[0].font.bold and not p.runs[1].font.bold
assert deck.core_properties.title == "Example"

odt = root / "text.odt"
doc = OpenDocumentText()
p = P()
p.addElement(Span(text="one "))
p.addElement(Span(text="two tail"))
doc.text.addElement(p)
from odf.dc import Title
doc.meta.addElement(Title(text="Before"))
doc.save(str(odt))
out = edited(odt, "odt", "content.xml", "meta.xml")
doc = load(str(out))
assert teletype.extractText(doc.text.getElementsByType(P)[0]) == "updated tail"
assert teletype.extractText(doc.meta.getElementsByType(Title)[0]) == "Example"

# Inert package markers exercise policy without loading or executing Office code.
for extension, marker in [("docm", "word/vbaProject.bin"), ("docx", "_xmlsignatures/sig1.xml")]:
    src = root / ("sensitive." + extension)
    target = root / ("fresh." + extension)
    occupied = root / ("occupied." + extension)
    occupied.write_bytes(b"keep existing destination")
    rewrite(word, src, {marker: b"inert test marker"})
    log = run("sensitive-" + extension, src, ["x:Title=Copy", "answer:replace", *saved(occupied),
                                               *saved(target)])
    assert "Choose a new file name" in log and occupied.read_bytes() == b"keep existing destination"
    compare(src, target, ["docProps/core.xml"])

# Sign the Word document body with a disposable key. A metadata-only edit must
# preserve the signed body and a valid package signature in the new destination.
signed = root / "signed-word.docx"
signed.write_bytes(word.read_bytes())
signer = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
          str(Path(__file__).with_name("office-sign-fixture.ps1"))]
subprocess.run([*signer, "-Path", str(signed)], timeout=30, check=True)
signed_copy = root / "signed-copy.docx"
occupied = root / "signed-occupied.docx"
occupied.write_bytes(b"keep")
log = run("signed-word", signed, ["x:Title=Copy", "answer:replace", *saved(occupied), *saved(signed_copy)])
assert "Choose a new file name" in log and occupied.read_bytes() == b"keep"
compare(signed, signed_copy, ["docProps/core.xml"])
subprocess.run([*signer, "-Path", str(signed_copy), "-Verify"], timeout=30, check=True)

# Nonstandard worksheet names must stay opaque even when they contain ordinary cell XML.
src = root / "custom.xlsx"
with ZipFile(excel) as archive:
    rewrite(excel, src, {"xl/worksheets/sheetBackup.xml": archive.read("xl/worksheets/sheet1.xml")})
edited(src, "custom", "xl/worksheets/sheet1.xml", "docProps/core.xml", 2)

# Save once, then undo and save another copy. The original package remains the basis for both.
first, second = root / "first.docx", root / "second.docx"
run("repeat", word, ["x:find=one two", "waitjob", "x:replace=new", "x:replace_all", "waitjob", *saved(first),
                     "undo", *saved(second)])
compare(word, first, ["word/document.xml"])
compare(word, second, [])
# Remove the two index registrations along with the metadata, then create it through Quick Edit.
import re
with ZipFile(word) as archive:
    types = re.sub(rb'<Override [^>]*PartName="/docProps/core\.xml"[^>]*/>', b'', archive.read('[Content_Types].xml'))
    rels = re.sub(rb'<Relationship [^>]*Target="docProps/core\.xml"[^>]*/>', b'', archive.read('_rels/.rels'))
missing = root / "missing.docx"
rewrite(word, missing, {"docProps/core.xml": None, "[Content_Types].xml": types, "_rels/.rels": rels})
restored = root / "restored.docx"
run("register", missing, ["x:Title=Restored", *saved(restored)])
compare(missing, restored, ["[Content_Types].xml", "_rels/.rels"], ["docProps/core.xml"])
assert Document(restored).core_properties.title == "Restored"
for name, replacements in [("absent-index", {"_rels/.rels": None}), ("dangling-index", {"docProps/core.xml": None})]:
    src = root / (name + ".docx")
    rewrite(missing if name == "absent-index" else word, src, replacements)
    target = root / (name + "-copy.docx")
    log = run(name, src, ["x:Title=Rejected", *saved(target)])
    assert not target.exists() and "Couldn't save" in log, log

doc = Document()
doc.sections[0].header.paragraphs[0].add_run("one two")
header = root / "header.docx"
doc.save(header)
out = edited(header, "header", "word/header1.xml", "docProps/core.xml")
assert Document(out).sections[0].header.paragraphs[0].text == "updated"

deck = Presentation()
slide = deck.slides.add_slide(deck.slide_layouts[6])
slide.notes_slide.notes_text_frame.text = "one two"
notes = root / "notes.pptx"
deck.save(notes)
out = edited(notes, "notes", "ppt/notesSlides/notesSlide1.xml", "docProps/core.xml")
assert Presentation(out).slides[0].notes_slide.notes_text_frame.text == "updated"

import xlsxwriter
shared = root / "shared.xlsx"
with xlsxwriter.Workbook(shared) as workbook:
    worksheet = workbook.add_worksheet()
    worksheet.write_rich_string("A1", workbook.add_format({"bold": True}), "one ", "two tail")
out = root / "shared-copy.xlsx"
run("shared", shared, ["x:find=one two", "expect:matches=1", "x:replace=updated", "x:replace_all", *saved(out)])
compare(shared, out, ["xl/worksheets/sheet1.xml", "xl/sharedStrings.xml"])
with ZipFile(out) as archive:
    assert b"tail" not in archive.read("xl/sharedStrings.xml")   # words that are gone don't stay behind
assert load_workbook(out).active["A1"].value == "updated tail"
if len(sys.argv) == 4:
    # Use the example from the XlsxWriter 3.3.5 source distribution, as inert data.
    project = Path(sys.argv[3]).resolve(strict=True)
    assert digest(project) == "0ced1464b3677e98f5e3a8c5d80135e18dc98dca39299f1a8cfd2a00999fbf9f"
    macro = root / "macro.xlsm"
    with xlsxwriter.Workbook(macro) as book:
        book.add_worksheet().write("A1", "macro fixture")
        book.set_properties({"title": "Original"})
        assert book.add_vba_project(str(project)) == 0
    target = root / "macro-copy.xlsm"
    occupied = root / "macro-occupied.xlsm"
    occupied.write_bytes(b"keep")
    log = run("macro-workbook", macro, ["x:Title=Copy", "answer:replace", *saved(occupied), *saved(target)])
    assert "Choose a new file name" in log and occupied.read_bytes() == b"keep"
    compare(macro, target, ["docProps/core.xml"])
    with ZipFile(target) as archive:
        assert archive.read("xl/vbaProject.bin") == project.read_bytes()
    assert load_workbook(target, keep_vba=True).properties.title == "Copy"
else:
    print("SKIPPED real VBA fixture (supply XlsxWriter example for acceptance)")
print("PASS Office package preservation")
