"""A PDF with page labels is only saved as a copy, and says why; the question before replacing names what a rebuilt PDF loses.
Usage: python test-pdf-keeps.py <private Pluto.exe> <new output folder>"""
import io

import pymupdf

from text_checks import save, session


def pdf(labels):
    with pymupdf.open() as doc:
        for n in range(3): doc.new_page().insert_text((60, 60), f"page {n + 1}")
        if labels: doc.set_page_labels(labels)
        out = io.BytesIO(); doc.save(out); return out.getvalue()


turn = ["press:Right", "expect:dirty=1"]
plain = session("plain", pdf(None), [*turn, "x:review", "answer:cancel", "save", "expect:dirty=1"], "pdf")
assert 'dialog: "Replace the original?"' in plain and "page labels" not in plain, plain[-1500:]
for name, labels in (("roman", [{"startpage": 0, "prefix": "", "style": "r", "firstpagenum": 1}]),
                     ("later", [{"startpage": 0, "prefix": "", "style": "D", "firstpagenum": 1}, {"startpage": 2, "prefix": "A-", "style": "D", "firstpagenum": 1}])):
    log = session(name, pdf(labels), [*turn, "snap:panel.png", "describe:all", *save(name, "copy.pdf"), "expect:dirty=0"], "pdf")
    assert "page labels" in log and "Replace the original?" not in log, (name, log[-2500:])
print("PASS page labels")
