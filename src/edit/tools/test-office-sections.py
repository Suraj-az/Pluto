"""Local Quick Edit tests with Word and ODT fixtures. Requires the Office test environment."""
from zipfile import ZipFile
from xml.etree import ElementTree as ET
from docx import Document
from docx.oxml import parse_xml
from docx.oxml.ns import nsdecls
from docx.opc.constants import RELATIONSHIP_TYPE as RT
from odf.opendocument import OpenDocumentText, load
from odf import text, style, teletype
from office_checks import root, run


def save(name):
    return [f"saveas:{root/name}", "waitjob"]


def section(label):
    return ["set:Section=" + label, "waitjob", "x:navigator"]


def correct(value):
    return ["press:Correct passage", "x:correction=" + value, "press:Apply correction", "waitjob"]


def parts(source):
    with ZipFile(source) as z:
        assert z.testzip() is None
        return {k: z.read(k) for k in z.namelist()}


def compare(before, name, expected):
    after = parts(root/name)
    assert before.keys() == after.keys()
    diff = {k for k in after if before[k] != after[k]}
    assert diff == expected, (name, diff)
    for k in diff:
        ET.fromstring(after[k])
    return after


doc = Document()
p = doc.add_paragraph()
p.add_run("Opening ").bold = True
p.add_run("musem").italic = True
p.add_run(" today.").underline = True
doc.add_paragraph("Same text", "List Bullet")
doc.add_paragraph("Before\tAfter")
doc.add_paragraph("اتجاه الكتابة")
doc.sections[0].header.paragraphs[0].text = "Same text"
doc.sections[0].footer.paragraphs[0].text = "Same text"
link = doc.part.relate_to("https://example.invalid/unchanged", RT.HYPERLINK, is_external=True)
p = doc.add_paragraph()
p._p.append(parse_xml(f'<w:hyperlink {nsdecls("w","r")} r:id="{link}"><w:r><w:t>Link label</w:t></w:r></w:hyperlink>'))
for snippet in [
    '<w:fldSimple w:instr="DATE"><w:r><w:t>Locked date</w:t></w:r></w:fldSimple>',
    '<w:r><w:fldChar w:fldCharType="begin"/></w:r><w:r><w:instrText>PAGE</w:instrText></w:r>'
    '<w:r><w:fldChar w:fldCharType="separate"/></w:r><w:r><w:t>Locked result</w:t></w:r>'
    '<w:r><w:fldChar w:fldCharType="end"/></w:r>',
    '<w:ins w:id="1" w:author="Editor"><w:r><w:t>Locked insertion</w:t></w:r></w:ins>',
    '<w:smartTag w:uri="urn:example" w:element="token"><w:r><w:t>Locked special</w:t></w:r></w:smartTag>'
]:
    p = doc.add_paragraph()
    p._p.append(parse_xml(f'<w:p {nsdecls("w")}>{snippet}</w:p>')[0] if "Locked result" not in snippet else
                parse_xml(f'<w:hyperlink {nsdecls("w")}>{snippet}</w:hyperlink>'))
source = root/"report.docx"
doc.save(source)
before = parts(source)
header = "word/header1.xml"
footer = "word/footer1.xml"
body = "word/document.xml"

log = run("word", source, [*section("Headers"), "snap:headers.png",
    "press:Correct passage", "type:Revised header", "key:Enter", "waitjob", "x:navigator", *save("header.docx"),
    "undo", "waitjob", *save("back.docx"), "redo", "waitjob", *section("Footers"),
    *correct("  New footer"), *save("both.docx"), *section("Body"), "press:Correct passage", "snap:edit.png",
    "x:correction=Opening museum today.", "key:Enter", "waitjob", *save("body.docx"),
    "set:Passage=5", "x:navigator", *correct("اتجاه النص"), *save("rtl.docx"),
    "set:Passage=6", "x:navigator", *correct("Link text"), *save("link.docx")])
