"""Word, OpenDocument, rich text and slides: content, formatting, selection, find, links, charts and damaged files, without Office.

    python tools/test-documents.py <Pluto.exe> <new work folder>

Every sample is made here (python-docx, python-pptx, odfpy, Pillow).
"""
import argparse, concurrent.futures, hashlib, os, re, subprocess, sys, zipfile
from pathlib import Path

import docx, pptx
from docx.shared import Pt, RGBColor, Inches
from odf import draw, opendocument, style, table, text as otext
from PIL import Image
from pptx.chart.data import CategoryChartData, XyChartData
from pptx.enum.chart import XL_CHART_TYPE
from pptx.enum.shapes import MSO_SHAPE
from pptx.enum.text import PP_ALIGN


def swap(src, dst, edit):
    """a copy of a package with parts changed: edit(name, bytes) -> bytes or None"""
    with zipfile.ZipFile(src) as z, zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as o:
        for i in z.infolist():
            b = edit(i.filename, z.read(i))
            if b is not None: o.writestr(i.filename, b)


def samples(d, work):
    pic = work / "red.png"
    Image.new("RGB", (300, 200), (220, 30, 40)).save(pic)

    w = docx.Document()
    w.core_properties.title = "Yearly report"; w.core_properties.author = "Test author"
    w.add_heading("Yearly report", 0)
    w.add_heading("Größe und 世界", 1)
    p = w.add_paragraph("Plain, ")
    r = p.add_run("bold red"); r.bold = True; r.font.color.rgb = RGBColor(0xC0, 0, 0); r.font.size = Pt(16)
    p.add_run(" and "); p.add_run("struck").font.strike = True
    for x in ("first point", "second point"): w.add_paragraph(x, style="List Bullet")
    for x in ("one", "two", "three"): w.add_paragraph(x, style="List Number")
    t = w.add_table(rows=3, cols=3); t.style = "Table Grid"
    for y in range(3):
        for x in range(3): t.cell(y, x).text = f"r{y + 1}c{x + 1}"
    t.cell(2, 0).merge(t.cell(2, 1))
    w.add_picture(str(pic), width=Inches(2))
    w.add_heading("Far below", 1)
    for i in range(400): w.add_paragraph(f"Paragraph {i + 1} with a few words to fill the line.")
    w.add_heading("The end", 2)
    w.add_paragraph("needle in the last line")
    q = w.add_paragraph("See ")
    rid = w.part.relate_to("https://example.com/a?b=1", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/hyperlink", is_external=True)
    h = docx.oxml.parse_xml(f'<w:hyperlink xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" r:id="{rid}"><w:r><w:t>the page</w:t></w:r></w:hyperlink>')
    q._p.append(h)
    w.save(d / "report.docx")
    # the picture is damaged, the words stay
    swap(d / "report.docx", d / "badpic.docx", lambda n, b: b"not a picture" if n.startswith("word/media/") else b)
    # only a link at the top
    w = docx.Document(); q = w.add_paragraph()
    rid = w.part.relate_to("https://example.com/top", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/hyperlink", is_external=True)
    q._p.append(docx.oxml.parse_xml(f'<w:hyperlink xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" r:id="{rid}"><w:r><w:rPr><w:sz w:val="96"/></w:rPr><w:t>WWWWWWWWWWWWWWWWWW</w:t></w:r></w:hyperlink>'))
    w.save(d / "link.docx")

    o = opendocument.OpenDocumentText()
    bold = style.Style(name="B", family="text"); bold.addElement(style.TextProperties(fontweight="bold", color="#0070c0")); o.automaticstyles.addElement(bold)
    o.text.addElement(otext.H(outlinelevel=1, text="Überschrift"))
    p = otext.P(text="Some "); p.addElement(otext.Span(stylename=bold, text="blue words")); o.text.addElement(p)
    l = otext.List()
    for x in ("alpha", "beta"): i = otext.ListItem(); i.addElement(otext.P(text=x)); l.addElement(i)
    o.text.addElement(l)
    t = table.Table(); t.addElement(table.TableColumn(numbercolumnsrepeated=2))
    for y in range(2):
        r = table.TableRow()
        for x in range(2): c = table.TableCell(); c.addElement(otext.P(text=f"o{y}{x}")); r.addElement(c)
        t.addElement(r)
    o.text.addElement(t)
    f = draw.Frame(width="4cm", height="3cm", anchortype="as-char"); f.addElement(draw.Image(href=o.addPicture(str(pic))))
    p = otext.P(); p.addElement(f); o.text.addElement(p)
    o.save(str(d / "text.odt"))
    (d / "renamed.docx").write_bytes((d / "text.odt").read_bytes())   # the other format under this name

    (d / "note.rtf").write_bytes(rb"{\rtf1\ansi\ansicpg1252{\fonttbl{\f0 Arial;}}{\colortbl;\red200\green0\blue0;}\f0\fs24 Hello {\b bold} and {\cf1 red}.\par Gr\'f6\u223?e \u19990?\u30028?\par}")
    (d / "card.vcf").write_text("BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Alex Example\r\nTEL;TYPE=cell:+1 555 0100\r\nEMAIL:alex@example.com\r\nEND:VCARD\r\n", encoding="utf8")

    s = pptx.Presentation()
    a = s.slides.add_slide(s.slide_layouts[0]); a.shapes.title.text = "Opening slide"; a.placeholders[1].text = "with a subtitle"
    a.notes_slide.notes_text_frame.text = "Say hello"
    b = s.slides.add_slide(s.slide_layouts[1]); b.shapes.title.text = "Points"
    tf = b.placeholders[1].text_frame; tf.text = "level one"; x = tf.add_paragraph(); x.text = "level two"; x.level = 1
    c = s.slides.add_slide(s.slide_layouts[6])
    g = c.shapes.add_shape(MSO_SHAPE.RIGHT_ARROW, Inches(1), Inches(1), Inches(3), Inches(2)); g.fill.solid(); g.fill.fore_color.rgb = pptx.dml.color.RGBColor(0x12, 0xA0, 0x34); g.rotation = 30; g.text_frame.text = "turned"
    c.shapes.add_picture(str(pic), Inches(5), Inches(1), width=Inches(3))
    t = c.shapes.add_table(2, 2, Inches(1), Inches(4), Inches(6), Inches(1)).table
    for y in range(2):
        for x in range(2): t.cell(y, x).text = f"p{y}{x}"
    e = s.slides.add_slide(s.slide_layouts[6])
    data = CategoryChartData(); data.categories = ["East", "West", "North"]; data.add_series("Sales", (4, 8, 6)); data.add_series("Costs", (3, 5, None))
    e.shapes.add_chart(XL_CHART_TYPE.COLUMN_CLUSTERED, Inches(0.5), Inches(0.5), Inches(4), Inches(3), data).chart.has_legend = True
    one = CategoryChartData(); one.categories = ["a", "b"]; one.add_series("Share", (1, 3))
    e.shapes.add_chart(XL_CHART_TYPE.PIE, Inches(5), Inches(0.5), Inches(4), Inches(3), one)
    xy = XyChartData(); k = xy.add_series("Points"); [k.add_data_point(i, i * i) for i in range(5)]
    e.shapes.add_chart(XL_CHART_TYPE.XY_SCATTER, Inches(0.5), Inches(4), Inches(4), Inches(3), xy)
    e.shapes.add_chart(XL_CHART_TYPE.BAR_STACKED, Inches(5), Inches(4), Inches(4), Inches(3), data)
    for i in range(40): z = s.slides.add_slide(s.slide_layouts[5]); z.shapes.title.text = f"Slide number {i + 5}"
    z.shapes.title.text = "Last needle"
    s.save(d / "deck.pptx")

    s = pptx.Presentation(); c = s.slides.add_slide(s.slide_layouts[6]); q = s.slides.add_slide(s.slide_layouts[6])
    b = c.shapes.add_textbox(Inches(1), Inches(2.5), Inches(8), Inches(2)); r = b.text_frame.paragraphs[0].add_run(); r.text = "WWWWWWWWW"; r.font.size = pptx.util.Pt(80); r.hyperlink.address = "https://example.com/slide"
    b.text_frame.paragraphs[0].alignment = PP_ALIGN.CENTER
    s.save(d / "link.pptx")

    o = opendocument.OpenDocumentPresentation()
    lay = style.PageLayout(name="PL"); lay.addElement(style.PageLayoutProperties(pagewidth="28cm", pageheight="21cm")); o.automaticstyles.addElement(lay)
    m = style.MasterPage(name="M", pagelayoutname=lay); o.masterstyles.addElement(m)
    fill = style.Style(name="F", family="graphic"); fill.addElement(style.GraphicProperties(fill="solid", fillcolor="#ff8800", stroke="none")); o.automaticstyles.addElement(fill)
    for i in range(2):
        p = draw.Page(name=f"Seite {i + 1}", masterpagename=m); o.presentation.addElement(p)
        f = draw.Frame(width="20cm", height="3cm", x="4cm", y="2cm"); tb = draw.TextBox(); tb.addElement(otext.P(text=f"Folie {i + 1}")); f.addElement(tb); p.addElement(f)
        p.addElement(draw.Rect(width="5cm", height="4cm", x="4cm", y="8cm", stylename=fill))
        f = draw.Frame(width="6cm", height="4cm", x="12cm", y="8cm"); f.addElement(draw.Image(href=o.addPicture(str(pic)))); p.addElement(f)
    o.save(str(d / "slides.odp"))

    for n in ("report.docx", "text.odt", "deck.pptx", "slides.odp"):
        whole = (d / n).read_bytes(); q = Path(n)
        (d / f"cut-{q.stem}{q.suffix}").write_bytes(whole[:len(whole) // 2])
        (d / f"words-{q.stem}{q.suffix}").write_bytes(b"just words, no package")
    # a part that isn't XML, one that nests without end, one that names itself
    swap(d / "deck.pptx", d / "junk.pptx", lambda n, b: b"\x00\xff<<<" if n == "ppt/slides/slide2.xml" else b)
    swap(d / "report.docx", d / "deep.docx", lambda n, b: b'<w:document xmlns:w="w"><w:body>' + b"<w:tbl><w:tr><w:tc>" * 50000 if n == "word/document.xml" else b)


def main():
    sys.stdout.reconfigure(encoding="utf8", errors="replace")
    ap = argparse.ArgumentParser(); ap.add_argument("exe"); ap.add_argument("out")
    a = ap.parse_args()
    exe, out = str(Path(a.exe).resolve()), Path(a.out).resolve()
    out.mkdir(parents=True)
    src, work = out / "samples", out / "work"
    src.mkdir(); work.mkdir()
    samples(src, work)
    before = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in src.iterdir()}
    env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", GLIMPSE_TEST_NOLAUNCH="1", PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_LOCALE="en-US")
    bad = []

    def check(name, ok, got=None):
        print(("ok   " if ok else "FAIL ") + name + ("" if ok or got is None else f": {str(got)[-900:]}"), flush=True)
        if not ok: bad.append(name)

    n = 0
    def show(name, script="wait:300", *more):
        nonlocal n
        n += 1
        png = work / f"{n:02d}-{name}.png"
        r = subprocess.run([exe, "--snap", str(src / name), str(png), *more, "--script", script], capture_output=True, timeout=60, env=env, cwd=work)
        o = r.stdout.decode("utf8", "replace")
        if r.returncode: check(f"{name} ends well", False, f"rc {r.returncode}")
        return o, png

    def colour(png, rgb, least=200):
        i = Image.open(png).convert("RGB"); i.thumbnail((600, 600), Image.NEAREST)
        return sum(all(abs(p - q) < 14 for p, q in zip(x, rgb)) for x in i.get_flattened_data()) >= least

    t, p = show("report.docx", "wait:900")
    check("docx view", "previewer=files.word" in t, t[-300:])
    check("docx title and headings", "doc title = Yearly report" in t and "doc heading = Größe und 世界" in t, t[:600])
    check("docx run formatting", re.search(r"look = bold red \| .* 16\.0 color C00000 .*bold", t), re.findall("look = .*", t)[:6])
    check("docx lists", "• > first point" in t and re.search(r"3\.? > three", t), re.findall("doc para = .*", t)[:9])
    check("docx table with a merged cell", re.search(r"doc row = .*r1c1 \| .*r1c2 \| .*r1c3", t) and "r3c1" in t, re.findall("doc row = .*", t))
    check("docx picture drawn", "doc picture =" in t and colour(p, (220, 30, 40)), p)
    check("docx properties", "Author = Test author" in t, re.findall("info .*", t)[:5])
    t, _ = show("report.docx", "wait:300;ckey:a;wait:60;ckey:c;wait:60")
    c = re.findall("doc copy = (.*)", t)
    check("docx copy keeps rows and labels", c and "r2c1 r2c2 r2c3↵" in c[0] and "• first point" in c[0] and int(re.findall(r"doc copied = (\d+)", t)[0]) > 18000, c[:1] + re.findall("doc copied.*", t))
    t, _ = show("report.docx", "wait:300;ckey:f;wait:200;type:needle;wait:700")
    check("docx find goes to the end", "doc found = 1 of 1: needle in the last line" in t and int((re.findall(r"doc top = (\d+)", t) or ["0"])[-1]) > 300, re.findall("doc (?:found|top).*", t)[-3:])
    t, _ = show("report.docx", "wait:300;menu:Far below;rclick:50%,50%;wait:400")
    check("docx go to heading", int((re.findall(r"doc top = (\d+)", t) or ["0"])[-1]) > 15, re.findall("doc top.*", t)[-3:] + t.splitlines()[-3:])
    t, _ = show("report.docx", "wait:300;drag:30%,20%,60%,60%;wait:60;ckey:c;wait:60")
    check("docx drag selects", len((re.findall("doc copy = (.*)", t) or [""])[0]) > 15, re.findall("doc copy.*", t))
    t, _ = show("link.docx", "wait:400;click:50%,16%;wait:100;click:50%,20%;wait:100;click:50%,24%;wait:200")
    check("docx link opens on a click", "doc follow = https://example.com/top" in t, t[-400:])
    t, _ = show("badpic.docx", "wait:600")
    check("docx words without the picture", "previewer=files.word" in t and "r1c1" in t, t[-300:])

    for name in ("text.odt", "renamed.docx"):
        t, p = show(name, "wait:900")
        check(f"{name}: heading, list, table, picture", "previewer=files.word" in t and "doc heading = Überschrift" in t and "> beta" in t and re.search(r"doc row = .*o00 \| .*o01", t) and colour(p, (220, 30, 40)), t[:900])
        check(f"{name}: colours", re.search(r"look = blue words \| .*color 0070C0 .*bold", t), re.findall("look = .*", t)[:4])
    t, _ = show("note.rtf")
    check("rtf", "previewer=files.message" in t and "Hello bold and red." in t and "Größe 世界" in t, t[:400])
    t, _ = show("card.vcf")
    check("vcf", "previewer=files.message" in t and "Alex Example" in t and "+1 555 0100" in t, t[:500])

    t, _ = show("deck.pptx", "wait:900")
    check("pptx view", "previewer=files.slides" in t and "slides = 44 of 960 x 720" in t and "slides read = 44" in t, re.findall("^(?:slides|snap).*", t, re.M))
    check("pptx titles and notes", "slide 1 = Opening slide" in t and "slide notes = Say hello" in t and "slide 44 = Last needle" in t, re.findall("^slide \\d.*", t, re.M)[:5])
    check("pptx levels", "• > level one" in t and "– > level two" in t, re.findall("doc para.*level.*", t))
    check("pptx table", re.search(r"doc row = p00 \| p01", t), re.findall("doc row.*", t))
    check("pptx turned shape", re.search(r"slide shape = 96,96 288x192 turn 30 .*fill 1 12A034", t), re.findall("turn 30.*", t))
    check("pptx charts", all(f"doc para = {x}" in t for x in ("East", "North", "Sales", "Costs")) and "note Chart" not in t, re.findall("note .*", t))
    t, p = show("deck.pptx", "wait:500;key:pgdn;key:pgdn;wait:900")
    check("pptx page down", re.findall(r"slide now = (\d+)", t) == ["2", "3"], re.findall("slide now.*", t))
    check("pptx fills and pictures drawn", colour(p, (0x12, 0xA0, 0x34)) and colour(p, (220, 30, 40)), p)
    t, _ = show("deck.pptx", "wait:500;click:50%,90%;wait:60;key:right;key:right;key:left;wait:100")
    check("pptx arrows after a click", re.findall(r"slide now = (\d+)", t) == ["2", "3", "2"], re.findall("slide now.*", t))
    t, _ = show("deck.pptx", "wait:900;ckey:f;wait:200;type:last needle;wait:600;key:enter;wait:200")
    check("pptx find", "doc found = 1 of 1: Last needle" in t and "slide 44 of 44" in t, t.splitlines()[-4:])
    t, _ = show("deck.pptx", "wait:900;ckey:a;wait:60;ckey:c;wait:60")
    c = (re.findall("doc copy = (.*)", t) or [""])[0]
    check("pptx copy", "Opening slide" in c and "p00 p01↵" in c and int(re.findall(r"doc copied = (\d+)", t)[0]) > 700, c[:300] + str(re.findall("doc copied.*", t)))
    t, _ = show("link.pptx", "wait:500;click:50%,50%;wait:60;click:50%,45%;wait:60;click:50%,55%;wait:200")
    check("pptx link", "doc follow = https://example.com/slide" in t, t.splitlines()[-4:])
    t, _ = show("junk.pptx", "wait:900")
    check("pptx: one broken slide leaves the others", "slides read = 44" in t and "Last needle" in t, t[-300:])

    t, p = show("slides.odp", "wait:900")
    check("odp", "previewer=files.slides" in t and "slides = 2 of 1058 x 794" in t and "doc para = Folie 2" in t, re.findall("^(?:slides|doc para).*", t, re.M))
    check("odp fills and pictures", colour(p, (0xFF, 0x88, 0)) and colour(p, (220, 30, 40)), p)

    for f in sorted(src.glob("cut-*")) + sorted(src.glob("words-*")):
        t, _ = show(f.name)
        check(f"{f.name} ends in the details card", "previewer=files.info" in t, t[-200:])
    show("deep.docx")
    check("no file changed", before == {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in src.iterdir()})
    print(len(bad), "failed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
