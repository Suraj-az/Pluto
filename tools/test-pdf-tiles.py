"""Exercise the simple raster, high-zoom tiles, scrolling and jump cancellation."""
import os
from pathlib import Path
import re
import subprocess
import sys
from PIL import Image, ImageDraw

exe, work = [Path(a).resolve() for a in sys.argv[1:3]]
work.mkdir(parents=True, exist_ok=True)
env = dict(os.environ, PLUTO_TEST_PDF_TILES="1")
pages = []
for channel in range(3):
    colour = tuple(220 if i == channel else 18 for i in range(3))
    page = Image.new("RGB", (900, 1100), colour)
    draw = ImageDraw.Draw(page)
    for i in range(0,900,13):
        draw.line((i,0,i+200,1100), fill=tuple(c//2 for c in colour))
    pages.append(page)
pdf = work/"drawing.pdf"
pages[0].save(pdf, "PDF", save_all=True, append_images=pages[1:])
def run(name, script, page):
    png = work/(name+".png")
    r = subprocess.run([exe, "--snap", pdf, png, "--script", script], capture_output=True, env=env, timeout=25)
    trace = (r.stdout+r.stderr).decode("utf8","replace")
    (work/(name+".txt")).write_text(trace, encoding="utf8")
    assert r.returncode == 0, trace[-360:]
    tiles = re.findall(r"tile page=(\d+) x=\d+ y=\d+ size=(\d+)x(\d+) of (\d+)x(\d+)", trace)
    if not page:
        assert not tiles
    else:
        assert sum(int(p)==page for p,*_ in tiles) >= 2, trace[-400:]
        assert all(int(w)<=768 and int(h)<=768 for _,w,h,_,_ in tiles)
        im = Image.open(png).convert("RGB")
        w,h = im.size
        area = im.crop((w//4,h//3,3*w//4,2*h//3))
        # The centre spans tile boundaries. No blank lines or old page colour.
        lo = area.getchannel(page-1).getextrema()[0]
        assert lo > 45 and all(area.getchannel(i).getextrema()[1] < 90 for i in range(3) if i != page-1), area.getextrema()
    print("PASS", name, len(tiles), "tiles", flush=True)
zoom = "wait:180;" + "key:plus;"*9 + "wait:800;"
run("normal", "wait:320", 0)
run("pan", zoom+"wheel:400,400,-480;wait:850", 1)
run("jump", zoom+"key:end;wait:100;key:home;wait:60;key:end;wait:1200", 3)
