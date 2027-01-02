"""Prove actual reader dispatch and recovery on the next file, including generic readers."""
import argparse
import concurrent.futures
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import time

from PIL import Image
import psutil
from reader_samples import make


def hashes(folder):
    return {str(p.relative_to(folder)): sha256(p.read_bytes()).hexdigest()
            for p in folder.rglob("*") if p.is_file()}


def run_one(reader, sample, exe, root):
    work = root / reader
    temp = work / "temp"
    temp.mkdir(parents=True)
    if reader == "core.info":
        # Exercise the host's last resort on a directory without the folder reader.
        exe = Path(shutil.copy2(exe, work / "Pluto.exe"))
        (work / "pluto.ini").write_text("[Pluto]\ntype_folders_shortcuts=0\n")
    broken = work / sample.name
    if sample.is_dir():
        broken.mkdir()
        (broken / "partial.png").write_bytes(b"\x89PNG")
    elif reader == "model.d3d":
        # Same over-limit statement as parser-checks, this time through the host.
        broken.write_bytes(b"#" + b"a" * (8 << 20) + b"\\n")
    else:
        data = sample.read_bytes()
        broken.write_bytes(data[:max(1, len(data) // 4)])
    healthy = work / "recovered.png"
    colour = (23, 147, 99)
    Image.new("RGB", (480, 320), colour).save(healthy)
    before = hashes(work)
    report, capture = work / "steps.txt", work / "last.png"
    script = "selection_status;nav:1;wait:450;selection_status;nav:1;wait:800;selection_status"
    env = dict(os.environ, TEMP=str(temp), TMP=str(temp), PLUTO_TEST_NOLAUNCH="1")
    if reader == "docs.json":
        env["PLUTO_TEST_JSON"] = "tree"
    cmd = [exe, "--snap", sample, capture, broken, healthy, "--log", "--out", report,
           "--wait", "350", "--timeout", "18000", "--script", script]
    errors = []
    children = set()
    peak_mb = peak_handles = 0
    with (work / "stdout.txt").open("wb") as trace:
        p = psutil.Popen(list(map(str, cmd)), env=env, cwd=work, stdout=trace, stderr=subprocess.STDOUT)
        start = time.monotonic()
        while p.poll() is None:
            try:
                family = [p] + p.children(recursive=True)
                children.update(family[1:])
                peak_mb = max(peak_mb, sum(c.memory_info().private for c in family) >> 20)
                peak_handles = max(peak_handles, sum(c.num_handles() for c in family))
            except psutil.Error:
                pass
            if time.monotonic() - start > 30 or peak_mb > 1024 or peak_handles > 4096:
                errors.append("exceeded time, memory or handle budget")
                if p.is_running():
                    p.kill()
                p.wait(timeout=5)
                break
            time.sleep(.05)
    _, alive = psutil.wait_procs(list(children), timeout=5)
    for child in alive:
        if child.is_running():
            errors.append("helper still running")
            child.kill()
    if p.returncode:
        errors.append(f"exit {p.returncode}")
    log = temp / "pluto-test-logs" / f"test-{p.pid}.log"
    text = log.read_text("utf-8-sig", errors="replace") if log.exists() else ""
    steps = report.read_text("utf-8-sig", errors="replace") if report.exists() else ""
    ready = re.findall(r" ready in [0-9.]+ ms \(([\w.]+)\)", text)
    attempted = re.findall(r" open " + re.escape(str(broken)) + r" with ([\w.]+)", text)
    if not ready or ready[0] != reader or f"selection={sample} resolved={sample.name} ready=1" not in steps:
        errors.append(f"positive reader {ready[:1]}")
    if reader not in attempted or f"selection={broken} " not in steps:
        errors.append(f"damage dispatch {attempted}")
    if (not ready or ready[-1] != "image.wic" or
            f"selection={healthy} resolved={healthy.name} ready=1" not in steps or not capture.exists()):
        errors.append("next image not ready")
    else:
        with Image.open(capture) as im:
            pixel = im.convert("RGB").getpixel((im.width // 2, im.height // 2))
            if max(abs(a-b) for a, b in zip(pixel, colour)) > 4:
                errors.append(f"stale pixels {pixel}")
    if any(not (work / k).exists() or sha256((work / k).read_bytes()).hexdigest() != v for k, v in before.items()):
        errors.append("test inputs changed")
    if any(q.is_file() and q.parent != log.parent for q in temp.rglob("*")):
        errors.append("temporary files left over")
    print(reader, errors or "pass", flush=True)
    return dict(reader=reader, sample=sample.name, attempts=attempted, ready=ready,
                peak_mib=peak_mb, peak_handles=peak_handles, errors=errors)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    args.out.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(dir=args.out.resolve(), prefix="matrix-"))
    print(root, flush=True)
    inventory = runpy.run_path(str(Path(__file__).with_name("format-inventory.py")))
    readers = {x.split("\t")[1] for x in inventory["compiled_routes"](exe) if x.startswith("viewer\t")}
    samples = make(root / "inputs", exe)
    # A dynamic dispatcher to user-installed providers, never opt the machine into it here.
    external = {"files.handler": "requires a separately installed and enabled Windows preview handler"}
    if readers != samples.keys() | external.keys():
        raise SystemExit(f"Reader coverage mismatch: {readers ^ (samples.keys() | external.keys())}")
    before = hashes(root / "inputs")
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        results = list(pool.map(lambda key: run_one(key, samples[key], exe, root), sorted(samples)))
    (root / "results.json").write_text(json.dumps(dict(readers=results, external=external), indent=2))
    if hashes(root / "inputs") != before:
        raise SystemExit("source sample changed")
    count = sum(bool(r["errors"]) for r in results)
    print(f"{len(results)} reader cases, {count} failed, external gaps: {external}", flush=True)
    if count:
        return True
    navigation = Path(__file__).with_name("test-navigation.py")
    subprocess.run([sys.executable, navigation, exe, root / "worker", root],
                   env=dict(os.environ, NAV_ONLY="reader-recovery"), timeout=240, check=True)
    return False


if __name__ == "__main__":
    sys.exit(main())
