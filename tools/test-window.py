"""Independent window size and position preferences, and full screen with its title bar.
python test-window.py <folder with Pluto.exe> <testdata> <new output folder>"""
import os, re, subprocess, sys
from pathlib import Path

build, data, out = (Path(a).resolve() for a in sys.argv[1:4])
app = out/"app"
app.mkdir(parents=True)
for f in build.iterdir():   # a copy with its own pluto.ini: settings are really written, and read after a restart
    if f.is_file() and f.suffix.lower() in (".exe", ".dll"):
        os.link(f, app/f.name)
ini = app/"pluto.ini"
fails = 0

def settings(**kw):
    ini.write_text("[Pluto]\n" + "".join(f"{k.replace('__', '.')}={v}\n" for k, v in {"log": 0, "animations": "off", **kw}.items()), encoding="ascii")

def value(key):
    m = re.search(rf"(?m)^{re.escape(key)}=(.*)$", ini.read_text(encoding="utf-8", errors="replace"))
    return m and m[1].strip()

n = 0
def run(file, steps, scale=None, shot=None):
    global n
    n += 1
    txt = out/f"{n:02}.txt"
    env = dict(os.environ, PLUTO_TEST_WRITE_SETTINGS="1")
    if scale: env["PLUTO_TEST_SCALE"] = str(scale)
    subprocess.run([app/"Pluto.exe", "--snap", file, shot or out/f"{n:02}.png", "--wait", "500", "--out", txt, "--script", ";".join(steps)],
                   env=env, timeout=90, cwd=out)
    text = txt.read_text(encoding="utf-8", errors="replace")
    return [dict(re.findall(r"(\w+)=(-?\d+)", l), size=tuple(map(int, re.search(r"window (\d+)x(\d+)", l).groups())))
            for l in text.splitlines() if re.search(r"window \d+x\d+ full", l)], text

def check(ok, what, *more):
    global fails
    print("PASS" if ok else "FAIL", what, *(() if ok else more), flush=True)
    fails += not ok

def near(a, b, d=2):
    return abs(a[0] - b[0]) <= d and abs(a[1] - b[1]) <= d

def fitted(size, f):   # a narrow window is wider once the name of the default app is known
    return abs(size[1] - fit[f][1]) <= 2 and abs(size[0] - fit[f][0]) < 180 and not near(size, (777, 555), 8)

def first(*globs):
    for g in globs:
        if f := next(iter(sorted(data.rglob(g))), None): return f
    raise SystemExit(f"no {globs} in {data}")

image, pdf, video, audio = first("*.png"), first("*.pdf"), first("*.mp4"), first("*.mp3", "*.wav", "*.flac")
model, other = first("*.glb", "*.obj", "*.fbx", "*.stl"), out/"unknown.zzz"
other.write_bytes(bytes(range(256)) * 4)

# The three-dot menu, the shortcut and Settings all change one preference.
settings()
follow_menu = ["menu:Follow Explorer selection", "action:menu", "wait:400"]
run(image, follow_menu)
check(value("follow_selection") == "0", "menu turns off the default Explorer follow preference")
run(image, ["cskey:F", "wait:400"])
check(value("follow_selection") == "1", "default shortcut restores following after reopening")
settings(follow_selection=1, key__view__follow_selection="Ctrl+Shift+Y")
run(image, ["cskey:F", "wait:350"])
check(value("follow_selection") == "1", "rebinding releases the default shortcut")
run(image, ["cskey:Y", "wait:400"])
check(value("follow_selection") == "0", "custom follow shortcut persists across windows")
settings(follow_selection=0, key__view__follow_selection="none")
run(image, ["cskey:F", "wait:350"])
check(value("follow_selection") == "0", "follow shortcut can be unbound")
run(image, follow_menu)
check(value("follow_selection") == "1", "menu still works without a shortcut")

settings(keep_size=0)
fit = {f: run(f, ["wait:400", "window"])[0][0]["size"] for f in (image, pdf, video)}
w, _ = run(image, ["wait:300", "size:777,555", "window", "window:reopen", "wait:300", "window"])
check(near(w[0]["size"], (777, 555)) and fitted(w[1]["size"], image), "off: a resize counts until the preview closes", w, fit)
check(value("window.w") is None, "off: nothing is written")

settings(keep_size=1)
w, _ = run(image, ["wait:300", "window"])
check(fitted(w[0]["size"], image) and value("window.w") is None, "on, nothing chosen yet: fitted, and a fitted size is not remembered", w, fit)
w, _ = run(image, ["wait:300", "size:777,555", "window:maximize", "window:restore", "action:fullscreen", "wait:200", "action:fullscreen", "window", "window:reopen", "wait:300", "window"])
check(all(near(x["size"], (777, 555)) for x in w[-2:]) and near((int(value("window.w")), int(value("window.h"))), (777, 555)),
      "a size chosen by hand is remembered; maximize and full screen don't change it", w, value("window.w"), value("window.h"))
for f, name in ((pdf, "a PDF"), (video, "a video"), (image, "an image")):
    w, _ = run(f, ["wait:500", "window"])
    check(near(w[0]["size"], (777, 555)) and w[0]["inside"] == "1", f"after a restart {name} opens at that size", w)
