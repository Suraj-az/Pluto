"""Needs python-docx, odfpy, openpyxl, python-pptx and psutil on Windows."""
import re

from docx import Document
from odf.opendocument import OpenDocumentText
from odf.text import H, P
from openpyxl import Workbook
from pptx import Presentation

from office_checks import root, run


def check(label, src, steps, expected):
    log = run(label, src, ["x:navigator", "snap:reader.png", *steps, "expect:dirty=0"])
    rows = re.findall(r"passages=\d+.*", log)
    assert len(rows) == len(expected) and all(want in row for row, want in zip(rows, expected)), (rows, expected)


word = Document()
word.add_paragraph(" ")
word.add_heading("Service agreement", 1)
word.add_paragraph("The museum will open at 10 am on Saturday and Sunday.")
word.add_paragraph("Media enquiries can be sent to the gallery team.")
word.add_heading("Exhibits", 1)
for i in range(8000):
    word.add_paragraph(f"Exhibit {i} · Sculpture, drawings and other works on loan")
word.save(root/"long.docx")
check("long", root/"long.docx", ["key:Down", "x:navigator", "press:Next", "x:navigator",
      "key:End", "x:navigator", "key:Home", "x:navigator", "ckey:F", "snap:find.png",
      "set:View=Properties", "snap:properties.png", "set:View=Read", "testsize:820,550",
      "theme:light", "wait:200", "snap:compact.png", "x:navigator"],
      ["Service agreement", "museum", "Exhibits", "Exhibit 7999", "Service agreement", "Service agreement"])

odt = OpenDocumentText()
odt.text.addElement(H(outlinelevel=1, text="Invitations"))
odt.text.addElement(P(text="Bring a friend."))
odt.text.addElement(H(outlinelevel=1, text="Agenda"))
odt.save(str(root/"plan.odt"))
check("odt", root/"plan.odt", ["press:Next", "x:navigator", "key:Up", "x:navigator"],
      ["Invitations", "Agenda", "Bring a friend"])

deck = Presentation()
for text in ("First in package", "First on screen"):
    slide = deck.slides.add_slide(deck.slide_layouts[0])
    slide.shapes.title.text = text
ids = deck.slides._sldIdLst
ids.insert(0, ids[-1])
deck.save(root/"slides.pptx")
check("slides", root/"slides.pptx", ["press:Next", "x:navigator"],
      ["Slide 1 | First on screen", "Slide 2 | First in package"])

book = Workbook()
book.active.title = "Profit & loss"
book.active["A1"] = "March"
book.create_sheet("Overview")["B2"] = "Summary"
book.save(root/"book.xlsx")
check("book", root/"book.xlsx", ["key:End", "x:navigator"],
      ["Profit & loss | March", "Overview | Summary"])

for ext, obj in [("docx", Document()), ("odt", OpenDocumentText()), ("xlsx", Workbook()), ("pptx", Presentation())]:
    src = root/("blank." + ext)
    obj.save(str(src))
    check("empty-" + ext, src, ["key:End", "key:Down", "key:Home"],
          ["No inline text" if ext == "xlsx" else "passages=0"])
print("PASS Office outline, reading order, navigation, original hashes and timestamps")
