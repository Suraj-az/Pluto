"""Synthetic PDF preservation and exact reviewed bytes. Use a fresh output."""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
from pypdf import PdfReader, PdfWriter
from pypdf.generic import (ArrayObject, BooleanObject, DecodedStreamObject, DictionaryObject,
                            NameObject, RectangleObject, TextStringObject)

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)
key=NameObject


def fixture(name):
    writer=PdfWriter()
    page=writer.add_blank_page(width=320,height=410)
    writer.add_blank_page(width=450,height=530)
    writer.add_metadata({"/Title":"Before","/Author":"Paper Trail"})
    if name in ("signature","form","annotation"):
        data=DictionaryObject({key("/Type"):key("/Annot"),key("/Rect"):RectangleObject((10,20,100,45))})
        if name=="annotation":
            data[key("/Subtype")]=key("/Text")
            data[key("/Contents")]=TextStringObject("Comment")
        else:
            data[key("/Subtype")]=key("/Widget")
            data[key("/T")]=TextStringObject("Name")
            data[key("/FT")]=key("/Sig" if name=="signature" else "/Tx")
            if name=="signature":
                data[key("/V")]=writer._add_object(DictionaryObject({key("/Type"):key("/Sig"),
                                                    key("/Contents"):TextStringObject("test field")}))
        field=writer._add_object(data)
        page[key("/Annots")]=ArrayObject([field])
        if name!="annotation":
            writer.root_object[key("/AcroForm")]=DictionaryObject({key("/Fields"):ArrayObject([field])})
    if name=="bookmark":
        writer.add_outline_item(title="Intro",page_number=0)
    if name=="tagged":
        writer.root_object[key("/MarkInfo")]=DictionaryObject({key("/Marked"):BooleanObject(True)})
        writer.root_object[key("/StructTreeRoot")]=writer._add_object(DictionaryObject({key("/Type"):key("/StructTreeRoot")}))
        xmp=DecodedStreamObject()
        xmp.set_data(b'<x:xmpmeta xmlns:x="adobe:ns:meta/">TEST-KEYWORD</x:xmpmeta>')
        xmp[key("/Type")]=key("/Metadata")
        xmp[key("/Subtype")]=key("/XML")
        page[key("/Metadata")]=writer._add_object(xmp)
    if name=="attached":
        writer.add_attachment("example.txt",b"Attachment")
    if name=="encrypted":
        writer.encrypt("",owner_password="fixture-password")
    src=root/(name+".pdf")
    writer.write(src)
    return src


def run(name,src,steps):
    work=root/name
    work.mkdir()
    before=hashlib.sha256(src.read_bytes()).digest()
    script=work/"steps.txt"
    script.write_text("\n".join(["waitjob","testsize:1140,810","theme:dark","wait:300","x:review"]+steps),
                      encoding="utf-8-sig")
    env=dict(os.environ,PLUTO_EDIT_TEST=f"{src}|@{script}|{work}",PLUTO_TEST_CLIPBOARD="1",TEMP=str(work),TMP=str(work))
    subprocess.run([exe,"--snap",src,work/"host.png","--wait","55000","--timeout","55000"],
                   timeout=60,cwd=work,env=env,check=True)
    log=(work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, log[-1700:]
    assert before==hashlib.sha256(src.read_bytes()).digest()
    assert not list(work.rglob(".pluto-save-*")),list(work.iterdir())
    print(name,ascii(re.findall("reviewed=.*",log)),flush=True)
    return log


def check_copy(log,path):
    matches=re.findall(r"reviewed=1 risks=\d+ digest=(\d+) bytes=(\d+)",log)
    assert matches,log[-1550:]
    expected,n=map(int,matches[-1])
    assert path.stat().st_size==n
    digest=14695981039346656037
    raw=path.read_bytes()
    # Our fixtures are single-revision files. A shorter rewrite must truncate
    # the old PDFium trailer as well as replacing the document information.
    assert raw.count(b"%%EOF")==1 and raw.rstrip().endswith(b"%%EOF"), path
    for b in raw:
        digest=((digest^b)*1099511628211)&0xffffffffffffffff
    assert digest==expected
    return PdfReader(path,strict=True)


review=["press:Review copy","waitjob","x:review","wait:350","snap:review.png"]
for name,label in [("plain",""),("form","form fields"),("signature","digital signatures"),
                   ("annotation","annotations or links"),("bookmark","bookmarks"),
                   ("tagged","accessibility tags"),("attached","attachments")]:
    src=fixture(name)
    out=root/(name+"-copy.pdf")
    extra=["x:meta:remove=1"] if name=="tagged" else ["x:meta:title=Reviewed"]
    steps=["x:rotate_right","tool:Text box","click:0.19,0.3","type:REVIEW SAMPLE","key:Esc","set:Task=Export"]
    log=run(name,src,steps+extra+review+[f"saveas:{out}","waitjob"])
    pdf=check_copy(log,out)
    assert len(pdf.pages)==2 and pdf.pages[0].rotation==90 and "REVIEW" in pdf.pages[0].extract_text()
    assert label in log and "Changed output pages 1." in log
    if name=="tagged":
        assert not pdf.metadata and b"TEST-KEYWORD" not in pdf.pages[0]["/Metadata"].get_data()
    else:
        assert pdf.metadata.title=="Reviewed" and pdf.metadata.author=="Paper Trail"

src=fixture("encrypted")
out=root/"encrypted-copy.pdf"
log=run("encrypted",src,["x:rotate_right","expect:dirty=0","snap:blocked.png",f"saveas:{out}","waitjob"])
assert "encryption" in log and not out.exists()
log=run("stale",root/"plain.pdf",["set:Task=Export"]+review+["x:meta:author=Changed","x:review","undo","x:review"]+
        review+["x:rotate_right","x:review"])
assert re.findall("reviewed=(.)",log)==list("010010")
log=run("replace",root/"annotation.pdf",["x:rotate_right","answer:replace","save","waitjob","expect:dirty=1"])
assert "annotations or links" in log
print("PASS strict reopen, original hashes, exact output, document risk warnings and invalidation")