w, _ = run(image, ["wait:300", "action:info.toggle", "wait:200", "window", "size:1000,600", "window", "action:info.toggle", "wait:200", "window"])
check(value("window.w") == "680" and near(w[-1]["size"], (680, 600)), "the info panel is not part of it", w, value("window.w"))
settings(keep_size=1, window__w=777, window__h=555)
for s in (1, 1.5, 2):
    w, _ = run(image, ["wait:300", "window"], s)
    check(near(w[0]["size"], (777, 555), 3) or w[0]["inside"] == "1" and s == 2, f"{s:.0%} display: the same size to the eye", w)
check(value("window.w") == "777", "another scale doesn't change the choice")
for bad in (("99999", "99999"), ("-5", "300"), ("abc", "def"), ("777", "")):
    settings(keep_size=1, window__w=bad[0], window__h=bad[1])
    w, _ = run(image, ["wait:300", "window"])
    check(fitted(w[0]["size"], image), f"a damaged size {bad} is ignored", w)
settings(keep_size=1, window__w=15000, window__h=9000, window__pos="remember", window__x=-30000, window__y=-30000)
w, _ = run(image, ["wait:300", "window"])
check(w[0]["inside"] == "1", "a huge size and a spot on a screen that is gone: fully on a screen", w)
settings(keep_size=1, window__w=777, window__h=555)
w, _ = run(image, ["wait:300", "action:view.keep_size", "wait:200", "window", "action:view.keep_size", "wait:200", "window"])
check(fitted(w[0]["size"], image) and w[0]["keep"] == "0", "turning it off fits the window at once", w)
check(near(w[1]["size"], (777, 555)) and w[1]["keep"] == "1" and value("keep_size") == "1", "turning it on again brings the size back, and Settings has it", w)
settings(keep_size=0)
w, _ = run(image, ["wait:300", "size:700,500", "menu:Remember window size", "rclick:50%,50%", "wait:400", "window", "window:reopen", "wait:300", "window"])
check(near(w[-1]["size"], (700, 500)) and value("keep_size") == "1", "the menu item keeps the size in front of the user", w)

settings(keep_size=0, window__pos="center")
toggle_position = ["wait:300", "menu:Remember window position", "rclick:50%,50%", "wait:300", "window"]
w, _ = run(image, toggle_position)
check(value("window.pos") == "remember" and all(value(f"window.{axis}") is not None for axis in "xy")
      and value("keep_size") == "0" and value("window.w") is None,
      "remembering the position stores a point without opting into a fixed size", w)
w, _ = run(pdf, toggle_position)
check(value("window.pos") == "center" and value("keep_size") == "0" and w[-1]["inside"] == "1",
      "a new process can switch back to centred placement independently of size", w)

settings(keep_size=1, window__w=777, window__h=555)
for f, name in ((image, "image"), (pdf, "PDF"), (video, "video"), (audio, "audio"), (data, "folder"), (model, "3D"), (other, "unknown file")):
    w, t = run(f, ["wait:700", "action:fullscreen", "wait:500", "window", "title_layout", f"snap:{out/('full-' + name.replace(' ', '-') + '.png')}",
                   "key:esc", "wait:200", "window"])
    lay = re.search(r"hits=(\d+)/(\d+) close=1 more=1", t)
    check(w[0]["full"] == "1" and w[0]["monitor"] == "1" and w[0]["title"] == "1" and w[0]["gap"] == "0" and lay and lay[1] == lay[2] and int(lay[2]) >= 4,
          f"{name}: full screen keeps the title bar, the content starts below it", w, t[-300:])
    check(w[1]["full"] == "0" and near(w[1]["size"], (777, 555)), f"{name}: Esc returns to the remembered size", w)
w, _ = run(image, ["wait:300", "key:f11", "wait:200", "window", "key:f11", "wait:200", "window", "dblclick:3,3", "wait:200", "window", "window:title_dblclick", "wait:200", "window"])
check([x["full"] for x in w] in (["1", "0", "1", "1", "0"], ["1", "0", "0", "0", "0"], ["1", "0", "1", "0"], ["1", "0", "0", "0"]), "keyboard, and a double-click on the title bar leaves", w)
w, _ = run(video, ["wait:800", "dblclick:50%,40%", "wait:500", "window", "window:title_dblclick", "wait:300", "window"])
check(w[0]["full"] == "1" and w[1]["full"] == "0", "video: double-click enters, double-click on the title bar leaves", w)
w, _ = run(image, ["wait:300", "window:maximize", "action:fullscreen", "wait:200", "window", "action:fullscreen", "wait:200", "window", "window:restore"])
check([(x["full"], x["max"]) for x in w] == [("0", "1"), ("1", "1"), ("0", "1"), ("0", "0")] and near(w[3]["size"], (777, 555)), "from maximized to full screen and back, then restored", w)
w, _ = run(image, ["wait:300", "window:maximize", "wait:200", "window:reopen", "wait:300", "window"])
check(w[-1]["max"] == "0" and near(w[-1]["size"], (777, 555)), "closed while maximized: opens as a normal window", w)
w, _ = run(image, ["wait:300", "action:fullscreen", "wait:200", "window"], 3)
check(w[0]["title"] == "1", "300% display: the title bar is there", w)
settings(fullscreen_video=1)
w, _ = run(video, ["wait:900", "window", "key:esc", "wait:400", "window"])
check(w[0]["full"] == "1" and w[1]["full"] == "0" and near(w[1]["size"], fit[video], 4) and w[1]["inside"] == "1", "Open videos in full screen: it does, and Esc gives the fitted window", w, fit)
w, _ = run(image, ["wait:500", "window"])
check(w[0]["full"] == "0", "and only videos", w)
print("ALL PASSED" if not fails else f"FAILED ({fails})")
sys.exit(fails)
