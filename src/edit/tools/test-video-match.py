"""The timeline's preview against the exported film, frame by frame: before, at and after every cut, scrubbing both ways.

    python src/edit/tools/test-video-match.py <Pluto.exe> <new output folder> [--only a,b]

Clips carry their frame number in the picture (video_lab.py). Where one clip fills the picture both sides must show the same
frame; everywhere the whole pictures are compared.
"""
import argparse, concurrent.futures, re, sys, time, traceback
from pathlib import Path
import numpy as np
from PIL import Image
sys.path.insert(0, str(Path(__file__).parent))
from video_lab import BLUE, FPS, GREEN, H, RED, W, Lab, decode

CASES = []
def case(f): CASES.append(f); return f
TW, TH = 96, 54


def small(px): return np.asarray(Image.fromarray(px).resize((TW, TH), Image.BOX)).astype(int)


def frames(c, path):
    raw = c.run([c.ffmpeg, "-v", "error", "-i", path, "-an", "-fps_mode", "passthrough", "-vf", f"scale={W}:{H}", "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1"])
    return np.frombuffer(raw, np.uint8).reshape(-1, H, W, 3)


def compare(c, name, source, steps, wanted, fps=FPS, settle=450, env=None, tail=(), reopen=None):
    """Runs the steps, shows every wanted frame forwards and backwards, exports, and lists where the two differ."""
    out = c.out / f"{name}.mp4"; wanted = sorted(set(wanted)); shots = []
    script = ["wait:900"] + steps + ["x:seek 0", "wait:600", "snap:cal.png"]
    for way, order in (("f", wanted), ("b", wanted[::-1])):
        for n in order:
            script += [f"x:seek {(n + .002) / fps:.5f}", f"wait:{settle}", f"snap:{way}{n}.png"]; shots.append((way, n))
    s = c.session(name, source, script + list(tail) + [f"x:export 1 \"{out}\" gpu=0", "waitjob"], seconds=55, env=env)
    return judge(c, name, s, out, shots), s


def judge(c, name, s, out, shots):
    film = frames(c, out); s.find_picture("cal.png"); bad = []; worst = 0
    for way, n in shots:
        shown = s.crop(f"{way}{n}.png"); assert n < len(film), f"{name}: the film has {len(film)} frames, {n} was shown"
        a, b = decode(shown), decode(film[n]); d = np.abs(small(shown) - small(film[n])).max(2); off = float((d > 40).mean()); worst = max(worst, off)
        near = [k for k in range(max(0, n - 4), min(len(film), n + 5)) if decode(film[k]) == a]
        if (a != b and (off > .01 or None not in (a.number, b.number))) or off > .04: bad.append(f"{way}{n}: shown {a.layer} {a.number}, film {b.layer} {b.number}, {off:.0%} differs" + (f", equals film {near}" if near else ""))
    return bad, worst, len(film)


def around(*cuts): return [n + d for n in cuts for d in (-1, 0, 1) if n + d >= 0]
def verdict(c, bad, worst, count, **more):
    c.note(film_frames=count, largest_difference=round(worst, 3), **more); assert not bad, f"{len(bad)} differ: " + "; ".join(bad[:6])


@case
def cuts_speed_and_reverse(c):
    """red [1,3], blue [2,6] twice as fast, green [.5,2.5] backwards, red [5,7]: cuts at 2, 4 and 6 s"""
    red, blue, green = c.numbered("red8", RED, 8), c.numbered("blue10", BLUE, 10), c.numbered("green4", GREEN, 4)
    steps = ["x:trim 0 1 3", f"x:add_clip {blue}", "wait:400", "x:trim 1 2 6", "x:clip_speed 1 2", f"x:add_clip {green}", "wait:400", "x:trim 2 0.5 2.5", "x:clip_reverse 2 1",
             f"x:add_clip {red}", "wait:400", "x:trim 3 5 7", "wait:4000", "x:info"]
    (bad, worst, count), s = compare(c, "cuts", red, steps, around(60, 120, 180) + [1, 30, 75, 90, 105, 135, 150, 165, 200, 238]); verdict(c, bad, worst, count)


@case
def slow_and_odd_speeds(c):
    red, blue = c.numbered("red8b", RED, 8), c.numbered("blue10b", BLUE, 10)
    steps = ["x:trim 0 1 2", "x:clip_speed 0 0.5", f"x:add_clip {blue}", "wait:400", "x:trim 1 1 4", "x:clip_speed 1 1.5", "wait:3000", "x:info"]
    (bad, worst, count), s = compare(c, "speeds", red, steps, around(60) + [1, 7, 20, 33, 47, 70, 81, 95, 110, 118]); verdict(c, bad, worst, count)


