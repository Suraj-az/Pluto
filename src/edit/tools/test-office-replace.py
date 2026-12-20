"""Use a fresh directory. Dependencies are the Office preservation suite and psutil."""
from zipfile import ZipFile
from docx import Document
import xlsxwriter
from openpyxl import load_workbook

from office_checks import root, run


def save(name):
    return [f"saveas:{root/name}", "waitjob"]


def index(text):
    return [f"x:find={text}", "waitjob"]


source = root/"minutes.docx"
doc = Document()
for i in range(12):
    p = doc.add_paragraph(f"Item {i + 1} · ")
    p.add_run("West ").bold = True
    p.add_run("Wing report").italic = True
doc.save(source)
query = [*index("west wing"), "expect:matches=12", "x:replace=East & North"]
run("single", source, [*query, "x:pick=6", "snap:single.png", "press:Read in context", "x:navigator",
    "ckey:F", "press:Replace this", "waitjob", "expect:matches=11", *save("one.docx"),
    "undo", "waitjob", "expect:matches=12", *save("unchanged.docx"),
    "redo", "waitjob", "expect:matches=11", *save("again.docx")])
for name, expected in [("one.docx", [6]), ("again.docx", [6]), ("unchanged.docx", [])]:
    out = Document(root/name)
    assert len(out.paragraphs) == 12
    for i, p in enumerate(out.paragraphs, 1):
        word = "East & North" if i in expected else "West Wing"
        assert p.text == f"Item {i} · {word} report", p.text
        assert p.runs[1].bold and p.runs[2].italic
    with ZipFile(source) as a, ZipFile(root/name) as b:
        diff = [n for n in a.namelist() if a.read(n) != b.read(n)]
        assert diff == (["word/document.xml"] if expected else []), diff

log = run("checked", source, [*query, "x:check=2", "x:check=7", "x:check=9", "snap:selected.png",
    "press:Replace selected (3)", "waitjob", "expect:matches=9", *save("group.docx"),
    "undo", "waitjob", "expect:matches=12", "press:Replace all (12)", "waitjob", "expect:matches=0",
    *save("all.docx")])
assert [i for i, p in enumerate(Document(root/"group.docx").paragraphs, 1) if "North" in p.text] == [2, 7, 9]
assert all("North" in p.text for p in Document(root/"all.docx").paragraphs)
run("stale", source, [*query, "x:stale_index", "x:replace_all", "expect:dirty=0",
                      "expect:matches=0", "expect:text~West Wing"])
log = run("typing", source, ["ckey:F", "type:West Wing", "key:Enter", "waitjob", "expect:matches=12",
         "key:Enter", "x:results", "expect:dirty=0", "key:Tab", "type:Main", "key:Enter",
         "x:results", "expect:dirty=0"])
assert "Match 2 of 12" in log and "Match 3 of 12" in log

many = root/"many.docx"
doc = Document()
doc.add_paragraph("abc." * 5000 + "abc")
doc.save(many)
log = run("limit", many, [*index("abc"), "expect:matches=5000", "x:results", "x:replace=x",
         "x:replace_all", "expect:dirty=0", "snap:limit.png"])
assert "Over 5,000" in log
run("boundary", many, [*index("abc."), "expect:matches=5000", "x:replace=abcde.",
    "x:replace_all", "waitjob", "expect:matches=0", *save("limit.docx"),
    "undo", "waitjob", "expect:matches=5000"])
assert Document(root/"limit.docx").paragraphs[0].text == "abcde." * 5000 + "abc"

shared = root/"shared.xlsx"
with xlsxwriter.Workbook(shared) as book:
    a = book.add_worksheet("Alpha")
    b = book.add_worksheet("Beta")
    a.write("A1", "Hill")
    b.write("A1", "Hill")
    a.write("B1", "Hill Avenue")
# The editor indexes both uses of the shared label. Select only Alpha!B1.
log = run("shared", shared, [*index("Hill"), "expect:matches=3", "x:results", "x:replace=Meadow",
          "snap:cells.png", "x:pick=2", "press:Replace this", "waitjob", *save("copy.xlsx")])
assert "read-only" not in log
result = load_workbook(root/"copy.xlsx")
assert result["Alpha"]["A1"].value == result["Beta"]["A1"].value == "Hill"
assert result["Alpha"]["B1"].value == "Meadow Avenue"
print("PASS single, checked, all, Undo, Redo, stale, 5000/5001, styled runs and independent shared cells")
