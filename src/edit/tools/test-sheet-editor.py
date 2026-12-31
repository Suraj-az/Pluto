"""The workbook editor: real sessions, every saved file read again by openpyxl.
Usage: test-sheet-editor.py Pluto.exe fresh-output-folder [folder with sheet_check.exe and calc_check.exe]
The two console checks come from src/tray/tools/build-appwin-harness.ps1 -Source src\\edit\\tools\\sheet_check.cpp (or calc_check.cpp).
"""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from pathlib import Path
import re
import subprocess
import sys
import traceback
from zipfile import ZipFile

from openpyxl import Workbook, load_workbook
from openpyxl.worksheet.table import Table
import xlsxwriter

import office_checks
from office_checks import root

SHEET1, SHEET2 = "xl/worksheets/sheet1.xml", "xl/worksheets/sheet2.xml"


def run(*args):
    return office_checks.run(*args, alone=False)


def save(name):
    return [f"saveas:{root/name}", "waitjob"]


def parts(path):
    with ZipFile(path) as z:
        assert z.testzip() is None
        return {n: z.read(n) for n in z.namelist()}


def changed(src, name):
    a, b = parts(src), parts(root/name)
    return {n for n in a.keys() | b.keys() if a.get(n) != b.get(n)}


def said(log, *lines):
    for line in lines:
        assert line in log, (line, log[-3000:])


plan = root/"plan.xlsx"
with xlsxwriter.Workbook(plan) as w:
    s, t, h = w.add_worksheet("Budget"), w.add_worksheet("Notes & more"), w.add_worksheet("Hidden")
    h.hide()
    head, money, red = w.add_format({"bold": True, "bg_color": "#305496", "font_color": "white"}), w.add_format({"num_format": "#,##0.00"}), w.add_format({"bg_color": "#FFC7CE"})
    for c, x in enumerate(["Item", "Qty", "Price", "Total"]):
        s.write(0, c, x, head)
    for i, (n, q, p) in enumerate([("Chairs", 4, 79.5), ("Tables", 2, 240), ("Lamps", 6, 35.25), ("Rugs", 1, 410)], 1):
        s.write(i, 0, n)
        s.write(i, 1, q)
        s.write(i, 2, p, money)
        s.write_formula(i, 3, f"=B{i+1}*C{i+1}", money, q * p)
    s.write(5, 0, "Sum")
    s.write_formula("D6", "=SUM(D2:D5)", money, 1419.5)
    s.conditional_format("D2:D5", {"type": "cell", "criteria": ">", "value": 400, "format": red})
    s.data_validation("B2:B5", {"validate": "integer", "criteria": ">", "value": 0})
    s.write_comment("A3", "two of them")
    s.freeze_panes(1, 0)
    t.write("A1", "Total from Budget")
    t.write_formula("B1", "=Budget!D6*2", None, 2839)
    t.write_formula("B2", '=CUBEVALUE("x",Budget!D6)', None, 7)
    t.add_table("D3:F6", {"description": "Letters and numbers", "data": [["a", 1, 2], ["b", 3, 4], ["c", 5, 6]], "columns": [{"header": "Name"}, {"header": "First"}, {"header": "Second"}]})
    h.write("A1", "Chairs in private")
    w.define_name("Totals", "=Budget!$D$2:$D$5")
    chart = w.add_chart({"type": "column"})
    chart.add_series({"values": "=Budget!$D$2:$D$5", "categories": "=Budget!$A$2:$A$5"})
    s.insert_chart("F3", chart)