@case
def clips_of_other_frame_rates(c):
    """A 30 fps timeline with clips of 24, 25, 60 and 23.976 fps"""
    red = c.numbered("red3", RED, 3); steps = ["x:trim 0 0 1"]
    for i, (colour, fps, tag) in enumerate(((BLUE, 24, "24"), (GREEN, 25, "25"), (BLUE, 60, "60"), (GREEN, (24000, 1001), "film"))):
        steps += [f"x:add_clip {c.numbered('rate' + tag, colour, 3, fps=fps)}", "wait:300", f"x:trim {i + 1} 1 2"]
    (bad, worst, count), s = compare(c, "rates", red, steps + ["wait:800", "x:info"], around(30, 60, 90, 120) + [37, 44, 51, 67, 74, 81, 97, 104, 111, 127, 134, 141]); verdict(c, bad, worst, count)


@case
def rows_of_other_frame_rates(c):
    """Rows of 24 and 60 fps over the main one, the second starting between two of its own frames"""
    red, film, fast = c.numbered("red4", RED, 4), c.numbered("row24", BLUE, 4, fps=24), c.numbered("row60", GREEN, 4, fps=60)
    steps = ["x:addtrack video", f"x:additem V2 0.5 {film}", "x:itemmode 1 0", "x:trimitem 1 0.5 1.5 1", f"x:additem V2 2.5 {fast}", "x:itemmode 2 0", "x:trimitem 2 2.5 1 0.7083", "wait:1500", "x:info"]
    (bad, worst, count), s = compare(c, "rowrates", red, steps, around(15, 60, 75, 105) + [22, 29, 36, 43, 50, 80, 87, 94, 101, 115]); verdict(c, bad, worst, count)


@case
def cuts_between_frames(c):
    """A 24 fps clip split and trimmed on the timeline's 30 fps: the pieces begin between two of its frames"""
    red, film = c.numbered("red2", RED, 2), c.numbered("film24", BLUE, 6, fps=24)
    steps = ["x:trim 0 0 1", f"x:add_clip {film}", "wait:400", "x:trim 1 0.7 1.9333", f"x:add_clip {film}", "wait:300", "x:trim 2 3.1 4.1333", f"x:add_clip {film}", "wait:300", "x:trim 3 5.01 5.71", "wait:700", "x:info"]
    (bad, worst, count), s = compare(c, "between", red, steps, around(30, 67, 98) + [34, 41, 48, 55, 60, 72, 79, 86, 93, 104, 111]); verdict(c, bad, worst, count)


@case
def rows_titles_and_fades(c):
    """Two rows over the main one, see-through, trimmed and fading, a title, a frozen frame, and a transition. Then the same from the reopened draft."""
    import shutil
    folder = c.out / "rows-files"; folder.mkdir(); src = []
    for p in (c.numbered("red8c", RED, 8), c.numbered("blue10c", BLUE, 10), c.numbered("green4c", GREEN, 4)): shutil.copy2(p, folder / p.name); src.append(folder / p.name)
    red, blue, green = src; draft = folder / "work.plutoedit"
    steps = ["x:trim 0 1 4", f"x:add_clip {green}", "wait:400", "x:trim 1 1 4", "x:transition 1 dissolve 1", "x:addtrack video", f"x:additem V2 1 {blue}", "x:itemmode 1 0", "x:trimitem 1 1 1 2.5",
             f"x:additem V2 4.5 {blue}", "x:itemmode 2 2 0.6 0.55 0.35", "x:trimitem 2 4.5 1 1", "x:itemprop 2 opacity 0.6", "x:itemprop 2 fadein 0.3", "x:add_text title Over_it", "x:text_done", "x:text_set 3 start 0.3", "x:text_set 3 dur 0.5",
             "wait:3500", "x:info"]
    wanted = around(9, 24, 30, 75, 105, 135, 165) + [90, 150, 176]
    (bad, worst, count), s = compare(c, "rows", red, steps, wanted, settle=600, tail=[f"x:save_draft {draft}", "waitjob"])
    again = []; script = ["wait:3500"]
    for n in sorted(set(wanted))[::2]: script += [f"x:seek {(n + .002) / FPS:.5f}", "wait:600", f"snap:r{n}.png"]; again.append(("r", n))
    t = c.session("rows-again", draft, script + ["x:info"], seconds=55); shutil.copy2(s.folder / "cal.png", t.folder / "cal.png")
    bad2, worst2, _ = judge(c, "rows-again", t, c.out / "rows.mp4", again); verdict(c, bad + ["reopened " + b for b in bad2], max(worst, worst2), count)


