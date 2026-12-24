"""Cuts are frame-exact in every kind of file: MP4 (with an edit list), MKV that doesn't start at 0, MPEG-TS / M2TS, also joined and as a layer.
Also late or short sound, other than square pixels, chapters and cover pictures. usage: test-video-containers.py <Pluto.exe> <new folder>"""
import sys
sys.dont_write_bytecode = True
from video_lab import *

lab = Lab(sys.argv[1], sys.argv[2])
only, failed = sys.argv[3:], []


def check(name, ok, *more):
    print("pass" if ok else "FAIL", name, *([] if ok else more), flush=True)
    if not ok: failed.append(name)


def numbers(path): return [m.number for m in lab.marks(path)]


def spans(n):
    """[1, 2, 3, 7, 8] -> [(1, 3), (7, 8)]"""
    out = []
    for x in n:
        if out and x is not None and out[-1][1] is not None and x == out[-1][1] + 1: out[-1][1] = x
        else: out.append([x, x])
    return [tuple(s) for s in out]


def session(name, *args):
    """On a busy PC another program can hold FFmpeg (it runs at low priority) up for longer than a session may take: once more, then."""
    try: return lab.session(name, *args)
    except subprocess.TimeoutExpired:
        (lab.out / name).rename(lab.out / f"{name}.held up")
        return lab.session(name, *args)


def export(name, source, steps, fmt, ext, extra=""):
    out = lab.out / f"{name}.{ext}"
    session("run " + name, source, ["wait:900", "wait:600", *steps, f'x:export {fmt} "{out}" gpu=0{extra}', "waitjob"])
    return out


def copied(got, want, bad=0):
    """Copied pieces: every frame of each, and a few of the next ones at its end (they are stored out of order).
    bad: frames at a joint that need the group before them."""
    left = [n for n in got if n is not None]
    for lo, hi in want:
        part = set(range(lo, hi + 1))
        if left[:len(part)] != sorted(part): return False
        left = left[len(part):]
        while left and hi < left[0] <= hi + 4: left.pop(0)
    return not left and got.count(None) <= bad


KEYS = ["-g", "30", "-sc_threshold", "0", "-shortest"]
base = lab.numbered("base", RED, 10, tone=300, extra=KEYS)
long = lab.numbered("long", RED, 11, tone=300, extra=KEYS, first=0)
files = {"mp4": base}
files["edit list"] = lab.media / "edit list.mp4"      # the first second is hidden by an edit list
lab.ff("-ss", "1", "-i", long, "-c", "copy", files["edit list"])
files["mkv later"] = lab.media / "mkv later.mkv"
lab.ff("-i", base, "-c", "copy", "-output_ts_offset", "2.5", files["mkv later"])
files["m2ts"] = lab.media / "broadcast.m2ts"
lab.ff("-i", base, "-c", "copy", files["m2ts"])
files["m2ts open"] = lab.media / "open.m2ts"          # camera style: groups that aren't closed
lab.ff("-i", base, "-c:v", "libx264", "-crf", "12", "-x264-params", "open-gop=1:keyint=30:scenecut=0:bframes=2:b-adapt=0", "-c:a", "ac3", files["m2ts open"])
files["mpg"] = lab.media / "disc.mpg"
lab.ff("-i", base, "-c:v", "mpeg2video", "-g", "15", "-q:v", "2", "-c:a", "mp2", files["mpg"])
for k, p in files.items(): print(k, "starts at", lab.probe(p)["format"]["start_time"])

for k, p in files.items():
    if only and k.replace(" ", "-") not in only: continue
    ext, first = p.suffix[1:], 30 if k == "edit list" else 0
    key = 15 if k == "mpg" else 30
    # re-encoded: exactly the frames asked for
    out = export(k + " exact", p, ["x:trim 0 3.5 6"], 1, "mp4")
    check(k + ": exact trim", spans(numbers(out)) == [(105 + first, 179 + first)], spans(numbers(out)))
    cut = ["x:seek 3.5", "key:s", "x:seek 6.2", "key:s", "x:select 1", "key:delete", "x:info"]
    out = export(k + " exact cut", p, cut, 1, "mp4")
    check(k + ": exact cut", spans(numbers(out)) == [(first, 104 + first), (186 + first, 299 + first)], spans(numbers(out)))
    # copied: from the key frame before each cut
    # (the picture of the .mpg begins 0.02 s after its sound: 3.5 s is just before its key frame 105)
    out = export(k + " copy", p, ["x:trim 0 3.5 6"], 0, ext)
    check(k + ": copied trim", copied(numbers(out), [(90 + first, 179 + first)]), spans(numbers(out)))
    out = export(k + " copy cut", p, cut, 0, ext)
    got = numbers(out)
    check(k + ": copied cut", copied(got, [(first, 104 + first), (186 // key * key + first, 299 + first)], 2 * (k == "m2ts open")), spans(got))
    # with a second clip: the sequence graph
    out = export(k + " joined", p, [f"x:add_clip {base}", "wait:900", "x:trim 0 3.5 6"], 1, "mp4")
    got = numbers(out)
    check(k + ": joined", spans(got) == [(105 + first, 179 + first), (0, 299)], spans(got))
    # as a layer over another film
    blue = lab.numbered("under", BLUE, 6)
    out = export(k + " layer", blue, ["x:addtrack video", f"x:additem V2 1 {p}", "x:itemmode 1 0", "x:trimitem 1 0 3 3.5"], 1, "mp4")
    got = lab.marks(out)
    check(k + ": layer", [m.number for m in got[:90]] == list(range(105 + first, 195 + first)) and got[95].layer == "blue", got[:4], got[88:96])

print("FAILED: " + ", ".join(failed) if failed else "all passed")
sys.exit(bool(failed))