def typing():
    log = run("typing", plan, [
        "x:go=B2", "type:10", "key:enter", "x:cell=D2", "x:cell=D6", "x:info",
        "x:go=E2", "type:=B2*", "x:target=C2", "click:0.5,0.5", "x:entry", "key:enter", "x:cell=E2",       # a click writes the address
        "x:go=E3", "type:=sum(", "x:target=B2:C4", "drag:0.1,0.1,0.9,0.9", "type:)", "key:enter", "x:cell=E3",
        "x:go=Notes & more!B1", "x:cell=B1", "x:cell=B2", "x:go=A5", "x:enter=1/2/2027", "x:enter==FILTER(A1:A2,1)", "x:enter==A5",
        "x:enter==SUM(1", "snap:notes.png", *save("typed.xlsx"), "expect:dirty=0",
        *["undo"] * 4, "x:go=Budget!D2", "x:cell=D2", *save("back.xlsx"), "redo", "x:cell=D2"])
    said(log, "D2 = 795.00 | =B2*C2", "D6 = 1,896.50", "entry =B2*C2", "E2 = 795 |", "E3 = 372.75 | =SUM(B2:C4)", "B1 = 3793 | =Budget!D6*2",
         "| STALE", "have to be entered in Excel", "uses its own cell")
    assert log.count("refused") == 3, log[-2500:]
    assert changed(plan, "typed.xlsx") == {SHEET1, SHEET2, "xl/styles.xml"}, changed(plan, "typed.xlsx")
    assert changed(plan, "back.xlsx") == set()
    now, f = load_workbook(root/"typed.xlsx", data_only=True), load_workbook(root/"typed.xlsx")
    assert now["Budget"]["B2"].value == 10 and now["Budget"]["D6"].value == 1896.5 and now["Budget"]["E3"].value == 372.75
    assert f["Budget"]["E2"].value == "=B2*C2" and isinstance(now["Notes & more"]["A5"].value, datetime)
    assert now["Notes & more"]["B2"].value == 7 and f.calculation.fullCalcOnLoad   # what Pluto can't work out keeps its result and is left to Excel
    assert len(f["Budget"]._charts) == 1 and f["Hidden"].sheet_state == "hidden"


def structure():
    log = run("structure", plan, [
        "x:go=A2", "x:rows=2", "x:cell=D8", "x:go=C1", "x:cols=1", "x:cell=E8", "x:go=Notes & more!A1", "x:cell=B1", "x:-rows=1", "x:cell=E2",
        *save("moved.xlsx"), "undo", "undo", "undo", *save("unmoved.xlsx"), "x:go=Budget!A6", "x:-rows=1", "x:go=Notes & more!B1", "x:cell=B1", *save("gone.xlsx")])
    said(log, "D8 = 1,419.50 | =SUM(D4:D7)", "E8 = 1,419.50 | =SUM(E4:E7)", "B1 = 2839 | =Budget!E8*2", "B1 = #REF! | =Budget!#REF!*2")
    assert changed(plan, "unmoved.xlsx") == set()
    b = load_workbook(root/"moved.xlsx")
    s, t = b["Budget"], b["Notes & more"]
    assert s["A4"].value == "Chairs" and s["E4"].value == "=B4*D4" and s["A5"].comment.text.endswith("two of them")
    assert [str(k.sqref) for k in s.conditional_formatting] == ["E4:E7"] and str(s.data_validations.dataValidation[0].sqref) == "B4:B7"
    assert b.defined_names["Totals"].attr_text == "Budget!$E$4:$E$7" and t.tables["Table1"].ref == "D2:F5"
    assert b"Budget!$E$4:$E$7" in parts(root/"moved.xlsx")["xl/charts/chart1.xml"]


def looks():
    log = run("looks", plan, [
        "x:go=A2:B3", "ckey:b", "ckey:i", "tool:Format cells", "expect:inspector=1", "press:Left", "x:format=0.000", "press:Borders", "press:Back to cells", "expect:inspector=0", "x:cell=B2", "x:go=A9:C10", "x:merge", "x:enter=wide", "x:cell=A9",
        "x:go=A20", "x:width=200", "snap:looks.png", *save("looks.xlsx"), *["undo"] * 8, *save("plain.xlsx")])
    said(log, "B2 = 4.000 |  | 4 | bold italic")
    assert changed(plan, "looks.xlsx") == {SHEET1, "xl/styles.xml"} and changed(plan, "plain.xlsx") == set()
    s = load_workbook(root/"looks.xlsx")["Budget"]
    c = s["B2"]
    assert c.font.b and c.font.i and c.alignment.horizontal == "left" and c.number_format == "0.000" and c.border.left.style and c.value == 4
    assert s["A1"].font.b and s["A1"].fill.fgColor.rgb == "FF305496" and not s["C2"].font.b
    assert [str(m) for m in s.merged_cells.ranges] == ["A9:C10"] and s["A9"].value == "wide" and s.column_dimensions["A"].width > 25


