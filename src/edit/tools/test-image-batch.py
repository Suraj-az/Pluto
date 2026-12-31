"""Accept the development executable and a fresh scratch path."""
import os
import ctypes
from pathlib import Path
import random
import subprocess
import sys
import time

from PIL import Image

exe, root = (Path(p).resolve() for p in sys.argv[1:3])
root.mkdir(parents=True)


def run(name, paths, steps, stop="", during=None):
    work = root / name
    work.mkdir()
    script = work / "steps.txt"
    start = ["waitjob", "tool:Save options", "press:Share-ready copy", "waitjob"] + ["x:add=" + str(p) for p in paths[1:]]
    script.write_text("\n".join(start + ["waitjob", "x:batch_plan"] + steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{paths[0]}|@{script}|{work}",
               PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_OUTPUT_STOP=stop, TEMP=str(work), TMP=str(work))
    deadline = time.monotonic() + 60
    with subprocess.Popen([exe, "--snap", paths[0], work/"host.png", "--wait", "55000", "--timeout", "55000"],
                          env=env, cwd=work) as proc:
        try:
            if during:
                while not (work/"review.png").exists():
                    assert proc.poll() is None and time.monotonic() < deadline-2
                    time.sleep(.025)
                during()
            # Read the test child's high-water mark only. Codec helpers are separate processes.
            class Counters(ctypes.Structure):
                _fields_ = [("cb", ctypes.c_uint32), ("faults", ctypes.c_uint32),
                            ("peak", ctypes.c_size_t), ("rest", ctypes.c_size_t * 7)]
            mem = Counters()
            mem.cb = ctypes.sizeof(mem)
            peak = 0
            while proc.poll() is None:
                assert time.monotonic() < deadline
                if ctypes.windll.psapi.GetProcessMemoryInfo(ctypes.c_void_p(int(proc._handle)),ctypes.byref(mem),mem.cb):
                    peak = max(peak,mem.peak)
                time.sleep(.08)
            print(name, "peak working set", peak, flush=True)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(5)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert proc.returncode == 0 and "done: 0 failure(s)" in log and "FAIL" not in log, log[-1250:]
    assert f"planned {len(paths)}" in log and not list(root.rglob(".pluto-save-*")), log[-1000:]
    print("pass", name, log.splitlines()[-1], flush=True)
    return log


paths = []
for i in range(100):
    p = root / ("same.jpg" if i == 1 else "same.png" if i == 0 else f"file{i}.png")
    paths.append(p)
    if i == 99:
        p.write_bytes(b"not an image")
        continue
    im = Image.new("RGBA", (240, 120) if i%2 else (120, 240), (90, 140, 20, 96))
    if i == 1:
        im = im.convert("RGB")
    im.save(p)
taken = root / "same (share).png"
taken.write_bytes(b"untouched")
steps = ["set:Format=PNG (keeps transparency)", "set:Longest side=Custom", "set:Maximum=96", "waitjob",
         "snap:review.png", "save", "waitjob", "x:result", "save", "waitjob", "x:result"]
log = run("hundred", paths, steps, "c1")
assert "Stopped · 1 of 100 saved" in log and "99 of 100 saved · 1 failed" in log, log[-1500:]
assert taken.read_bytes() == b"untouched" and len(list(root.glob("* (share*.png"))) == 100
for n, dims in [(2,(48,96)), (3,(96,48))]:
    with Image.open(root / f"same (share {n}).png") as image:
        assert image.size == dims
        if n == 2:
            assert image.convert("RGBA").getpixel((10,20))[3] == 96
assert not (root/"file99 (share).png").exists()
single = root/"single.png"
work=root/"single"
work.mkdir()
steps=work/"steps.txt"
steps.write_text(f"waitjob\ntool:Resize\nset:Width=48\nsaveas:{single}\nwaitjob",encoding="utf-8-sig")
env=dict(os.environ,PLUTO_EDIT_TEST=f"{paths[0]}|@{steps}|{work}",PLUTO_TEST_CLIPBOARD="1",TEMP=str(work),TMP=str(work))
subprocess.run([exe,"--snap",paths[0],work/"host.png","--wait","55000","--timeout","55000"],
               timeout=60,cwd=work,check=True,env=env)
assert "done: 0 failure(s)" in (work/"edit-test.txt").read_text(encoding="utf-8-sig")
assert Image.open(single).convert("RGBA").tobytes() == Image.open(root/"same (share 2).png").convert("RGBA").tobytes()

first, second = root/"first.png", root/"second.png"
Image.frombytes("RGB", (480,360), random.Random(74).randbytes(480*360*3)).save(first)
Image.new("RGB",(160,100),"red").save(second)
jpeg = ["set:Format=JPEG (opaque)", "waitjob", "set:Quality=91", "set:Limit file size=on", "set:Maximum per file=5"]
log = run("limit", [first, second], jpeg+["save","waitjob","x:result","save","waitjob","x:result"])
assert "Target missed" in log and not (root/"first (share).jpg").exists(), log[-850:]
assert len(list(root.glob("second (share*.jpg"))) == 1 and (root/"second (share).jpg").stat().st_size <= 5120
def change():
    Image.new("RGB", (120,80),"green").save(second)
    (root/"first (share).png").write_bytes(b"another writer")
log = run("race", [first, second], ["snap:review.png","wait:1000","save","waitjob","x:result"], during=change)
assert "0 of 2 saved" in log and "Output name taken" in log, log[-850:]
assert not (root/"second (share).png").exists() and (root/"first (share).png").read_bytes()==b"another writer"
log = run("webp", [second], ["set:Format=WebP","waitjob","save","waitjob","x:result"])
assert "1 of 1 saved" in log and Image.open(root/"second (share).webp").size == (120,80)
print("PASS batch resize, duplicate stems, transparency, stop and retry, target and source checks")
