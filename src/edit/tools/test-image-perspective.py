"""Run against a private build and a new evidence directory."""
import os
from pathlib import Path
import subprocess
import sys
import time

from PIL import Image, ImageDraw, ImageOps

exe, root = (Path(s).resolve() for s in sys.argv[1:3])
root.mkdir(parents=True)


def run(name, src, commands, change=None, **opts):
    folder = root/name
    folder.mkdir()
    before = src.read_bytes()
    steps = folder/"steps.txt"
    setup = ["waitjob", "tool:Crop", "press:Correct perspective", "waitjob", "expect:windows=2",
             "testsize:1080,700", "wait:300", "x:paper"]
    steps.write_text("\n".join(setup + commands), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{steps}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               PLUTO_EDITS_DIR=str(folder/"projects"), TEMP=str(folder), TMP=str(folder), **opts)
    deadline = time.monotonic()+60
    with subprocess.Popen([exe, "--snap", src, folder/"host.png", "--wait", "55000", "--timeout", "55000"],
                          env=env, cwd=folder) as p:
        try:
            if change:
                while not (folder/"pause.png").exists():
                    assert p.poll() is None and time.monotonic() < deadline-3
                    time.sleep(.025)
                change()
            p.wait(timeout=max(.01, deadline-time.monotonic()))
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(5)
    log = (folder/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert p.returncode == 0 and "done: 0 failure(s)" in log and "FAIL" not in log, log[-1400:]
    assert not list(root.rglob(".pluto-save-*"))
    if not change:
        assert before == src.read_bytes()
    print("pass", name, flush=True)
    return log


def save(name):
    return ["waitjob", f"saveas:{root/name}", "waitjob"]


# Independent trapezoid fixture. Parallel horizontal lines converge in reverse
# proportion to edge width. Sample inside each cell, clear of its number.
def point(u, v):
    f = v*440 / (600*(1-v)+440*v)
    return 100-80*f+(440+160*f)*u, 40+400*f


photo = root/"receipt.png"
paper = Image.new("RGB", (640,480), "#353d4a")
d = ImageDraw.Draw(paper)
colors = ["#b9472e","#4294ac","#e2b644","#237155","#fcfcfc","#6764ab","#745e4e","#81b3a2","#254878"]
for i, color in enumerate(colors):
    x, y = i%3, i//3
    d.polygon([point((x+a)/3,(y+b)/3) for a,b in [(0,0),(1,0),(1,1),(0,1)]], fill=color, outline="#141414",width=2)
    d.text(point((x+.45)/3,(y+.43)/3),str(i+1),fill="black" if i==4 else "white",font_size=28)
paper.save(photo)
corners = ["x:corner 0 100 40", "x:corner 1 540 40", "x:corner 2 620 440", "x:corner 3 20 440"]
log=run("grid", photo, corners+["waitjob", "snap:corrected.png", "x:paper", *save("page.png"),
    "x:corner 0 639 479", "x:corner 2 580 420 cancel", *save("invalid.png"), "press:Reset corners",
    *save("reset.png"), "undo", *save("undo.png"), "redo", *save("redo.png")])
page = Image.open(root/"page.png").convert("RGB")
assert page.size == (600,408), (page.size,log[-1000:])
for i,col in enumerate(colors):
    expected = Image.new("RGB", (1,1), col).getpixel((0,0))
    assert page.getpixel((i%3*200+55,i//3*136+35)) == expected
# Compare the digit at the centre using the destination pixel centre and
# bilinear weights, rather than rounding to an adjacent ink pixel.
for x,y in [(300,204),(300,202),(295,206),(305,204),(305,210)]:
    sx,sy=point((x+.5)/600,(y+.5)/408)
    sx-=.5
    sy-=.5
    v = sum(paper.getpixel((i,j))[0]*(1-abs(i-sx))*(1-abs(j-sy))
            for i in [int(sx),int(sx)+1] for j in [int(sy),int(sy)+1])
    assert abs(page.getpixel((x,y))[0]-v) <= 1,(x,y,v,page.getpixel((x,y)))
for name, expected in [("invalid",page),("reset",paper),("undo",page),("redo",paper)]:
    actual=Image.open(root/(name+".png")).convert("RGB")
    assert actual.size == expected.size and actual.tobytes()==expected.tobytes(), name

for o in (2,6,8):
    src=root/f"ori{o}.png"
    ex=Image.Exif()
    ex[274]=o
    paper.save(src,exif=ex)
    run(f"rotated{o}", src, save(f"saved{o}.png"))
    assert Image.open(root/f"saved{o}.png").convert("RGB").tobytes() == ImageOps.exif_transpose(Image.open(src)).tobytes()

large = root/"large.png"
paper.resize((3840,2880)).save(large)
run("cancel",large,save("cancel.png"),PLUTO_TEST_STOP_PAGE="1")
assert not (root/"cancel.png").exists()
collision=root/"collision.png"
collision.write_bytes(b"keep me")
run("preserve",photo,save("collision.png"))
assert collision.read_bytes()==b"keep me"
run("stale",large,["snap:pause.png","wait:1100",*save("stale.png")],lambda: large.write_bytes(photo.read_bytes()))
assert not (root/"stale.png").exists()
print("PASS corners, grid, preview, undo, EXIF, cancel, collision and source revision")
