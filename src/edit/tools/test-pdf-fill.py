"""Synthetic form checks. Use a fresh output folder."""
from pathlib import Path
import hashlib
import os
import re
import shutil
import subprocess
import sys

from PIL import Image
from pypdf import PdfReader, PdfWriter
from pypdf.generic import ArrayObject, DictionaryObject, NameObject, RectangleObject, TextStringObject

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
source, signed = root/"form.pdf", root/"signature-field.pdf"
writer = PdfWriter()
for rotation in (90,270):
    page = writer.add_blank_page(width=612, height=792)
    page.cropbox = RectangleObject((30,40,580,750))
    page.rotate(rotation)
writer.write(source)

# Simulate a signature field for the preservation warning only. No valid signature.
writer = PdfWriter()
page = writer.add_blank_page(width=612, height=792)
value = writer._add_object(DictionaryObject({NameObject("/Type"): NameObject("/Sig"),
                                             NameObject("/Contents"): TextStringObject("synthetic")}))
field = writer._add_object(DictionaryObject({NameObject("/FT"): NameObject("/Sig"),
                                             NameObject("/Subtype"): NameObject("/Widget"),
                                             NameObject("/T"): TextStringObject("Signature1"),
                                             NameObject("/Rect"): RectangleObject((30,40,100,100)),
                                             NameObject("/V"): value}))
page[NameObject("/Annots")] = ArrayObject([field])
writer.root_object[NameObject("/AcroForm")] = DictionaryObject({NameObject("/Fields"):ArrayObject([field])})
writer.write(signed)


def run(name, steps, original=source):
    folder = root/name
    folder.mkdir()
    before = hashlib.sha256(original.read_bytes()).digest()
    script = folder/"steps.txt"
    script.write_text("\n".join(["waitjob","testsize:1140,760","theme:dark","wait:300","x:form"] + steps),
                      encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{original}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               TEMP=str(folder), TMP=str(folder))
    subprocess.run([exe,"--snap",original,folder/"host.png","--wait","55000","--timeout","55000"],
                   timeout=60,cwd=folder,check=True,env=env)
    log = (folder/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, [l for l in log.splitlines() if "FAIL" in l]
    assert not list(folder.rglob(".pluto-save-*"))
    assert before == hashlib.sha256(original.read_bytes()).digest()
    print(name, re.findall("stored=.*",log),flush=True)
    return log


out = root/"filled.pdf"
name = "Renée Álvarez — München, Αθήνα, София"
log = run("write", ["set:Task=Mark up","press:Text box","click:0.13,0.12","type:Wrong name","key:Esc",
    "press:Edit text","ckey:a",f"type:{name}","key:Enter","type:Second line","press:Finish text","undo","redo",
    "set:Task=Fill","press:Check mark","click:0.25,0.35","press:Today's date","click:0.13,0.49",
    "press:Draw mark","drag:0.15,0.72,0.30,0.65,6","drag:0.16,0.77,0.33,0.77","x:form",
    "press:Finish mark","snap:first.png","x:page:2","wait:250","press:Use mark","click:0.45,0.58",
    "press:Forget saved mark","x:form","set:Task=Fill","press:Check mark","click:0.78,0.35","snap:last.png",f"saveas:{out}","waitjob"])
assert re.findall(r"stored=(\d) strokes=(\d) protected=(\d)",log)==[("0","0","0"),("1","2","0"),("0","0","0")]
pages = PdfReader(out,strict=True).pages
text = pages[0].extract_text()
print(ascii(text))
# PDFium's embedded Arial can map visually identical spaces and hyphens
# to their non-breaking and discretionary forms in the ToUnicode map.
text = text.replace("\xa0"," ").replace("\xad","-")
assert name in text and "Wrong" not in text and "Second line" in text and re.search(r"\d{4}-\d{2}-\d{2}",text)
assert [p.rotation for p in pages]==[90,270]
assert all(tuple(p.cropbox)==(30,40,580,750) for p in pages)
for p in pages:
    ops = [key for _,key in p.get_contents().operations]
    assert ops.count(b"m") >= 3 and ops.count(b"l") >= 4

for problem, text, reason in (("overflow","W"*125,"Text runs off page"),
                              ("missing-glyph","漢字","Arial can't print")):
    target = root/(problem+".pdf")
    log = run(problem,["tool:Text box","click:0.1,0.2","type:"+text,"key:Esc",f"saveas:{target}","waitjob","expect:dirty=1"])
    assert reason in log and not target.exists(), log[-1200:]

# A second editor must not inherit marks from a previous one.
log = run("window",["set:Task=Fill","press:Draw mark","drag:0.14,0.22,0.31,0.23","press:Finish mark",
                    "x:form",f"open:{source}","waitjob","x:form"])
assert re.findall(r"stored=(\d)",log)==["0","1","0"]
log = run("protected",["set:Task=Mark up","set:Task=Fill","press:Check mark","click:0.5,0.5","snap:warning.png",
                       f"saveas:{signed}","waitjob","expect:dirty=1",f"saveas:{root/'visual.pdf'}","waitjob"],signed)
assert "protected=1" in log and (root/"visual.pdf").is_file()

# Exercise a file-based print pipeline. No system printer or spooler.
gs, render = shutil.which("gswin64c"), shutil.which("pdftoppm")
if gs and render:
    printed = root/"print.pdf"
    subprocess.run([gs,"-q","-dSAFER","-dBATCH","-dNOPAUSE","-dUseCropBox","-sDEVICE=pdfwrite",
                    f"-sOutputFile={printed}",out],check=True,timeout=45)
    for doc in (out,printed):
        subprocess.run([render,"-png","-cropbox","-r","72",doc,root/doc.stem],check=True,timeout=45)
        for i, checks in enumerate([[(.25,.35),(.17,.49),(.20,.77)],[(.78,.35),(.49,.69)]],1):
            with Image.open(root/f"{doc.stem}-{i}.png") as image:
                w,h=image.size
                assert abs(w-710)<=1 and abs(h-550)<=1,(w,h)
                for x,y in checks:
                    u,v=int(w*x),int(h*y)
                    assert image.crop((u-16,v-16,u+16,v+16)).convert("L").getextrema()[0]<180,(doc,i,u,v)
    print("PASS file print and independent raster positions")
else:
    print("SKIP independent print check requires Ghostscript and Poppler")
print("PASS rotated cropped forms, multilingual text, visual marks, signature warning and isolation")
