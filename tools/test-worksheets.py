"""Workbooks: number formats, layout, selection, sheets, links, notes and damaged files, without Excel.

    python tools/test-worksheets.py <Pluto.exe> <new work folder>

Every sample is made here. The expected words are what Excel shows with English (United States) settings.
"""
import argparse, concurrent.futures, datetime as dt, hashlib, os, re, subprocess, sys, zipfile
from pathlib import Path

import xlsxwriter

D = dt.datetime
FORMATS = [  # value, format, what Excel shows
    (1234.5, "General", "1234.5"), (0.1 + 0.2, "General", "0.3"), (1e11, "General", "1E+11"), (123456789012, "General", "1.23457E+11"), (0.00001234, "General", "1.234E-05"), (-7, "General", "-7"),
    (12345678901, "General", "12345678901"), (1 / 3, "General", "0.333333333"), (7, "000", "007"), (1234567.891, "#,##0.00", "1,234,567.89"), (0, "#,##0", "0"), (-1234.5, "#,##0.0", "-1,234.5"),
    (1.005, "0.00", "1.01"), (2.5, "0", "3"), (0.125, "0%", "13%"), (0.1234, "0.00%", "12.34%"), (12345, "0.00E+00", "1.23E+04"), (0.00012, "0.00E+00", "1.20E-04"), (12345, "##0.0E+0", "12.3E+3"),
    (-5, "0;(0)", "(5)"), (0, '0;-0;"zero"', "zero"), (-1234.5, "$#,##0.00_);[Red]($#,##0.00)", "($1,234.50)"), (1234567, '0.0,,"M"', "1.2M"), (1500, "#,##0,", "2"),
    (1234.5, '[$€-407] #,##0.00', "€ 1,234.50"), (5551234567, "(000) 000-0000", "(555) 123-4567"), (0.5, "# ?/?", "1/2"), (3.25, "# ?/?", "3 1/4"), (3.14159, "# ??/??", "3 1/7"), (0.375, "# ?/8", "3/8"),
    (12, '0 "pcs"', "12 pcs"), (12.5, "0.0##", "12.5"), (12, "#.##", "12."), (0.5, "#.##", ".5"), (75, "[<50]\"low\";[>=70]\"high\";\"mid\"", "high"), (60, "[<50]\"low\";[>=70]\"high\";\"mid\"", "mid"),
    (5, ";;;", ""), (1234, r"0\-00\-0", "1-23-4"),
    (D(2026, 12, 23, 9, 5, 7), "yyyy-mm-dd hh:mm:ss", "2026-12-23 09:05:07"), (D(2026, 12, 23, 15, 5), "h:mm AM/PM", "3:05 PM"), (D(2026, 3, 4), "dddd, mmmm d, yyyy", "Wednesday, March 4, 2026"),
    (D(2026, 3, 4), "ddd d-mmm-yy", "Wed 4-Mar-26"), (D(2026, 3, 4), "m/d/yyyy", "3/4/2026"), (D(2026, 3, 4), "[$-409]mmmmm", "M"), (1.5, "[h]:mm", "36:00"), (0.75, "[mm]:ss", "1080:00"),
    (0.5 + 1.5 / 86400, "h:mm:ss.0", "12:00:01.5"), (D(2026, 12, 23, 0, 0, 0), "d\"th of\" mmmm", "23th of December"), (59, "d mmm yyyy", "28 Feb 1900"), (60, "d mmm yyyy", "29 Feb 1900"), (61, "d mmm yyyy", "1 Mar 1900"),
    (D(2026, 12, 23, 23, 59, 59), "hh:mm", "23:59"), (-1, "yyyy-mm-dd", "########"),
]


