"""The open preview follows its file: saved again, half written, swapped, still growing, deleted.

    python tools/test-live-refresh.py <Pluto.exe> <new work folder> [--only name,..]

Pluto runs with --snap and a script. The script prints "log: change" when the view is set up, then this test changes the file, and the
script prints the view again (zoom, page, scroll, playback position) and takes a picture. Needs Pillow. ffmpeg.exe beside Pluto.exe
makes the video.
"""
import argparse, concurrent.futures, os, struct, subprocess, sys, threading, time, wave, math
from pathlib import Path

from PIL import Image

RED, BLUE = (200, 30, 30), (30, 60, 200)


def picture(p, color, size): Image.new("RGB", size, color).save(p)


def pdf(p, color, pages=5):
    ims = [Image.new("RGB", (600, 800), color) for _ in range(pages)]
    ims[0].save(p, "PDF", save_all=True, append_images=ims[1:])


def text(p, word, lines=400): p.write_text("".join(f"{word} {i}\n" for i in range(lines)), encoding="utf8")


def rtf(p, word): p.write_bytes(b"{\\rtf1 " + b"".join(b"%s %d\\par " % (word.encode(), i) for i in range(300)) + b"}")


def sound(p, hz, secs=20):
    with wave.open(str(p), "wb") as w:
        w.setparams((1, 2, 8000, 0, "NONE", ""))
        w.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(i * hz / 8000 * 6.283))) for i in range(8000 * secs)))


def cube(p, s):
    v = [(x * s, y * s, z * s) for x in (0, 1) for y in (0, 1) for z in (0, 1)]
    p.write_text("".join("v %f %f %f\n" % c for c in v) + "f 1 2 4 3\nf 5 7 8 6\nf 1 5 6 2\nf 3 4 8 7\nf 1 3 7 5\nf 2 6 8 4\n")


