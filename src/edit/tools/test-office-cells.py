"""Cell-specific shared and inline corrections with inert real Office packages."""
from datetime import datetime
from zipfile import ZipFile
from xml.etree import ElementTree as ET
import xlsxwriter
from openpyxl import Workbook, load_workbook
from office_checks import root, run


def save(name):
    return [f"saveas:{root/name}", "waitjob"]


def sheet(name):
    return ["set:Worksheet=" + name, "waitjob", "x:navigator"]


def correct(text):
    return ["press:Correct cell", "x:correction=" + text, "key:Enter", "waitjob"]


def read(path):
    with ZipFile(path) as z:
        assert z.testzip() is None
        return {n: z.read(n) for n in z.namelist()}


def only(before, name, changed):
    after = read(root/name)
    assert before.keys() == after.keys()
    diff = {k for k in after if before[k] != after[k]}
    assert diff == set(changed), (diff, changed)
    return after


source = root/"sales.xlsx"
with xlsxwriter.Workbook(source) as book:
    red = book.add_format({"color": "red", "bold": True})
    money = book.add_format({"num_format": "0.00"})
    date = book.add_format({"num_format": "yyyy-mm-dd"})
    west = book.add_worksheet("West")
    east = book.add_worksheet("East")
    hidden = book.add_worksheet("Private")
    hidden.hide()
    for ws in (west, east, hidden):
        ws.write_rich_string("A1", red, "North", " store")
        ws.write_number("A2", 178, money)
        ws.write_datetime("A3", datetime(2026, 12, 15), date)
        ws.write_formula("B2", '=IF(A2>0,"North store","Other")')
    west.set_row(3, None, None, {"hidden": True})
    west.write("A4", "Locked row")
    west.merge_range("B5:C5", "Locked merge")
    west.set_column("F:F", None, None, {"hidden": True})
    west.write("F6", "Locked column")
    west.write("A7", "Separate")
    chart = book.add_chart({"type": "column"})
    chart.add_series({"values": "=West!$A$2", "name": "North store"})
    west.insert_chart("D10", chart)

before = read(source)
sst = "xl/sharedStrings.xml"
west_part, east_part = "xl/worksheets/sheet1.xml", "xl/worksheets/sheet2.xml"
log = run("one", source, ["x:navigator", *sheet("East"), "snap:sheet.png", *correct("Central store"),
    "x:navigator", *save("one.xlsx"), "undo", "waitjob", *save("restored.xlsx"), "redo", "waitjob",
    *sheet("West"), *correct("Old store"), *save("two.xlsx")])
assert "East · A1" in log and "West · A1" in log, log[-1000:]
after = only(before, "one.xlsx", [sst, east_part])
only(before, "restored.xlsx", [])
only(before, "two.xlsx", [sst, east_part, west_part])
old_table, new_table = ET.fromstring(before[sst]), ET.fromstring(after[sst])
assert old_table.get("count") == new_table.get("count")
assert int(new_table.get("uniqueCount")) == len(new_table) == len(old_table) + 1
assert ET.tostring(new_table[-1]) == ET.tostring(old_table[0]).replace(b"North", b"Central")
assert after[east_part] == before[east_part].replace(b"<v>0</v>", f"<v>{len(old_table)}</v>".encode(), 1)
for output, names in [("one.xlsx", ["North", "Central", "North"]), ("two.xlsx", ["Old", "Central", "North"])]:
    reloaded = load_workbook(root/output)
    assert reloaded.sheetnames == ["West", "East", "Private"]
    for ws, name in zip(reloaded, names):
        assert ws["A1"].value == name + " store"
        assert ws["A2"].value == 178 and ws["A2"].number_format == "0.00"
        assert ws["A3"].value == datetime(2026, 12, 15)
        assert ws["B2"].value == '=IF(A2>0,"North store","Other")'
    assert len(reloaded["West"]._charts) == 1
    assert reloaded["West"].row_dimensions[4].hidden
    assert "B5:C5" in reloaded["West"].merged_cells

log = run("find", source, ["x:find=North", "waitjob", "expect:matches=3", "x:results", *sheet("West"),
    "expect:matches=1", "x:replace=South", "press:Replace this", "waitjob", *save("west.xlsx"),
    "x:find=Locked", "waitjob", "x:results", "snap:locked.png", "x:replace=Wrong",
    "x:replace_all", "waitjob", *save("safe.xlsx")])
assert "1 read-only" in log and "3 read-only" in log, log[-1900:]
assert only(before, "west.xlsx", [sst, west_part]) == read(root/"safe.xlsx")
assert load_workbook(root/"safe.xlsx")["West"]["A1"].value == "South store"

source = root/"inline.xlsx"
book = Workbook()
ws = book.active
ws["A1"] = "Annual report"
ws["B1"] = '="Annual report"'
ws["C1"] = 120
ws["D1"] = "Annual report"
ws["D1"].hyperlink = "https://example.invalid/preserved"
ws["A2"] = "Hidden"
ws.row_dimensions[2].hidden = True
book.save(source)
before = read(source)
run("inline", source, ["set:Passage=2", "x:navigator", *correct("Updated cell"), *save("inline-copy.xlsx")])
after = only(before, "inline-copy.xlsx", [west_part])
assert after[west_part].count(b"Updated cell") == 1
ws = load_workbook(root/"inline-copy.xlsx").active
assert ws["A1"].value == "Annual report" and ws["D1"].value == "Updated cell"
assert ws["B1"].value == '="Annual report"' and ws["C1"].value == 120
assert ws["D1"].hyperlink.target == "https://example.invalid/preserved"

ambiguous = root/"ambiguous.xlsx"
with ZipFile(ambiguous, "w") as out:
    for path, raw in before.items():
        out.writestr(path, raw.replace(b'r="D1"', b'r="A1"') if path == west_part else raw)
log = run("ambiguous", ambiguous, ["x:find=Annual", "waitjob", "x:results", "x:replace=Wrong",
    "x:replace_all", "waitjob", "expect:dirty=0"])
assert "2 read-only" in log
print("PASS isolated shared cells, reference counts, inline, hyperlinks, hidden rows and columns, merges, formulas, charts and Undo")
