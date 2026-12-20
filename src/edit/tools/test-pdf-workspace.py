"""Generate a 300-page image PDF. Use a fresh test folder."""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
from PIL import Image, ImageDraw
from pypdf import PdfReader, PdfWriter
from pypdf.generic import DecodedStreamObject, NameObject, NumberObject

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
src = root/"receipts.pdf"


def receipt(n):
    im = Image.new("RGB", (240,312), "white")
    d = ImageDraw.Draw(im)
    d.rectangle((19,22,221,66), fill=["#244558","#18816d","#455ea1","#9b4c3c"][n%4])
    d.text((27,34), f"Receipt   {n:03d}", fill="white", font_size=20)
    for y in range(96,225,28):
        d.rectangle((23,y,111,y+5), fill="#c7cdd2")
        d.rectangle((177,y,214,y+5), fill="#7d8992")
    d.line((23,241,216,241), "#3d5661", 2)
    d.text((118,250), f"Total   {n*3}.00", fill="#192934", font_size=15)
    return im


receipt(1).save(src, "PDF", resolution=72, save_all=True, append_images=[receipt(i) for i in range(2,301)])
before = hashlib.sha256(src.read_bytes()).digest()
steps = ["waitjob","theme:dark","testsize:1140,760","wait:350","expect:pages=300",
         "press:Page overview","wait:650","snap:overview.png","expect:render-budget","x:workspace",
         "set:Go to page=298","skey:End","skey:Left","x:workspace","snap:end.png",
         "press:Right","x:workspace","press:Open page","testsize:840,560","wait:180","x:workspace",
         "testsize:1140,760","wait:200","x:workspace","press:Page overview","undo","x:workspace",
         "press:Move up","x:workspace","undo","x:workspace","redo","x:workspace","undo",
         "set:Task=Find pages","x:workspace","press:First page","press:Last page","x:workspace",
         "set:Task=Fill and mark","x:workspace","tool:Text box","click:0.28,0.36","type:Sample",
         "key:Esc","set:Task=Find pages","set:Go to page=1","set:Text in added labels=sample","press:Next","x:workspace",
         "set:Task=Export","x:workspace","snap:export.png","set:Task=Organize","press:Page overview"]
for i in range(1,31):
    steps += [f"set:Go to page={i if i%2 else 301-i}", "expect:render-budget"]
steps += ["set:Go to page=300","wait:750","expect:render-budget","x:workspace","press:Open page","wait:600",
          "expect:render-budget","x:workspace","snap:page.png",f"saveas:{root/'copy.pdf'}","waitjob"]
script=root/"steps.txt"
script.write_text("\n".join(steps), encoding="utf-8-sig")
env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{root}", PLUTO_TEST_CLIPBOARD="1", TEMP=str(root),TMP=str(root))
subprocess.run([exe,"--snap",src,root/"host.png","--wait","55000","--timeout","55000"], timeout=60,cwd=root,check=True,env=env)
log = (root/"edit-test.txt").read_text(encoding="utf-8-sig")
assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, [s for s in log.splitlines() if "FAIL" in s]
states = re.findall(r"page=(\d+) source=(\d+) selection=(\d+) overview=(\d+) peak-bitmap=(\d+) peak-pending=(\d+)",log)
states = [tuple(map(int,row)) for row in states]
print("states",states)
assert [s[:4] for s in states] == [(1,1,1,1),(299,299,2,1),(299,299,2,1),
    (299,299,2,0),(299,299,2,0),(299,299,2,1),(298,299,2,1),(299,299,2,1),(298,299,2,1),
    (299,299,2,1),(300,300,1,1),(300,300,1,0),(300,300,1,0),(300,300,1,0),(300,300,1,1),(300,300,1,0)]
assert 0 < states[-1][4] <= 64<<20 and 0 < states[-1][5] <= 40<<20
pending = [int(v) for v in re.findall(r"queued (\d+)",log)]
print("pending after rapid navigation",pending[-1],"largest observed queue",max(pending))
pages=PdfReader(root/"copy.pdf").pages
assert all(page.rotation == 0 for page in pages)
assert len(pages)==300 and "Sample" in pages[-1].extract_text()


def scan_image(page):
    objects = page["/Resources"]["/XObject"]
    return objects[next(iter(objects))].get_object().get_data()


base = PdfReader(src)
assert all(scan_image(a) == scan_image(b) for a, b in zip(base.pages, pages, strict=True))
assert before == hashlib.sha256(src.read_bytes()).digest()
print("PASS scan overview, range, identity, navigation, markup, cache and output")

# Each jump should retire stale thumbnail requests even when the PDF worker
# is busy decoding the last viewport. Keep just one full raster in the generator.
work = root/"pressure"
work.mkdir()
large = work/"scans.pdf"
writer = PdfWriter()
# Lossless grayscale forces work even at thumbnail size. PDFium can decode
# the JPEGs in the first fixture at reduced resolution almost immediately.
for i in range(1, 49):
    page = writer.add_page(base.pages[i-1])
    objects = page["/Resources"]["/XObject"]
    stream = DecodedStreamObject()
    with receipt(i).convert("L").resize((2400, 3120)) as im:
        stream.set_data(im.tobytes())
    stream = stream.flate_encode()
    for key, value in dict(Type="/XObject", Subtype="/Image", ColorSpace="/DeviceGray",
                           BitsPerComponent=8, Width=2400, Height=3120).items():
        stream[NameObject("/"+key)] = NumberObject(value) if isinstance(value, int) else NameObject(value)
    objects[next(iter(objects))] = writer._add_object(stream)
writer.write(large)
before = hashlib.sha256(large.read_bytes()).digest()
script = work/"steps.txt"
steps = ["waitjob", "testsize:1140,760", "expect:pages=48", "press:Page overview"]
for i in range(1, 17):
    steps += [f"x:page:{i if i%2 else 49-i}", "expect:render-budget"]
steps += ["x:page:48", "press:Open page", "wait:4000", "expect:render-budget", "x:workspace", "snap:final.png"]
script.write_text("\n".join(steps), encoding="utf-8-sig")
env = dict(os.environ, PLUTO_EDIT_TEST=f"{large}|@{script}|{work}", PLUTO_TEST_CLIPBOARD="1", TEMP=str(work), TMP=str(work))
subprocess.run([exe, "--snap", large, work/"host.png", "--wait", "55000", "--timeout", "55000"],
               timeout=60, cwd=work, check=True, env=env)
log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, log[-1300:]
queue = [int(v) for v in re.findall(r"queued (\d+)", log)]
print("large scans, pending requests", queue)
assert len(queue) == 17 and max(queue) <= 8 and queue[-1] == 0
assert "page=48 source=48 selection=1 overview=0" in log
assert before == hashlib.sha256(large.read_bytes()).digest()
print("PASS high-resolution scan navigation and queue drain")
