"""Readable at 100, 125, 150 and 200 %, in light, dark and contrast themes, and in the narrowest windows: every control and text that a window
describes is measured in a picture of that window. Usage: python test-display.py <private Pluto.exe> <appwin_harness.exe> <testdata> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image

exe, harness, data, root = (Path(p).resolve() for p in sys.argv[1:5])
sys.argv = [sys.argv[0], str(exe), str(data), str(root)]
sys.path.insert(0, str(Path(__file__).parents[1] / "src/edit/tools"))
every = __import__("test-every-editor")
LOOKS = {"light": {"PLUTO_TEST_THEME": "light"}, "dark": {"PLUTO_TEST_THEME": "dark"}, "black": {"PLUTO_TEST_CONTRAST": "black"}, "white": {"PLUTO_TEST_CONTRAST": "white"}}
NODE = re.compile(r"^(\w+) \| (.*) \| @(-?\d+),(-?\d+),(-?\d+),(-?\d+)$", re.S)


def light(rgb):
    c = rgb / 255.0; c = np.where(c <= .04045, c / 12.92, ((c + .055) / 1.055) ** 2.4); return c @ np.array([.2126, .7152, .0722])


def contrast(part):
    """The strongest contrast with the most common colour. Smoothed small text reaches a little less than its real colour"""
    flat = part.reshape(-1, 3).astype(np.uint32); code = flat[:, 0] << 16 | flat[:, 1] << 8 | flat[:, 2]
    values, counts = np.unique(code, return_counts=True); b = int(values[counts.argmax()])
    ground = float(light(np.array([[b >> 16, b >> 8 & 255, b & 255]], float))[0]); l = np.sort(light(flat.astype(float)))
    n = max(2, len(l) // 2000); low, high = l[n], l[-n - 1]
    return max((max(v, ground) + .05) / (min(v, ground) + .05) for v in (low, high))


def measure(picture, lines, where):
    """[(contrast, line)] of everything too faint; the number of measured items"""
    image = np.asarray(Image.open(picture).convert("RGB")); high, wide = image.shape[:2]; faint = []; count = 0
    top = high - next(int(m[1]) for m in (re.search(r"client height (\d+)", line) for line in lines) if m)   # the picture has the caption too
    for line in lines:
        m = NODE.match(line)
        if not m or m[1] in ("Content", "Separator", "Progress", "Slider") or "| disabled" in line or "Colour #" in line: continue   # a swatch shows its colour, not a text
        l, t, r, b = (int(v) for v in m.groups()[2:]); t += top; b += top
        if b > high or t < top: continue   # half scrolled away
        inside = image[max(t, 0):min(b, high), max(l, 0):min(r, wide)]
        if inside.shape[0] < 6 or inside.shape[1] < 6: faint.append((0, f"{where}: cut off: {line}")); continue
        count += 1; c = contrast(inside)
        if c < (4.0 if m[1] == "Text" else 2.5 if r - l < 24 else 3.0): faint.append((round(c, 2), f"{where}: {line}"))
        if m[1] in ("Button", "Toggle", "Link", "Combo", "Edit", "Choice") and (l < 0 or r > wide + 1): faint.append((0, f"{where}: past the edge: {line}"))
    return faint, count


def editor(name, look, scale):
    home = root / f"{name.replace(' ', '-')}-{look}-{scale}"; home.mkdir(); source = every.EDITORS[name][0]; f = home / f"file{source.suffix}"; shutil.copy2(source, f)
    env = dict(LOOKS[look], PLUTO_TEST_SCALE=str(scale))
    steps = []
    for size in ("1140,760", "720,480"): steps += [f"testsize:{size}", f"log: size {size}", "describe:all", f"snap:{size.split(',')[0]}.png"]
    log = run(f, home / "run", steps, env); faint, count = [], 0
    for size in ("1140,760", "720,480"):
        part = log.split(f"log: size {size}")[-1].split("snap ok")[0]
        lines = re.findall(r"(?:  item: |describe: )(.*)", part); assert len(lines) > 5, "nothing described"
        f1, n = measure(next((home / "run").rglob(size.split(",")[0] + ".png")), lines, f"{name} {look} {scale} {size}"); faint += f1; count += n
    return faint, count


def run(source, work, steps, extra):
    work.mkdir(); script = work / "steps.txt"; script.write_text("\n".join(["waitjob", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work / "edits"), TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_NOLAUNCH="1", **extra)
    subprocess.run([str(exe), "--snap", str(source), str(work / "host.png"), "--wait", "50000", "--timeout", "50000"], cwd=work, env=env, timeout=70, check=True)
    text = (work / "edit-test.txt").read_text(encoding="utf-8-sig"); assert "done: 0 failure(s)" in text and "TIMEOUT" not in text, text[-900:]; return text


def pages(look, scale):
    """Settings and the Guide, every page"""
    home = root / f"pages-{look}-{scale}"; home.mkdir(); tool = home / harness.name; shutil.copy2(harness, tool)
    r = subprocess.run([str(tool), "shoot", str(home / "out")], cwd=home, env=dict(os.environ, PLUTO_TEST_SCALE=str(scale), PLUTO_SHOOT_THEME=look if look in ("light", "dark") else "light", **LOOKS[look]),
                       capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=170)
    assert r.returncode == 0 and "FAIL" not in r.stdout, r.stdout[-900:]
    faint, count = [], 0
    for text in sorted((home / "out").glob("*.txt")):
        f, n = measure(text.with_suffix(".png"), text.read_text(encoding="utf-8").splitlines(), f"{text.stem} {look} {scale}"); faint += f; count += n
    return faint, count


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8"); failed = 0; total = 0; jobs = []
    with ThreadPoolExecutor(6) as pool:
        for look, scale in (("light", 1), ("dark", 1.5), ("dark", 2), ("black", 1.25), ("white", 1)): jobs.append((f"Settings and Guide {look} {scale}", pool.submit(pages, look, scale)))
        for i, name in enumerate(every.EDITORS):
            for look, scale in (("light", 1), ("dark", 1.25), ("black", 1.5), ("white", 2)): jobs.append((f"{name} {look} {scale}", pool.submit(editor, name, look, scale)))
        for name, job in jobs:
            try:
                faint, count = job.result(); total += count; failed += bool(faint)
                print("FAIL" if faint else "PASS", name, count, flush=True)
                for c, line in sorted(faint)[:12]: print(f"   {c}  {line[:230]}", flush=True)
            except Exception as e: failed += 1; print("FAIL", name, type(e).__name__, str(e)[-900:], flush=True)
    print(f"{total} items measured, {failed} of {len(jobs)} views with something faint or cut off"); sys.exit(bool(failed))
