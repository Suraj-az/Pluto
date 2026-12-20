"""Disposable protected and damaged packages, no external applications."""
import re
import stat
from xml.etree import ElementTree as ET
from zipfile import ZipFile

from docx import Document
from docx.opc.constants import RELATIONSHIP_TYPE as RT
from odf.opendocument import OpenDocumentText
from odf.text import P
from openpyxl import Workbook
from pptx import Presentation

from office_checks import root, run


def mutate(source, name, changes):
    path = root/(name + source.suffix)
    with ZipFile(source) as original, ZipFile(path, "w") as dest:
        for info in original.infolist():
            data = original.read(info)
            if info.filename in changes:
                data = changes[info.filename](data)
            dest.writestr(info, data)
    return path


def save(target):
    return [f"saveas:{target}", "waitjob"]


def blocked(name, path):
    output = root/("blocked-" + name + path.suffix)
    log = run(name, path, ["x:policy", "x:Title=Edit", "snap:readonly.png", *save(output), "expect:dirty=0"])
    assert "Protected document" in log and not output.exists(), log


doc = Document()
doc.add_paragraph("A small document with a link")
doc.part.relate_to("https://example.invalid/document", RT.HYPERLINK, is_external=True)
word = root/"report.docx"
doc.save(word)
protected = mutate(word, "proof", {"word/settings.xml": lambda x: x.replace(b"</w:settings>",
    b'<w:documentProtection w:edit="readOnly" w:enforcement="1"/></w:settings>')})
blocked("word", protected)

book = Workbook()
book.active["A1"] = "Hello"
book.active.protection.sheet = True
book.save(root/"locked.xlsx")
blocked("excel", root/"locked.xlsx")

deck = Presentation()
deck.slides.add_slide(deck.slide_layouts[6])
deck.save(root/"slides.pptx")
locked = mutate(root/"slides.pptx", "locked", {"ppt/presentation.xml": lambda x: x.replace(
    b"</p:presentation>", b"<p:modifyVerifier/></p:presentation>")})
blocked("slides", locked)

odt = OpenDocumentText()
odt.text.addElement(P(text="Hello"))
odt.save(str(root/"text.odt"))
locked = mutate(root/"text.odt", "locked", {"content.xml": lambda x: x.replace(
    b"<text:p>", b'<text:section text:protected="true"><text:p>').replace(b"</text:p>", b"</text:p></text:section>")})
blocked("odt", locked)

root_rels = "_rels/.rels"
for name, change in [
        ("wrong-owner", lambda x: x.replace(b'word/document.xml', b'word/styles.xml')),
        ("missing", lambda x: x.replace(b'word/document.xml', b'word/gone.xml')),
        ("outside", lambda x: x.replace(b'word/document.xml', b'../word/document.xml')),
        ("broken", lambda x: x[:-8]),
        ("duplicate", lambda x: re.sub(rb'Id="[^"]+"', b'Id="rSame"', x))]:
    damaged = mutate(word, name, {root_rels: change})
    target = root/("result-" + name + ".docx")
    target.write_bytes(b"previous bytes")
    log = run(name, damaged, ["x:Title=New", "answer:replace", *save(target), "expect:dirty=1"])
    assert "Could not verify _rels/.rels" in log and target.read_bytes() == b"previous bytes", log

damaged = mutate(root/"text.odt", "invalid-manifest", {"META-INF/manifest.xml":
    lambda x: x.replace(b"content.xml", b"absent.xml")})
output = root/"damaged-copy.odt"
log = run("manifest", damaged, ["x:Title=New", *save(output)])
assert "Could not verify META-INF/manifest.xml" in log and not output.exists()

word.chmod(stat.S_IREAD)
occupied = root/"occupied.docx"
occupied.write_bytes(b"occupied")
copy = root/"safe.docx"
try:
    log = run("readonly", word, ["x:policy", "x:Title=New", "answer:replace", *save(occupied),
              "snap:review.png", *save(copy)])
    assert "original file is read-only" in log and "Choose a new file name" in log
    assert occupied.read_bytes() == b"occupied" and Document(copy).core_properties.title == "New"
    with ZipFile(copy) as a, ZipFile(word) as b:
        assert a.testzip() is None
        for name in a.namelist():
            if name.endswith(".rels"):
                assert a.read(name) == b.read(name)
                ET.fromstring(a.read(name))
finally:
    word.chmod(stat.S_IWRITE)
unlocked = Workbook()
unlocked.active["B4"] = "Inline label"
unlocked.save(root/"labels.xlsx")
text = root/"labels.txt"
run("inline", root/"labels.xlsx", [*save(text)])
assert "Inline label" in text.read_text(encoding="utf-8-sig")
print("PASS protection, corrupt relationships, external links, manifests and read-only copies")