def clipboard():
    run("clipboard", plan, [
        "x:go=A2:D6", "ckey:c", "x:go=A11", "ckey:v", "x:cell=D15", "x:go=A11:A12", "ckey:x", "x:go=H1", "ckey:v",
        "x:go=A20", "type:Mon", "key:enter", "x:go=A20", "x:fill=A20:C20", "x:go=A21", "x:enter=1", "x:go=A22", "x:enter=3", "x:go=A21:A22", "x:fill=A21:A24",
        r"x:clipboard=x\t=1+2\t12%\n\"\n5\tTRUE", "x:go=A30", "ckey:v", "x:go=D2:D5", "ckey:d", "x:go=B2", "key:delete", *save("pasted.xlsx")])
    s, v = (load_workbook(root/"pasted.xlsx", data_only=d)["Budget"] for d in (False, True))
    assert s["D15"].value == "=SUM(D11:D14)" and v["D15"].value == 1419.5 and s["A11"].value is None and [s["H1"].value, s["H2"].value] == ["Chairs", "Tables"]
    assert [s[c].value for c in ("A20", "B20", "C20")] == ["Mon", "Tue", "Wed"] and [s[f"A{r}"].value for r in range(21, 25)] == [1, 3, 5, 7]
    assert s["B30"].value == "=1+2" and v["B30"].value == 3 and s["C30"].value == 0.12 and s["A32"].value == 5 and s["B32"].value is True
    assert s["B2"].value is None and v["D2"].value == 0


def finding():
    log = run("finding", plan, [
        "x:find=a", "x:find=Chairs", "x:results", "expect:matches=1", "x:replace=Seats", "press:Replace this", "expect:matches=0",
        "x:find=1,419", "expect:matches=1", "x:replace=5", "x:replace_all", "x:find=b", "x:find=C5", "expect:matches=1", "x:replace=B5", "snap:find.png", "x:replace_all", "x:go=D5", "x:cell=D5",
        *save("found.xlsx"), "undo", "undo", *save("lost.xlsx")])
    said(log, "Budget!A2", "Only results of formulas match", "D5 = 1.00 | =B5*B5")
    assert changed(plan, "lost.xlsx") == set()
    b = load_workbook(root/"found.xlsx")
    assert b["Budget"]["A2"].value == "Seats" and b["Hidden"]["A1"].value == "Chairs in private"


def outputs():
    log = run("outputs", plan, ["x:go=A2", 'x:enter=say "hi", twice', *save("sheet.csv"), *save("all.txt"), "tool:details", "snap:details.png",
                                "x:Title=Plan", "x:Author=Nobody", *save("titled.xlsx"), "x:clear_personal", *save("cleared.xlsx")])
    assert (root/"sheet.csv").read_text(encoding="utf-8-sig").splitlines()[:3] == ["Item,Qty,Price,Total", '"say ""hi"", twice",4,79.50,318.00', "Tables,2,240.00,480.00"], log
    words = (root/"all.txt").read_text(encoding="utf-8-sig")
    assert "Notes & more" in words and "private" not in words
    p = load_workbook(root/"titled.xlsx").properties
    assert p.title == "Plan" and p.creator == "Nobody" and not load_workbook(root/"cleared.xlsx").properties.creator


