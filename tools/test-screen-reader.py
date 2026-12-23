"""Pluto without a mouse and through a screen reader: every control of every editor tool, the floating bars of the previews, and a real
UI Automation client from another process. Usage: python test-screen-reader.py <private Pluto.exe> <testdata> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile

exe, data, root = (Path(p).resolve() for p in sys.argv[1:4])
sys.argv = [sys.argv[0], str(exe), str(data), str(root)]
sys.path.insert(0, str(Path(__file__).parents[1] / "src/edit/tools"))
every = __import__("test-every-editor")   # makes the folder and the small documents
READER = Path(__file__).with_name("read-screen.ps1")
FOCUS = "action:view.focus_controls"      # F6


def book(path):
    page = "<html xmlns='http://www.w3.org/1999/xhtml'><head><title>One</title></head><body><h1>One</h1>" + "<p>Words on a page.</p>" * 400 + "</body></html>"
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("mimetype", "application/epub+zip", zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", "<container version='1.0' xmlns='urn:oasis:names:tc:opendocument:xmlns:container'><rootfiles><rootfile full-path='c.opf' media-type='application/oebps-package+xml'/></rootfiles></container>")
        z.writestr("c.opf", "<package xmlns='http://www.idpf.org/2007/opf' version='3.0' unique-identifier='i'><metadata xmlns:dc='http://purl.org/dc/elements/1.1/'><dc:identifier id='i'>1</dc:identifier><dc:title>Test</dc:title><dc:language>en</dc:language></metadata><manifest>" + "".join(f"<item id='p{n}' href='p{n}.xhtml' media-type='application/xhtml+xml'/>" for n in (1, 2, 3)) + "</manifest><spine>" + "".join(f"<itemref idref='p{n}'/>" for n in (1, 2, 3)) + "</spine></package>")
        [z.writestr(f"p{n}.xhtml", page.replace("One", f"Part {n}")) for n in (1, 2, 3)]
    return path


def read(pid, steps):
    r = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(READER), "-ProcessId", str(pid), "-Steps", steps],
                       capture_output=True, text=True, encoding="utf-8", timeout=60)
    assert r.returncode == 0 and '{"end":true}' in r.stdout, (r.stderr[-800:], r.stdout[-300:])
    lists, now = [], []
    for line in r.stdout.splitlines():
        if not line.startswith("{"): continue
        item = json.loads(line)
        if "end" in item: lists.append(now); now = []
        else: now.append(item)
    return lists


def preview(name, files, steps, reader=None):
    work = root / f"view-{name}"; work.mkdir(); log = work / "log.txt"
    env = dict(os.environ, TEMP=str(work), TMP=str(work), PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_CLIPBOARD="1")
    p = subprocess.Popen([str(exe), "--snap", str(files[0]), str(work / "end.png"), *map(str, files[1:]), "--out", str(log), "--timeout", "50000", "--script", ";".join(steps)], env=env, cwd=work)
    try: found = read(p.pid, reader) if reader else None; assert p.wait(60) == 0
    finally:
        if p.poll() is None: p.kill(); p.wait()
    return log.read_text(encoding="utf-8-sig", errors="replace"), found


def edit(name, source, steps, reader=None):
    work = root / f"edit-{name}"; work.mkdir(); src = work / f"file{Path(source).suffix}"; shutil.copy2(source, src)
    if not reader: return every.run(src, work / "run", steps), None
    run = work / "run"; run.mkdir(); script = run / "steps.txt"; script.write_text("\n".join(["waitjob", *steps]), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{src}|@{script}|{run}", PLUTO_EDITS_DIR=str(run / "edits"), TEMP=str(run), TMP=str(run), PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_NOLAUNCH="1")
    p = subprocess.Popen([str(exe), "--snap", str(src), str(run / "host.png"), "--wait", "50000", "--timeout", "50000"], env=env, cwd=run)
    try: found = read(p.pid, reader); assert p.wait(60) == 0
    finally:
        if p.poll() is None: p.kill(); p.wait()
    text = (run / "edit-test.txt").read_text(encoding="utf-8-sig"); assert "done: 0 failure(s)" in text, text[-1500:]
    return text, found


def tools(name):
    """Every tool of the editor: names, places, one focus; Tab reaches each control, brings it into view and changes nothing"""
    log, _ = edit(name, every.EDITORS[name][0], ["testsize:1140,760", "describe", "walk", "walk:tools", "testsize:760,560", "describe", "walk"])
    assert log.count(" 0 wrong") == log.count("describe: ") >= 2, log[-1500:]
    walked = [int(n) for n in re.findall(r"walk: (\d+) of", log)]
    return f"{len(walked)} views, {sum(walked)} controls"


def stops(log): return re.findall(r'fkey \S+ -> focus "([^"]*)"', log)


def bars(name, files, expected, act=(), check=None):
    """F6 to the bar, Tab through all of it, Esc back"""
    n = len(expected) + 2
    log, _ = preview(name, files, ["wait:900", FOCUS, FOCUS, *["fkey:Tab"] * n, *act, "wait:300", FOCUS])
    seen = stops(log)
    missing = [e for e in expected if not any(re.fullmatch(e, s) for s in seen)]
    assert not missing, (missing, seen)
    if check: assert re.search(check, log), (check, log[-900:])
    return f"{len(expected)} controls"


def title():
    log, _ = preview("title", [data / "image/photo.jpg"], ["wait:600", FOCUS, *["fkey:Tab"] * 7, "fkey:esc"]); seen = stops(log)
    assert {"Quick Edit", "More options", "Minimize", "Toggle full screen", "Close preview"} <= set(seen) and seen[-1] == "Pluto", seen
    return "title bar"


def info():
    log, _ = preview("info", [data / "video/h264.mp4"], ["wait:900", "action:info.toggle", "wait:400", FOCUS, FOCUS, FOCUS, "fkey:down", "fkey:down", "fkey:enter", "wait:200", "fkey:esc"])
    assert "Copied" in log, log[-900:]; return "info panel"


def picture_by_keys():
    """Choose a tool, type a size, undo and redo, all without the mouse"""
    edit("keys", data / "image/image.png", ["testsize:1140,760", "control:", "skey:F6", "control:Select and move", *["key:down"] * 5, "control:Resize",
         "key:space", "waitjob", "expect:tool=Resize", "key:F6", "control:", "key:F6", "control:Size and canvas*", "key:tab", "control:Width, px", "type:400", "key:tab", "waitjob", "control:Height, px", "expect:dirty=1",
         "key:tab", "control:Keep aspect ratio", "key:space", "key:space", "key:esc", "control:", "undo", "expect:dirty=0", "redo", "expect:dirty=1"])
    return "resize"


def outside_preview():
    steps = "wait:900;list;press:Button:Next page;wait:500;list;press:Button:Choose an application;wait:1200;list"
    log, (first, second, menu) = preview("outside", [data / "docs/sample.pdf"], ["wait:300", FOCUS, FOCUS, "wait:9000", "key:esc", "wait:400"], steps)
    page = lambda items: [i["value"] for i in items if i["type"] == "Custom" and i["name"] == "sample.pdf"][0]
    assert page(first).startswith("Page 1 of 6") and page(second).startswith("Page 2 of 6"), (page(first), page(second))
    names = {i["name"] for i in menu if i["type"] == "MenuItem"}; assert len(names) > 5 and "" not in names, names
    nameless = [i for i in first if not i["name"] and i["type"] not in ("Pane", "Window")]; assert not nameless, nameless
    return f"{len(first)} items, menu of {len(names)}"


def outside_editor():
    steps = "wait:1500;list;text:Width, px:320;wait:700;list"
    log, (first, second) = edit("outside", data / "image/image.png", ["testsize:1140,760", "tool:Resize", "wait:7000", "expect:dirty=1"], steps)
    value = lambda items, name: [i for i in items if i["name"] == name and i["type"] == "Edit"][0]["value"]
    assert value(second, "Width, px") == "320" and value(second, "Height, px") != value(first, "Height, px"), second
    chosen = [i["name"] for i in first if i["type"] == "RadioButton" and i.get("on")]; assert chosen == ["Resize"], chosen
    assert sum(bool(i["focused"]) for i in second if not i["root"]) <= 1; return f"{len(first)} items"


sequence = sorted((data / "sequence/png").iterdir()); page = r"Page 1 of \d+, go to page"
JOBS = {f"tools {n}": (tools, n) for n in every.EDITORS} | {
    "title bar": (title,), "info panel": (info,), "picture by keys": (picture_by_keys,), "outside preview": (outside_preview,), "outside editor": (outside_editor,),
    "pdf bar": (bars, "pdf", [data / "docs/sample.pdf"], [page, "Next page", "Zoom out", r"Zoom \d+%, actual size", "Zoom in", "Fit to width", "Two pages"], ["fkey:Tab", "fkey:Tab", "fkey:Tab"]),
    "book bar": (bars, "book", [book(root / "book.epub")], ["Next", "Zoom out", r"Zoom \d+%, reset", "Zoom in", r".*, (contents|go to page)"]),
    "3D bar": (bars, "model", [data / "model/textured.glb"], [r"Fit to view.*", r"Wireframe.*", r"Textures.*", r"Grid.*", r"Turntable.*", r"Measure.*"], ["fkey:space"]),
    "video bar": (bars, "video", [data / "video/h264.mp4"], ["Playback", "Mute", r"Playback position.*", r"Volume.*", "Back 10 seconds", "Forward 10 seconds", r"Playback speed, 1 times", "Loop", "Full screen", "Audio, subtitles and more"]),
    "picture bar": (bars, "picture", [data / "image/animated.gif"], ["Play animation", "Zoom out", "Zoom in", "Rotate right"]),
}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    with ThreadPoolExecutor(4) as pool:
        for name, job in [(n, pool.submit(*j)) for n, j in JOBS.items()]:
            try: print("PASS", name, "-", job.result(), flush=True)
            except Exception as e: failed += 1; print("FAIL", name, type(e).__name__, str(e)[-1400:], flush=True)
    print(f"{len(JOBS) - failed} of {len(JOBS)} passed"); sys.exit(bool(failed))
