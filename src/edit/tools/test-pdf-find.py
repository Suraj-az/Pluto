"""Run against an isolated Pluto.exe with a fresh output folder."""
from pathlib import Path
import hashlib
import os
import re
import subprocess
import sys
from PIL import Image, ImageDraw, ImageFont
from pypdf import PdfWriter

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
blank, text, scan = root/"blank.pdf",root/"letters.pdf",root/"scans.pdf"
writer = PdfWriter()
for angle in (0,90,270):
    writer.add_blank_page(612,792).rotate(angle)
writer.write(blank)
im = Image.new("RGB",(1400,960),"white")
draw = ImageDraw.Draw(im)
font = ImageFont.truetype("arial.ttf",78)
draw.text((100,185),"PLUTO RECEIPT 4829",font=font,fill="black")
draw.text((100,398),"WINDOWS DOCUMENT",font=font,fill="black")
im.transpose(Image.Transpose.ROTATE_90).save(scan,"PDF",resolution=144,save_all=True,append_images=[im,im])


def run(name, src, steps):
    work = root/name
    work.mkdir()
    before=hashlib.sha256(src.read_bytes()).digest()
    script=work/"steps.txt"
    script.write_text("\n".join(["waitjob","testsize:1140,760","theme:dark","wait:300","x:findstate"]+steps),
                      encoding="utf-8-sig")
    env=dict(os.environ,PLUTO_EDIT_TEST=f"{src}|@{script}|{work}",PLUTO_TEST_CLIPBOARD="1",
             TEMP=str(work),TMP=str(work))
    subprocess.run([exe,"--snap",src,work/"host.png","--wait","55000","--timeout","55000"],
                   check=True,timeout=60,cwd=work,env=env)
    log=(work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, [l for l in log.splitlines() if "FAIL" in l]
    assert hashlib.sha256(src.read_bytes()).digest()==before
    print(name,ascii(re.findall("found=.*",log)),flush=True)
    assert "found=0 boxes=0 busy=0 page=1 scan=0" in log
    return log


steps=["tool:Text box"]
for i in range(1,4):
    steps.extend([f"x:page:{i}","click:0.25,0.25","type:Álvarez — Αθήνα София","key:Esc"])
run("prepare",blank,steps+[f"saveas:{text}","waitjob"])
log=run("text",text,["set:Task=Find pages","set:Search text=áLVaREZ","press:Find text","waitjob","x:findstate",
    "press:Later","x:findstate","press:Copy match","x:copiedtext","wait:300","snap:rotated.png",
    "press:Earlier","press:Earlier","x:findstate","set:Search text=софия","press:Find text","waitjob","x:findstate",
    "press:Copy match","x:copiedtext","x:rotate_right","x:findstate","undo","x:findstate"])
assert re.findall(r"found=3 boxes=7 busy=0 page=(\d)",log)==["1","2","3"]
assert "copied=Álvarez" in log and "copied=София" in log
assert re.findall(r"found=(\d+)",log)[-2:]==["0","0"]
with Image.open(root/"text"/"rotated.png") as screenshot:
    region = screenshot.convert("RGB").crop((460,325,625,420))
    accent = sum(n for n,(r,g,b) in region.getcolors(165*95) if max(r,g,b)-min(r,g,b)>25)
    assert accent>25, accent

log=run("scan",scan,["x:rotate_right","set:Task=Find pages","set:Search text=receipt",
    "press:Read scan","waitjob","x:findstate","snap:ocr.png"])
if "Windows has no text recognition" in log or "OCR is unavailable" in log:
    print("SKIP OCR recognition. Install a Windows OCR language to exercise the positive case.")
else:
    assert "found=1 boxes=1 busy=0 page=1 scan=1" in log
    log=run("copy",scan,["x:page:2","set:Task=Find pages","set:Search text=Receipt","press:Read scan",
        "waitjob","press:Copy match","x:copiedtext","press:Copy scan text","x:copiedtext","x:page:3","x:findstate"])
    assert "COPIED=RECEIPT" in log.upper() and "4829" in log
    assert "found=0 boxes=0 busy=0 page=3 scan=0" in log
for name, action in [("delete","x:delete"),("reorder","x:move:1,3")]:
    log=run(name,scan,["set:Task=Find pages","press:Read scan",action,"waitjob","x:findstate","expect:dirty=1"])
    assert re.findall("found=.*",log)[-1].startswith("found=0 boxes=0 busy=0")
print("PASS page search, navigation, clipboard, rotated highlight and invalidation")
