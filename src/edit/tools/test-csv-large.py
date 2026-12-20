"""Windows + psutil. Time scripted work and sample private memory on the test PID only."""
import os
import re
import time
import subprocess
import psutil
from text_checks import exe, root, session, save


def measured(label, data, steps):
    work = root/label
    work.mkdir()
    source = work/"source.csv"
    source.write_bytes(data)
    script = work/"steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1140,760", "mem:open", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work/"edits"),
               TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    samples = []
    start = time.perf_counter()
    p = subprocess.Popen([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                         cwd=work, env=env)
    try:
        proc = psutil.Process(p.pid)
        while p.poll() is None:
            elapsed = time.perf_counter() - start
            if elapsed > 59.9:
                raise TimeoutError(label)
            try:
                samples.append((elapsed*1000, proc.memory_info().private/(1024*1024)))
            except (psutil.NoSuchProcess, psutil.AccessDenied):
                pass
            time.sleep(.01)
    finally:
        if p.poll() is None:
            p.kill()
            p.wait(timeout=5)
    assert p.returncode == 0 and samples
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and all(x not in log for x in ("FAIL", "TIMEOUT", "unknown command")), log[-2000:]
    assert source.read_bytes() == data and not list(work.rglob(".pluto-save-*"))
    print(label, "sampled peak private MiB", round(max(m for _,m in samples),1))
    (work/"memory.tsv").write_text("ms\tprivate_MiB\n" + "".join(f"{t:.1f}\t{m:.2f}\n" for t,m in samples))
    for line in log.splitlines():
        if re.search("mem |content ready|: press:|: cancel|cancelled|waitjob: done|saved .* in |window closed|done: 0", line):
            print(line)
    return log


for n in [1000, 100000]:
    label = str(n)
    data = b"id,team,number\r\n" + b"".join(f"{i:06},Blue,{i*7}\r\n".encode() for i in range(n,0,-1))
    measured(label, data, ["x:cell:1,0", "press:Sort ascending", "waitjob", "mem:sort", "x:expect:cell:1,0=000001",
        "undo", "expect:dirty=0", "press:Find and filter", "set:Find in all columns=blue", "press:Apply filters",
        "waitjob", "mem:filter", "press:Clear filters", *save(label, "grid.csv"), "mem:save",
        "set:View as text=1", "waitjob", "mem:text", *save(label, "raw.csv"),
        "set:View as text=0", "waitjob", "expect:dirty=0", f"x:expect:size={n+1}x3", "mem:back"])
    for name in ("grid", "raw"):
        assert (root/label/(name+".csv")).read_bytes() == data
    session(label+"-again", (root/label/"raw.csv").read_bytes(),
            [f"x:expect:size={n+1}x3", f"x:expect:cell:{n},0=000001", "expect:dirty=0"], "csv")

# Place a high surrogate at the end of the first writer buffer.
sample = "x"*32767 + '🙂,"a""b\r\nc"\n' + 'z,🪐\r' * 17500
for name, codec, bom in [("utf8", "utf-8", b"\xef\xbb\xbf"), ("le", "utf-16-le", b"\xff\xfe"),
                         ("be", "utf-16-be", b"\xfe\xff")]:
    data = bom + sample.encode(codec)
    session(name, data, [*save(name, "grid.csv"), "set:View as text=1", "waitjob",
        *save(name, "text.csv"), "set:View as text=0", "waitjob", "expect:dirty=0"], "csv")
    assert (root/name/"grid.csv").read_bytes() == data == (root/name/"text.csv").read_bytes()

# A large payload gives the ordinary Cancel command time to interrupt the worker.
for n in (1000, 100000):
    label = f"cancel-{n}"
    data = b"name,amount\r\n" + (b"x"*(24000000//n) + b",019\r\n")*n
    log = measured(label, data, ["x:cell:1,1", "x:paste_cells:020", "expect:dirty=1",
        "saveas:" + str(root/label/"cancel.csv"), "cancel", "waitjob", "expect:dirty=1", "mem:cancel",
        "undo", "expect:dirty=0"])
    assert "cancel requested" in log and not (root/label/"cancel.csv").exists(), log[-1400:]

data = b"header,other\n" + b"first," + b"y"*(64 << 20)
log = session("oversized", data, ["x:csv_read", "type:no", "expect:dirty=0", "snap:read.png"], "csv")
assert "readonly=1 excerpt=1" in log
data = b"a,b\n" + b"x,"*4096 + b"z\n"
log = session("wide", data, ["x:csv_read", "expect:dirty=0"], "csv")
assert "readonly=1" in log
print("PASS streamed saves, view switching, cancellation, boundary characters and read-only limits")
