"""Use fresh synthetic presentations only. Requires python-pptx and psutil."""
from zipfile import ZipFile
from pptx import Presentation
from pptx.chart.data import CategoryChartData
from pptx.enum.chart import XL_CHART_TYPE
from pptx.util import Inches
from office_checks import root, run


def save(name):
    return [f"saveas:{root/name}", "waitjob"]


def section(name):
    return ["set:Section=" + name, "waitjob", "x:navigator"]


def package(path):
    with ZipFile(path) as archive:
        assert archive.testzip() is None
        return {p: archive.read(p) for p in archive.namelist()}


def verify(name, expected):
    parts = package(root/name)
    assert parts.keys() == before.keys()
    assert {k for k in parts if parts[k] != before[k]} == set(expected)
    for path, (old, new) in expected.items():
        assert parts[path] == before[path].replace(old, new, 1), path
    return Presentation(root/name)


deck = Presentation()
for i in range(2):
    slide = deck.slides.add_slide(deck.slide_layouts[0])
    title = slide.shapes.title.text_frame.paragraphs[0]
    lead = title.add_run()
    lead.text = "Same "
    lead.font.bold = True
    term = title.add_run()
    term.text = "title"
    term.font.italic = True
    term.hyperlink.address = "https://example.invalid/slide" + str(i)
    slide.notes_slide.notes_text_frame.text = f"Same title in notes {i + 1}"
    group = slide.shapes.add_group_shape()
    group.shapes.add_textbox(0, 0, Inches(2), Inches(1)).text = "Same title in group"
    data = CategoryChartData()
    data.categories = ["Same title"]
    data.add_series("Scores", (i + 2,))
    slide.shapes.add_chart(XL_CHART_TYPE.COLUMN_CLUSTERED, 0, 0, Inches(2), Inches(1), data)

# Presentation order differs from both the XML filenames and ZIP entry order.
ids = deck.slides._sldIdLst
ids.insert(0, ids[-1])
source = root/"reordered.pptx"
deck.save(source)
before = package(source)
slide_path = "ppt/slides/slide2.xml"
notes_path = "ppt/notesSlides/notesSlide2.xml"
title_edit = {slide_path: (b">title<", b">forecast<")}
notes_edit = {notes_path: (b"notes 2", b"revised notes 2")}
log = run("title", source, ["x:navigator", *section("Slides only"), "press:Correct passage",
    "x:correction=Same forecast", "key:Enter", "waitjob", "x:navigator", "snap:slide.png",
    *save("title.pptx"), "undo", "waitjob", *save("undo.pptx"), "redo", "waitjob",
    *section("Speaker notes only"), "snap:notes.png", "press:Correct passage",
    "x:correction=Same title in revised notes 2", "press:Apply correction", "waitjob",
    "snap:review.png", *save("both.pptx"), "key:Down", "x:navigator"])
assert "Slide 1 | Same title · Shape" in log and "Slide 1 | Same forecast" in log
assert "Notes for slide 1 | Same title in notes 2" in log and "Notes for slide 2 | Same title in notes 1" in log, log[-1800:]
first = verify("title.pptx", title_edit)
assert first.slides[0].shapes.title.text == "Same forecast" and first.slides[1].shapes.title.text == "Same title"
assert first.slides[0].notes_slide.notes_text_frame.text == "Same title in notes 2"
a, b = first.slides[0].shapes.title.text_frame.paragraphs[0].runs
assert a.font.bold and b.font.italic and b.hyperlink.address.endswith("/slide1")
verify("undo.pptx", {})
both = verify("both.pptx", {**title_edit, **notes_edit})
assert both.slides[0].notes_slide.notes_text_frame.text == "Same title in revised notes 2"

log = run("find", source, ["x:find=Same title", "waitjob", "expect:matches=4", *section("Slides only"),
    "expect:matches=2", *section("Speaker notes only"), "expect:matches=2", "x:replace=Presenter",
    "press:Replace this", "waitjob", "expect:matches=1", *save("note.pptx")])
verify("note.pptx", {notes_path: (b"Same title", b"Presenter")})

# Remove only the link to a speaker note. The orphan remains readable but locked.
orphan = root/"unplaced.pptx"
rel = "ppt/slides/_rels/slide2.xml.rels"
with ZipFile(orphan, "w") as z:
    for name, content in before.items():
        z.writestr(name, content.replace(b"/notesSlide\"", b"/other\"") if name == rel else content)
log = run("orphan", orphan, [*section("Speaker notes only"), "x:find=notes 2", "waitjob", "x:results",
    "x:replace=Wrong", "x:replace_all", "waitjob", "expect:dirty=0"])
assert "1 read-only" in log, log[-1100:]
print("PASS slide order, notes ownership, shape correction, scopes, styled text, links, chart, group, master and Undo")
