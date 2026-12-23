"""Answers in a form stay visible and searchable in every copy Pluto makes, for other readers too.
Usage: python test-pdf-forms.py <private Pluto.exe> <new output folder>"""
import re

import numpy as np
import pymupdf
from pypdf import PdfReader

from audio_checks import root, session


def form(name, drawn=True):
    """A text answer, a tick and a choice on page 1, a link on page 2, an answer on turned page 3"""
    path = root / name
    with pymupdf.open() as doc:
        for _ in range(3): doc.new_page(width=420, height=400)
        first, second, third = doc[0], doc[1], doc[2]
        for i, (kind, value) in enumerate(((pymupdf.PDF_WIDGET_TYPE_TEXT, "FilledAnswer"), (pymupdf.PDF_WIDGET_TYPE_CHECKBOX, True), (pymupdf.PDF_WIDGET_TYPE_COMBOBOX, "SecondChoice"))):
            w = pymupdf.Widget(); w.field_name, w.field_type, w.rect = f"field{i}", kind, pymupdf.Rect(60, 60 + 60 * i, 260, 84 + 60 * i)
            if kind == pymupdf.PDF_WIDGET_TYPE_COMBOBOX: w.choice_values = ["FirstChoice", "SecondChoice"]
            w.field_value = value; first.add_widget(w)
        first.insert_link({"kind": pymupdf.LINK_URI, "uri": "https://example.com/help", "from": pymupdf.Rect(300, 20, 400, 40)})
        second.insert_text((60, 60), "Terms"); second.insert_link({"kind": pymupdf.LINK_URI, "uri": "https://example.com/terms", "from": pymupdf.Rect(50, 40, 120, 70)})
        w = pymupdf.Widget(); w.field_name, w.field_type, w.field_value, w.rect = "last", pymupdf.PDF_WIDGET_TYPE_TEXT, "TurnedAnswer", pymupdf.Rect(60, 200, 260, 224); third.add_widget(w); third.set_rotation(90)
        if not drawn:   # some programs store the answer only and leave drawing it to the reader
            for x in range(1, doc.xref_length()):
                text = doc.xref_object(x, compressed=True)
                if "/Subtype/Widget" in text and "/AS" not in text: doc.update_object(x, re.sub(r"/AP<<.*?>>", "", text))
            root_ = doc.pdf_catalog(); fields = re.search(r"/Fields\[[^]]*\]", doc.xref_object(root_, compressed=True) + "".join(doc.xref_object(x, compressed=True) for x in range(1, doc.xref_length())))[0]
            doc.xref_set_key(root_, "AcroForm", f"<<{fields}/NeedAppearances true/DA(/Helv 0 Tf 0 g)/DR<</Font<</Helv<</Type/Font/Subtype/Type1/BaseFont/Helvetica/Encoding/WinAnsiEncoding>>>>>>>>")
        doc.save(path)
    return path


def pictures(path):
    with pymupdf.open(path) as doc: return [np.frombuffer((p := page.get_pixmap(alpha=False)).samples, np.uint8).reshape(p.height, p.width, 3).astype(int) for page in doc]


def words(path):
    with pymupdf.open(path) as doc: here = [set(p.get_text().split()) for p in doc]
    return here, [set(re.findall(r"\w+", p.extract_text())) for p in PdfReader(path).pages]


src = form("form.pdf"); copy, turned = root / "copy.pdf", root / "turned.pdf"
session(src, "copy", ["x:cover:2,200,200,240,240", f"saveas:{copy}", "waitjob"])
for reader in words(copy): assert {"FilledAnswer", "SecondChoice"} <= reader[0] and "Terms" in reader[1] and "TurnedAnswer" in reader[2], reader
for i, (a, b) in enumerate(zip(pictures(src), pictures(copy))): assert i == 1 or np.abs(a - b).max() == 0, (i, np.abs(a - b).mean())
with pymupdf.open(copy) as doc: assert [l["uri"] for l in doc[1].get_links()] == ["https://example.com/terms"], "the link on a page without fields is lost"
with pymupdf.open(copy) as doc: assert [(l["uri"], l["from"]) for l in doc[0].get_links()] == [("https://example.com/help", pymupdf.Rect(300, 20, 400, 40))], doc[0].get_links()
session(src, "turned", ["x:rotate_all_right", f"saveas:{turned}", "waitjob"])
for a, b in zip(pictures(src), pictures(turned)): assert np.abs(np.rot90(a, -1) - b).mean() < .6, np.abs(np.rot90(a, -1) - b).mean()
bare, out = form("bare.pdf", drawn=False), root / "bare copy.pdf"
session(bare, "bare", ["x:rotate_all_right", f"saveas:{out}", "waitjob"])
for reader in words(out): assert {"FilledAnswer", "SecondChoice"} <= reader[0] and "TurnedAnswer" in reader[2], reader
print("PASS form answers in copies, turned pages, undrawn answers, links on other pages")
