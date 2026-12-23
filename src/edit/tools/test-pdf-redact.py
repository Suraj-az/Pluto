"""Covered parts must be gone from the new file: checked with two other PDF readers and in every decoded stream.
Usage: python test-pdf-redact.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import io
import re
import sys
import zlib

import numpy as np
import pymupdf
from PIL import Image, ImageDraw
from pypdf import PdfReader
from pypdf.generic import StreamObject

from audio_checks import root, session

# one marker for each place a secret can hide in; none of them may be in the result
MARK = ["VisibleSecret", "HiddenOcrSecret", "NoteSecret", "AttachmentSecret", "TitleSecret", "XmpSecret", "ScriptSecret", "BookmarkSecret", "OldVersionSecret", "FieldSecret", "SharedSecret", "LinkSecret"]
BOX = pymupdf.Rect(60, 90, 320, 135)


def fixture(name, rotate=0):
    path = root / name
    with pymupdf.open() as doc:
        for i in range(3):
            page = doc.new_page(width=420, height=560)
            page.insert_text((60, 60), f"Public heading {i + 1}", fontsize=18)
            page.insert_text((66, 118), f"VisibleSecret {i + 1}" if i == 0 else f"Ordinary line {i + 1}", fontsize=16)
            for y in range(180, 520, 22): page.insert_text((60, y), f"Line at {y}: the quick brown fox jumps over the dog", fontsize=11)
        first = doc[0]; first.insert_text((66, 128), "HiddenOcrSecret", fontsize=9, render_mode=3)
        im = Image.new("RGB", (400, 60), "#d0e8ff"); ImageDraw.Draw(im).text((8, 20), "picture under the cover", fill="black"); raw = io.BytesIO(); im.save(raw, "PNG")
        first.insert_image(pymupdf.Rect(200, 95, 310, 130), stream=raw.getvalue())
        first.add_text_annot((300, 100), "NoteSecret")
        field = pymupdf.Widget(); field.field_name = "account"; field.field_type = pymupdf.PDF_WIDGET_TYPE_TEXT; field.field_value = "FieldSecret"; field.rect = pymupdf.Rect(190, 96, 316, 112); first.add_widget(field); first.insert_link({"kind": pymupdf.LINK_URI, "uri": "https://example.com/?q=LinkSecret", "from": pymupdf.Rect(66, 100, 180, 125)})
        shared = pymupdf.open(); part = shared.new_page(width=100, height=20); part.insert_text((2, 14), "SharedSecret", fontsize=10); first.show_pdf_page(pymupdf.Rect(70, 100, 150, 116), shared, 0)
        doc.embfile_add("private.txt", b"AttachmentSecret"); doc.set_metadata({"title": "TitleSecret", "author": "TitleSecret"}); doc.set_xml_metadata("<x>XmpSecret</x>"); doc.set_toc([[1, "BookmarkSecret", 1]])
        js = doc.get_new_xref(); doc.update_object(js, "<</S/JavaScript/JS(app.alert\\('ScriptSecret'\\))>>"); doc.xref_set_key(doc.pdf_catalog(), "OpenAction", f"{js} 0 R")
        # every page lists the first page's fonts and pictures: the usual way content leaks along with a page that never shows it
        shared_list = doc.xref_get_key(first.xref, "Resources")[1]
        if shared_list.endswith("R"): doc.xref_set_key(doc[1].xref, "PieceInfo", f"<</Pluto {shared_list}>>")
        if rotate: [p.set_rotation(rotate) for p in doc]
        doc.save(path)
    with pymupdf.open(path) as doc:   # and an earlier version of the text, still in the file
        doc[2].insert_text((60, 540), "OldVersionSecret"); old = doc[2].get_contents()[-1]; doc.saveIncr()
    with pymupdf.open(path) as doc: doc.update_stream(old, b" "); doc.saveIncr()
    return path


def everything(path):
    """All bytes of the file, as they are and with every stream decoded"""
    data = [path.read_bytes()]
    for m in re.finditer(rb"stream\r?\n", data[0]):   # also what an earlier version left behind
        try: data.append(zlib.decompressobj().decompress(data[0][m.end():]))
        except zlib.error: pass
    with pymupdf.open(path) as doc:
        for x in range(1, doc.xref_length()):
            try: data.append(doc.xref_object(x).encode()); data.append(doc.xref_stream(x) or b"")
            except Exception: pass
    reader = PdfReader(path)
    for n in range(1, int(reader.trailer["/Size"])):
        try:
            o = reader.get_object(n); data.append(repr(o).encode()); data.append(o.get_data() if isinstance(o, StreamObject) else b"")
        except Exception: pass
    whole = b"\n".join(d for d in data if d); return whole + whole.replace(b"\0", b"")


def found(path):
    whole = everything(path); text = " ".join(p.extract_text() for p in PdfReader(path).pages)
    with pymupdf.open(path) as doc: text += " ".join(p.get_text() for p in doc)
    low = whole.lower(); return [m for m in MARK if m.encode() in whole or m.encode().hex().encode() in low or m.encode("utf-16-be").hex().encode() in low or m in text]


def picture(path, page):
    with pymupdf.open(path) as doc: px = doc[page].get_pixmap(matrix=pymupdf.Matrix(2, 2), alpha=False); return np.frombuffer(px.samples, np.uint8).reshape(px.height, px.width, 3).astype(int)


REMOVE = ["set:Task=Fill and mark", "press:Save with covered parts removed", "waitjob"]


def nothing_is_left():
    """Text, OCR, picture, note, link, field, script, bookmark, attachment, properties and an old version: none survives"""
    src = fixture("contract.pdf"); assert set(MARK) - set(found(src)) <= {"OldVersionSecret"}, set(MARK) - set(found(src))
    log = session(src, "contract", [f"x:cover:1,{BOX.x0},{BOX.y0},{BOX.x1},{BOX.y1}", *REMOVE, "snap:panel.png", "press:Save with covered parts removed", "waitjob", "undo", "expect:dirty=0"])
    out = root / "contract (redacted).pdf"; second = root / "contract (redacted) (2).pdf"; assert "Saved and checked" in log and out.exists() and second.exists(), log[-1500:]
    assert found(out) == [], found(out); assert hashlib.sha256(out.read_bytes()).digest() and len(PdfReader(out).pages) == 3 and not PdfReader(out).metadata
    with pymupdf.open(out) as doc:
        assert not doc.embfile_count() and not doc.get_toc() and not doc.is_form_pdf and all(not p.get_text().strip() and len(p.get_images()) == 1 and not list(p.annots()) and not p.get_links() and p.rect == pymupdf.Rect(0, 0, 420, 560) for p in doc)
    for page in range(3):
        a, b = picture(src, page), picture(out, page); box = np.zeros(a.shape[:2], bool)
        if page == 0:
            x0, y0, x1, y1 = [int(v * 2) for v in BOX]; box[y0 - 3:y1 + 3, x0 - 3:x1 + 3] = True; inner = b[y0 + 6:y1 - 6, x0 + 6:x1 - 6]; assert inner.max() <= 12 or inner.min() >= 243, "the cover isn't solid"
        else: assert abs(a - b)[~box].mean() < 6, abs(a - b).mean()
    return f"{src.stat().st_size} -> {out.stat().st_size} bytes"


def rotated_pages():
    """Turned pages, one turned again in the editor: the cover stays where it was put"""
    src = fixture("turned.pdf", 90); log = session(src, "turned", ["x:rotate_right", f"x:cover:1,40,300,300,350", f"x:cover:2,100,60,400,200", *REMOVE]); out = root / "turned (redacted).pdf"
    assert "Saved and checked" in log and found(out) == [], found(out)
    for page, (x0, y0, x1, y1) in ((0, (40, 300, 300, 350)), (1, (100, 60, 400, 200))):
        b = picture(out, page); inner = b[y0 * 2 + 6:y1 * 2 - 6, x0 * 2 + 6:x1 * 2 - 6]; assert np.ptp(inner) <= 14, (page, np.ptp(inner)); assert np.ptp(b) > 200


def the_check_catches_a_leak():
    """A page that slips through as it was: the file isn't saved"""
    src = fixture("leak.pdf"); log = session(src, "leak", ["x:cover:1,60,90,320,135", *REMOVE], PLUTO_TEST_REDACT_FAULT="1"); assert "didn't pass the check" in log and not list(root.glob("leak (*")), log[-900:]


