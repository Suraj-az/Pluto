"""Nothing typed is lost: a side-panel box, an open cell or a renamed item counts on save, close and sign-out, and a partial export is no save.
Usage: python test-save-fields.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import sys
import zipfile

from docx import Document
from openpyxl import Workbook, load_workbook
import pymupdf

from text_checks import root, save, session

pool, jobs = ThreadPoolExecutor(3), []


def go(name, data, steps, ext, *said, check=None):
    def one():
        log = session(name, data, steps, ext)
        for line in said: assert line in log, (name, line, log[-2500:])
        if check: check(log)
    jobs.append(pool.submit(one))


def made(build, ext):
    path = root / ("fixture" + ext); build(path); return path.read_bytes()


def workbook(path):
    book = Workbook(); book.active.append(["alpha", 1]); book.create_sheet("Two").append(["second", 2]); book.save(path)


def words(path):
    doc = Document(); doc.add_paragraph("alpha text"); doc.save(path)


def pdf(path):
    with pymupdf.open() as doc: doc.new_page().insert_text((60, 60), "page"); doc.save(path)


def archive(path):
    with zipfile.ZipFile(path, "w") as z: z.writestr("one.txt", "one"); z.writestr("two.txt", "two")


sheet, letter, page, packed = made(workbook, ".xlsx"), made(words, ".docx"), made(pdf, ".pdf"), made(archive, ".zip")
table = b"a,b\r\n1,2\r\n3,4\r\n"
ask, stay = 'dialog: "Save changes?" -> Cancel', ["answer:cancel", "close", "wait:300", "expect:windows=1", "expect:dirty=1"]

# A box in the side panel: closing asks, saving writes it, signing out waits. Only looked at, it changes nothing.
title = ["tool:Details", "focus:Title"]
go("sheet-close", sheet, [*title, "type:New title", *stay], "xlsx", ask)
go("sheet-save", sheet, [*title, "type:New title", *save("sheet-save", "copy.xlsx"), "expect:dirty=0"], "xlsx",
   check=lambda log: load_workbook(root/"sheet-save/copy.xlsx").properties.title == "New title" or sys.exit("title lost"))
go("sheet-look", sheet, [*title, "expect:signout=1", "save", "expect:dirty=0", "close", "wait:300", "expect:windows=0"], "xlsx", "No changes to save")
go("pdf-close", page, ["set:Task=Export", "focus:Title", "type:New", *stay], "pdf", ask)

# An open cell. A formula that can't be read keeps the window open.
go("csv-close", table, ["x:cell:1,0", "type:changed", *stay], "csv", ask)
go("csv-save", table, ["x:cell:1,0", "type:changed", *save("csv-save", "copy.csv"), "expect:dirty=0"], "csv",
   check=lambda log: (root/"csv-save/copy.csv").read_bytes() == b"a,b\r\nchanged,2\r\n3,4\r\n" or sys.exit("cell lost"))
go("cell-save", sheet, ["x:go=A1", "type:changed", "answer:cancel", "save", "expect:dirty=1"], "xlsx", 'dialog: "Replace the original?" -> Cancel')
go("formula", sheet, ["x:go=A1", "type:=SUM(1,", "close", "wait:300", "expect:windows=1", "x:entry", "save", "x:entry"], "xlsx", "entry =SUM(1,")

# The item being renamed in an archive
go("archive-rename", packed, ["x:select one.txt", "key:F2", "waitjob", "type:first", "answer:cancel", "close", "waitjob", "wait:300", "expect:windows=1", "expect:dirty=1"], "zip", ask)

# Windows signs out: it waits for edits, typed or finished, and goes on without them.
go("signout", b"one\n", ["expect:signout=1", "type:x", "expect:signout=0", "undo", "expect:signout=1"], "txt")
go("signout-cell", table, ["x:cell:1,0", "type:changed", "expect:signout=0", "expect:dirty=1"], "csv")

# A copy that holds only a part leaves the document edited.
for ext in "csv", "txt":
    go("part-" + ext, sheet, ["x:go=Two!A1", "x:enter=edited", *save("part-" + ext, "part." + ext), "expect:dirty=1", *stay], "xlsx", "Still editing source.xlsx", ask)
go("part-word", letter, ["x:title=Changed", *save("part-word", "part.txt"), "expect:dirty=1", *stay], "docx", "Still editing source.docx", ask)

for job in jobs: job.result()
print("PASS typed text, open cells, sign-out and partial copies")