def halves(p, make, pause):
    """Writes the new content in two parts, with a pause between them."""
    t = p.with_name("new-" + p.name); make(t); data = t.read_bytes(); t.unlink()
    with open(p, "wb") as f:
        f.write(data[:len(data) // 2]); f.flush(); time.sleep(pause); f.write(data[len(data) // 2:])


def swap(p, make):
    t = p.with_name("new-" + p.name); make(t); os.replace(t, p)


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("--only", default="")
    a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
    ff = exe.with_name("ffmpeg.exe")
    lock, failed = threading.Lock(), []

    def video(p, color, secs=20):
        subprocess.run([str(ff), "-v", "error", "-y", "-f", "lavfi", "-i", f"color={color}:s=320x180:r=25:d={secs}", "-pix_fmt", "yuv420p", str(p)], check=True, timeout=30)

    def run(name, file, make, change, script, live=True, folder=None):
        """Returns the printed lines, and views/pictures in order."""
        d = work / name; d.mkdir(); p = d / file; make(p)
        shots = [str(d / f"{i}.png") for i in range(script.count("SNAP"))]
        for s in shots: script = script.replace("SNAP", "snap:" + s, 1)
        env = {**os.environ, "PLUTO_TEST_LIVE": "1"}
        if not live: env.pop("PLUTO_TEST_LIVE")
        q = subprocess.Popen([str(exe), "--snap", str(p), str(d / "end.png"), "--log", "--script", script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        kill = threading.Timer(50, q.kill); kill.start()
        lines = []; err = None
        for raw in q.stdout:
            s = raw.decode("utf-8", "replace").rstrip(); lines.append(s)
            if s.startswith("  log: change"):
                try: change(p)
                except Exception as e: err = e
        q.wait(); kill.cancel()
        r = type("R", (), {})()
        r.text = "\n".join(lines); r.err = err; r.code = q.returncode; r.dir = d
        r.views = [[float(x) for x in s[6:].replace("(reloading)", "").split()] for s in lines if s.startswith("  view")]
        r.loads = [s.split("reloaded with ")[1] for s in lines if s.startswith("  live: reloaded")]
        r.color = [Image.open(s).convert("RGB").getpixel((Image.open(s).width // 2, Image.open(s).height // 2)) if os.path.exists(s) else None for s in shots]
        r.size = [Image.open(s).size if os.path.exists(s) else None for s in shots]
        return r

    near = lambda c, want: c is not None and all(abs(x - y) < 40 for x, y in zip(c, want))
    same = lambda v, w, tol=0.02: len(v) == len(w) > 0 and all(abs(x - y) <= tol * max(1, abs(x)) for x, y in zip(v, w))

    def check(name, r, **tests):
        bad = [k for k, ok in tests.items() if not ok]
        if r.code and name[:10] != "the folder": bad.append(f"exit {r.code}")
        if r.err: bad.append(f"the change failed: {r.err}")
        with lock:
            if bad: failed.append(name)
            print("FAIL" if bad else "PASS", name, bad or "", *(["views", r.views, "loads", r.loads, "colours", r.color, r.size, "\n" + "\n".join(l[:200] for l in r.text.splitlines() if "live" in l or "ready" in l or "fail" in l)[-900:]] if bad else []), flush=True)

    ZOOM = "key:plus;key:plus;key:plus;wait:700;view;SNAP;log:change;wait:3000;view;SNAP"

    def image():
        r = run("picture", "render.png", lambda p: picture(p, RED, (1600, 1200)), lambda p: picture(p, BLUE, (1600, 1200)), ZOOM)
        check("picture saved again keeps zoom", r, once=len(r.loads) == 1, view=len(r.views) == 2 and same(*r.views), old=near(r.color[0], RED), new=near(r.color[1], BLUE), window=r.size[0] == r.size[1])

    def bigger():
        r = run("bigger", "render.png", lambda p: picture(p, RED, (1600, 1200)), lambda p: picture(p, BLUE, (3200, 2400)), ZOOM)
        check("picture with twice the pixels looks the same size", r, once=len(r.loads) == 1, view=len(r.views) == 2 and same(*r.views), new=near(r.color[1], BLUE), window=r.size[0] == r.size[1])

    def half():
        r = run("half", "render.png", lambda p: picture(p, RED, (1600, 1200)), lambda p: threading.Thread(target=halves, args=(p, lambda t: Image.effect_noise((1600, 1200), 90).convert("RGB").save(t), 3.5)).start(),
                "log:change;" + "wait:700;SNAP;" * 4 + "wait:4500;SNAP;view")
        old = all(near(c, RED) for c in r.color[:4])
        check("half-written picture never shows as an error", r, old=old, new=not near(r.color[4], RED), viewer=set(r.loads) == {"image.wic"}, card="files.info" not in r.text)

    def swapped():
        r = run("swapped", "render.png", lambda p: picture(p, RED, (800, 600)), lambda p: swap(p, lambda t: picture(t, BLUE, (800, 600))), "log:change;wait:2600;SNAP")
        check("picture replaced by a new file", r, once=len(r.loads) == 1, new=near(r.color[0], BLUE))

    def gone():
        def away(p): q = p.with_suffix(".old"); p.rename(q)
        r = run("gone", "render.png", lambda p: picture(p, RED, (800, 600)), away, "log:change;wait:2500;SNAP")
        check("deleted file: the picture stays", r, none=not r.loads, old=near(r.color[0], RED))

    def folder():
        def move(p): p.parent.rename(p.parent.with_name("folder-moved"))
        r = run("folder", "render.png", lambda p: picture(p, RED, (800, 600)), move, "wait:1500;log:change;wait:1200")
        check("the folder can be renamed while its file is shown", r, moved=(work / "folder-moved").exists())

    def closed():
        r = run("closed", "render.png", lambda p: picture(p, RED, (800, 600)), lambda p: picture(p, BLUE, (800, 600)), "window:reopen;log:change;wait:3500;SNAP")
        check("closed and opened again: one reload", r, once=len(r.loads) == 1, new=near(r.color[0], BLUE))

    def off():
        r = run("off", "render.png", lambda p: picture(p, RED, (800, 600)), lambda p: picture(p, BLUE, (800, 600)), "log:change;wait:2500;SNAP", live=False)
        check("turned off: nothing happens", r, none=not r.loads, old=near(r.color[0], RED))

    def document():
        r = run("pdf", "export.pdf", lambda p: pdf(p, RED), lambda p: pdf(p, BLUE, 6), "key:pgdn;wait:600;key:pgdn;wait:600;ckey:plus;wait:900;view;SNAP;log:change;wait:3500;view;SNAP")
        check("PDF exported again keeps page and zoom", r, once=r.loads == ["docs.pdf"], view=len(r.views) == 2 and same(*r.views) and r.views[0][0] + r.views[0][1] > 0.3, new=near(r.color[1], BLUE))

    def shorter():
        r = run("pdf-short", "export.pdf", lambda p: pdf(p, RED, 8), lambda p: halves(p, lambda t: pdf(t, BLUE, 1), 2.0), "ckey:end;key:end;wait:700;view;log:change;wait:5500;view;SNAP")
        check("PDF that lost its pages", r, viewer=set(r.loads) == {"docs.pdf"}, page=len(r.views) == 2 and r.views[1][0] == 0, new=near(r.color[0], BLUE))

    def words():
        r = run("text", "notes.txt", lambda p: text(p, "old"), lambda p: text(p, "new"), "key:pgdn;wait:500;key:pgdn;wait:700;view;log:change;wait:2800;view")
        check("text keeps its scroll position", r, once=len(r.loads) == 1, view=len(r.views) == 2 and same(*r.views) and r.views[0][0] > 5)

    def long_document(ext):
        # A position deeper than the opening sample must survive replacement.
        # Keep line lengths constant so the expected anchor is identical.
        def write(p, word):
            data = "kind,value\n" + (f"{word},01234567890123456789\n" * 50000)
            other = p.with_suffix(".replacement")
            other.write_bytes(data.encode())
            other.replace(p)
        r = run("long-" + ext, "many." + ext, lambda p: write(p, "old"), lambda p: write(p, "new"),
                "wait:600;key:end;wait:650;view;log:change;wait:3500;view")
        check("deep scroll survives " + ext + " replacement", r, once=len(r.loads) == 1,
              view=len(r.views) == 2 and same(*r.views) and r.views[0][0] > 49000)

    def log():
        def grow(p):
            def go():
                for i in range(24):
                    with open(p, "a") as f: f.write(f"line {i}\n")
                    time.sleep(0.25)
            threading.Thread(target=go).start()
        r = run("log", "output.txt", lambda p: text(p, "start", 50), grow, "log:change;wait:5200;log:growing;wait:3500")
        t = r.text.split("log: growing", 1)
        check("a text that keeps growing is read on the way (logs: test-logs.py)", r, during="live: reloaded" in t[0], after=len(t) == 2 and "live: reloaded" in t[1])

    def rich():
        r = run("rtf", "paper.rtf", lambda p: rtf(p, "old"), lambda p: rtf(p, "new"), "key:pgdn;wait:500;key:pgdn;wait:700;view;log:change;wait:3000;view")
        check("document keeps its scroll position", r, once=r.loads == ["files.message"], view=len(r.views) == 2 and same(*r.views) and r.views[0][0] > 5)

    def player(name, file, make):
        r = run(name, file, lambda p: make(p, 0), lambda p: make(p, 1), "wait:300;" + "key:right;wait:400;" * 2 + "key:K;wait:400;view;log:change;wait:3500;view")
        check(f"{name} keeps position and pause", r, once=len(r.loads) == 1, place=len(r.views) == 2 and r.views[0][0] > 1.2 and abs(r.views[0][0] - r.views[1][0]) < 0.3, paused=len(r.views) == 2 and r.views[0][1] == r.views[1][1])

    def model():
        r = run("model", "part.obj", lambda p: cube(p, 1), lambda p: cube(p, 1.2), "drag:50%,50%,70%,60%;wait:900;view;log:change;wait:3500;view")
        check("3D model keeps the camera", r, once=len(r.loads) == 1, view=len(r.views) == 2 and same(*r.views, 0.01))

    jobs = {"image": image, "bigger": bigger, "half": half, "swapped": swapped, "gone": gone, "folder": folder, "closed": closed, "off": off, "pdf": document, "short": shorter,
            "text": words, "log": log, "rtf": rich, "model": model, "audio": lambda: player("audio", "mix.wav", lambda p, n: sound(p, 300 + n * 200)),
            "video": lambda: player("video", "clip.mp4", lambda p, n: video(p, ["red", "blue"][n]))}
    jobs.update({"long-text": lambda: long_document("txt"), "long-table": lambda: long_document("csv")})
    if a.only: jobs = {k: v for k, v in jobs.items() if k in a.only.split(",")}
    with concurrent.futures.ThreadPoolExecutor(6) as ex:
        for k, f in {k: ex.submit(v) for k, v in jobs.items()}.items():
            try: f.result()
            except Exception as e: failed.append(k); print("FAIL", k, repr(e), flush=True)
    print(f"{len(jobs) - len(failed)}/{len(jobs)} passed")
    return len(failed)


if __name__ == "__main__":
    sys.exit(main())