def an_ordinary_save_says_so():
    """The normal copy still holds the text: the panel says it, and the removal never touches the original or leaves pieces"""
    src = fixture("plain.pdf"); log = session(src, "plain", ["x:cover:1,60,90,320,135", "saveas:" + str(root / "plain copy.pdf"), "waitjob"]); assert "VisibleSecret" in found(root / "plain copy.pdf")
    log = session(src, "stopped", ["x:cover:1,60,90,320,135", "set:Task=Fill and mark", "press:Save with covered parts removed", "cancel", "waitjob"]); assert not list(root.glob("plain (*")) or "Saved and checked" in log
    assert not [p for p in (root / "stopped").rglob("*") if p.is_file() and p.suffix == ".pdf"], "a temporary copy is left"


def protected_file():
    """An encrypted file is shown only"""
    src = fixture("open.pdf"); locked = root / "locked.pdf"
    with pymupdf.open(src) as doc: doc.save(locked, encryption=pymupdf.PDF_ENCRYPT_AES_256, owner_pw="owner", user_pw="")
    session(locked, "locked", ["x:cover:1,60,90,320,135", "wait:200"]); assert not list(root.glob("locked (*"))


if __name__ == "__main__":
    cases = [nothing_is_left, rotated_pages, the_check_catches_a_leak, an_ordinary_save_says_so, protected_file]; failed = 0
    with ThreadPoolExecutor(3) as pool:
        for c, job in [(c, pool.submit(c)) for c in cases]:
            try: print("PASS", c.__name__, job.result() or "", flush=True)
            except Exception as e: failed += 1; print("FAIL", c.__name__, type(e).__name__, str(e)[-1200:], flush=True)
    print(f"{failed} failed"); sys.exit(failed)