def samples(d):
    b = xlsxwriter.Workbook(str(d / "formats.xlsx"))
    s = b.add_worksheet("Formats")
    for i, (v, f, _) in enumerate(FORMATS):
        x = b.add_format({"num_format": f})
        (s.write_datetime if isinstance(v, dt.datetime) else s.write_number)(i, 0, v, x)
    b.close()

    b = xlsxwriter.Workbook(str(d / "book.xlsx"))
    head = b.add_format({"bold": True, "bg_color": "#1F4E78", "font_color": "#FFFFFF", "border": 1, "align": "center"})
    a = b.add_worksheet("Orders")
    a.freeze_panes(1, 1)
    a.set_column(0, 0, 20); a.set_column(3, 3, None, None, {"hidden": True})
    a.write_row(0, 0, ["Größe", "Betrag", "世界", "geheim", "Sum"], head)
    for r in range(1, 1501):
        a.write_row(r, 0, [f"Row {r}", r, r / 4, "hidden"])
        a.write_formula(r, 4, f"=B{r + 1}+C{r + 1}", None, r + r / 4)
    a.set_row(4, None, None, {"hidden": True})
    a.merge_range("G2:I4", "Merged words", b.add_format({"align": "center", "valign": "vcenter"}))
    a.write_url("G6", "https://example.com/a?b=1", string="A link")
    a.write_url("G7", "internal:'Second sheet'!B3", string="Go there")
    a.write_comment("G8", "Checked\nby hand")
    a.write_string("G9", "=not a formula"); a.write_boolean("G10", True); a.write_formula("G11", "=1/0", None, "#DIV/0!")
    a.write("G12", "line one\nline two", b.add_format({"text_wrap": True}))
    a.conditional_format("B2:B9", {"type": "cell", "criteria": ">", "value": 5, "format": b.add_format({"bg_color": "#FFC7CE"})})
    s = b.add_worksheet("Second sheet"); s.set_tab_color("#FF0000"); s.write("B3", "target")
    b.add_worksheet("Hidden").hide()
    b.add_worksheet("Empty")
    t = b.add_worksheet("Table")
    t.add_table("B2:C5", {"data": [["x", 1], ["y", 2], ["z", 3]], "columns": [{"header": "Name"}, {"header": "Value"}]})
    b.close()

    b = xlsxwriter.Workbook(str(d / "far.xlsx"))
    s = b.add_worksheet(); s.write("A1", "start"); s.write(1048575, 16383, "end"); b.close()
    b = xlsxwriter.Workbook(str(d / "mac.xlsx"), {"date_1904": True})
    s = b.add_worksheet(); s.write_datetime(0, 0, D(2026, 12, 23), b.add_format({"num_format": "yyyy-mm-dd"})); b.close()

    # Written by hand: shared formulas, no cell addresses, inline and rich text, other prefixes, an odd place for the workbook.
    ns = 'xmlns:x="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"'
    rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"
    with zipfile.ZipFile(d / "hand.xlsx", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", "<Types/>")
        z.writestr("_rels/.rels", f'<Relationships><Relationship Id="a" Type="{rel}officeDocument" Target="/odd/wb.xml"/></Relationships>')
        z.writestr("odd/_rels/wb.xml.rels", f'<Relationships><Relationship Id="s1" Type="{rel}worksheet" Target="../sheets/one.xml"/><Relationship Id="ss" Type="{rel}sharedStrings" Target="words.xml"/></Relationships>')
        z.writestr("odd/wb.xml", f'<x:workbook {ns}><x:sheets><x:sheet name="A &amp; B" sheetId="1" r:id="s1"/></x:sheets></x:workbook>')
        z.writestr("odd/words.xml", f'<x:sst {ns}><x:si><x:r><x:t>rich </x:t></x:r><x:r><x:t>text</x:t></x:r><x:rPh><x:t>no</x:t></x:rPh></x:si></x:sst>')
        z.writestr("sheets/one.xml", f'<x:worksheet {ns}><x:sheetData><x:row><x:c t="s"><x:v>0</x:v></x:c><x:c t="inlineStr"><x:is><x:t>in &lt;line&gt;</x:t></x:is></x:c></x:row>'
                   '<x:row r="3"><x:c r="B3"><x:f t="shared" ref="B3:B4" si="0">A3*$C$1+SUM(D$1:D3)&amp;"A3"</x:f><x:v>1</x:v></x:c></x:row><x:row r="4"><x:c r="B4"><x:f t="shared" si="0"/><x:v>2</x:v></x:c></x:row></x:sheetData></x:worksheet>')
    data = (d / "book.xlsx").read_bytes()
    (d / "cut.xlsx").write_bytes(data[:len(data) // 2])
    (d / "words.xlsx").write_bytes(b"not a workbook")
    with zipfile.ZipFile(d / "nosheet.xlsx", "w") as z: z.writestr("xl/workbook.xml", "<workbook/>")


def main():
    p = argparse.ArgumentParser(); p.add_argument("exe", type=Path); p.add_argument("out", type=Path); a = p.parse_args()
    out = a.out.resolve(); out.mkdir(parents=True); src = out / "src"; src.mkdir()
    samples(src)
    before = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in src.iterdir()}
    env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_LOCALE="en-US", GLIMPSE_TEST_NOLAUNCH="1")
    bad = []

    def show(name, script="wait:100"):
        r = subprocess.run([str(a.exe), "--snap", str(src / name), str(out / f"{name}-{abs(hash(script)) % 9999}.png"), "--script", script], capture_output=True, env=env, timeout=120)
        return r.stdout.decode("utf8", "replace")

    def check(what, good, more=""):
        print("PASS " if good else "FAIL ", what, "" if good else f" <- {more}", flush=True)
        if not good: bad.append(what)

    rows = lambda t: [l[10:] for l in t.splitlines() if l.startswith("doc row = ")]
    picks = lambda t: [l.split("sheet select = ")[1] for l in t.splitlines() if "sheet select = " in l]

    t = show("formats.xlsx")
    got = [r.removesuffix(" | ").removesuffix(" |") for r in rows(t)]
    for i, (v, f, want) in enumerate(FORMATS):
        have = got[i] if i < len(got) else None
        check(f"{v} as {f}", have == want, f"{have!r}, not {want!r}")

    t = show("book.xlsx")
    r = rows(t)
    check("previewer", "previewer=files.sheet" in t, t[-300:])
    check("size, frozen part, merged cells", "sheet size = 1501 x 7, frozen 1 x 1, merged 1" in t, re.findall("sheet size.*", t))
    check("words of the head", r[0].startswith("Größe | Betrag | 世界 | geheim | Sum"), r[:1])
    check("saved results of formulas", r[2].startswith("Row 2 | 2 | 0.5 | hidden | 2.5"), r[2:3])
    check("sheets, without the hidden one", [l[12:] for l in t.splitlines() if l.startswith("doc sheet = ")] == ["Orders *", "Second sheet", "Empty", "Table"], t[:400])
    check("colours of the head", "sheet look = A1 fill 1F4E78 color FFFFFF bold align 2" in t, re.findall("look = A1.*", t))
    check("a conditional colour", "look = B7 fill FFC7CE" in t and "look = B6 fill FFC7CE" not in t, re.findall("look = B[67].*", t))
    check("hidden sheets are named in the info", "Hidden sheets = 1" in t)

    # Keys: the click gives the grid the arrow keys, Esc gives them back.
    t = show("book.xlsx", "click:60,80;wait:80;key:down;key:right;key:right;key:right;ckey:end;ckey:home;ckey:down;ckey:a;key:esc;wait:80")
    q = picks(t)
    check("arrow keys, over a hidden column", [x.split(" | ")[0] for x in q[2:6]] == ["A3", "B3", "C3", "E3"], q)
    check("the formula of the cell", "=B3+C3" in q[5], q[5:6])
    check("Ctrl+End, Ctrl+Home, Ctrl+Down", [x.split(" | ")[0] for x in q[6:9]] == ["G1501", "A1", "A1501"], q[6:9])
    check("select all: count and sum", "A1:I1501" in q[9] and "count 7512" in q[9], q[9:10])
    for ref, what, words in (("G6", "a link", "link https://example.com/a?b=1"), ("G8", "a note", "note Checked by hand"), ("G9", "text like a formula", "=not a formula |  |"), ("G10", "a truth value", "TRUE"), ("G11", "an error", "#DIV/0!")):
        n = int(ref[1:])
        t = show("book.xlsx", "click:60,80;" + "key:right;" * 5 + "key:down;" * (n - 2 if n < 5 else n - 5) + "wait:60")
        check(what, any(x.startswith(ref + " ") and words in x for x in picks(t)), picks(t)[-1:])
    t = show("book.xlsx", "ckey:pgdn;wait:500;ckey:pgdn;wait:500;ckey:pgdn;wait:500")
    check("the next sheets", all(f"doc status = Excel workbook  ·  {n}" in t for n in ("Second sheet", "Empty", "Table")), re.findall("doc status.*", t))
    check("a table's own colours", "sheet look = B2 fill" in t and "bold" in re.findall("look = B2.*", t)[-1], re.findall("look = B2.*", t))
    t = show("book.xlsx", "ckey:f;wait:200;type:Row 1499;wait:900")
    check("find selects the cell", any(x.startswith("A1500 | Row 1499") for x in picks(t)), picks(t)[-2:])

    t = show("far.xlsx", "click:60,80;ckey:end;wait:300")
    check("the last cell Excel has", any(x.startswith("XFD1048576 | end") for x in picks(t)), picks(t))
    check("dates counted from 1904", rows(show("mac.xlsx")) == ["2026-12-23 | "], rows(show("mac.xlsx")))
    t = show("hand.xlsx", "click:120,80;wait:50;key:down;key:down;key:down;wait:50")
    r = rows(t)
    check("other prefixes, rich and inline text, no addresses", r and r[0] == "rich text | in <line> | ", r)
    check("a shared formula follows its row", any('=A4*$C$1+SUM(D$1:D4)&"A3"' in x for x in picks(t)), picks(t))
    for n in ("cut.xlsx", "words.xlsx", "nosheet.xlsx"): check(f"{n} ends in the details card", "previewer=files.info" in show(n), show(n)[-200:])
    after = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in src.iterdir()}
    check("no file changed", before == after)
    print(len(bad), "failed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
