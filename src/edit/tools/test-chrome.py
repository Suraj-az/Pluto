"""Capture real editors from a private copy. Usage: test-chrome.py build/folder testdata NEW_OUTPUT [families...]"""
from pathlib import Path
import hashlib, os, shutil, subprocess, sys

build, data, root = (Path(s).resolve() for s in sys.argv[1:4])
root.mkdir(parents=True, exist_ok=False)
bin_dir = root/"app"
bin_dir.mkdir()
for file in build.iterdir():
    if file.suffix.lower() in (".dll", ".exe"):
        shutil.copyfile(file, bin_dir/file.name)
sources = dict(video="video/h264.mp4", audio="audio/tone.wav", image="image/alpha.png", pdf="docs/sample.pdf",
               text="docs/utf16.txt", markdown="docs/notes.md", csv="docs/table.csv", json="docs/data.json",
               subtitles="video/subs.srt", office="misc/sample.docx", archive="misc/archive.zip", model="model/scene.obj",
               folder=".", font="misc/font.ttf", shortcut="misc/missing-target.lnk")
def run(name, family, scale, size, steps):
    d = root/name
    d.mkdir()
    file = data/sources[family]
    if family == "folder":
        src = d/"Photos"
        src.mkdir()
        for n in range(6):
            (src/f"Frame{n}.txt").write_text("test")
    else:
        src = d/(file.name if family != "text" else "Résumé — 編集 — storyboards for the winter project 2026 — second draft.txt")
        shutil.copyfile(file, src)
        original = hashlib.sha256(src.read_bytes()).digest()
    (bin_dir/"pluto.ini").write_text(f"[Pluto]\nedit.window=0,0,{size}\nanimations=off\n", encoding="utf-16")
    script = d/"steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_TEST_SCALE=str(scale), PLUTO_EDIT_TEST=f"{src}|@{script}|{d}",
               PLUTO_EDITS_DIR=str(d/"recovery"), PLUTO_EDIT_TEST_TIMEOUT="45000", PLUTO_TEST_CLIP_FILE=str(d/"clip"))
    result = subprocess.run([bin_dir/"Pluto.exe", "--snap", src, d/"host.png", "--wait", "60000", "--timeout", "60000"],
                            cwd=d, timeout=65, env=env)
    log = (d/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert result.returncode == 0 and not any(e in log for e in ("FAIL", "TIMEOUT", "unknown command")), log
    if src.is_file():
        assert original == hashlib.sha256(src.read_bytes()).digest()
    for step in steps:
        if step.startswith("snap:"):
            assert (d/step[5:]).stat().st_size > 1000
    print("PASS", name, flush=True)
    return log

for family in sys.argv[4:] or sources:
    if family == "compact":
        for kind in sources:
            run("small-" + kind, kind, 1.5, "720,510", ["theme:dark", "wait:800", "snap:compact.png"])
        run("max", "video", 1, "1420,860,1", ["theme:light", "wait:1000", "snap:wide.png",
            "menusnap:menu.png", "skey:f10", "dialog:warning.png|1.25|2"])
        continue
    if family == "inspector":
        for i, scale in enumerate((1, 1.25, 1.5, 2)):
            for kind in ("video", "audio"):
                steps = ["wait:1100", "theme:light", "press:Timing details",
                         *(["press:Markers, speed and fades"] if kind == "video" else []), "x:marker 1", "x:marker 2", "x:marker 3",
                         "snap:details.png", "set:Playback rate=1.5", "set:Fade in=0.4", "panelend", "snap:end.png",
                         "undo", "undo", "tool:Audio", "theme:dark", "snap:volume.png", "panelend", "snap:audio-end.png"]
                run(f"inspect-{kind}{i}", kind, scale, ("720,500", "1180,750", "1440,880", "850,650")[i], steps)
        continue
    if family == "timeline":
        for i, scale in enumerate((1, 1.25, 1.5, 2)):
            for kind in ("video", "audio"):
                steps = ["wait:1200", "theme:dark", "snap:normal.png", "x:toolbar", "x:seek 2", "key:n", "wait:250",
                         "x:toolbar", "x:precise 1", "wait:200", "snap:precise.png", "x:toolbar", "undo",
                         "theme:light", "skey:f10", "x:info"]
                if kind == "video":
                    steps += ["x:duration 3672", "wait:300", "snap:long.png", "x:toolbar", "undo"]
                log = run(f"{kind}{i}", kind, scale, ("720,500", "1180,750", "1440,880", "850,650")[i], steps)
                rows = [line for line in log.splitlines() if "PASS toolbar" in line]
                assert len(rows) == (4 if kind == "video" else 3), log
                assert "Original quality" in rows[0] and "Re-encode" in rows[2], rows
                assert rows[0].split("more=")[1] == rows[1].split("more=")[1], rows
                assert ("snap=1" in rows[0]) != ("snap=1" in rows[1]), rows
        continue
    if family == "header":
        for i, scale in enumerate((1, 1.25, 1.5, 2)):
            log = run(f"header{i}", "text", scale, "720,520" if i % 2 else "1420,850",
                      ["theme:dark", "snap:start.png", "header:name", "type:cancel", "key:esc", "expect:dirty=0",
                       "key:f2", "snap:focus.png", "type:Résumé final", "key:enter", "expect:dirty=1",
                       "theme:light", "snap:edited.png", "undo", "expect:dirty=0"])
            assert '-> "Résumé final.txt"' in log, log
        continue
    steps = ["wait:1200", "theme:dark", "snap:dark.png", "theme:light", "snap:light.png"]
    if family in ("audio", "video"):
        steps += ["tool:Trim", "wait:250", "snap:trim.png", "tool:Audio", "snap:audio.png"]
    run(family, family, 1, "1280,800", steps)