def inline():   # text inside the cells instead of the shared list, and a protected neighbour
    src = root/"inline.xlsx"
    b = Workbook()
    b.active["A1"], b.active["B1"] = "one two", '="one two"'
    b.active["C1"] = "=B1&A1"
    b.active["D1"] = "link"
    b.active["D1"].hyperlink = "https://example.invalid/kept"
    shut = b.create_sheet("Shut")
    shut["A1"] = "one two"
    shut.protection.sheet = True
    b.save(src)
    log = run("inline", src, ["x:find=one two", "x:cell=C1", "expect:matches=4", "x:replace=new", "x:replace_all", "x:go=C1", "x:cell=C1", "x:go=Shut!A1", "x:enter=no", *save("inline-copy.xlsx")])
    said(log, "C1 = one twoone two", "C1 = newnew", "This sheet is protected", "refused")
    b = load_workbook(root/"inline-copy.xlsx")
    assert b.active["A1"].value == "new" and b.active["B1"].value == '="new"' and b["Shut"]["A1"].value == "one two"
    assert b.active["D1"].hyperlink.target == "https://example.invalid/kept"
    assert SHEET2 not in changed(src, "inline-copy.xlsx")


def table():
    log = run("table", plan, ["x:go=Notes & more!D3", "x:enter=First", "x:cell=D3", "x:enter==1", "x:enter=Who", *save("table.xlsx"),
                                "x:go=D1", "x:-cols=3", "x:go=E1", "x:cols=1", "x:go=A3", "x:-rows=1"])
    said(log, "already has a column with this name", "has to be a word", "D3 = Name", "bold fill 4F81BD")
    assert log.count("can only be changed in Excel") == 2 and "can only be deleted in Excel" in log, log[-2500:]
    t = load_workbook(root/"table.xlsx")["Notes & more"]
    assert t["D3"].value == "Who" and [c.name for c in t.tables["Table1"].tableColumns] == ["Who", "First", "Second"]


def large():
    src = root/"large.xlsx"
    b = Workbook(write_only=True)
    s = b.create_sheet("Data")
    for r in range(1, 40001):
        s.append([r, f"row {r % 500}", r * 1.5, f"=A{r}*C{r}", f"=SUM(A$1:A{r % 50 + 1})"])
    s.append(["=SUM(A1:A40000)"])
    b.save(src)
    log = run("large", src, ["x:go=A1", "x:enter=100", "x:go=A40001", "x:cell=A40001", "x:go=A2", "x:rows=1", "undo", "undo", "x:find=row 7", "ckey:s", *save("large-copy.xlsx")])
    said(log, "A40001 = 800020099")
    step = {m[2]: float(m[1]) for m in re.finditer(r"\[ *([\d.]+)\] step \d+: (.*)", log)}
    took = step["x:go=A40001"] - step["x:enter=100"]
    print("typing into a cell 40,000 formulas depend on:", round(took), "ms")
    assert took < 1500


failed = 0
with ThreadPoolExecutor(3) as pool:
    for job in [pool.submit(f) for f in (large, typing, structure, looks, clipboard, finding, outputs, inline, table)]:
        try:
            job.result()
        except Exception:
            failed += 1
            traceback.print_exc()
assert not failed and not list(root.rglob(".pluto-save-*"))

if len(sys.argv) > 3:
    tools = Path(sys.argv[3])
    again = root/"again"
    again.mkdir()
    files = [str(p) for p in (plan, root/"inline.xlsx", root/"moved.xlsx", root/"looks.xlsx", root/"pasted.xlsx")]
    for seed in range(1, 31):   # random edits, all undone, all redone, saved and read back
        p = subprocess.run([str(tools/"sheet_check.exe"), str(again), str(seed), *files], capture_output=True, text=True, encoding="utf-8", timeout=60)
        assert p.returncode == 0 and p.stdout.count("OK ") == len(files), p.stdout
        for f in files:
            load_workbook(again/Path(f).name)
    p = subprocess.run([str(tools/"calc_check.exe"), files[0], str(root/"inline-copy.xlsx"), *files[2:]], capture_output=True, text=True, encoding="utf-8", timeout=60)
    assert re.search(r"total: \d+ same, 0 different", p.stdout), p.stdout
    print(p.stdout.splitlines()[-1])
print("PASS typing, formulas, rows and columns, looks, clipboard, fill, find, outputs, protection and tables")