@case
def empty_time_and_a_picture(c):
    red = c.numbered("red8d", RED, 8); still = c.media / "still.png"; Image.new("RGB", (W, H), GREEN).save(still)
    steps = ["x:trim 0 1 2", f"x:add_clip {still}", "wait:2500", "x:clip_len 1 1", f"x:add_clip {red}", "wait:400", "x:trim 2 3 5", "x:addtrack video", f"x:additem V2 5 {still}", "x:itemmode 1 0", "x:trimitem 1 5 1", "wait:2500", "x:info"]
    (bad, worst, count), s = compare(c, "gaps", red, steps, around(30, 60, 120, 150) + [15, 45, 90, 135, 165, 178]); verdict(c, bad, worst, count)


def light(c, name, clip, edits, wanted, fps):
    """The comparison with light copies on: the player must really use one, the film must come from the original."""
    steps = ["x:light 1"] + edits + ["wait:6000", "x:light"]
    (bad, worst, count), s = compare(c, name, clip, steps, wanted, fps=fps, tail=["x:light"])
    state = s.replies("light"); assert "ready" in state[-1] and "playing" in state[-1], state
    assert c.stream(c.out / f"{name}.mp4")["width"] == 2560, "the film isn't made from the original"
    left = [p.name for p in c.temp.rglob("light-*")]; assert not left, left
    return bad, worst, count


BIG = ["-vf", "scale=2560:1440:flags=neighbor:out_color_matrix=bt709", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "16", "-g", "250", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709"]


@case
def light_copies_show_the_same_frames(c):
    """A large clip with sound on a timeline, cut and mixed with a small one"""
    big, blue = c.numbered("big30", RED, 6, codec=BIG, tone=300), c.numbered("blue4l", BLUE, 4)
    verdict(c, *light(c, "light", big, ["x:trim 0 1 3", f"x:add_clip {blue}", "wait:300", "x:trim 1 1 2", f"x:add_clip {big}", "wait:300", "x:trim 2 4 6"], around(60, 90) + [1, 17, 44, 75, 103, 131, 148], FPS))


@case
def light_copy_of_a_film_rate_clip(c):
    big = c.numbered("bigfilm", RED, 5, fps=(24000, 1001), codec=BIG)
    bad, worst, count = light(c, "lightfilm", big, [], [0, 1, 23, 24, 47, 71, 95, 118, 119], 24000 / 1001); verdict(c, bad, worst, count)


@case
def light_copies_only_when_needed(c):
    """Small clips never get one, "never" makes none, and a slow clip gets one by itself"""
    small, big = c.numbered("small", RED, 3), c.numbered("bigauto", RED, 3, codec=BIG)
    s = c.session("small", small, ["wait:900", "x:light 1", "wait:1500", "x:light"]); assert "#" not in s.replies("light")[-1], s.replies("light")
    s = c.session("never", big, ["wait:900", "x:light 2", "x:slow_seeks", "wait:1500", "x:light"]); assert "#" not in s.replies("light")[-1], s.replies("light")
    s = c.session("auto", big, ["wait:900", "x:light", "x:slow_seeks", "wait:5000", "x:light", "x:play", "wait:300", "x:pause", "x:seek 1.5", "wait:500", "snap:a.png"])
    assert "#" not in s.replies("light")[0] and "ready playing" in s.replies("light")[-1], s.replies("light"); assert s.frame("a.png").number == 45, s.frame("a.png")


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(); ap.add_argument("exe"); ap.add_argument("out", type=Path); ap.add_argument("--only", default=""); a = ap.parse_args()
    a.out.mkdir(parents=True); only = [w for w in a.only.split(",") if w]
    def one(f):
        c = Lab(a.exe, a.out / f.__name__); facts = {}; c.note = lambda **k: facts.update(k); t0, why = time.monotonic(), ""
        try: f(c)
        except AssertionError as e: why = str(e) or traceback.format_exc()[-300:]
        except Exception: why = traceback.format_exc()[-600:]
        print("FAIL" if why else "pass", f.__name__, f"{time.monotonic() - t0:.1f}s", facts, why, flush=True); return bool(why)
    with concurrent.futures.ThreadPoolExecutor(3) as x: failed = sum(x.map(one, [f for f in CASES if not only or any(w in f.__name__ for w in only)]))
    print(f"{failed} failed"); return failed


if __name__ == "__main__": sys.exit(main())
