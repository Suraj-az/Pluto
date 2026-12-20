"""Pass a private Pluto.exe and a fresh folder. Requires pypdf and PyMuPDF."""
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from PIL import Image
import pymupdf
from pypdf import PdfReader

exe, root = (Path(x).resolve() for x in sys.argv[1:3])
root.mkdir(parents=True)
source, second, third = [root/(name+".pdf") for name in ("A","B","C")]
for src in (source,second,third):
    with pymupdf.open() as doc:
        for n in (1,2,3):
            page = doc.new_page(width=560+n*12, height=800)
            page.insert_text((44,68),src.stem+str(n),fontsize=22)
        doc.save(src)


def stamp(path):
    return sha256(path.read_bytes()).hexdigest(), path.stat().st_mtime_ns


def run(label, steps, during=None):
    folder = root/label
    folder.mkdir()
    script = folder/"steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1140,760", "theme:dark", "wait:300", *steps]),
                      encoding="utf-8-sig")
    before = {src:stamp(src) for src in (source,second,third)}
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_TEST_CLIPBOARD="1",
               TEMP=str(folder), TMP=str(folder))
    end = time.monotonic()+60
    with subprocess.Popen([exe,"--snap",source,folder/"host.png","--wait","55000","--timeout","55000"],
                          env=env,cwd=folder) as proc:
        try:
            if during:
                during(proc)
            proc.wait(timeout=max(.01,end-time.monotonic()))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    log = (folder/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert not proc.returncode and "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command",log), log[-3500:]
    assert all(stamp(f)==s for f,s in before.items())
    assert not list(root.rglob(".pluto-save-*"))
    result = re.findall(r"files=\d+.*",log)
    if label == "partial":
        assert "page=2 source=2" in log
    print(label,result,flush=True)
    return result


def labels(path):
    return [p.extract_text().replace("\xa0"," ").splitlines()[0].strip() for p in PdfReader(path, strict=True).pages]


setup = ["set:Task=Export", "press:Split or combine"]
inspect = ["press:Review files", "waitjob", "x:files"]
publish = ["press:Create files", "waitjob", "x:files"]
# A1 A2 A3 B1 B2 B3 C1 C2 C3 -> C3 A1 A2 A3 B1 B2 B3 C1 C2
data = run("ordered", ["set:Position=End of document", f"x:drop:{second}|{third}", "waitjob",
    "x:move:9,1", "x:page:1", "x:rotate_right", "tool:Text box", "click:0.2,0.3", "type:Extra", "key:Esc",
    *setup, "set:Output=Combine ranges", "set:Base name=Review", "set:Ranges=2, 5, 1, 5",
    "set:Reverse pages in each file=on", *inspect, "set:Page in file=2", "snap:order.png",
    *publish, "expect:dirty=1", "expect:pages=9"])
ordered = root/"Review (ordered).pdf"
assert labels(ordered) == ["B1","C3","B1","A1"], labels(ordered)
pages = PdfReader(ordered).pages
assert [p.rotation for p in pages] == [0,90,0,0] and "Extra" in pages[1].extract_text()
assert "files=1 committed=0" in data[0] and "files=1 committed=1" in data[1]
assert re.findall(r" (\d+)#\d+",data[1]) == ["5","1","5","2"]

run("selected", ["x:select:1,3","press:Extract","waitjob","x:files","set:Page in file=2",
    *publish, "expect:pages=3", "expect:dirty=0"])
assert labels(root/"A (selected).pdf")==["A1","A3"]
data = run("invalid", [*setup,"set:Output=One file per range","set:Ranges=2, 1-7", *inspect,
    "set:Ranges=1,2", "set:Base name=../oops", *inspect,"set:Base name=CON", *inspect,
    "set:Base name=New","set:Ranges=3-1",*inspect,"set:Ranges=",*inspect,
    "set:Ranges=1,,2",*inspect,"set:Ranges=1 2",*inspect])
assert len(data)==7 and all(x.startswith("files=0") for x in data)
assert not list(root.glob("New*.pdf"))

