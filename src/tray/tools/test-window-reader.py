"""Dialogs, menus, Settings and the Guide through UI Automation, from another process. Usage: python test-window-reader.py <appwin_harness.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import shutil
import subprocess
import sys
from threading import Timer

harness, root = (Path(p).resolve() for p in sys.argv[1:3]); root.mkdir(parents=True)
READER = Path(__file__).parents[3] / "tools/read-screen.ps1"


def window(kind, steps, timeout=60):
    home = root / kind; home.mkdir(); exe = home / harness.name; shutil.copy2(harness, exe)   # its settings file is beside it
    # Start UI Automation first. A background menu can close after 400 ms,
    # before a new PowerShell process has even loaded the automation library.
    reader = subprocess.Popen(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(READER),
                               "-ProcessId", "0", "-Class", "Pluto*", "-Steps", steps],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, encoding="utf-8")
    timer = Timer(timeout, reader.kill)
    timer.start()
    p = None
    try:
        if reader.stdout.readline().strip() != "READY":
            raise RuntimeError("UI Automation did not start: " + reader.communicate(timeout=5)[1][-900:])
        p = subprocess.Popen([str(exe), "said", kind, "--reader-pipe"], cwd=home, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        stdout, stderr = reader.communicate(f"{p.pid}\n", timeout=timeout)
        assert reader.returncode == 0, stderr[-900:]
        out = p.communicate(input=b"done", timeout=30)[0].decode("utf-8", "replace")
    finally:
        timer.cancel()
        if reader.poll() is None: reader.kill(); reader.wait()
        if p is not None and p.poll() is None: p.kill(); p.wait()
    lists, now = [], []
    for line in stdout.splitlines():
        if not line.startswith("{"): continue
        item = json.loads(line)
        if "end" in item: lists.append([i for i in now if i["window"] != "PlutoSaidOwner"]); now = []
        else: now.append(item)
    (home / "items.json").write_text(json.dumps(lists, indent=1), encoding="utf-8"); return lists, out


def of(items, kind): return [i for i in items if i["type"] == kind]


def dialog():
    (first,), out = window("dialog", "wait:600;list;press:Button:Don't save")
    assert [b["name"] for b in of(first, "Button")][:3] == ["Save", "Don't save", "Cancel"], of(first, "Button")
    text = " ".join(i["name"] for i in first); assert "Save changes?" in text and "Your edits will be lost" in text and "Landscape.png" in text, text
    assert "result 1" in out, out; return "3 buttons"


def menu():
    (first, second), out = window("menu", "wait:20;list;press:MenuItem:Turn;wait:35;list;press:MenuItem:Left")
    names = {i["name"]: i for i in of(first, "MenuItem")}; assert set(names) == {"Open", "Paste", "Turn"} and not names["Paste"]["enabled"] and names["Open"]["keys"] == "Enter", names
    assert "Right" in [i["name"] for i in of(second, "MenuItem")], second; assert "result 21" in out, out; return "menu and submenu"


def settings():
    (first, second, third), out = window("settings", "wait:900;list;press:CheckBox:Follow the File Explorer selection*;wait:400;list;press:RadioButton:Shortcuts;wait:600;list")
    toggle = lambda items: [i for i in of(items, "CheckBox") if i["name"].startswith("Follow the File Explorer selection")][0]["on"]
    assert toggle(first) and not toggle(second) and "follow_selection 0" in out, out
    assert [i["name"] for i in of(third, "RadioButton") if i["on"]][:1] == ["Shortcuts"] and len(third) > 40, (len(third), of(third, "RadioButton"))
    assert not [i for i in first + third if not i["name"] and i["type"] not in ("Pane", "Window", "Separator")]; return f"{len(first)} and {len(third)} items"


def guide():
    (first,), _ = window("guide", "wait:900;list"); assert len(first) > 15 and of(first, "RadioButton") and len(of(first, "Text")) > 5, first; return f"{len(first)} items"


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8"); failed = 0
    with ThreadPoolExecutor(4) as pool:
        for name, job in [(j.__name__, pool.submit(j)) for j in (dialog, menu, settings, guide)]:
            try: print("PASS", name, "-", job.result(), flush=True)
            except Exception as e: failed += 1; print("FAIL", name, type(e).__name__, str(e)[-1500:], flush=True)
    sys.exit(bool(failed))
