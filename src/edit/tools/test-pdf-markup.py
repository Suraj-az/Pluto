"""Pass Pluto.exe and a new scratch directory. Requires pypdf and PyMuPDF."""
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import sys

import pymupdf
from pypdf import PdfReader

exe, root = (Path(x).resolve() for x in sys.argv[1:3])
root.mkdir(parents=True)
source = root / "source.pdf"
with pymupdf.open() as pdf:
    for rot in (90, 270):
        page = pdf.new_page(width=620, height=800)
        page.insert_text((278, 405), "SEARCH", fontsize=16)
        page.set_cropbox(pymupdf.Rect(10, 20, 610, 780))
        page.set_rotation(rot)
    pdf.save(source)
before = (sha256(source.read_bytes()).hexdigest(), source.stat().st_mtime_ns)


def run(label, steps):
    d = root / label
    d.mkdir()
    script = d / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1140,760", "theme:dark", "wait:300", *steps]),
                      encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{d}", PLUTO_TEST_CLIPBOARD="1",
               TEMP=str(d), TMP=str(d))
    subprocess.run([exe, "--snap", source, d/"host.png", "--wait", "55000", "--timeout", "55000"],
                   env=env, cwd=d, check=True, timeout=60)
    log = (d / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command", log), log[-3500:]
    assert before == (sha256(source.read_bytes()).hexdigest(), source.stat().st_mtime_ns)
    assert not list(d.rglob(".pluto-save-*"))
    states = []
    for n, count, primary, cover, body in re.findall(r"marks=(\d+) selected=(\d+) primary=(\d+) cover=(\d+)(.*)", log):
        marks = {}
        for raw in re.findall(r"\[([0-9 .-]+)\]", body):
            ident, kind, *box, width, picked = map(float, raw.split())
            marks[ident] = (kind, box, width, picked)
        assert len(marks) == int(n) and sum(m[-1] for m in marks.values()) == int(count)
        states.append((int(primary), marks))
    print(label, [len(m) for _, m in states], flush=True)
    return states


draw = ["tool:Highlight", "drag:0.16,0.17,0.74,0.84", "tool:Rectangle", "drag:0.24,0.22,0.77,0.71",
        "tool:Line", "drag:0.18,0.17,0.78,0.77", "tool:Freehand ink", "drag:0.30,0.30,0.78,0.30",
        "tool:Cover box", "drag:0.4,0.38,0.60,0.62", "tool:Select / move"]
for num, angle in enumerate((90, 270), 1):
    out = root / f"copy-{angle}.pdf"
    states = run(f"stack-{angle}", [f"x:page:{num}", *draw,
        "click:0.35,0.6", "x:marks", "click:0.50,0.50", "x:marks", "press:Select below", "x:marks",
        "press:Bring to front", "x:marks", "undo", "x:marks", "redo", "x:marks", "press:Send to back",
        "x:marks", "undo", "click:0.355,0.345", "x:marks", "cclick:0.50,0.50", "x:marks",
        "cclick:0.5,0.5", "x:marks", "press:All marks", "x:marks", "snap:group.png",
        "key:Right", "skey:Down", "x:marks", "undo", "undo", "x:marks",
        "drag:0.5,0.5,0.56,0.57", "x:marks", "undo", "x:marks", "press:Left", "x:marks",
        "undo", "press:Middle", "x:marks", "undo", "x:marks", "ckey:d", "x:marks", "expect:pages=2",
        "key:Delete", "x:marks", "undo", "x:marks", "undo", "x:marks", "set:Task=Export",
        "snap:warning.png", f"saveas:{out}", "waitjob"])
    def selected(index):
        p, marks = states[index]
        return marks[p][0]

    assert [selected(i) for i in (0, 1, 2, 7)] == [1, 6, 2, 4]  # inside hollow rectangle, cover, ink, line
    ids = list(states[0][1])
    assert list(states[3][1])[-1] == ids[3] and list(states[4][1]) == ids
    assert states[5] == states[3] and list(states[6][1])[0] == ids[3]
    assert [sum(m[-1] for m in states[i][1].values()) for i in (8, 9, 10, 18)] == [2, 1, 5, 5]
    assert states[10] == states[12] == states[14] == states[17] == states[21]
    for ident, (_, box, _, _) in states[10][1].items():
        for i, dx, dy, tol in [(11, 1, 10, .02), (13, .06*760, .07*600, 2)]:
            moved = states[i][1][ident][1]
            assert all(abs(v-a-b) <= tol for v, a, b in zip(moved, box, [dx,dy,dx,dy])), (moved,box)
    assert len({m[1][0] for m in states[15][1].values()}) == 1
    middle = [(m[1][1]+m[1][3])/2 for m in states[16][1].values()]
    assert max(middle)-min(middle) < .02
    assert len(states[18][1]) == 10 and states[18] == states[20]
    assert list(states[19][1]) == list(states[10][1])
    page = PdfReader(out, strict=True).pages[num-1]
    assert page.rotation == angle and "SEARCH" in page.extract_text()
    with pymupdf.open(out) as pdf:
        page = pdf[num-1]
        assert page.search_for("SEARCH") and len(page.get_drawings()) == 5
        image = page.get_pixmap()
        assert image.pixel(image.width//2, image.height//2) == (255,255,255)

states = run("style", ["tool:Line", "set:Line width=7", "drag:0.11,0.11,0.45,0.11",
    "tool:Rectangle", "set:Line width=2", "drag:0.50,0.56,0.76,0.85", "tool:Select / move",
    "click:0.22,0.11", "press:Copy style", "click:0.50,0.67", "x:marks", "press:Apply style",
    "x:marks", "undo", "x:marks", "redo", "x:marks", "press:All marks", "drag:0.22,0.11,0.99,0.99",
    "x:marks", "undo", "x:marks", "x:page:2", "x:marks", "x:page:1", "x:marks"])
assert [list(m.values())[1][2] for _,m in states[:4]] == [2,7,2,7]
assert states[4] != states[5] and states[6] == (0,{}) and states[7][0] == 0
for m in states[4][1].values():
    x,y,r,b = m[1]
    assert 0 <= x < r <= 760 and 0 <= y < b <= 600
# Field size changes during input are part of the insertion. A second undo
# must never be required to remove an empty remnant of a newly typed box.
states = run("fields", ["tool:Text box", "click:0.17,0.16", "type:WWWWWW", "set:Font size=24",
    "press:Finish text", "x:marks", "undo", "x:marks", "expect:dirty=0", "redo", "x:marks",
    "tool:Select / move", "click:0.32,0.17", "x:marks", "press:Edit text", "set:Font size=12",
    "press:Finish text", "x:marks", "undo", "x:marks", "x:area:side", "click:0.5,0.1",
    "x:marks", "ckey:d", "expect:pages=3", "undo", "expect:pages=2"])
assert states[1] == (0,{}) and states[3][0] and not states[-1][0]
def width(s):
    box = next(iter(s[1].values()))[1]
    return box[2] - box[0]
assert width(states[0]) == width(states[2]) == width(states[5]) > width(states[4])*1.9
print("PASS rotated groups, stacking, precise hits, nudges, alignment, drag limits, fields, style, Undo, searchable covers")
