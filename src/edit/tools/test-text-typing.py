"""Typing: whole characters, undo of the open cell only, one line ending when lines moved, notes for text that doesn't fit, colours that stay.
Usage: python test-text-typing.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor

from openpyxl import Workbook, load_workbook
from PIL import Image

from text_checks import root, save, session

pool, jobs = ThreadPoolExecutor(3), []


def go(name, data, steps, ext, *said, check=None):
    def one():
        log = session(name, data, steps, ext)
        for line in said: assert line in log, (name, line, log[-2500:])
        if check: check(root/name, log)
    jobs.append(pool.submit(one))


def same(file, want):
    def check(work, log):
        got = (work/file).read_bytes()
        assert got == want, (file, got[:200], want[:200])
    return check


def book(value):
    path = root/"book.xlsx"
    b = Workbook(); b.active.append([value, 1]); b.save(path)
    return path.read_bytes()


# Emoji are one character everywhere: panel box, text, open cells.
smile = "\U0001F642"
go("emoji-text", ("a" + smile + "b").encode(), ["key:end", "key:left", "key:backspace", "key:home", "key:right", "type:" + smile + smile, "key:left", "key:delete",
   *save("emoji-text", "copy.txt")], "txt", check=same("copy.txt", ("a" + smile + "b").encode()))
go("emoji-cell", b"a,b\r\n1,2\r\n", ["x:cell:1,0", "type:x" + smile, "key:backspace", "key:enter", "x:expect:cell:1,0=x", *save("emoji-cell", "copy.csv")], "csv",
   check=same("copy.csv", b"a,b\r\nx,2\r\n"))
short, full = book("alpha"), book("x" * 20000)
go("emoji-sheet", short, ["x:go=A1", "type:x" + smile, "key:backspace", "key:enter", *save("emoji-sheet", "copy.xlsx")], "xlsx",
   check=lambda work, log: load_workbook(work/"copy.xlsx").active["A1"].value == "x" or exit("emoji left"))

# A panel box has a caret; Up and Down go on from what was typed.
go("box", short, ["tool:Details", "focus:Title", "type:ac" + smile, "key:backspace", "key:left", "type:b", "expect:field=Title=abc", "key:home", "key:delete", "expect:field=Title=bc",
                  "ckey:a", "ckey:c", "key:end", "ckey:v", "expect:field=Title=bcbc", "snap:dark.png", "theme:light", "snap:light.png"], "xlsx")
go("number", b"line\n" * 90, ["focus:Go to line", "type:40", "key:up", "expect:field=Go to line=41", "key:down", "key:down", "expect:field=Go to line=39"], "txt")

# Ctrl+Z in an open cell gives back its text and leaves the table alone.
go("undo", b"a,b\r\n1,2\r\n", ["x:cell:1,1", "type:9", "key:enter", "x:cell:1,0", "type:changed", "ckey:z", "key:enter", "x:expect:cell:1,0=1", "x:expect:cell:1,1=9"], "csv")

# Mixed endings stay with their lines, or the file gets one.
mixed = b"one\r\ntwo\nthree\r\nfour\nfive\n"
ask = 'dialog: "Use one line ending?"'
go("mixed-line", mixed, ["key:end", "type:!", *save("mixed-line", "copy.txt")], "txt", check=lambda work, log: same("copy.txt", mixed.replace(b"one", b"one!"))(work, log) or ask not in log or exit("asked"))
go("mixed-cancel", mixed, ["key:enter", "answer:cancel", *save("mixed-cancel", "copy.txt"), "expect:dirty=1"], "txt", ask + " -> Cancel",
   check=lambda work, log: (work/"copy.txt").exists() and exit("saved"))
# Down one line, delete it, add one at the end: as many lines as before, but others
go("mixed-moved", mixed, ["key:down", "skey:down", "key:delete", "ckey:end", "type:six", "key:enter", "answer:Unix (LF)", *save("mixed-moved", "copy.txt"), "expect:dirty=0"], "txt", ask,
   check=same("copy.txt", b"one\nthree\nfour\nfive\nsix\n"))
rows = b"n,v\r\n2,b\n1,a\r\n3,c\n"
go("mixed-cell", rows, ["x:cell:1,1", "type:z", *save("mixed-cell", "copy.csv")], "csv", check=same("copy.csv", rows.replace(b"2,b", b"2,z")))
go("mixed-sort", rows, ["x:cell:1,0", "press:Sort A\u2192Z", "waitjob", "answer:Windows (CRLF)", *save("mixed-sort", "copy.csv")], "csv", ask,
   check=same("copy.csv", b"n,v\r\n1,a\r\n2,b\r\n3,c\r\n"))

# Text that doesn't fit says so.
twice = ["ckey:a", "ckey:c", "key:end", "ckey:v", "key:enter"]
go("long-cell", b"a,b\r\n" + b"x" * 60000 + b",2\r\n", ["x:cell:1,0", "key:f2", *twice], "csv", "A cell holds 100,000 characters here.")
go("long-sheet", full, ["x:go=A1", "key:f2", *twice], "xlsx", "A cell holds 32,767 characters.")

# Decimal commas, and inches in pasted cells
go("commas", "n;v\r\n1,5;a\r\n12;b\r\n1.000,25;c\r\n2,25;d\r\n".encode(), ["x:cell:1,0", "press:Sort A\u2192Z", "waitjob", *save("commas", "copy.csv")], "csv", "numbers",
   check=same("copy.csv", b"n;v\r\n1,5;a\r\n2,25;d\r\n12;b\r\n1.000,25;c\r\n"))
go("inches", b"a,b\r\n1,2\r\n", ["x:cell:1,0", 'x:paste_block:5" pipe\u21e5"two\u21b5lines"', "waitjob", "press:Paste block", 'x:expect:cell:1,0=5" pipe', *save("inches", "copy.csv")], "csv",
   check=same("copy.csv", b'a,b\r\n"5"" pipe","two\nlines"\r\n'.replace(b"\n", b"\r\n").replace(b"\r\r", b"\r")))


# Colours don't go away while typing.
def coloured(work, log):
    def count(name):
        with Image.open(work/name) as im:
            return sum(n for n, (r, g, b) in im.convert("RGB").crop((60, 60, 700, 600)).getcolors(1 << 24) if max(r, g, b) - min(r, g, b) > 60)
    before, during, lines = (count(n) for n in ("before.png", "during.png", "lines.png"))
    print("coloured pixels", before, during, lines, flush=True)
    assert before > 500 and during > before * .9 and lines > before * .9


code = b"def work(name):\n    return \"text\"  # note\n" * 60
go("colours", code, ["wait:350", "waitjob", "snap:before.png", "type:x", "snap:during.png", "key:enter", "snap:lines.png"], "py", check=coloured)

# The right-click menu does what the keys do. A click beside the selection moves there first.
menu = ["rclick:0.5,0.5", "menu:Select all", "rclick:0.5,0.5", "menu:Copy", "rclick:0.5,0.5", "expect:dirty=0", "menu:Cut", "rclick:0.5,0.5", "expect:dirty=1",
        "menu:Paste", "rclick:0.5,0.5", "menu:Paste", "rclick:0.5,0.5"]
go("menu-text", b"one\ntwo\n", [*menu, *save("menu-text", "copy.txt")], "txt", "Cut|Copy|Paste|Select all", check=same("copy.txt", b"one\ntwo\none\ntwo\n"))
go("menu-cells", b"a,b\r\n1,2\r\n3,4\r\n", ["x:cell:1,0", "skey:right", "ckey:x", "x:cell:2,0", "menu:Paste", "rclick:0.05,0.09", "waitjob", "press:Paste block", "menu:Select all", "rclick:0.05,0.09", "snap:cells.png",
   *save("menu-cells", "copy.csv")], "csv", "Cut|Copy|Paste|Select all", check=lambda work, log: b"1,2" in (work/"copy.csv").read_bytes() or exit("not pasted"))

for job in jobs: job.result()
print("PASS characters, open cells, line endings, limits, numbers, colours and the menu")
