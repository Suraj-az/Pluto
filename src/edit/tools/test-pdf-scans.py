"""Generated documents, two readers, no physical printer."""
import io
from PIL import Image, ImageDraw
import pymupdf
from pypdf import PdfReader
from audio_checks import root,session

def fixture(name, defect=None):
    path=root/(name+".pdf")
    with pymupdf.open() as doc:
        for i in range(3):
            page=doc.new_page(width=360,height=480)
            im=Image.new("RGB",(1000,1333),"#f8f7f0")
            draw=ImageDraw.Draw(im)
            for y in range(5,1320,35):
                draw.text((120,y),"Page %d    1234    abcde   Documents and notes   "%(i+1)*3,fill="black")
            draw.rectangle((260,410,760,910),fill=["red","green","blue"][i])
            draw.text((469,644),"Pluto scan",fill="white")
            stream=io.BytesIO()
            im.save(stream,"PNG")
            page.insert_image(page.rect,stream=stream.getvalue())
            if i==1: page.set_rotation(90)
            if i==2:
                if defect=="text": page.insert_text((20,25),"Searchable OCR",render_mode=3)
                if defect=="vector": page.draw_line((10,10),(80,80))
                if defect=="link": page.insert_link(dict(kind=pymupdf.LINK_URI,uri="https://example.com",**{"from":pymupdf.Rect(2,2,20,20)}))
        doc.set_metadata({"author":"Fixture author"})
        doc.save(path)
    return path

panel=["set:Task=Export"]
compare=["press:Compare scans","waitjob","x:scan_size"]
save=["press:Save smaller copy","waitjob","x:scan_size"]
source=fixture("scan")
log=session(source,"export",[*panel,"set:Go to page=2",*compare,"snap:detail.png","set:Detail=100%",
    "snap:normal.png",*save,"press:Back to pages","expect:dirty=0"])
print([v for v in log.splitlines() if "sample=" in v])
target=root/"scan (smaller).pdf"
assert 0<target.stat().st_size<source.stat().st_size and "Saved scan (smaller).pdf" in log
print("bytes",source.stat().st_size,target.stat().st_size)
with pymupdf.open(source) as original, pymupdf.open(target) as result:
    assert not result.metadata.get("author")
    assert len(result)==len(original)==3
    for i,page in enumerate(result):
        assert page.rect==original[i].rect and not page.get_text() and len(page.get_images())==1
        pix=page.get_pixmap(matrix=pymupdf.Matrix(2,2))
        rgb=pix.pixel(pix.width//2-50,pix.height//2-50)
        assert max(range(3),key=rgb.__getitem__)==i,(i,rgb)
        pix.save(str(root/f"reader2-{i}.png"))
assert all(not p.extract_text() for p in PdfReader(target).pages)
session(target,"reopen",["set:Go to page=3","wait:550","snap:reopened.png"])
for defect in ["text","vector","link"]:
    log=session(fixture(defect,defect),defect,[*panel,*compare,"expect:dirty=0"])
    assert "sample=0" in log and "Page 3" in log
log=session(source,"tiny",[*panel,"set:Limit (0 off)=1",*compare,*save])
assert "No file saved" in log
log=session(source,"stop",[*panel,"presscancel:Compare scans","waitjob",*compare,
    "presscancel:Save smaller copy","waitjob","x:scan_size"])
assert "Stopped" in log
log=session(source,"disk",[*panel,*compare,*save],PLUTO_TEST_SCAN_DISK="1")
assert "Check disk space" in log
assert list(root.glob("scan (smaller)*"))==[target] and not list(root.rglob(".pluto-save-*"))
print("PASS scan estimate, zoom, two readers, OCR, vectors, links, target, cancellation and write failure")