clash = root/"Trial (pages 1-2).pdf"
clash.write_bytes(b"keep this")
old = stamp(clash)
data = run("repeat", [*setup, "set:Output=One file per range", "set:Ranges=1-2,3,1-2",
    "set:Base name=Trial","set:Reverse pages in each file=on",*inspect,"press:Next file",
    "press:Previous file","snap:conflicts.png",*publish])
assert stamp(clash)==old
assert "files=3 committed=3" in data[1] and data[1].count("[1 1 ")==2
for k in (2,3):
    assert labels(root/f"Trial (pages 1-2) ({k}).pdf")==["A2","A1"]
assert labels(root/"Trial (page 3).pdf")==["A3"]

first, race = root/"Batch (page 1).pdf",root/"Batch (page 2).pdf"
def between(proc):
    end = time.monotonic()+25
    while not first.is_file():
        assert proc.poll() is None and time.monotonic()<end
        time.sleep(.02)
    between.first = stamp(first)
    race.write_bytes(b"other writer")
    between.race = stamp(race)


data = run("partial", [*setup,"set:Base name=Batch",*inspect,"x:stop_after:1",*publish,"wait:1100",
    "press:Retry unfinished","waitjob","x:files","x:workspace","snap:stopped.png","press:Check names again","waitjob",
    "x:files","press:Retry unfinished","waitjob","x:files","snap:complete.png"],between)
assert [int(re.search(r"committed=(\d+)",s)[1]) for s in data]==[0,1,1,1,3], data
assert between.first==stamp(first) and between.race==stamp(race)
assert labels(first)==["A1"] and labels(root/"Batch (page 2) (2).pdf")==["A2"]
assert labels(root/"Batch (page 3).pdf")==["A3"] and not (root/"Batch (page 1) (2).pdf").exists()
data = run("stale", ["x:move:2,1",*setup,*inspect,"undo","x:files","redo","x:files",*inspect,
    "x:rotate_left","x:files","expect:dirty=1"])
assert [x.split()[0] for x in data]==["files=3","files=0","files=0","files=3","files=0"]
run("legacy", ["x:split:every=2","waitjob"])
assert labels(root/"A (pages 1-2).pdf")==["A1","A2"]
assert labels(root/"A (page 3).pdf")==["A3"]
# A user's unrelated partial download must never be treated as our staging file.
quick = root/"quick-files"
quick.mkdir()
picture = root/"photo.png"
Image.new("RGB", (200,120), "yellow").save(picture)
targets = ["A (page 1).pdf","A (page 2).png","joined.pdf","photos.pdf"]
sentinels = [quick/(leaf+".part") for leaf in targets]
for path in sentinels:
    path.write_bytes(b"partial download")
old = [stamp(p) for p in sentinels]
run("quick", [f"quick:pdfsplit|{source}|{quick}|every=1", f"quick:pdfpng|{source}|{quick}|72",
    f"quick:pdfmerge|{quick/'joined.pdf'}|{source}|{third}", f"quick:img2pdf|{quick/'photos.pdf'}|a4=1|{picture}"])
assert [stamp(p) for p in sentinels] == old
assert labels(quick/targets[0])==["A1"]
with Image.open(quick/targets[1]) as image:
    assert image.width == 584
assert labels(quick/"joined.pdf")==["A1","A2","A3","C1","C2","C3"]
assert len(PdfReader(quick/"photos.pdf").pages)==1
# Occupy the quick command's full numbered-name range for the second
# file. This forces a late failure after the first file was published.
blocked = root/"blocked"
blocked.mkdir()
for i in range(1,1000):
    suffix = f" ({i})" if i>1 else ""
    (blocked/f"A (page 2){suffix}.pdf").write_bytes(b"occupied")
run("rollback", [f"quick:!pdfsplit|{source}|{blocked}|every=1"])
assert not (blocked/"A (page 1).pdf").exists()
assert len(list(blocked.iterdir()))==999 and all(p.read_bytes()==b"occupied" for p in blocked.iterdir())
print("PASS ordered document, selected extraction, repeated ranges, conflicts, interruption, retry, invalidation and private stages")
