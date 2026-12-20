"""Pass a development Pluto.exe and a fresh scratch directory."""
from pathlib import Path
import hashlib
import os
import subprocess
import shutil
import sys

from PIL import Image, ImageDraw
from pypdf import PdfReader, PdfWriter

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
base = root/"letter.pdf"
extra = root/"a4.pdf"
writer = PdfWriter()
for n in range(1, 7):
    writer.add_blank_page(611+n, 792)
writer.write(base)
writer = PdfWriter()
writer.add_blank_page(595, 842).rotate(90)
writer.write(extra)
jpg, png, broken = root/"phone.jpg", root/"mirror.png", root/"broken.png"
im = Image.new("RGB", (400, 200), "#ff0000")
ImageDraw.Draw(im).rectangle((200,0,399,199),fill="#0000ff")
exif = Image.Exif()
exif[274] = 6
im.save(jpg, quality=97, dpi=(144,144), exif=exif)
exif[274] = 2
im.save(png, dpi=(96,96), exif=exif)
broken.write_bytes(b"broken")
originals = {p: hashlib.sha256(p.read_bytes()).digest() for p in root.iterdir()}


def run(name, steps, custom=False):
    folder = root/name
    folder.mkdir()
    script = folder/"steps.txt"
    script.write_text("\n".join(["waitjob","testsize:1140,760","theme:dark","wait:350"] + steps +
                                  [f"saveas:{folder/'out.pdf'}","waitjob"]),encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{base}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               TEMP=str(folder), TMP=str(folder))
    binary = exe
    if custom:
        # Scope the bindings to a disposable, private copy of the test binary.
        binary = folder / exe.name
        shutil.copyfile(exe, binary)
        shutil.copyfile(exe.with_name("pdfium.dll"), folder / "pdfium.dll")
        (folder / "pluto.ini").write_text("[Pluto]\nkey.edit.pdf_move_up=Ctrl+F7\nkey.edit.pdf_move_down=Ctrl+F8\n",
                                         encoding="utf-16")
    subprocess.run([binary,"--snap",base,folder/"host.png","--wait","55000","--timeout","55000"],
                   timeout=60,check=True,cwd=folder,env=env)
    log = (folder/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, log[-2250:]
    assert not list(folder.rglob(".pluto-save-*")), list(folder.iterdir())
    assert all(hashlib.sha256(p.read_bytes()).digest()==v for p,v in originals.items())
    pages = PdfReader(folder/"out.pdf", strict=True).pages
    print(name, [(float(p.mediabox.width),float(p.mediabox.height),p.rotation) for p in pages],flush=True)
    return pages, log


pages, log = run("insert", ["set:Position=Before selection", f"x:drop:{extra}|{jpg}|{png}",
    "waitjob","expect:pages=9","undo","expect:pages=6","redo","expect:pages=9",
    "x:page:2","wait:350","snap:fit.png","x:page:3","wait:350","snap:mirrored.png"])
assert pages[0].rotation == 90 and pages[0].mediabox.width == 595
assert round(pages[1].mediabox.height) == 842 and round(pages[2].mediabox.width)==842
assert len(pages[1].images)==1 and len(pages[2].images)==1 and pages[-1].mediabox.width==617
assert pages[2].images[0].image.convert("RGB").getpixel((10,20)) == (0,0,255)
pages, log = run("actual", ["set:Position=End of document","set:Picture size=Actual size (96 dpi minimum)",
    f"x:drop:{jpg}|{png}", "waitjob","expect:pages=8","wait:350","snap:actual.png"])
assert abs(pages[-2].mediabox.width-100)<.1 and abs(pages[-2].mediabox.height-200)<.1
assert abs(pages[-1].mediabox.width-300)<.1 and abs(pages[-1].mediabox.height-150)<.1
pages, log = run("broken", [f"x:drop:{extra}|{png}|{broken}","waitjob","expect:pages=6","expect:dirty=0",
                            f"x:insert:{extra}","waitjob","expect:pages=7"])
assert "Couldn't insert" in log and pages[1].rotation==90
pages, log = run("duplicate", ["x:select:1,3","press:Duplicate selected","expect:pages=8","press:Right",
                              "undo","undo","expect:pages=6","redo","redo","expect:pages=8"])
assert [p.mediabox.width for p in pages] == [612,613,614,612,614,615,616,617]
assert [p.rotation for p in pages] == [0,0,0,90,90,0,0,0]
pages, log = run("position", ["x:select:2,5","set:Move to page=6","press:Move after",
                              "set:Move to page=1","press:Move before","press:Delete","undo"])
assert [p.mediabox.width for p in pages] == [613,616,612,614,615,617]
pages, log = run("drag", ["press:Page overview","x:select:1,3","canceldrag:0.1,0.12,0.93,0.12",
                          "expect:dirty=0","drag:0.1,0.12,0.93,0.12","x:workspace","undo","redo"])
assert [p.mediabox.width for p in pages] == [613,615,616,612,614,617]
pages, log = run("keyboard", ["press:Page overview","x:select:2,4","menu:Move down","skey:F10",
                              "ckey:d","expect:pages=8","undo","expect:pages=6"])
assert [p.mediabox.width for p in pages] == [612,614,616,613,615,617]
pages, log = run("shortcuts", ["press:Page overview", "x:select:1", "ckey:Up", "expect:dirty=0",
                              "key:Right", "ckey:Down", "undo", "redo", "ckey:Up", "undo"])
assert [p.mediabox.width for p in pages] == [612,614,613,615,616,617]
pages, log = run("rebound", ["press:Page overview","x:select:2", "ckey:Down", "expect:dirty=0",
                            "x:select:2,4", "ckey:F8", "ckey:F7", "undo"], custom=True)
assert [p.mediabox.width for p in pages] == [612,614,616,613,615,617]
print("PASS mixed photo insertion, rollback, duplicate, placement, overview drag and page keybindings")
