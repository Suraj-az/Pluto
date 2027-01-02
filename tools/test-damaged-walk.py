"""Walk quickly through damaged files of every type: the healthy file after them must still open, and nothing may stay behind.
Usage: python test-damaged-walk.py <private Pluto.exe> <new output folder> [folder with more files] [--paired]"""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import time

import numpy as np
from PIL import Image
import psutil

paired = "--paired" in sys.argv
if paired:
    sys.argv.remove("--paired")
exe, out = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(); out.mkdir(parents=True); more = [Path(p) for p in sys.argv[3:]]
made = subprocess.run([sys.executable, Path(__file__).parents[1] / "src/thumbs/tools/thumb_matrix.py", str(exe), str(out / "made")], capture_output=True, timeout=200)
rng = random.Random(275); good = {}
for folder in [out / "made/good", *more]:
    for p in sorted(folder.rglob("*")):
        if p.is_file() and 0 < p.stat().st_size < 24 << 20: good.setdefault(p.suffix.lower(), p)
assert len(good) > 120, (len(good), made.stderr[-500:])


def damage(data, kind):
    if kind == 0: return data[:max(1, len(data) * 2 // 5)]
    b = bytearray(data)
    if kind == 1:   # wrong numbers where sizes and counts live, the signature kept
        for _ in range(24): b[rng.randrange(min(12, len(b) - 1), min(len(b), 2048))] = rng.choice((0, 1, 0x7F, 0x80, 0xFF, rng.randrange(256)))
    else: b[len(b) // 3:len(b) * 2 // 3] = bytes(len(b) * 2 // 3 - len(b) // 3)
    return bytes(b)


def walk(n, types, patience=1500):
    """Preview a group with either rapid navigation or alternating healthy controls."""
    kind, home = n % 3, out / f"walk{n:02}{'' if patience == 1500 else ' again'}"; folder, temp = home / "files", home / "temp"; folder.mkdir(parents=True); temp.mkdir(); colour = [(200, 40, 40), (40, 160, 60), (50, 80, 210)][kind]
    for i, ext in enumerate(types): (folder / f"{i:03} damaged{ext}").write_bytes(damage(good[ext].read_bytes(), kind))
    # Keep the rapid navigation pass. A separate paired run proves recovery
    # after every input, even if that reader consumes the normal arrow key.
    steps = ["size:900,640", "wait:300"]
    expected = []
    if paired:
        for i, damaged in enumerate(sorted(folder.iterdir())):
            sentinel = folder / f"{i:03} healthy-{chr(65 + i)}.png"
            rgb = (25 + 9 * i, 174, 50 if i % 2 else 210)
            Image.new("RGB", (640, 400), rgb).save(sentinel)
            shot = home / f"pair{i}.png"
            expected.append((damaged, sentinel, shot, rgb))
            if i:
                steps += ["nav:1", "wait:85"]
            # Keep the early diagnostic. A slow system codec can finish a
            # cancelled read after we navigate away. Verify the settled image
            # separately, in the very same process, without retrying the walk.
            steps += ["selection_status", "nav:1", "wait:280", "selection_status",
                      "wait:1550", "selection_status", f"snap:{shot}"]
    else:
        Image.new("RGB", (640, 400), colour).save(folder / "999 healthy.png")
        steps += ["key:right;wait:60"] * len(types) + [f"wait:{patience}", f"snap:{home / 'last.png'}"]
    files = sorted(folder.iterdir())
    before = {p.name: sha256(p.read_bytes()).digest() for p in files}
    env = dict(os.environ, TEMP=str(temp), TMP=str(temp), PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_DUMP_INFO="1")
    p = psutil.Popen([str(exe), "--snap", str(files[0]), str(home / "end.png"), *map(str, files[1:]), "--log", "--out", str(home / "log.txt"), "--wait", "300", "--timeout", "95000", "--script", ";".join(steps)], env=env, cwd=home, stdout=open(home / "steps.txt", "wb"), stderr=subprocess.DEVNULL)
    peak, children, end = 0, {}, time.time() + 100
    while p.poll() is None and time.time() < end:
        try:
            family = [p, *p.children(recursive=True)]; children |= {c.pid: c for c in family[1:]}; peak = max(peak, sum(c.memory_info().private for c in family))
        except psutil.Error: pass
        time.sleep(.05)
    late = p.poll() is None
    if late: [c.kill() for c in [*children.values(), p] if c.is_running()]
    errors = ["didn't finish"] if late else [f"exit code {p.returncode}"] if p.returncode else []
    # Shutdown can be asynchronous on a busy machine. Never wait for or
    # terminate an unrelated process that inherited the same numeric PID.
    _, alive = psutil.wait_procs([c for c in children.values() if c.is_running()], timeout=5)
    for child in alive:
        try:
            if child.is_running() and child.status() != psutil.STATUS_ZOMBIE:
                errors.append(f"still running after 5 s: {child.name()}")
        except psutil.NoSuchProcess:
            pass
    if {q.name: sha256(q.read_bytes()).digest() for q in folder.iterdir()} != before: errors.append("a file in the folder changed")
    left = [str(q.relative_to(temp)) for q in temp.rglob("*") if q.is_file() and q.parent.name != "pluto-test-logs"]   # its own log, asked for here
    if left: errors.append(f"left in the temporary folder: {left[:5]}")
    if paired:
        report = home / "log.txt"
        log = report.read_text("utf-8-sig", errors="replace") if report.is_file() else ""
        for damaged, sentinel, shot, rgb in expected:
            if (f"selection={damaged} " not in log or
                    f"selection={sentinel} resolved={sentinel.name} ready=1" not in log or not shot.exists()):
                errors.append(f"{damaged.name}: missing selection, recovery or snapshot")
                continue
            with Image.open(shot) as im:
                middle = im.convert("RGB").getpixel((im.width // 2, im.height // 2))
                if max(abs(a - b) for a, b in zip(middle, rgb)) > 5:
                    errors.append(f"{damaged.name}: wrong recovery picture {middle}")
    elif not (home / "last.png").exists(): errors.append("no last picture")
    else:
        px = np.asarray(Image.open(home / "last.png").convert("RGB")).astype(int); middle = px[px.shape[0] // 2 - 20:px.shape[0] // 2 + 20, px.shape[1] // 2 - 20:px.shape[1] // 2 + 20].reshape(-1, 3).mean(0)
        if abs(middle - colour).max() > 12 and patience == 1500 and not errors: return walk(n, types, 12000)   # a slow PC, or stuck?
        if abs(middle - colour).max() > 12:
            log = [re.sub(r"\S*[\\/]", "", x[11:]) for x in (home / "steps.txt").read_text("utf-8", "replace").splitlines()]
            errors.append(f"the healthy picture isn't shown: {middle.round()}\n" + "\n".join("FAIL   " + x[:150] for x in log[-60:]))
    if peak > 2 << 30: errors.append(f"used {peak >> 20} MB")
    return errors, peak >> 20, len(children), types


if __name__ == "__main__":
    types = sorted(good); size = 22; groups = [types[i:i + size] for i in range(0, len(types), size)]; jobs = [(k * len(groups) + i, g) for k in range(3) for i, g in enumerate(groups)]
    jobs = [(k * 3 + kind, g) for k, g in enumerate(groups) for kind in range(3)]; failed = 0; top = 0
    with ThreadPoolExecutor(4) as pool:
        for (n, g), (errors, peak, helpers, _) in zip(jobs, pool.map(lambda j: walk(*j), jobs)):
            top = max(top, peak); failed += bool(errors); print(f"{'FAIL' if errors else 'pass'} walk {n:02} {g[0]} to {g[-1]}: peak {peak} MB, {helpers} helpers {'; '.join(errors)}", flush=True)
    print(f"{len(types)} types damaged in 3 ways, {len(jobs)} walks, {failed} failed, highest peak {top} MB"); sys.exit(bool(failed))
