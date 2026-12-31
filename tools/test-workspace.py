"""Shared editor controls, keyboard routing and moving video vs. album art.

Run with python tools/test-workspace.py build/Release/Pluto.exe <empty output directory>.
Only generated media, isolated settings and scripted app inputs. No system clipboard writes.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def run(binary, root):
    root.mkdir(parents=True, exist_ok=True)
    if any(root.iterdir()):
        raise ValueError("Use a fresh output directory")
    for name in ("Pluto.exe", "libmpv-2.dll", "ffmpeg.exe", "ffprobe.exe"):
        shutil.copy2(binary.with_name(name), root / name)
    exe = root / "Pluto.exe"
    env = dict(os.environ, TEMP=str(root), TMP=str(root), PLUTO_TEST_CLIPBOARD="1",
               PLUTO_TEST_MENU_KEYS="1", PLUTO_TEST_NOLAUNCH="1", PLUTO_MPV_OPTS="mute=yes",
               PLUTO_TEST_SCALE="1", PLUTO_TEST_TEXT_SCALE="100")
    (root / "pluto.ini").write_text("[Pluto]\nmute=1\ninfo_panel=0\nkey.edit.split=Ctrl+J\n"
                                    "key.copy_file=Ctrl+C / Ctrl+F9\n", encoding="ascii")

    def ff(*args):
        subprocess.run([root / "ffmpeg.exe", "-nostdin", "-v", "error", *args],
                       check=True, cwd=root, timeout=30)

    for folder in ["alone", "random", "cover", "embedded", "video"]:
        (root / folder).mkdir()
    ff("-f", "lavfi", "-i", "anullsrc=r=44100:cl=stereo", "-t", "8", "alone/tone.wav")
    ff("-i", "alone/tone.wav", "alone/tone.mp3")
    ff("-f", "lavfi", "-i", "color=red:size=256x256", "-frames:v", "1", "cover/Cover.png")
    shutil.copy2(root / "cover/Cover.png", root / "random/unrelated.png")
    for folder in ["cover", "random"]:
        for f in (root / "alone").iterdir():
            shutil.copy2(f, root / folder)
    ff("-i", "alone/tone.mp3", "-i", "cover/Cover.png", "-map", "0:a", "-map", "1:v",
       "-c", "copy", "-disposition:v", "attached_pic", "embedded/art.mp3")
    ff("-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25", "-i", "alone/tone.wav",
       "-t", "8", "-c:v", "libx264", "-threads", "2", "-c:a", "aac", "video/test.mp4")
    ff("-i", "video/test.mp4", "-i", "cover/Cover.png", "-map", "0", "-map", "1",
       "-c", "copy", "-disposition:v:1", "attached_pic", "video/with-art.mp4")
    (root / "note.txt").write_text("Hello world\nAnother line\n")
    (root / "link.url").write_text("[InternetShortcut]\nURL=https://example.org/\n")

    def preview(src, script, tag):
        out = root / (tag + ".txt")
        result = subprocess.run([exe, "--snap", root / src, root / (tag + ".png"), "--log",
                                 "--timeout", "15000", "--wait", "200", "--script", script, "--out", out],
                                cwd=root, env=env, timeout=90, check=True)
        assert result.returncode == 0
        path = max((root / "pluto-test-logs").glob("test-*.log"), key=lambda f: f.stat().st_mtime_ns)
        return path.read_text(encoding="utf-8-sig"), out.read_text(encoding="utf-8-sig")

    menu = "rclick:50%,50%"
    for item in ["alone/tone.wav", "alone/tone.mp3", "random/tone.wav", "random/tone.mp3",
                 "cover/tone.wav", "cover/tone.mp3", "embedded/art.mp3", "video/test.mp4", "video/with-art.mp4"]:
        video = item.startswith("video")
        script = f"{menu};action:info.toggle;wait:100;info;wait:1200;info;key:I;wait:200;{menu}"
        if video:
            script += ";ckey:C;wait:800"
        log, out = preview(item, script, item.replace("/", "-"))
        assert out.count("Copy frame") == (2 if video else 0), (item, out)
        assert ("Save frame as PNG" in out) == video and ("Show timecode" in out) == video, out
        assert ("info [Video]" in out) == video, (item, out)
        assert ("menu key: Copy file | Ctrl+F9" in log) == video, (item, log[-1000:])
        assert log.count("menu key: Close") == 2 and "Close | Space" not in log, log[-1100:]
        if video:
            assert re.search(r"test frame DIB 320x-?180 32-bit", log), log[-900:]
        else:
            assert "menu key: Copy file | Ctrl+C" in log and "Spectrogram" in out, log[-800:]
        print("PASS", item, flush=True)
    log, out = preview("note.txt", f"{menu};ckey:A;{menu}", "document")
    assert "menu key: Copy file | Ctrl+C" in log and "menu key: Copy file | Ctrl+F9" in log, log[-1200:]
    assert log.count("menu key: Copy | Ctrl+C") == 1
    log, out = preview("cover/Cover.png", menu, "image")
    assert "menu key: Copy file | Ctrl+F9" in log and "menu key: Copy image | Ctrl+C" in log, log[-800:]
    print("PASS file fallback, document selection and image copy", flush=True)

    def edit(tag, src, steps, scale=100, dpi=1):
        work = root / tag
        work.mkdir()
        script = work / "steps.txt"
        source = root / src
        script.write_text("\n".join(["waitjob", "wait:900", *steps]), encoding="utf-8-sig")
        edit_env = dict(env, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}",
                        PLUTO_EDITS_DIR=str(work / "drafts"), PLUTO_TEST_TEXT_SCALE=str(scale), PLUTO_TEST_SCALE=str(dpi))
        subprocess.run([exe, "--snap", source, work / "host.png", "--timeout", "50000", "--wait", "50000"],
                       cwd=work, env=edit_env, timeout=90, check=True)
        lines = (work / "edit-test.txt").read_text(encoding="utf-8-sig")
        assert "done: 0 failure(s)" in lines and "FAIL" not in lines, lines[-1800:]
        return lines

    video = "video/test.mp4"
    for width in [760, 1440]:
        steps = [f"testsize:{width},760", "x:pause", "x:seek 0", "wait:350", "x:actions", "x:toolbar",
                 "x:seek 2", "wait:350", "x:mark_range 1 5", "x:actions", "ckey:J", "x:expect:clips 2",
                 "x:actions", "key:delete", "x:expect:clips 1", "x:actions", "undo", "undo",
                 f"x:add_clip {root / video}", "wait:600", "x:select_clip 0", "x:pick_main 1 1",
                 "x:actions", "key:delete", "x:expect:clips 2", "x:addtrack video",
                 f"x:additem V2 0 {root / video}", "x:seek 3", "wait:400", "x:selitem 1",
                 "x:actions", "x:lock_row V2", "x:selitem 1", "x:actions", "key:delete",
                 "x:expect:items 1", "x:lock_row V2", "x:selitem 1", "key:delete", "x:expect:items 0"]
        log = edit(f"actions-{width}", video, steps)
        actions = [line for line in log.splitlines() if "Add media on " in line]
        assert len(actions) == 7, actions
        assert ["Delete on" in row for row in actions] == [False, False, True, False, False, True, False], actions
        assert "Split off Ctrl+J" in actions[0] and "Split on Ctrl+J visible" in actions[1], actions
        assert "Split off" in actions[-1], actions
        print("PASS timeline commands", width, flush=True)
    for scale in [100, 150, 200]:
        steps = ["testsize:1280,850", "describe:all", "snap:wide.png", "walk", "testsize:760,560",
                 "describe", "snap:compact.png", "walk"]
        for tag, src in [("video", video), ("image", "cover/Cover.png"), ("link", "link.url")]:
            extra = []
            if tag == "video":
                extra.append("x:toolbar")
                for width in [1000, 1140, 1280, 1440]:
                    extra += [f"testsize:{width},760", "x:toolbar"]
            if tag == "image":
                extra = ["tool:Crop", "waitjob", "describe:all", "key:tab", "control:Crop left", "key:right", "key:esc"]
            if tag == "link":
                extra = ["key:tab", "control:Web address*", "key:tab", "control:Icon file", "key:esc", "control:"]
            log = edit(f"{tag}-{scale}", src, steps + extra, scale)
            if tag == "video":
                assert log.count("PASS toolbar") == 5, log[-1200:]
                rect = re.search(r"item: Button \| Export copy \| .*?@\d+,(\d+),\d+,(\d+)", log)
                assert rect and int(rect[2]) - int(rect[1]) == round(32 * scale / 100), log[:1000]
                assert "Slider | Timeline playhead" in log and "More timeline tools" in log
        print("PASS focus and text size", scale, flush=True)


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