assert "Revised header" in log and "Link label" in log and "اتجاه الكتابة" in log, log[-1500:]
assert compare(before, "header.docx", {header})[header] == before[header].replace(b"Same text", b"Revised header")
compare(before, "back.docx", set())
after = compare(before, "both.docx", {header, footer})
assert b'xml:space="preserve">  New footer' in after[footer]
after = compare(before, "body.docx", {header, footer, body})
assert after[body] == before[body].replace(b"musem", b"museum")
reopened = Document(root/"body.docx")
assert reopened.paragraphs[0].text == "Opening museum today."
assert reopened.paragraphs[0].runs[1].italic and reopened.paragraphs[0].runs[2].underline
assert reopened.paragraphs[2].text == "Before\tAfter"
after = compare(before, "link.docx", {header, footer, body})
assert after[body] == before[body].replace(b"musem", b"museum").replace(
    "اتجاه الكتابة".encode(), "اتجاه النص".encode()).replace(b"Link label", b"Link text")

log = run("scoped", source, ["x:find=Same text", "waitjob", "expect:matches=3", *section("Headers"),
    "expect:matches=1", "x:replace=Header only", "press:Replace all (1)", "waitjob", *save("scoped.docx"),
    *section("Body"), "x:find=Locked", "waitjob", "x:results", "snap:locked.png",
    "x:replace=Wrong", "x:replace_all", "waitjob", *save("locked.docx")])
assert "4 read-only" in log, log[-1500:]
assert compare(before, "locked.docx", {header})[header] == before[header].replace(b"Same text", b"Header only")
run("cancel", source, ["press:Correct passage", "type:discard", "key:Escape", "expect:dirty=0",
    *section("Body"), "x:find=BeforeAfter", "waitjob", "expect:matches=0", *save("cancel.docx")])
compare(before, "cancel.docx", set())

doc = OpenDocumentText()
layout = style.PageLayout(name="pm1")
doc.automaticstyles.addElement(layout)
master = style.MasterPage(name="Standard", pagelayoutname=layout)
for tag in (style.Header, style.Footer):
    block = tag()
    block.addElement(text.P(text="Shared"))
    master.addElement(block)
doc.masterstyles.addElement(master)
doc.text.addElement(text.P(text="Shared"))
p = text.P(text="Left")
p.addElement(text.Tab())
p.addText("Right")
doc.text.addElement(p)
p = text.P(text="Main")
note = text.Note(noteclass="footnote", id="ftn1")
note.addElement(text.NoteCitation(text="1"))
nb = text.NoteBody()
nb.addElement(text.P(text="Check note"))
note.addElement(nb)
p.addElement(note)
doc.text.addElement(p)
p = text.P()
p.addElement(text.PageNumber(text="Field value", selectpage="current"))
doc.text.addElement(p)
source = root/"memo.odt"
doc.save(str(source))
before = parts(source)
log = run("odt", source, [*section("Headers"), *correct("Changed"), *save("header.odt"),
    *section("Notes"), "snap:notes.png", *correct("Checked note"), *section("Body"),
    *correct("  Exact  spacing"), *save("notes.odt"), "x:find=LeftRight", "waitjob", "expect:matches=0",
    "x:find=Field value", "waitjob", "x:results"])
assert "1 read-only" in log and "Note | Check note" in log, log[-1700:]
assert compare(before, "header.odt", {"styles.xml"})["styles.xml"] == before["styles.xml"].replace(b"Shared", b"Changed", 1)
after = compare(before, "notes.odt", {"styles.xml", "content.xml"})
assert b"Checked note" in after["content.xml"] and b"<text:tab" in after["content.xml"]
reopened = load(str(root/"notes.odt"))
assert teletype.extractText(reopened.text.getElementsByType(text.P)[0]) == "  Exact  spacing"
print("PASS scoped DOCX and ODT, styled correction, RTL, links, whitespace, protected ranges, notes and cancellation")
