"""Regression tests of the Quick Edit video editor (findings A-009 to A-014).

    python src/edit/tools/test-video-editor.py <Pluto.exe> <new output folder> [--all] [--strict] [--only a,b] [--list]

Every case knows the ticket that fixes it. Tickets in OPEN are not finished yet: their cases are skipped, unless
  --all         runs them too and reports them as "known" (still broken) or "FIXED" (remove the ticket from OPEN)
  --only X      runs cases whose name or ticket contains X, open or not
  --strict      open cases that fail count as failures (what a ticket's owner runs before handing over)
Exit code = number of failures. results.json has the build hash, every measurement and the reason of each failure.

Clips carry their frame number in the picture (video_lab.py), so "the right frame" means exactly that frame. The scripted
editor starts with --snap in its test mode: no resident Pluto, no registry, no real mouse or clipboard.
"""
import argparse
import hashlib
import json
from pathlib import Path
import random
import re
import sys
import time
import traceback

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from video_lab import BLUE, FPS, GREEN, H, RED, W, Lab, Mark

# Tickets whose fixes are not on this branch yet. The owner removes the line together with the fix.
OPEN = {}

CASES = []


def case(ticket=None):
    def add(f):
        CASES.append((f.__name__, ticket, f))
        return f
    return add


def frame_of(t):
    return int(round(t * FPS))


def near(a, b, tolerance):
    return all(abs(int(x) - int(y)) <= tolerance for x, y in zip(a, b))


class Ctx(Lab):
    """The lab plus the standard clips: red V1 (8 s), blue (10 s), green (4 s)."""

    @property
    def red(self):
        return self.numbered("red8", RED, 8)

    @property
    def blue(self):
        return self.numbered("blue10", BLUE, 10)

    @property
    def green(self):
        return self.numbered("green4", GREEN, 4)

    def over(self, layer, start=2.0, mode=0, track="V2", item=1):
        """Steps that put `layer` full-frame on a new video row."""
        return ["x:addtrack video", f"x:additem {track} {start} {layer}", f"x:itemmode {item} {mode}"]


# ==================================================================================== layers while seeking
def scrub(c, name, seeks, settle, warm):
    steps = ["wait:900"] + c.over(c.blue)
    if warm:
        for t, _ in seeks:
            steps += [f"x:seek {t:.4f}", "wait:450"]
        steps += ["x:seek 0.5", "wait:400"]
    for i, (t, _) in enumerate(seeks):
        steps += [f"x:seek {t:.4f}", f"snap:e{i}.png"]
        if settle:
            steps += [f"wait:{settle}", f"snap:s{i}.png"]
    s = c.session(name, c.red, steps, seconds=100)
    early = [(t, want, s.frame(f"e{i}.png")) for i, (t, want) in enumerate(seeks)]
    late = [(t, want, s.frame(f"s{i}.png")) for i, (t, want) in enumerate(seeks)] if settle else []
    return early, late


def seeks_in_layer(count, seed):
    """Whole-frame times in [2, 8) where the blue layer covers everything, with the frame it must show."""
    r = random.Random(seed)
    out = []
    for n in r.sample(range(0, 179), count):
        out.append((2 + n / FPS, Mark("blue", n)))
    return out


@case()
def scrub_cold_never_shows_lower_layer(c):
    early, _ = scrub(c, "scrub-cold", seeks_in_layer(50, 1), 0, False)
    wrong = [(round(t, 3), m.layer) for t, _, m in early if m.layer == "red"]
    c.note(seeks=len(early), lower_layer_shown=len(wrong), pending=sum(m.layer is None for _, _, m in early))
    assert not wrong, f"{len(wrong)} of {len(early)} captures show V1 under an opaque V2, first at {wrong[0][0]} s"


@case()
def scrub_warm_never_shows_lower_layer(c):
    early, _ = scrub(c, "scrub-warm", seeks_in_layer(25, 2), 0, True)
    wrong = [(round(t, 3), m.layer) for t, _, m in early if m.layer not in ("blue", None)]
    c.note(seeks=len(early), lower_layer_shown=len(wrong), pending=sum(m.layer is None for _, _, m in early))
    assert not wrong, f"{len(wrong)} of {len(early)} warm captures show V1 under an opaque V2: {wrong[:3]}"


@case()
def seek_during_timeline_reload(c):
    """The first restart is from loading the new timeline, not the requested seek."""
    steps = ["wait:900"] + c.over(c.blue) + ["wait:1000", "x:reload_seek 4",
             "wait:900", "snap:settled.png", "x:layers", "wait:650", "snap:later.png", "x:layers"]
    s = c.session("reload-seek", c.red, steps)
    times = [float(line.split()[1]) for line in s.replies("layers")]
    assert len(times) == 2 and all(abs(t - 4) < 0.001 for t in times), times
    for shot in ("settled.png", "later.png"):
        frame = s.frame(shot)
        assert frame == Mark("blue", 60), (shot, frame)


@case()
def settled_layer_frame_is_exact(c):
    _, late = scrub(c, "scrub-settled", seeks_in_layer(20, 3), 900, False)
    off = [(round(t, 3), want.number, m.number) for t, want, m in late if m != want]
    c.note(seeks=len(late), wrong_frames=len(off), worst=max([abs((m.number or 0) - w.number) for _, w, m in late]))
    assert not off, f"{len(off)} of {len(late)} settled frames are not the requested one (time, want, shown): {off[:4]}"


@case()
def layer_starts_without_a_hole_while_playing(c):
    """Playing into a layer: its first frames are ready when it starts, the picture never turns into a placeholder."""
    s = c.session("play-in", c.red, ["wait:900"] + c.over(c.blue, start=3.0) + ["x:seek 1", "wait:700", "x:play"] + ["wait:10", "x:layers"] * 70 + ["x:pause", "x:layers", "wait:900", "key:right", "x:layers", "x:seek 4", "x:layers", "wait:900", "x:layers"])
    seen = re.findall(r"timeline (\d+\.\d+)(?: #\d+ \S+ (\w+) \d+)?", s.log)
    states = [(float(a), b) for a, b in seen[:-1] if b]
    holes = [a for a, b in states if b == "pending"]
    c.note(layer_samples=len(states), pending=len(holes), longest=round(max(holes) - min(holes), 3) if holes else 0)
    assert len(states) >= 8, (len(states), seen[-3:])
    assert not holes, f"{len(holes)} of {len(states)} samples had no layer frame, {holes[0]:.2f} to {holes[-1]:.2f} s"


@case()
def main_clip_frame_is_exact(c):
    r = random.Random(4)
    times = [n / FPS for n in r.sample(range(240), 14)]
    steps = ["wait:900"]
    for i, t in enumerate(times):
        steps += [f"x:seek {t:.4f}", "wait:400", f"snap:s{i}.png"]
    s = c.session("main-exact", c.red, steps)
    off = [(round(t, 3), s.frame(f"s{i}.png")) for i, t in enumerate(times) if s.frame(f"s{i}.png") != Mark("red", frame_of(t))]
    assert not off, off


@case()
def layer_boundaries(c):
    """V2 covers [2, 5): preview settled around both edges, and all 240 exported frames."""
    out = c.out / "boundaries.mp4"
    s = c.session("boundaries", c.red, ["wait:900"] + c.over(c.blue) + ["x:trimitem 1 2 3 0",
                  "x:seek 1.9667", "wait:700", "snap:a.png", "x:seek 2", "wait:700", "snap:b.png",
                  "x:seek 4.9667", "wait:700", "snap:c.png", "x:seek 5", "wait:700", "snap:d.png",
                  f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    assert [s.frame(f"{k}.png").layer for k in "abcd"] == ["red", "blue", "blue", "red"]
    want = [Mark("blue", i - 60) if 60 <= i < 150 else Mark("red", i) for i in range(240)]
    got = c.marks(out)
    wrong = [(i, g) for i, (g, w) in enumerate(zip(got, want)) if g != w]
    assert len(got) == 240 and not wrong, (len(got), wrong[:5])


@case()
def see_through_layers(c):
    """Opacity, a corner layout, a hidden row and V3 over V2 look the same in the settled preview and the export."""
    out = c.out / "layers"
    common = ["wait:900"] + c.over(c.blue) + ["x:seek 1", "wait:300", "snap:cal.png"]
    runs = {
        "half": ["x:itemprop 1 opacity 0.5"],
        "clear": ["x:itemprop 1 opacity 0"],
        "corner": ["x:itemmode 1 2 0.6 0.55 0.35"],
        "hidden": ["x:trackoff V2 1"],
        "row": ["x:tracklevel V2 0.25"],
    }
    steps = list(common)
    for k, v in runs.items():
        steps += v + ["x:seek 4", "wait:800", f"snap:{k}.png", f"x:export 1 \"{out}-{k}.mp4\" gpu=0", "waitjob", "undo"]
    steps += ["x:addtrack video", "x:seek 1", "wait:300", "snap:cal3.png", f"x:additem V3 3 {c.green}", "x:itemmode 2 0", "x:seek 4", "wait:900", "snap:three.png",
              f"x:export 1 \"{out}-three.mp4\" gpu=0", "waitjob"]
    s = c.session("see-through", c.red, steps)
    points = [(0.1, 0.15), (0.5, 0.2), (0.75, 0.62), (0.97, 0.15)]
    s.find_picture("cal.png")
    worst = 0
    for k in list(runs) + ["three"]:
        if k == "three":
            s.find_picture("cal3.png")
        px = c.frame_pixels(Path(f"{out}-{k}.mp4"), 120)
        for u, v in points:
            shown, saved = s.rgb(f"{k}.png", u, v), px[int(v * H), int(u * W)]
            worst = max(worst, max(abs(int(a) - int(b)) for a, b in zip(shown, saved)))
            assert near(shown, saved, 12), f"{k} at {u},{v}: preview {shown}, export {tuple(saved)}"
    assert near(s.rgb("three.png", 0.5, 0.2), GREEN, 12)
    c.note(largest_difference=worst)


# ==================================================================================== project time
@case()
def layer_past_main_end_is_exported(c):
    out = c.out / "tail.mp4"
    s = c.session("tail", c.red, ["wait:900"] + c.over(c.blue) + ["x:info", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    assert s.items()[0][3:] == (2.0, 10.0), s.items()
    got = c.marks(out)
    want = [Mark("red", i) if i < 60 else Mark("blue", i - 60) for i in range(360)]
    c.note(frames=len(got), expected=360)
    assert len(got) == 360, f"{len(got)} frames instead of 360: the last {12 - len(got) / FPS:.1f} s are lost"
    wrong = [i for i, (g, w) in enumerate(zip(got, want)) if g != w]
    assert not wrong, f"wrong frames {wrong[:5]}"


@case()
def appending_keeps_the_layer_length(c):
    s = c.session("append", c.red, ["wait:900"] + c.over(c.blue) + [f"x:add_clip {c.red}", "wait:600", "x:info", "undo", "x:info"])
    c.note(after_append=s.items(0), total=s.duration(0))
    assert s.items(0)[0][3:] == (2.0, 10.0), f"the 10 s layer became {s.items(0)[0][4]} s"
    assert abs(s.duration(0) - 16) < 0.01, s.duration(0)
    assert s.items(1)[0][3:] == (2.0, 10.0), "undo did not bring the layer back"


@case()
def end_title_after_the_last_clip(c):
    out = c.out / "endtitle.mp4"
    c.session("endtitle", c.red, ["wait:900", "x:add_text title The_End", "x:text_done", "x:text_set 1 start 8", "x:text_set 1 dur 4", "x:info",
              f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    v = c.stream(out)
    c.note(frames=int(v["nb_read_packets"]))
    assert int(v["nb_read_packets"]) == 360, f"{v['nb_read_packets']} frames instead of 360"
    last = c.frame_pixels(out, 330)
    assert last[5:40].mean() < 12, "the project background is not black behind the title"
    assert (last.max(2) > 200).sum() > 400, "no title in the added time"


@case()
def music_tail_keeps_the_sound(c):
    tone = c.media / "music.wav"
    c.ff("-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=11", "-c:a", "pcm_s16le", tone)
    out = c.out / "musictail.mp4"
    c.session("musictail", c.red, ["wait:900", "x:addtrack audio", f"x:additem A2 1 {tone}", "x:info", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    v, a = c.stream(out), c.stream(out, "audio")
    c.note(video=float(v["duration"]), audio=float(a["duration"]))
    assert abs(float(v["duration"]) - 12) < 0.05 and abs(float(a["duration"]) - 12) < 0.05, (v["duration"], a["duration"])


# ==================================================================================== drops
@case()
def video_never_lands_on_a_text_row(c):
    s = c.session("drop-text", c.red, ["wait:900", "x:add_text title Opening", "x:text_done", "x:itempos 1", "x:info"])
    v = float(s.replies("itempos")[0].split()[2])
    s = c.session("drop-text-2", c.red, ["wait:900", "x:add_text title Opening", "x:text_done", f"x:drop 0.72 {v:.3f} {c.green}", "wait:1500", "x:info"])
    on_text = [i for i in s.items() if i[1].startswith("T") and i[2] != 3]
    c.note(items=s.items())
    assert not on_text, f"a video is on a text row: {on_text}"


@case()
def drop_whose_row_is_deleted_meanwhile(c):
    """The row goes away while the dropped file is still being read: nothing may land on a row the user did not choose."""
    s = c.session("drop-gone", c.red, ["wait:900", "x:addtrack video", f"x:additem V2 0 {c.green}", "x:addtrack video", f"x:additem V3 0 {c.green}", "x:itempos 2", "x:info"])
    v = float(s.replies("itempos")[0].split()[2])
    s = c.session("drop-gone-2", c.red, ["wait:900", "x:addtrack video", f"x:additem V2 0 {c.green}", "x:addtrack video", f"x:additem V3 0 {c.green}",
                  f"x:drop 0.8 {v:.3f} {c.blue}", "x:deltrack V3", "wait:1500", "x:info"])
    c.note(items=s.items())
    assert len(s.items()) == 1, f"the late file was placed anyway: {s.items()}"


@case()
def drop_on_the_main_row(c):
    """Files dropped behind and inside the main row become clips there; one undo step each."""
    s = c.session("drop-main", c.red, ["wait:900", "x:clippos 0"])
    _, _, v, _ = (float(x) for x in s.replies("clippos")[0].split())
    s = c.session("drop-main-2", c.red, ["wait:900", f"x:drop 0.97 {v:.3f} {c.green}", "wait:1500", "x:expect:clips 2", "x:expect:seqlen 12", "undo", "x:expect:clips 1", "x:info"])
    assert abs(s.duration() - 8) < 0.01


# ==================================================================================== everyday editing
@case()
def undo_returns_to_the_start(c):
    c.session("undo", c.red, ["wait:900", "x:info"] + c.over(c.blue) + ["x:add_text title Hello", "x:text_done", "x:seek 3", "x:marker 3", f"x:add_clip {c.green}", "wait:500",
              "x:transition 1 dissolve 0.5"] + ["undo"] * 7 + ["x:expect:items 0", "x:expect:texts 0", "x:expect:markers 0", "x:expect:clips 1", "x:expect:multi 0"])


@case()
def recovery_after_a_crash(c):
    """A killed editor loses nothing: the next start offers the edit and restores the same clips, rows and texts."""
    folder = c.out / "recovery"
    folder.mkdir()
    build = ["wait:900"] + c.over(c.blue) + ["x:trimitem 1 2 5 1", f"x:add_clip {c.green}", "wait:500", "x:transition 1 dissolve 0.6", "x:add_text title Back_again", "x:text_done", "x:marker 3",
             "x:info", "x:autosave_now", "wait:600", "x:crash"]
    a = c.session("crash", c.red, build, expect_fail=True, recovery=folder)
    b = c.session("restore", c.red, ["wait:900", "x:expect:recovery 1", "x:recover", "waitjob", "wait:500", "x:info", "x:expect:clips 2", "x:expect:markers 1", "x:expect:texts 1"], recovery=folder)
    assert a.items() == b.items(), (a.items(), b.items())
    assert abs(a.duration() - b.duration()) < 1e-6


# ------------------------------------------------------------------------------------------------ drafts
def draft_state(s, i=-1):
    r = s.replies("draft")[i]
    return {k: v for k, v in (x.split("=", 1) for x in r.split(" [")[0].split(" ") if "=" in x)} | {"gone": sorted(x.rstrip("]") for x in r.split(" [")[1:])}


def hidden_leftovers(folder):
    return [p.name for p in folder.rglob("*") if ".pluto-save" in p.name or p.name.endswith((".tmp", ".part"))]


def draft_folder(c, name):
    """A folder of its own with the standard clips, and the steps that make an edit of them."""
    import shutil
    folder = c.out / name
    folder.mkdir()
    for p in (c.red, c.blue, c.green):
        shutil.copy2(p, folder / p.name)
    red, blue, green = (folder / p.name for p in (c.red, c.blue, c.green))
    steps = ["wait:900", f"x:add_clip {blue}", "wait:600", "x:trim 1 0 4", "x:addtrack video", f"x:additem V2 3 {green}", "x:trimitem 1 3 2", "x:add_text title Draft_title", "x:text_done",
             "x:text_set 2 start 9", "x:marker 5", "wait:600"]
    return folder, red, blue, green, steps


@case()
def draft_opens_after_its_folder_moved(c):
    """Save a draft, move the whole folder, open the draft itself: the same clips, rows and texts, and the same export."""
    folder, red, blue, green, steps = draft_folder(c, "moving")
    hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in folder.iterdir()}
    draft = folder / "red8.plutoedit"
    a = c.session("draft-save", red, steps + [f"x:save_draft {draft}", "waitjob", "x:draft", "x:info", "x:marker 6", "x:draft", "x:save_draft_again", "waitjob", "undo", "x:draft", f"x:export 1 \"{c.out / 'before.mp4'}\" gpu=0", "waitjob"])
    assert draft_state(a, 0)["dirty"] == "0" and draft_state(a, 1)["dirty"] == "1" and draft_state(a, 2)["dirty"] == "1", a.replies("draft")
    moved = c.out / "moved to ünother place"
    folder.rename(moved)
    b = c.session("draft-open", moved / "red8.plutoedit", ["wait:2500", "x:draft", "x:info", "undo", "redo", f"x:export 1 \"{c.out / 'after.mp4'}\" gpu=0", "waitjob"])
    st = draft_state(b)
    assert (st["missing"], st["clips"], st["items"], st["dirty"], st["draft"]) == ("0", "2", "2", "0", "red8.plutoedit"), st
    assert a.items() == b.items(), (a.items(), b.items())
    assert "markers=2" in b.replies("info")[-1]
    old, new = c.marks(c.out / "before.mp4"), c.marks(c.out / "after.mp4")
    assert len(old) == len(new) and old == new
    assert {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in moved.iterdir() if p.suffix == ".mp4"} == hashes, "a source file changed"
    assert not hidden_leftovers(moved)


@case()
def missing_files_keep_their_clips(c):
    """Files that are gone stay in the edit as missing, block the export, and come back together when one is found."""
    folder, red, blue, green, steps = draft_folder(c, "missing")
    draft, refused, good = folder / "cut.plutoedit", c.out / "refused.mp4", c.out / "found.mp4"
    c.session("missing-save", red, steps + [f"x:save_draft {draft}", "waitjob"])
    away = c.out / "elsewhere"
    away.mkdir()
    blue.rename(away / blue.name)
    green.rename(away / green.name)
    s = c.session("missing-open", draft, ["wait:2500", "x:draft", "x:info", "x:seek 4", "wait:500", "snap:layer.png", "x:seek 9", "wait:700", "snap:main.png", "x:seek 7", "wait:300", "x:play", "wait:2500",
                                          "x:pause", "x:info", f"x:export 1 \"{refused}\" gpu=0", "waitjob", f"x:relink_file {away / blue.name}", "waitjob", "wait:900", "x:draft", "x:seek 9", "wait:700",
                                          "snap:again.png", f"x:export 1 \"{good}\" gpu=0", "waitjob", f"x:save_draft {folder / 'found.plutoedit'}", "waitjob"])
    first, last = draft_state(s, 0), draft_state(s, 1)
    assert first["gone"] == ["blue10.mp4", "green4.mp4"] and first["clips"] == "2" and first["items"] == "2", first
    assert not refused.exists(), "an export left out the missing files"
    assert last["missing"] == "0", last
    played = float(re.search(r" t=([\d.]+)", s.replies("info")[1]).group(1))
    assert played > 8.5, f"the empty time did not play: {played}"
    m = c.marks(good)
    c.note(first=first, frames=len(m), played_to=played)
    assert m[100].layer == "green" and m[frame_of(8.5)].layer == "blue", "the found files are not in the export"
    again = c.session("missing-again", folder / "found.plutoedit", ["wait:2500", "x:draft"])
    assert draft_state(again)["missing"] == "0"


@case()
def failed_draft_save_keeps_the_old_one(c):
    """Full disk, cancel, a locked and a read-only file: the previous draft is byte for byte the same, and a retry works."""
    import os, stat, subprocess, threading
    folder, red, blue, green, steps = draft_folder(c, "failing")
    draft = folder / "safe.plutoedit"
    c.session("fail-first", red, ["wait:900", f"x:add_clip {blue}", "wait:600", f"x:save_draft {draft}", "waitjob"])
    before = draft.read_bytes()
    for name, fail in (("disk-full", 1), ("cancelled", 2)):
        s = c.session("fail-" + name, red, steps + [f"x:draft_fail {fail}", f"x:save_draft {draft}", "waitjob", "x:draft"], expect_fail=True)
        assert draft_state(s)["dirty"] == "1" and draft_state(s)["draft"] == "", draft_state(s)
        assert draft.read_bytes() == before and not hidden_leftovers(folder), name
    script = f"$f = [IO.File]::Open('{draft}', 'Open', 'ReadWrite', 'None'); 'locked'; [Console]::In.ReadLine() | Out-Null; $f.Dispose()"
    p = subprocess.Popen(["powershell", "-NoProfile", "-Command", script], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert p.stdout.readline().strip() == "locked"
        s = c.session("fail-locked", red, steps + [f"x:save_draft {draft}", "waitjob", "x:draft"], expect_fail=True)
        assert draft_state(s)["dirty"] == "1"
    finally:
        p.communicate("\n", timeout=20)
    assert draft.read_bytes() == before and not hidden_leftovers(folder), (hidden_leftovers(folder))
    os.chmod(draft, stat.S_IREAD)
    s = c.session("fail-readonly", red, steps + [f"x:save_draft {draft}", "waitjob", "x:draft"], expect_fail=True)
    os.chmod(draft, stat.S_IWRITE)
    assert draft_state(s)["dirty"] == "1" and draft.read_bytes() == before and not hidden_leftovers(folder)
    s = c.session("fail-retry", red, steps + ["x:draft_fail 1", f"x:save_draft {draft}", "waitjob", f"x:save_draft {draft}", "waitjob", "x:draft"], expect_fail=True)
    assert draft_state(s)["dirty"] == "0" and draft.read_bytes() != before
    s = c.session("fail-reopen", draft, ["wait:2500", "x:draft"])
    assert draft_state(s)["items"] == "2"


@case()
def unreadable_drafts_change_nothing(c):
    """A newer format, a file that was cut off, another kind of file and wild numbers: refused or tamed, never half open."""
    folder, red, blue, green, steps = draft_folder(c, "unreadable")
    good = folder / "good.plutoedit"
    c.session("unread-save", red, steps + [f"x:save_draft {good}", "waitjob"])
    text = good.read_bytes()
    bad = {"newer": text.replace(b"pluto-edit\t1", b"pluto-edit\t2"), "cut": text[: len(text) * 2 // 3], "other": b"\x00\x01hello", "empty": b"",
           "clip": re.sub(rb"\tsrc=1\t", rb"\tsrc=77\t", text)}
    opens = []
    for name, data in bad.items():
        (folder / f"{name}.plutoedit").write_bytes(data)
        opens += [f"x:open_draft {folder / (name + '.plutoedit')}", "waitjob", "wait:200", "x:draft"]
    s = c.session("unread-open", red, ["wait:900"] + opens)
    for i, name in enumerate(bad):
        assert draft_state(s, i)["clips"] == "1" and draft_state(s, i)["dirty"] == "0", (name, draft_state(s, i))
    wild = re.sub(rb"\tin=0\t", rb"\tin=nan\t", text)
    wild = wild.replace(b"speed=1\t", b"speed=1e300\t").replace(b"aspect=0", b"aspect=999").replace(b"\tlf=0", b"\tlf=-5").replace(b"\ttk=0", b"\ttk=99").replace(b"kind=0", b"kind=44")
    wild = wild.replace(b"\ttrack=0\t", b"\ttrack=900\t").replace(b"style=0", b"style=1234567890123").replace(b"pos=2", b"pos=-9")
    (folder / "wild.plutoedit").write_bytes(wild)
    s = c.session("unread-wild", red, ["wait:900", f"x:open_draft {folder / 'wild.plutoedit'}", "waitjob", "wait:500", "x:draft", "x:seek 1", "wait:300", "x:info", "undo", "wait:200", "x:draft"])
    assert draft_state(s, 1)["clips"] == "1", "one undo step must return to the edit before"


@case()
def recovery_keeps_missing_clips(c):
    """2.6.4 threw clips away when their file was missing after a crash."""
    folder, red, blue, green, steps = draft_folder(c, "recover-missing")
    edits = c.out / "recover-edits"
    edits.mkdir()
    c.session("gone-crash", red, steps + ["x:autosave_now", "wait:600", "x:crash"], expect_fail=True, recovery=edits)
    blue.unlink()
    left = c.temp / "Pluto" / "edit-av" / "clip-4194300-1.mp4"   # what a crashed session left (no such process)
    left.parent.mkdir(parents=True, exist_ok=True)
    left.write_bytes(b"left over")
    s = c.session("gone-restore", red, ["wait:900", "x:expect:recovery 1", "x:recover", "waitjob", "wait:500", "x:draft", "x:expect:clips 2"], recovery=edits)
    st = draft_state(s)
    assert st["gone"] == ["blue10.mp4"] and st["items"] == "2" and abs(float(st["end"]) - 13) < 0.01, st
    assert not left.exists(), "files of a crashed session stay in the temporary folder"


@case()
def edits_from_2_6_4_ask_about_the_tail(c):
    """The file 2.6.4 left after a crash (fixtures): what lies past the main clips is kept, or cut off on request."""
    folder = c.out / "old-edit"
    folder.mkdir()
    esc = lambda p: str(p).replace("\\", "\\\\")
    text = (Path(__file__).parent / "fixtures" / "edit-2.6.4.plutoedit").read_text("utf-8")
    old = folder / "old.plutoedit"
    old.write_bytes(text.replace("{main}", esc(c.red)).replace("{layer}", esc(c.green)).encode("utf-8"))
    keep, cut = c.out / "old-keep.mp4", c.out / "old-cut.mp4"
    s = c.session("old-keep", old, ["wait:2500", "x:draft", f"x:export 1 \"{keep}\" gpu=0", "waitjob"])
    assert draft_state(s)["items"] == "2" and abs(float(draft_state(s)["end"]) - 16) < 0.01, draft_state(s)
    s = c.session("old-cut", c.red, ["wait:900", "answer:end with the clips", f"x:open_draft {old}", "waitjob", "wait:500", "x:draft", f"x:export 1 \"{cut}\" gpu=0", "waitjob", "undo", "x:draft"])
    assert draft_state(s, 0)["items"] == "1" and abs(float(draft_state(s, 0)["end"]) - 10) < 0.01 and draft_state(s, 1)["items"] == "2", s.replies("draft")
    lengths = [len(c.marks(p)) for p in (keep, cut)]
    c.note(frames=lengths)
    assert abs(lengths[0] - 16 * FPS) <= 1 and abs(lengths[1] - 10 * FPS) <= 1


@case()
def draft_takes_plutos_own_pictures_along(c):
    """Freeze frames and recordings live in Pluto's folder: the draft brings copies, so clearing that folder loses nothing."""
    import shutil
    folder, red, blue, green, steps = draft_folder(c, "own-media")
    edits, draft = c.out / "own-edits", folder / "own.plutoedit"
    edits.mkdir()
    s = c.session("own-save", red, ["wait:900", "x:seek 3", "wait:300", "x:freeze 2", "waitjob", "wait:600", "x:draft", f"x:save_draft {draft}", "waitjob", f"x:save_draft {draft}", "waitjob"], recovery=edits)
    clips = draft_state(s)["clips"]
    pictures = [p.name for p in (folder / "own media").iterdir()]
    assert len(pictures) == 1, pictures
    shutil.rmtree(edits)
    edits.mkdir()
    b = c.session("own-open", draft, ["wait:2500", "x:draft"], recovery=edits)
    assert draft_state(b)["missing"] == "0" and draft_state(b)["clips"] == clips, (clips, draft_state(b))


@case()
def draft_beside_the_video_is_offered(c):
    folder, red, blue, green, steps = draft_folder(c, "beside")
    c.session("beside-save", red, steps + [f"x:save_draft {folder / 'red8.plutoedit'}", "waitjob"])
    s = c.session("beside-open", red, ["wait:1500", "x:draft", "snap:offer.png", "press:Open draft", "waitjob", "wait:500", "x:draft", "x:autosave_now", "wait:300", "x:draft"])
    assert draft_state(s, 0)["found"] == "red8.plutoedit" and draft_state(s, 0)["clips"] == "1", draft_state(s, 0)
    assert draft_state(s, 1)["clips"] == "2" and draft_state(s, 1)["draft"] == "red8.plutoedit" and draft_state(s, 1)["dirty"] == "0"


# ------------------------------------------------------------------------------------------------ export choices
def export_info(s, i=-1, cmd="export_info"):
    r = s.replies(cmd)[i]
    head, name = r.split(" name=", 1)
    d = dict(x.split("=", 1) for x in head.split(" "))
    return {k: v if k == "size" else float(v) for k, v in d.items()} | {"name": name.strip()}


@case()
def export_click_commits_and_focuses_next_field(c):
    """Clicking another field commits the old value and can rebuild every panel control mid-click."""
    out = c.out / "clicked-size.mp4"
    steps = ["wait:1200", "x:window_px 1920 1200", "tool:Export", "press:MP4", "set:Resolution=Custom…",
             "set:Lock aspect=on", "clickfield:Width", "type:480", "clickfield:Height", "x:export_info",
             "type:180", "clickfield:Width", "x:export_info", "type:640", "key:Enter", "x:export_info",
             "set:Lock aspect=off", "clickfield:Height", "type:240", "clickfield:Width", "type:400",
             "clickfield:Height", "x:export_info", "type:300", "key:Esc", "x:export_info",
             f"x:export 1 \"{out}\" gpu=0", "waitjob"]
    s = c.session("click-custom-size", c.red, steps, seconds=30)
    sizes = [export_info(s, i)["size"] for i in range(len(s.replies("export_info")))]
    assert sizes == ["480x270", "320x180", "640x360", "400x240", "400x240"], sizes
    video = c.stream(out)
    assert (video["width"], video["height"]) == (400, 240), video
    c.note(sizes=sizes, exported="400x240")


@case()
def range_exports_in_every_kind_of_format(c):
    """The marked range as a copy, MP4, smaller MP4, GIF, pictures, sound and in parts: all of them hold that range only."""
    import subprocess
    sound = c.media / "keys.mp4"
    c.ff("-i", c.red, "-f", "lavfi", "-i", "sine=f=440:r=48000:d=8", "-c:v", "libx264", "-crf", "8", "-g", "30", "-keyint_min", "30", "-sc_threshold", "0", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", sound)
    f = c.out / "range-files"
    f.mkdir()
    ex = lambda fmt, name, more="": [f"x:export {fmt} \"{f / name}\" gpu=0 range=1 {more}".rstrip(), "waitjob"]
    s = c.session("ranges", sound, ["wait:1500", "x:mark_range 2 5", "x:export_range", "wait:200", "x:export_info", "snap:panel.png"] + ex(0, "copy.mp4") + ["x:export_info"] + ex(1, "mp4.mp4")
                  + ex(1, "parts.mp4", "split=every:1") + ex(11, "anim.gif", "fps=10") + ex(15, "shot.jpg", "fps=5") + ex(19, "sound.wav")
                  + ["x:mark_range 2.5 5", "x:export_range", "x:export_quick 0"] + ex(0, "early.mp4"))
    got = {n: c.marks(f / n) for n in ("copy.mp4", "mp4.mp4")}
    for n, m in got.items():
        extra = 3 if n == "copy.mp4" else 1   # copied packets end in decoding order: B-frames after the cut come along
        assert 0 <= len(m) - 90 <= extra and m[0].number == 60 and m[-1].number == 59 + len(m), (n, len(m), m[0], m[-1])
    parts = [c.marks(p) for p in sorted(f.glob("parts_*.mp4"))]
    assert [len(x) for x in parts] == [30, 30, 30] and [x[0].number for x in parts] == [60, 90, 120], [(len(x), x[0]) for x in parts]
    assert len(list(f.glob("shot_*.jpg"))) == 15, sorted(p.name for p in f.iterdir())
    assert abs(float(c.stream(f / "sound.wav", "audio")["duration"]) - 3) < 0.03
    assert abs(float(c.stream(f / "anim.gif")["duration"]) - 3) < 0.11
    info, early = export_info(s, 0), export_info(s, -1, "export_quick 0")
    assert info["range"] == 1 and abs(info["secs"] - 3) < 0.01 and info["name"] == "keys (range).mp4" and info["copied"] == 1, info
    assert abs(early["early"] - 0.5) < 0.02 and abs(early["secs"] - 3) < 0.04, early
    size = (f / "early.mp4").stat().st_size
    c.note(early=early, real_bytes=size)
    assert 0.5 < early["bytes"] / size < 2, (early["bytes"], size)
    assert [p.name for p in f.iterdir() if p.name.startswith(".")] == []


@case()
def original_quality_is_offered_only_when_it_is_true(c):
    """Cuts and joins copy; a title, a crop or another picture size encode, and the panel says so."""
    s = c.session("original", c.red, ["wait:1500", "x:export_info", "x:trim 0 1 3", "x:export_info", "x:precise 1", "x:export_info", "x:precise 0", "x:add_text title Hi", "x:text_done", "x:export_info",
                                      "undo", "undo", "x:export_info", "x:export_quick 2", "x:export_quick 1"])
    a = [export_info(s, i) for i in range(len(s.replies("export_info")))]
    assert (a[0]["format"], a[0]["lossless"], a[0]["original"]) == (0, 1, 1), a[0]
    assert a[2]["copied"] == 0 and a[2]["early"] == 0 and abs(a[2]["secs"] - 2) < 0.01, a[2]
    assert a[3]["original"] == 0 and a[3]["format"] == 1 and a[3]["quick"] == 1, a[3]
    assert a[4]["format"] == 0, a[4]
    assert export_info(s, -1, "export_quick 2")["quick"] == 2 and export_info(s, -1, "export_quick 1")["quick"] == 1


@case()
def exports_never_hit_a_source_or_a_busy_file(c):
    """An output that is a file of this edit, read-only, open elsewhere or on a full disk is refused before any encoding."""
    import os, shutil, stat, subprocess
    f = c.out / "refusals"
    f.mkdir()
    main, layer, other = f / "main.mp4", f / "layer.mp4", f / "link.mp4"
    shutil.copy2(c.red, main)
    shutil.copy2(c.green, layer)
    os.link(layer, other)
    locked, fixed, small = f / "locked.mp4", f / "fixed.mp4", f / "small.mp4"
    for p in (locked, fixed):
        p.write_bytes(b"the user's older export")
    os.chmod(fixed, stat.S_IREAD)
    before = {p.name: p.read_bytes() for p in f.iterdir()}
    proc = subprocess.Popen(["powershell", "-NoProfile", "-Command", f"$f = [IO.File]::Open('{locked}', 'Open', 'Read', 'Read'); 'locked'; [Console]::In.ReadLine() | Out-Null; $f.Dispose()"],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert proc.stdout.readline().strip() == "locked"
        s = c.session("refusals-run", main, ["wait:1500", "x:addtrack video", f"x:additem V2 1 {layer}"] + [x for p in (main, layer, other, locked, fixed) for x in (f"x:export 1 \"{p}\" gpu=0", "waitjob")]
                      + [f"x:export 14 \"{f / 'nowhere' / 'a.png'}\"", "waitjob"], expect_fail=True)
    finally:
        proc.communicate("\n", timeout=20)
    os.chmod(fixed, stat.S_IWRITE)
    assert {p.name: p.read_bytes() for p in f.iterdir()} == before, sorted(p.name for p in f.iterdir())
    notes = [l for l in s.log.splitlines() if "error: " in l]
    for words in ("main.mp4 is used in this edit", "layer.mp4 is used in this edit", "link.mp4 is used in this edit", "locked.mp4 is open in another program", "fixed.mp4 is read-only", "isn't there any more"):
        assert any(words in n for n in notes), (words, notes)
    s = c.session("refusals-full", main, ["wait:1500", f"x:export 1 \"{small}\" gpu=0", "waitjob", "answer:export anyway", f"x:export 1 \"{small}\" gpu=0", "waitjob"], env={"PLUTO_TEST_FREE": "20000"}, expect_fail=True)
    assert any("not enough space" in l for l in s.log.splitlines()) and len(c.marks(small)) == 240


@case()
def cancelled_picture_export_preserves_only_reported_frames(c):
    long = c.media / "longer.mp4"
    c.ff("-f", "lavfi", "-i", "testsrc2=s=1280x720:r=30:d=60", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", long)
    f = c.out / "100%dframes"
    f.mkdir()
    (f / "old_0001.png").write_bytes(b"older frame")
    cancelled = c.session("frames-cancel", long, ["wait:900", f"x:export 14 \"{f / 'new.png'}\"", "wait:1500", "cancel", "waitjob", "x:trim 0 1 1.2", f"x:export 14 \"{f / 'old.png'}\"", "waitjob"])
    # The editor keeps already published frames for Retry unfinished. Cancellation
    # during rendering must still publish nothing. Check the actual committed
    # prefix, decode every file and keep the unrelated destination untouched.
    from PIL import Image
    assert "cancel requested" in cancelled.log
    stopped = re.search(r"Stopped · (\d+) of (\d+) saved · (\d+) pending", cancelled.log)
    count = 0
    if stopped:
        count, total, pending = map(int, stopped.groups())
        assert count + pending == total == 1800 and pending > 0
    prefix = [f"new_{i:04d}.png" for i in range(1, count+1)]
    assert sorted(p.name for p in f.iterdir()) == prefix + ["old_0001.png"]
    assert (f / "old_0001.png").read_bytes() == b"older frame"
    hashes = {}
    for name in prefix:
        with Image.open(f/name) as image:
            image.load()
            assert image.size == (1280,720)
        hashes[name] = hashlib.sha256((f/name).read_bytes()).digest()
    c.note(complete_frames=count)
    c.session("frames-replace", long, ["wait:900", "x:trim 0 1 1.2", "answer:replace", f"x:export 14 \"{f / 'old.png'}\"", "waitjob"])
    assert sorted(p.name for p in f.iterdir()) == prefix + [f"old_{i:04d}.png" for i in range(1, 7)]
    assert (f / "old_0001.png").stat().st_size > 1000
    assert all(hashlib.sha256((f/name).read_bytes()).digest() == h for name,h in hashes.items())


@case()
def cancelled_export_leaves_nothing_and_retries(c):
    long = c.media / "long.mp4"
    c.ff("-f", "lavfi", "-i", "testsrc2=s=1920x1080:r=30:d=40", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", long)
    folder = c.out / "cancelled"
    folder.mkdir()
    out = folder / "film.mp4"
    c.session("cancel", long, ["wait:900", f"x:export 1 \"{out}\" gpu=0", "wait:700", "cancel", "waitjob", "x:trim 0 1 3", f"x:export 1 \"{folder / 'again.mp4'}\" gpu=0", "waitjob"])
    left = sorted(p.name for p in folder.rglob("*"))
    assert left == ["again.mp4"], left
    assert abs(float(c.stream(folder / "again.mp4")["duration"]) - 2) < 0.04


@case()
def clip_speed_and_reverse(c):
    out = c.out / "speed.mp4"
    c.session("speed", c.green, ["wait:900", "x:clip_speed 0 2", f"x:add_clip {c.green}", "wait:300", "x:clip_reverse 1 1", "wait:3000", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    got = c.marks(out)
    assert len(got) == 180, len(got)
    fast, back = [m.number for m in got[:60]], [m.number for m in got[60:]]
    assert all(abs(n - 2 * i) <= 1 for i, n in enumerate(fast)), fast[:8]
    assert all(abs(n - (119 - i)) <= 1 for i, n in enumerate(back)), back[:8]


@case()
def parts_of_a_reversed_clip_take_the_right_section(c):
    """SliceSequence ignores Clip::reverse: each part of a reversed clip is cut from the wrong end of it."""
    folder = c.out / "part-files"
    folder.mkdir()
    c.session("parts", c.red, ["wait:900", "x:trim 0 0 1", f"x:add_clip {c.green}", "wait:300", "x:clip_reverse 1 1", "wait:3000",
                               f"x:export 1 \"{folder / 'film.mp4'}\" gpu=0 split=every:1", "waitjob"])
    parts = sorted(folder.glob("*.mp4"))
    assert len(parts) == 5, [p.name for p in parts]
    shown = [[m.number for m in c.marks(p)][::29] for p in parts[1:]]
    want = [[119 - 30 * k, 90 - 30 * k] for k in range(4)]
    c.note(first_and_last_frames=shown)
    assert all(abs(a - b) <= 1 for s, w in zip(shown, want) for a, b in zip(s, w)), f"parts show {shown}, expected {want}"


# ==================================================================================== transitions, titles, sound
def joined(c, extra=()):
    """red [1,5] then blue [2,6]: the cut is at 4 s and both sides have spare frames for the transition."""
    return ["wait:900", "x:trim 0 1 5", f"x:add_clip {c.blue}", "wait:500", "x:trim 1 2 6", *extra]


@case()
def exported_transition_keeps_the_time(c):
    out = c.out / "dissolve.mp4"
    c.session("dissolve", c.red, joined(c, ["x:transition 1 dissolve 1"]) + ["x:expect:seqlen 8", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    v = c.stream(out)
    assert int(v["nb_read_packets"]) == 240, v["nb_read_packets"]
    at = lambda i: c.frame_pixels(out, i)[60, 320]
    half = [(a + b) // 2 for a, b in zip(RED, BLUE)]
    assert near(at(100), RED, 12) and near(at(140), BLUE, 12) and near(at(120), half, 14), [tuple(at(i)) for i in (100, 120, 140)]
    c.note(first_mixed=next(i for i in range(100, 121) if not near(at(i), RED, 4)), last_mixed=next(i for i in range(140, 119, -1) if not near(at(i), BLUE, 4)))


def picked(log):
    """What each x:info of the test said: (selected item, number of items); the session's own first one is left out."""
    return [(int(a), int(b)) for b, a in re.findall(r" items=(\d+) stem=\d markers=\d+ sel=(\d+)", log)][1:]


@case()
def typing_keeps_copy_and_cut_to_itself(c):
    """Ctrl+C / X / V belong to the text or number being typed, never to the clip selected behind it."""
    s = c.session("typing", c.red, ["wait:900"] + c.over(c.blue) + ["x:add_text title First", "x:info",
                  "x:text_edit 2", "ckey:c", "ckey:v", "x:text_get 2", "ckey:x", "x:text_get 2", "ckey:v", "x:text_get 2", "x:info", "x:text_done",
                  "x:selitem 1", "x:info", "focus:start", "ckey:c", "ckey:x", "type:3.5", "key:enter", "x:info"],
                  env={"PLUTO_TEST_CLIPBOARD": "1"})
    assert re.findall(r"text=(.*)", s.log) == ["FirstFirst", "", "FirstFirst"], re.findall(r"text=(.*)", s.log)
    assert picked(s.log) == [(2, 2), (2, 2), (1, 2), (1, 2)], picked(s.log)
    assert "[#1 V2 k0 3.50" in s.log, "the number typed after a cut did not arrive"


@case()
def clip_shortcuts_copy_paste_and_change_rows(c):
    """The clip shortcuts work on the selection, and changed keys are followed, also one with Alt (a system key)."""
    steps = ["wait:900"] + c.over(c.blue) + ["x:seek 3", "wait:300", "x:select_row -1", "x:select_row 1", "x:info"]
    go = ["cskey:up", "x:info", "cskey:down", "x:info", "cskey:up", "x:info"]
    paste = ["x:info", "x:seek 20", "wait:200", "ckey:v", "x:info", "ckey:x", "x:info"]
    s = c.session("rows", c.red, steps + go + ["ckey:c"] + paste, env={"PLUTO_TEST_CLIPBOARD": "1"})
    seen = picked(s.log)
    assert [a for a, _ in seen[1:4]] == [1, 0, 1], seen
    assert [n for _, n in seen[4:]] == [1, 2, 1], seen
    ini = Path(c.exe).with_name("pluto.ini")
    before = ini.read_bytes() if ini.exists() else None
    try:
        text = (before or b"[Pluto]\r\n").decode("utf-8-sig").rstrip() + "\r\nkey.edit.clip_copy=Ctrl+J\r\nkey.edit.row_up=Alt+J\r\n"
        ini.write_text(text, encoding="utf-8", newline="")
        s = c.session("rebound", c.red, steps + ["cskey:up", "x:info", "akey:j", "x:info", "ckey:c", "x:seek 20", "ckey:v", "x:info", "ckey:j", "ckey:v", "x:info"],
                      env={"PLUTO_TEST_CLIPBOARD": "1"})
    finally:
        ini.write_bytes(before) if before is not None else ini.unlink(missing_ok=True)
    seen = picked(s.log)
    assert [a for a, _ in seen[1:3]] == [0, 1] and [n for _, n in seen[3:]] == [1, 2], seen


@case()
def live_transition_matches_the_export(c):
    out = c.out / "live.mp4"
    frames = {"start": 106, "quarter": 112, "middle": 120, "late": 128, "end": 134}
    worst = {}
    for kind in ("dissolve", "black", "white", "slide", "wipe"):
        out = c.out / f"live-{kind}.mp4"
        # Under load an overlap may still be rendering while a dip is already
        # visible. Check the rendered join is in the player before scoring pixels.
        overlap = kind in ("dissolve", "slide", "wipe")
        steps = joined(c, [f"x:transition 1 {kind} 1", "x:seek 1",
                           "wait:8000" if overlap else "wait:4000", "snap:cal.png", "x:joins"])
        if overlap:
            steps.append("x:expect:joins 1")
        for k, n in frames.items():
            steps += [f"x:seek {n / FPS:.4f}", "wait:1200", f"snap:{k}.png"]
        s = c.session(f"live-{kind}", c.red, steps + [f"x:export 1 \"{out}\" gpu=0", "waitjob"])
        s.find_picture("cal.png")
        for k, n in frames.items():
            px = c.frame_pixels(out, n)
            for u in (0.08, 0.3, 0.45, 0.7, 0.92):      # not on the moving edge of slide and wipe
                shown, saved = s.rgb(f"{k}.png", u, 0.2), px[int(0.2 * H), int(u * W)]
                worst[kind] = max(worst.get(kind, 0), max(abs(int(a) - int(b)) for a, b in zip(shown, saved)))
    c.note(largest_difference=worst)
    bad = {k: v for k, v in worst.items() if v > 20}
    assert not bad, f"preview and export differ during {bad}"


@case()
def live_transition_under_edits(c):
    """Rows above a transition, an edit while it is ready, undo, playing through it, and closing while one is being made."""
    ready = lambda reply: re.findall(r"state=(\d)", reply)          # 1 being made, 2 ready
    # Give the wipe the same render budget as the export parity test above.
    # Still require ready before seeking and invalidation after the volume edit.
    steps = joined(c, ["x:transition 1 wipe 1", "wait:8000", "x:joins", "x:seek 1", "wait:500", "snap:cal.png", "x:seek 4", "wait:600", "snap:plain.png", "x:expect:joins 1",
                       "x:addtrack video", f"x:additem V2 3 {c.green}", "x:itemmode 1 0", "wait:800", "x:seek 4", "wait:800", "snap:layer.png", "x:expect:joins 1",
                       "undo", "undo", "undo", "x:add_text title Over_the_join", "x:text_done", "x:text_set 1 start 3", "x:text_set 1 dur 2", "x:text_set 1 pos 1", "x:selitem 0", "x:seek 4",
                       "wait:800", "snap:title.png", "x:expect:joins 1",
                       "x:clip_prop 0 vol -6", "x:joins", "undo", "x:joins", "x:expect:joins 1",
                       "x:seek 2", "wait:300", "x:play", "wait:3500", "x:pause", "x:info", "x:transition 1 slide 1.5", "wait:60"])
    s = c.session("join-edits", c.red, steps)
    j = s.replies("joins")
    assert ready(j[0]) == ["2"] and ready(j[1]) == ["1"] and ready(j[2]) == ["2"], j
    s.find_picture("cal.png")
    c.note(left=s.rgb("plain.png", 0.2, 0.2), right=s.rgb("plain.png", 0.8, 0.2))
    assert near(s.rgb("plain.png", 0.2, 0.2), BLUE, 14) != near(s.rgb("plain.png", 0.2, 0.2), RED, 14)
    assert near(s.rgb("layer.png", 0.2, 0.2), GREEN, 14) and near(s.rgb("layer.png", 0.8, 0.2), GREEN, 14), "the layer is not over the transition"
    # The new T1 row takes height from the picture, shrinking the synthetic
    # frame counter. Measure only the title band above that black/white code.
    def title_ink(file):
        pic = s.crop(file)
        return int((pic[:len(pic) // 3].min(2) > 200).sum())
    before, after = title_ink("plain.png"), title_ink("title.png")
    c.note(title_pixels=(before, after))
    assert after > before + 300, "the title is not over the transition"
    leftovers = list((c.temp / "Pluto" / "edit-av").glob("joint-*"))
    assert not leftovers, f"rendered transitions were left behind: {leftovers}"


def envelope(samples, rate=48000, step=0.02):
    n = int(rate * step)
    k = len(samples) // n
    return np.sqrt((samples[:k * n].reshape(k, n) ** 2).mean(1) * 2)


@case()
def clip_sound_is_the_same_in_the_preview(c):
    """Volume, mute, fades and dips of the main clips: the preview's mix filter against the sound of the export."""
    a, b = c.numbered("loud8", RED, 8, tone=500), c.numbered("loud6", BLUE, 6, tone=500)
    out = c.out / "gain.mp4"
    s = c.session("gain", a, ["wait:900", "x:trim 0 0 4", f"x:add_clip {b}", "wait:500", f"x:add_clip {a}", "wait:500", "x:trim 2 0 2", "x:clip_prop 0 vol -6", "x:clip_prop 0 fadein 1",
                              "x:clip_prop 1 fadeout 1.5", "x:clip_prop 2 mute 1", "x:transition 1 black 1", "wait:600", "x:join_filter", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    f = s.replies("join_filter")[0].removeprefix("filter ")
    assert f.startswith("volume="), f
    c.ff("-f", "lavfi", "-i", "sine=frequency=500:sample_rate=48000:duration=12", "-af", f, "-c:a", "pcm_f32le", c.out / "preview.wav")
    c.ff("-f", "lavfi", "-i", "sine=frequency=500:sample_rate=48000:duration=1", "-c:a", "pcm_f32le", c.out / "full.wav")
    full = np.median(envelope(c.sound(c.out / "full.wav")))
    shown, saved = envelope(c.sound(c.out / "preview.wav")) / full, envelope(c.sound(out)) / full
    n = min(len(shown), len(saved))
    worst = float(np.abs(shown[:n] - saved[:n]).max())
    c.note(largest_difference=round(worst, 3), filter=f[:160])
    assert worst < 0.06, f"at {int(np.abs(shown[:n] - saved[:n]).argmax()) * 0.02:.2f} s"


@case()
def title_looks_the_same_in_the_export(c):
    out = c.out / "title.mp4"
    s = c.session("title", c.red, ["wait:900", "x:add_text title Hello_Pluto", "x:text_done", "x:text_set 1 start 1", "x:text_set 1 dur 3", "x:text_set 1 size 0.14", "x:text_set 1 pos 1",
                  "x:seek 6", "wait:400", "snap:cal.png", "x:seek 2", "wait:500", "x:selitem 0", "snap:t.png", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    s.find_picture("cal.png")
    from PIL import Image
    shown = np.asarray(Image.fromarray(s.crop("t.png")).resize((W, H), Image.LANCZOS)).astype(int)
    saved = c.frame_pixels(out, 60).astype(int)
    a, b = (shown[:140].min(2) > 170), (saved[:140].min(2) > 170)
    overlap = (a & b).sum() / max(1, (a | b).sum())
    c.note(overlap=round(float(overlap), 3))
    assert b.sum() > 800 and overlap > 0.75, overlap
    assert c.marks(out)[29] == Mark("red", 29) and (c.frame_pixels(out, 29)[:140].min(2) > 170).sum() == 0 and (c.frame_pixels(out, 120)[:140].min(2) > 170).sum() == 0


@case()
def see_through_text_is_the_same_in_the_export(c):
    """Opacity of the text and of its row, a fade, an outline and a shadow: preview against export, whole picture."""
    out = c.out / "seethrough.mp4"
    s = c.session("seethrough", c.red, ["wait:900", "x:add_text title HIM", "x:text_done", "x:text_set 1 start 1", "x:text_set 1 dur 4", "x:text_set 1 size 0.25", "x:text_set 1 pos 1",
                  "x:text_set 1 outline 0.1", "x:text_set 1 shadow 0.8", "x:text_set 1 opacity 0.5", "x:text_set 1 fadein 2", "x:seek 6", "wait:400", "snap:cal.png", "x:selitem 0",
                  "x:seek 2", "wait:500", "snap:fading.png", "x:seek 4", "wait:500", "snap:half.png", "x:tracklevel T1 0.4", "wait:200", "snap:row.png", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    s.find_picture("cal.png")
    from PIL import Image
    shown = lambda n: np.asarray(Image.fromarray(s.crop(n)).resize((W, H), Image.LANCZOS)).astype(int)[:120]
    peak = lambda a: int(np.percentile(a.max(2), 99))
    levels = {n: peak(shown(n + ".png")) for n in ("fading", "half", "row")}
    a, b = shown("row.png"), c.frame_pixels(out, 120).astype(int)[:120]
    c.note(levels=levels, saved=peak(b), mean_difference=round(float(np.abs(a - b).mean()), 2))
    assert levels["half"] > levels["fading"] and levels["half"] > levels["row"], levels
    assert np.abs(a - b).mean() < 2.5 and abs(peak(a) - peak(b)) < 10, "the text differs"
    assert a.min() < 120 and (a[:, :, 0].astype(int) < 150).sum() > 200, "no shadow or outline"


@case()
def subtitles_round_trip(c):
    srt = c.media / "lines.srt"
    text = "1\n00:00:01,000 --> 00:00:02,500\nFirst line\n\n2\n00:00:03,200 --> 00:00:05,040\nSecond line\nwith two rows\n\n3\n00:00:06,000 --> 00:00:07,900\nDrei äöü 中文\n"
    srt.write_text(text, encoding="utf-8")
    out = c.out / "lines.srt"
    c.session("subs", c.red, ["wait:900", f"x:import_subs {srt}", "wait:700", "x:expect:texts 3", f"x:export_srt {out}", "wait:500"])
    got = out.read_text(encoding="utf-8-sig").replace("\r\n", "\n")
    assert got.strip() == text.strip(), got


@case()
def subtitle_files_of_every_kind(c):
    """UTF-16 and the system code page are read; '<' in a line is kept; .vtt comes back the same; a row can be shifted."""
    srt = "1\r\n00:00:01,000 --> 00:00:02,000\r\n<i>Caf\u00e9</i> I <3 you & a < b\r\n\r\n2\r\n00:00:03,000 --> 00:00:04,000\r\nSecond\r\n"
    want = ["Caf\u00e9 I <3 you & a < b", "Second"]
    import html
    for enc in ("utf-8", "utf-16", "mbcs"):
        src, out = c.media / f"kind-{enc}.srt", c.out / f"kind-{enc}.vtt"
        src.write_bytes(srt.encode(enc))
        c.session(f"kind-{enc}", c.red, ["wait:900", f"x:import_subs {src}", "wait:700", "x:expect:texts 2", "x:text_shift 1 0.5", f"x:export_srt {out}", "wait:500",
                                         "x:text_shift 1 -9", f"x:export_srt {out.with_suffix('.srt')}", "wait:500", f"x:import_subs {out}", "wait:700", "x:expect:texts 4"])
        rows = out.read_text(encoding="utf-8").splitlines()
        assert rows[0] == "WEBVTT" and "00:00:01.500 --> 00:00:02.500" in rows and "00:00:03.500 --> 00:00:04.500" in rows, rows
        assert [html.unescape(r) for r in rows if r in (html.escape(w, quote=False) for w in want)] == want, rows
        assert "00:00:00,000 --> 00:00:01,000" in out.with_suffix(".srt").read_text(encoding="utf-8"), enc


@case()
def sound_stays_in_place(c):
    """A tone on an audio row starts and stops exactly where the row says, under a clip with another sample rate."""
    base = c.numbered("tone8", RED, 8, tone=200, rate=44100)
    tone = c.media / "beep.wav"
    c.ff("-f", "lavfi", "-i", "sine=frequency=2000:sample_rate=32000:duration=2", "-c:a", "pcm_s16le", tone)
    out = c.out / "sound.mov"
    c.session("sound", base, ["wait:900", "x:addtrack audio", f"x:additem A2 3 {tone}", "x:itemprop 1 vol 6", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    y = c.sound(out)
    step = 480
    blocks = y[:len(y) // step * step].reshape(-1, step)
    k = np.arange(step) / 48000
    level = np.hypot(blocks @ np.cos(2 * np.pi * 2000 * k), blocks @ np.sin(2 * np.pi * 2000 * k)) / step
    on = np.where(level > level.max() * 0.5)[0]
    c.note(first=on[0] / 100, last=(on[-1] + 1) / 100, length=len(y) / 48000)
    assert abs(on[0] / 100 - 3) <= 0.034 and abs((on[-1] + 1) / 100 - 5) <= 0.034, (on[0], on[-1])
    assert abs(len(y) / 48000 - 8) < 0.06


# ==================================================================================== file types
def open_seek_export(c, name, path, frames, seconds, at=1.0):
    out = c.out / f"{name}.mp4"
    s = c.session(name, path, ["wait:1500", f"x:seek {at}", "wait:900", "snap:a.png", "x:expect:ready", "x:info", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    v = c.stream(out)
    assert abs(int(v["nb_read_packets"]) - frames) <= 1, f"{name}: {v['nb_read_packets']} frames, expected {frames}"
    assert abs(float(v["duration"]) - seconds) < 0.06, (name, v["duration"])
    return s, out


@case()
def formats(c):
    """Long GOP, HEVC, ProRes 4K, fractional rate: open, show the right frame, export every frame."""
    gop = c.numbered("gop", RED, 5, codec=["-c:v", "libx264", "-g", "250", "-sc_threshold", "0", "-bf", "3", "-pix_fmt", "yuv420p", "-crf", "14"])
    s, out = open_seek_export(c, "f-gop", gop, 150, 5, 3.1)
    assert s.frame("a.png").number == 93 and [m.number for m in c.marks(out)] == list(range(150))
    hevc = c.numbered("hevc", RED, 4, codec=["-c:v", "libx265", "-preset", "ultrafast", "-x265-params", "log-level=error", "-tag:v", "hvc1", "-pix_fmt", "yuv420p", "-crf", "14"])
    s, out = open_seek_export(c, "f-hevc", hevc, 120, 4, 2.5)
    assert s.frame("a.png").number == 75 and [m.number for m in c.marks(out)] == list(range(120))
    film = c.numbered("film", RED, 4, fps=(24000, 1001), codec=["-c:v", "libx264", "-g", "48", "-pix_fmt", "yuv420p", "-crf", "14"])
    s, out = open_seek_export(c, "f-film", film, 96, 96 * 1001 / 24000, 2.0)
    assert [m.number for m in c.marks(out)] == list(range(96)) and c.stream(out)["r_frame_rate"] == "24000/1001", c.stream(out)["r_frame_rate"]
    prores = c.numbered("prores4k", RED, 1.5, ext="mov", codec=["-vf", "scale=3840:2160:flags=neighbor", "-c:v", "prores_ks", "-profile:v", "3", "-pix_fmt", "yuv422p10le"])
    s, out = open_seek_export(c, "f-prores", prores, 45, 1.5, 0.5)
    assert s.frame("a.png").number == 15, s.frame("a.png")


@case()
def phone_clip(c):
    """Portrait by a rotation tag, variable frame rate, 44.1 kHz sound: upright, in time, nothing dropped at the end."""
    raw = c.numbered("phone-src", RED, 4, tone=300, rate=44100)
    vfr = c.media / "phone-vfr.mp4"
    c.ff("-i", raw, "-vf", "select='not(eq(mod(n\\,7)\\,3))'", "-fps_mode", "vfr", "-c:v", "libx264", "-crf", "14", "-c:a", "copy", vfr)
    phone = c.media / "phone.mp4"
    c.ff("-display_rotation", "90", "-i", vfr, "-c", "copy", phone)
    out = c.out / "phone-out.mp4"
    s = c.session("phone", phone, ["wait:1200", "x:info", "x:trim 0 1 3", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    v, a = c.stream(out), c.stream(out, "audio")
    c.note(size=f"{v['width']}x{v['height']}", video=float(v["duration"]), audio=float(a["duration"]), info=s.replies("info")[0][:80])
    assert (v["width"], v["height"]) == (H, W), (v["width"], v["height"])
    assert abs(float(v["duration"]) - 2) < 0.08 and abs(float(a["duration"]) - 2) < 0.08, (v["duration"], a["duration"])


@case()
def alpha_layer(c):
    """A see-through ProRes 4444 clip as a layer: the main clip shows through in the preview and in the export."""
    ghost = c.numbered("ghost", BLUE, 4, ext="mov", alpha=0, codec=["-c:v", "prores_ks", "-profile:v", "4444", "-pix_fmt", "yuva444p10le"])
    out = c.out / "alpha.mp4"
    s = c.session("alpha", c.red, ["wait:900"] + c.over(ghost) + ["x:seek 1", "wait:300", "snap:cal.png", "x:seek 4", "wait:1000", "snap:a.png", f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    s.find_picture("cal.png")
    px = c.frame_pixels(out, 120)
    assert near(px[60, 320], RED, 12), tuple(px[60, 320])
    assert near(s.rgb("a.png", 0.5, 0.17), RED, 12), s.rgb("a.png", 0.5, 0.17)


@case()
def damaged_files(c):
    """A cut-off and a nonsense file end in a message, not in a hang or a crash, also as a layer."""
    whole = c.numbered("cutoff-src", RED, 4, extra=["-movflags", "+faststart"]).read_bytes()
    cut = c.media / "cutoff.mp4"
    cut.write_bytes(whole[:len(whole) * 6 // 10])
    junk = c.media / "junk.mp4"
    junk.write_bytes(random.Random(5).randbytes(200_000))
    s = c.session("cutoff", cut, ["wait:1500", "x:seek 1", "wait:500", "snap:a.png", "x:seek 3.8", "wait:800", "x:info"], expect_fail=True)
    assert "done:" in s.log, "the editor hung on a cut-off file"
    s = c.session("junk", c.red, ["wait:900", "x:addtrack video", f"x:additem V2 1 {junk}", "x:info"], expect_fail=True)
    assert "done:" in s.log and not s.items(), s.items()
    s = c.session("junk-main", junk, ["wait:1500", "snap:a.png"], expect_fail=True, seconds=40)
    c.note(junk_seconds=round(s.seconds, 1))
    assert s.seconds < 35


@case()
def saved_picture_matches_the_preview(c):
    """Looks, zoom, rotation and fit on a landscape and a portrait clip: the picture on screen against "Save frame as PNG"."""
    from PIL import Image

    def still(name, w, h):
        p = c.media / f"{name}.mp4"
        c.ff("-f", "lavfi", "-i", f"testsrc2=size={w}x{h}:rate=30:duration=0.04", "-vf", "gblur=sigma=1.2,loop=loop=119:size=1,setpts=N/30/TB", "-frames:v", "120",
             "-c:v", "libx264", "-crf", "10", "-pix_fmt", "yuv420p", "-colorspace", "smpte170m", p)
        return p
    steps = ["wait:900", f"x:add_clip {still('land', 640, 360)}", f"x:add_clip {still('port', 270, 480)}", "wait:700", "x:seek 2", "wait:400", "snap:cal.png"]
    jobs = []

    def shot(tag, t):
        jobs.append(tag)
        steps.extend([f"x:seek {t}", "wait:500", f"snap:p_{tag}.png", f"x:extract_frame {c.out / f'e_{tag}.png'}", "waitjob"])
    shot("plain", 9)
    for look in ("vivid", "vintage", "sharpen", "blur"):
        steps.append(f"x:clip_look 1 filter {look}")
        shot(look, 9)
    steps += ["x:clip_look 1 filter none", "x:clip_kb 1 0.4 0.4 1 0.6 0.6 1.6"]
    shot("zoom", 10)
    shot("portrait", 13)
    steps.append("x:clip_prop 2 rot 90")
    shot("turned", 13)
    steps += ["x:clip_prop 2 rot 0", "x:clip_fit 2 1"]
    shot("filled", 13)
    s = c.session("saved", c.red, steps, seconds=120)
    s.find_picture("cal.png")
    worst = {}
    for j in jobs:
        a = np.asarray(Image.fromarray(s.crop(f"p_{j}.png")).resize((W, H), Image.LANCZOS)).astype(int)
        b = np.asarray(Image.open(c.out / f"e_{j}.png").convert("RGB").resize((W, H))).astype(int)
        worst[j] = round(float(np.abs(a - b).mean()), 2)
    c.note(mean_difference=worst)
    bad = {k: v for k, v in worst.items() if v > 3.5}
    assert not bad, f"preview and saved picture differ: {bad}"


@case()
def parts_go_on_where_the_whole_is(c):
    """Zooms, fades, transitions, titles and layers that cross the edge of a range, a split part or a single picture look
    and sound exactly as they do at that moment of the whole film."""
    import subprocess
    from PIL import Image
    f = c.out / "part-of-files"
    f.mkdir()
    a, b = c.numbered("tone8", RED, 8, tone=500), c.numbered("tone6", BLUE, 6, tone=700)
    music = c.media / "music.wav"
    c.ff("-f", "lavfi", "-i", "sine=f=900:r=48000:d=8", music)
    ex = lambda name, more="": [f"x:export 1 \"{f / name}\" gpu=0 q=95 {more}".rstrip(), "waitjob"]
    shots = [3.9, 4.2, 1.5, 6.5, 9.5, 11.8]
    ranges = [(1.5, 3), (4, 6), (3.8, 4.1), (6.2, 8.2), (9, 11.5)]
    steps = ["wait:900", "x:trim 0 1 5", f"x:add_clip {b}", "wait:400", "x:trim 1 1 5", f"x:add_clip {a}", "wait:400", "x:trim 2 2 6", "x:transition 1 dissolve 1", "x:transition 2 black 1",
             "x:clip_kb 0 0.4 0.4 1 0.6 0.6 1.6", "x:clip_prop 0 fadein 3", "x:clip_prop 2 fadeout 3", "x:clip_kb 2 0.5 0.5 1.5 0.5 0.5 1",
             "x:add_text title Title", "x:text_done", "x:text_set 1 start 5", "x:text_set 1 dur 4", "x:text_set 1 fadein 2", "x:text_set 1 fadeout 2",
             "x:addtrack audio", f"x:additem A2 2 {music}", "x:itemprop 2 fadein 3", "x:itemprop 2 fadeout 3", "wait:400"] + ex("whole.mp4")
    for i, t in enumerate(shots):
        steps += [f"x:seek {t}", "wait:200", f"x:extract_frame {f / f'shot{i}.png'}", "waitjob"]
    for i, (p, q) in enumerate(ranges):
        steps += [f"x:mark_range {p} {q}"] + ex(f"range{i}.mp4", "range=1")
    s = c.session("part-of", a, steps + ex("split.mp4", "split=every:2.5"), seconds=200)

    def frames(p):
        n = int(c.stream(p)["nb_read_packets"])
        raw = subprocess.run([str(c.ffmpeg), "-v", "error", "-i", str(p), "-f", "rawvideo", "-pix_fmt", "rgb24", "-"], capture_output=True, timeout=60).stdout
        got = np.frombuffer(raw, np.uint8).reshape(-1, H, W, 3)
        assert len(got) == n, (p.name, len(got), n)
        return got
    whole, sound = frames(f / "whole.mp4"), c.sound(f / "whole.mp4")
    assert len(whole) == 360, len(whole)
    diff = lambda x, y: float(np.abs(x.astype(int) - y.astype(int)).mean())
    worst = {f"picture at {t}": diff(np.asarray(Image.open(f / f"shot{i}.png").convert("RGB")), whole[round(t * FPS)]) for i, t in enumerate(shots)}
    loud = {}

    def part(name, p, start, seconds):
        got = frames(p)
        assert abs(len(got) - seconds * FPS) <= 1, (name, len(got), seconds)
        k = round(start * FPS)
        worst[name] = max(diff(x, whole[k + i]) for i, x in enumerate(got))
        have = envelope(c.sound(p))
        want = envelope(sound[round(start * 48000):])
        n = min(len(have), len(want))
        loud[name] = float(np.abs(have[2:n - 2] - want[2:n - 2]).max())
    for i, (p, q) in enumerate(ranges):
        part(f"range {p}-{q}", f / f"range{i}.mp4", p, q - p)
    pieces = sorted(f.glob("split_*.mp4"))
    assert len(pieces) == 5, [p.name for p in pieces]
    for i, p in enumerate(pieces):
        part(f"part {i + 1}", p, i * 2.5, min(2.5, 12 - i * 2.5))
    c.note(picture={k: round(v, 2) for k, v in worst.items()}, sound={k: round(v, 3) for k, v in loud.items()})
    bad = {k: round(v, 2) for k, v in worst.items() if v > 3} | {k + " (sound)": round(v, 3) for k, v in loud.items() if v > 0.06}
    assert not bad, f"not as in the whole film: {bad}"


@case()
def trimmed_project_keeps_its_picture(c):
    """Trim project to a length inside a zoom, just past a transition: the rest looks the same, Undo brings all of it back."""
    f = c.out / "trim-files"
    f.mkdir()
    ex = lambda name: [f"x:export 1 \"{f / name}\" gpu=0 q=95", "waitjob"]
    s = c.session("trimmed", c.red, joined(c, ["x:transition 1 dissolve 1", "x:clip_kb 1 0.4 0.4 1 0.6 0.6 1.6", "x:clip_prop 1 fadeout 1", "wait:300"]) + ex("whole.mp4")
                  + ["x:shorten 6 2", "wait:300", "x:ends"] + ex("short.mp4") + ["x:shorten 4.1 2", "wait:300", f"x:add_clip {c.green}", "wait:500", "x:ends"] + ex("longer.mp4")
                  + ["ckey:z", "ckey:z", "ckey:z", "wait:300", "x:ends", "x:expect:seqlen 8"], seconds=120)
    n = lambda name: int(c.stream(f / name)["nb_read_packets"])
    assert [n(x) for x in ("whole.mp4", "short.mp4", "longer.mp4")] == [240, 180, 243], [n(x) for x in ("whole.mp4", "short.mp4", "longer.mp4")]
    diff = lambda name, i: float(np.abs(c.frame_pixels(f / name, i).astype(int) - c.frame_pixels(f / "whole.mp4", i).astype(int)).mean())
    worst = {i: round(diff("short.mp4", i), 2) for i in (60, 110, 120, 150, 178)}
    c.note(difference=worst, green=[int(x) for x in c.frame_pixels(f / "longer.mp4", 200)[60, 320]])
    assert max(worst.values()) < 3, worst
    assert near(c.frame_pixels(f / "longer.mp4", 200)[60, 320], GREEN, 12), "the clip added after the trim is not shown"


@case()
def drop_inside_a_shot(c):
    """Insert by splitting, at the nearest cut, or replace the shot. One Undo each, and the playhead comes back."""
    clips = lambda s: [m for m in re.findall(r"main ([\d.]+) content", s.log)]
    steps = ["wait:1500"]
    for choice in (1, 2, 3):
        steps += ["x:seek 3", "wait:300", f"x:drop_choice {choice}", f"x:drop 0.50 0.60 {c.green}", "wait:1500", "x:ends", "x:info", "ckey:z", "wait:500", "x:ends", "x:layers"]
    s = c.session("inside", c.red, steps)
    c.note(main=clips(s))
    assert [float(x) for x in clips(s)] == [12, 8, 12, 8, 4, 8], clips(s)
    back = [float(x) for x in re.findall(r"timeline ([\d.]+)", s.log)]
    assert all(abs(x - 3) < 0.05 for x in back), back


@case()
def sound_of_a_layer_becomes_its_own(c):
    """Add sound from video: it starts with its picture, both move together, and the export has it there."""
    loud, out = c.numbered("loud4", GREEN, 4, tone=500), c.out / "layersound.mp4"
    s = c.session("layersound", c.red, ["wait:900"] + c.over(loud) + ["x:selitem 1", "x:layer_audio", "x:info", "x:layer_audio", "x:info", "ckey:z", "x:info", "ckey:y", "x:info",
                  f"x:export 1 \"{out}\" gpu=0", "waitjob"])
    assert [n for _, n in picked(s.log)] == [2, 2, 1, 2], picked(s.log)
    env = envelope(c.sound(out))
    on = np.flatnonzero(env > env.max() * 0.3) * 0.02
    c.note(first=round(float(on[0]), 2), last=round(float(on[-1]), 2))
    assert abs(on[0] - 2) < 0.06 and abs(on[-1] - 6) < 0.06, (on[0], on[-1])


@case()
def long_empty_time_plays_and_exports(c):
    """More empty time than one piece of the preview's clock file (60 s): it plays across the seam and is exported whole."""
    out = c.out / "longgap.mp4"
    s = c.session("longgap", c.red, ["wait:900", "x:add_text title Late", "x:text_done", "x:text_set 1 start 75", "x:text_set 1 dur 5", "wait:2500", "x:seek 2", "wait:400", "snap:cal.png",
                  "x:seek 67", "wait:500", "x:info", "x:play", "wait:2500", "x:info", "x:pause", "x:seek 77", "wait:600", "snap:title.png", "x:seek 30", "wait:500", "snap:empty.png",
                  f"x:export 1 \"{out}\" gpu=0", "waitjob"], seconds=120)
    s.find_picture("cal.png")
    at = [float(t) for t in re.findall(r" t=([\d.]+)", s.log)][-2:]
    assert abs(at[0] - 67) < 0.05 and at[1] - at[0] > 1.2, f"playing from 67 s went to {at}"
    assert s.crop("empty.png").max() < 30, "empty time is not black"
    assert (s.crop("title.png").max(2) > 200).sum() > 400, "no title after the empty time"
    v = c.stream(out)
    c.note(moved=round(at[1] - at[0], 2), frames=int(v["nb_read_packets"]))
    assert int(v["nb_read_packets"]) == 80 * FPS, v["nb_read_packets"]


@case()
def transition_next_to_a_gap(c):
    """red [1,5], blue [2,6], green: a dissolve at 4 s stays right when the clip after it becomes empty time."""
    out = c.out / "joingap.mp4"
    s = c.session("joingap", c.red, joined(c, [f"x:add_clip {c.green}", f"x:add_clip {c.red}", "wait:600", "x:transition 1 dissolve 1", "x:select_clip 2", "x:leave_gap", "wait:2500", "x:info",
                  "x:seek 1", "wait:500", "snap:cal.png", "x:seek 4", "wait:900", "snap:mid.png", "x:seek 10", "wait:500", "snap:gap.png", "x:seek 13", "wait:700", "snap:after.png",
                  f"x:export 1 \"{out}\" gpu=0", "waitjob"]))
    s.find_picture("cal.png")
    v = c.stream(out)
    assert int(v["nb_read_packets"]) == 20 * FPS, v["nb_read_packets"]
    half = [(a + b) // 2 for a, b in zip(RED, BLUE)]
    assert near(c.frame_pixels(out, 120)[60, 320], half, 14) and near(s.rgb("mid.png", 0.5, 0.17), half, 16), (tuple(c.frame_pixels(out, 120)[60, 320]), s.rgb("mid.png", 0.5, 0.17))
    assert c.frame_pixels(out, 300).max() < 30 and s.crop("gap.png").max() < 30, "the empty time is not black"
    assert s.frame("after.png") == Mark("red", 30), s.frame("after.png")


@case()
def close_while_files_are_added(c):
    """Closing at once after adding files, while they are read and their filmstrips made, is quick and clean."""
    for i, pause in enumerate((0, 60, 250)):
        steps = ["wait:500", "x:addtrack video", "x:addtrack audio"] + [f"x:drop 0.5 {v} {f}" for v, f in ((0.25, c.blue), (0.9, c.green), (0.9, c.red))] + ([f"wait:{pause}"] if pause else []) + ["answer:dontsave", "close"]
        s = c.session(f"closing{i}", c.red, steps, expect_fail=True, seconds=40)
        assert "done:" in s.log and "window closed" in s.log, f"no clean close after {pause} ms: {s.log[-400:]}"
    c.note(seconds=round(s.seconds, 1))


# ==================================================================================== cost: measured, with wide limits
@case()
def many_layers_memory_and_close(c):
    """30 layers visited three times: memory settles and the window closes quickly."""
    small = c.numbered("blue1", BLUE, 1)
    steps = ["wait:900", "x:addtrack video", f"x:add_clip {c.red}", f"x:add_clip {c.red}", f"x:add_clip {c.red}", "wait:800"]
    steps += [f"x:additem V2 {i} {small}" for i in range(30)] + [f"x:trimitem {i + 1} {i} 1 0" for i in range(30)]
    for lap in range(3):
        for i in range(30):
            steps += [f"x:seek {i + 0.5}", "wait:120"]
        steps += [f"snap:lap{lap}.png"]
    s = c.session("many", c.red, steps, seconds=100)
    import re
    closed = float(re.search(r"window closed, private ([\d.]+) MB", s.log).group(1))
    stamps = [float(x) for x in re.findall(r"^\[\s*([\d.]+)\]", s.log, re.M)]
    close_ms = stamps[-2] - stamps[-3]
    c.note(private_mb_after_close=closed, close_ms=round(close_ms), seconds=round(s.seconds, 1))
    assert close_ms < 3000, close_ms


# ==================================================== pre-release stability checks
@case()
def close_during_job_rechecks_unsaved_edit(c):
    """Ask on completion even if the cancellable worker finished before its message arrived."""
    s = c.session("busy-close", c.red, ["wait:1200", "waitjob", "x:marker 1", "expect:dirty=1", "answer:cancel",
                  "closejob", "waitjob", "expect:dirty=1", "x:expect:markers 1", "x:info"], seconds=30)
    assert 'dialog: "Save your project?"' in s.log and '-> Cancel' in s.log
    assert "markers=1" in s.replies("info")[-1]


@case()
def close_save_preserves_later_edit(c):
    """Insert an edit before the close-triggered draft save can deliver its completion."""
    path = c.out / "quiet.plutoedit"
    s = c.session("quiet-close", c.red, ["wait:1200", "waitjob", "x:marker 1", f"x:save_draft {path}", "waitjob",
                  "expect:dirty=0", "x:marker 2", "answer:save draft", "closeedit:marker 3", "waitjob",
                  "expect:dirty=1", "x:info"], seconds=30)
    assert "markers=3" in s.replies("info")[-1]
    assert len(re.findall(rb"(?m)^marker\t", path.read_bytes())) == 2


@case()
def cancelling_a_live_move_keeps_history(c):
    """Escape and Undo during a move roll back the item. Only the next Undo removes the marker."""
    steps = ["wait:1200", "x:window_px 1366 768"] + c.over(c.green, 1) + [
        "x:marker 6", "wait:300", "x:info", "x:begin_move 1", "x:info", "key:Esc", "x:info",
        "x:begin_move 1", "x:info", "undo", "x:info", "undo", "x:info"]
    s = c.session("cancel-live", c.red, steps, seconds=30)
    positions = [s.items(i)[0][3] for i in range(-6, 0)]
    assert positions == [1, 2, 1, 2, 1, 1], positions
    assert "markers=1" in s.replies("info")[-2] and "markers=0" in s.replies("info")[-1]


@case()
def stop_and_close_finalize_two_takes(c):
    """No real microphone. The second take must be added before the save prompt."""
    import wave
    s = c.session("two-takes", c.red, ["wait:1200", "waitjob", "x:vo_countin 0", "x:vo_start", "wait:550",
                  "x:vo_stop", "waitjob", "x:seek 3", "wait:200", "x:vo_start", "wait:550", "answer:cancel",
                  "close", "waitjob", "expect:dirty=1", "x:info"], seconds=30, env={"PLUTO_VO_INJECT": "tone:440"})
    files = list((s.folder / "recovery" / "voice").glob("*.wav"))
    assert len(files) == len(s.items()) == 2, (files, s.items())
    assert 'dialog: "Save your project?"' in s.log and '-> Cancel' in s.log
    for path in files:
        with wave.open(str(path), "rb") as take:
            assert take.getnframes() > 0 and take.getnchannels() == 2
            assert len(take.readframes(take.getnframes())) == take.getnframes() * 4


@case()
def damaged_draft_cannot_alias_media_or_ids(c):
    """Reject overflowing indices before narrowing. Restore unique IDs even for old counters."""
    folder, red, blue, green, steps = draft_folder(c, "draft-indices")
    good, bad, ids, renewed = (folder / (name + ".plutoedit") for name in ("good", "bad", "ids", "renewed"))
    c.session("indices-save", red, steps + [f"x:save_draft {good}", "waitjob"], seconds=30)
    raw = good.read_bytes()
    assert b"\tsrc=1\t" in raw
    bad.write_bytes(raw.replace(b"\tsrc=1\t", b"\tsrc=4294967297\t"))
    data = re.sub(rb"\t(id|nextClip|nextItem)=\d+", rb"\t\g<1>=1", raw)
    ids.write_bytes(data)
    s = c.session("indices-open", red, ["wait:1200", "x:marker 1", f"x:open_draft {bad}", "waitjob", "x:draft",
                  f"x:open_draft {ids}", "waitjob", "x:draft", f"x:save_draft {renewed}", "waitjob"], seconds=30)
    assert draft_state(s, 0)["clips"] == "1" and draft_state(s, 0)["dirty"] == "1"
    assert draft_state(s, 1)["clips"] == "2" and draft_state(s, 1)["items"] == "2"
    saved = renewed.read_bytes()
    for kind, counter in ((b"clip", b"nextClip"), (b"item", b"nextItem")):
        seen = [int(x) for x in re.findall(rb"(?m)^" + kind + rb"\t[^\r\n]*?\bid=(\d+)", saved)]
        assert len(set(seen)) == len(seen) == 2 and min(seen) > 0, seen
        assert int(re.search(counter + rb"=(\d+)", saved)[1]) > max(seen)


@case()
def draft_omits_undo_only_media(c):
    """Undo an import and then add a different file. Its source index must be remapped on disk."""
    draft = c.out / "pruned.plutoedit"
    c.session("prune-save", c.red, ["wait:1200", f"x:add_clip {c.blue}", "wait:700", "x:expect:clips 2", "undo",
                  f"x:add_clip {c.green}", "wait:700", "x:expect:clips 2", f"x:save_draft {draft}", "waitjob"], seconds=30)
    raw = draft.read_bytes()
    assert c.blue.name.encode() not in raw and c.green.name.encode() in raw
    assert len(re.findall(rb"(?m)^src\t", raw)) == 2 and b"\tsrc=1\t" in raw
    s = c.session("prune-open", c.red, ["wait:1200", f"x:open_draft {draft}", "waitjob", "x:draft"], seconds=30)
    assert draft_state(s)["clips"] == "2" and draft_state(s)["missing"] == "0"


@case()
def frame_includes_overlay_and_respects_files(c):
    """Extract a frame with a visible V2 and verify unrelated adjacent files and input media."""
    out = c.out / "layer.png"
    neighbour = Path(str(out) + ".pluto-tmp.png")
    neighbour.write_bytes(b"unrelated file")
    import shutil
    layer = c.out / "layer-input.mp4"
    shutil.copy2(c.green, layer)
    before = hashlib.sha256(layer.read_bytes()).digest()
    c.session("layer-frame", c.red, ["wait:1200"] + c.over(layer, 2) + [
              "x:seek 3", "wait:500", f"x:extract_frame {out}", "waitjob", f"x:extract_frame {layer}", "waitjob"], seconds=30)
    assert neighbour.read_bytes() == b"unrelated file"
    assert hashlib.sha256(layer.read_bytes()).digest() == before
    assert c.marks(out) == [Mark("green", FPS)], c.marks(out)


@case()
def stacked_look_survives_draft(c):
    """Compare a stacked look to the editor, its preset alone and its reopened draft."""
    from PIL import Image
    draft = c.out / "colours.plutoedit"
    base, after, restored = (c.out / f"{n}.png" for n in ("base", "stack", "restored"))
    settings = ["tint 0.55", "shadows 0.65", "highlights -0.3", "sharpen 0.6", "blur 0.25"]
    s = c.session("stack", c.red, ["wait:1300", "x:seek 2", "wait:500", "snap:cal.png",
        "x:clip_look 0 filter warm", "wait:800", f"x:extract_frame {base}", "waitjob"] +
        ["x:clip_look 0 " + v for v in settings] + ["wait:800", "snap:live.png",
        f"x:extract_frame {after}", "waitjob", f"x:save_draft {draft}", "waitjob"])
    assert any("gblur=" in line and "unsharp=" in line for line in s.log.splitlines())
    c.session("stack-reopen", draft, ["wait:2300", "x:seek 2", "wait:600", f"x:extract_frame {restored}", "waitjob"])
    s.find_picture("cal.png")
    live = np.array(Image.fromarray(s.crop("live.png")).resize((W, H))).astype(int)
    original, adjusted, reopened = [c.frame_pixels(path, 0).astype(int) for path in (base, after, restored)]
    delta = float(np.abs(adjusted - original).mean())
    error = float(np.abs(adjusted - live).mean())
    c.note(change=round(delta, 2), preview_error=round(error, 2))
    assert delta > 5 and error < 10, (delta, error)
    assert np.array_equal(adjusted, reopened), "reopened look changed"


@case()
def overlay_transform_matches_export(c):
    """Crop the left quarter, rotate right, flip horizontally, compare both outputs to a known grid."""
    from PIL import Image
    grid, after, restored = (c.out / f"{n}.png" for n in ("grid", "transformed", "restored-grid"))
    draft, movie = c.out / "grid.plutoedit", c.out / "grid.mp4"
    px = np.zeros((240, 320, 3), np.uint8)
    px[:, :80] = (255, 255, 255)
    px[:120, 80:200], px[:120, 200:] = RED, BLUE
    px[120:, 80:200], px[120:, 200:] = GREEN, (230, 210, 35)
    Image.fromarray(px).save(grid)
    # Clockwise then horizontal flip is a transpose.
    expected = px[:, 80:].transpose(1, 0, 2).astype(int)
    s = c.session("layer-transform", c.red, ["wait:1200", "x:seek 1", "wait:500", "snap:cal.png"] +
        c.over(grid, 2, 1) + ["x:item_transform 1 25 0 0 0 1 1 0", "undo", "redo", "x:seek 3", "wait:1100",
        "snap:grid.png", f"x:extract_frame {after}", "waitjob", f"x:save_draft {draft}", "waitjob",
        f"x:export 1 \"{movie}\" gpu=0", "waitjob"])
    c.session("grid-reopen", draft, ["wait:2500", "x:seek 3", "wait:750", f"x:extract_frame {restored}", "waitjob"])
    s.find_picture("cal.png")
    for frame in [s.crop("grid.png"), c.frame_pixels(after, 0), c.frame_pixels(restored, 0), c.frame_pixels(movie, 3 * FPS)]:
        h, w = frame.shape[:2]
        for i in (60, 180):
            for j in (60, 180):
                sample = frame[int(h * i / 240), int(w / 2 + h * (j / 240 - .5))]
                assert near(sample, expected[i, j], 22), (sample, expected[i, j])


@case()
def main_group_edits_are_reversible(c):
    """Disjoint picks and range selection. Editing a group should yield one history entry."""
    s = c.session("v1-group", c.red, ["wait:1300", f"x:add_clip {c.blue}", f"x:add_clip {c.green}", "wait:700",
        "x:select_clip 0", "x:pick_main 2 1", "x:main_order", "x:move_main_group 1", "x:main_order",
        "undo", "x:main_order", "x:clip_copy", "x:layer_dup", "x:main_order", "undo", "x:main_order",
        "x:clip_cut", "x:main_order", "x:seek 0", "wait:450", "x:clip_paste", "x:main_order", "undo", "undo",
        "x:main_order", "x:select_clip 0", "x:pick_main 1 2", "x:main_order", "key:delete", "x:main_order",
        "undo", "x:main_order", "redo", "x:main_order"])
    orders = [re.findall(r"(\d+)(\*?)", line) for line in re.findall(r"\] +order ([0-9* ]+)", s.log)]
    assert len(orders) == 12, orders
    ids = lambda i: [v for v, star in orders[i]]
    selected = lambda i: [v for v, star in orders[i] if star]
    a, b, d = ids(0)
    assert selected(0) == [a, d] and ids(1) == [b, a, d] and selected(1) == [a, d], orders
    assert orders[0] == orders[2] == orders[4] == orders[7], orders
    assert len(set(ids(3))) == 5 and len(selected(3)) == 2, orders
    assert ids(5) == [b] and len(ids(6)) == 3 and ids(6)[-1] == b, orders
    assert selected(8) == [a, b] and ids(9) == ids(11) == [d] and orders[8] == orders[10], orders


@case()
def detached_audio_returns_to_its_owner(c):
    source = c.numbered("detach4", BLUE, 4, tone=470)
    draft = c.out / "audio.plutoedit"
    s = c.session("detach-origin", source, ["wait:1300", "x:detach 0", "wait:900", "x:lock_row A2",
        "x:reattach 1", "x:lock_row A2", f"x:save_draft {draft}", "waitjob"])
    assert "reattach=0 items=1" in s.log
    s = c.session("reattach", draft, ["wait:2400", "x:trimitem 1 0 2 0", "x:reattach 1", "undo",
        "x:reattach 1", "x:info", "undo", "x:info", "redo", "x:info"])
    assert re.findall(r"reattach=(\d) items=(\d)", s.log) == [("0", "1"), ("1", "0")]
    assert [n for _, n in picked(s.log)][-3:] == [0, 1, 0]


@case()
def timeline_bleep_uses_export_expression(c):
    source = c.numbered("tone4", GREEN, 4, tone=500)
    output = c.out / "bleep.mp4"
    s = c.session("live-bleep", source, ["wait:1700", "x:bleep 1 2", "wait:400", "x:live_audio",
        "x:bleep_sound silence", "wait:400", "x:live_audio", f"x:export 1 \"{output}\" gpu=0", "waitjob",
        "undo", "undo", "wait:400", "x:live_audio"])
    graphs = re.findall(r"audio graph([^\r\n]*)", s.log)
    assert len(graphs) == 3 and "sin(2*PI*1000*t)" in graphs[0] and "aeval" in graphs[1] and "sin(" not in graphs[1], graphs
    assert not graphs[2].strip(), graphs
    # Exercise the live filter string independently of the audio device.
    f = graphs[0].strip().removeprefix("[aid1]").removesuffix("[ao]")
    samples = c.run([c.ffmpeg, "-v", "error", "-i", source, "-vn", "-af", f, "-ac", 1, "-ar", 48000, "-f", "f32le", "pipe:1"])
    x = np.frombuffer(samples, "<f4")[60000:84000]
    assert int(np.argmax(np.abs(np.fft.rfft(x)))) == 500, "expected 1 kHz in a half-second window"
    y = c.sound(output)
    assert np.max(np.abs(y[60000:84000])) < 0.01 and np.max(np.abs(y[12000:36000])) > 0.05


@case()
def shared_decode_respects_transform_and_pressure(c):
    """Coalesce exact requests, never a mirror variant. Restore full sampling after pressure."""
    s = c.session("shared-overlay", c.red, ["wait:1300"] + c.over(c.green, 1, 1) +
        c.over(c.green, 1, 1, "V3", 2) + ["x:seek 2", "wait:1400", "x:layers", "x:cache",
        "x:item_transform 2 0 0 0 0 0 1 0", "wait:1200", "x:layers",
        "x:pressure 1", "wait:1000", "x:cache", "x:pressure 2", "wait:1000", "x:cache", "x:layers"])
    snapshots = [re.findall(r"ready (\d+) ", line) for line in s.log.splitlines() if "]   timeline " in line]
    c.note(serials=snapshots)
    assert len(snapshots) == 3 and all(len(ids) == 2 for ids in snapshots), snapshots
    assert len(set(snapshots[0])) == 1 and all(len(set(ids)) == 2 for ids in snapshots[1:]), snapshots
    readings = re.findall(r"x:cache\r?\n\[[^]]+\]\s+cache overlays=(\d+) rows=\d+ pressure=(\d)", s.log)
    assert [t for n, t in readings][-2:] == ["1", "0"], readings
    assert all(0 < int(n) <= (12 if t == "1" else 48) * 1024**2 for n, t in readings), readings


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("out")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    only = [w for w in a.only.split(",") if w]
    if a.list:
        for name, ticket, f in CASES:
            print(f"{name:42} {ticket or '-':6} {'open' if ticket in OPEN else ''}")
        return 0
    c = Ctx(a.exe, a.out)
    results, failures, known = [], 0, 0
    for name, ticket, f in CASES:
        is_open = ticket in OPEN
        if only and not any(w in name or w == ticket for w in only):
            continue
        if is_open and not (a.all or only):
            continue
        facts, broken = {}, False
        c.note = lambda **k: facts.update(k)
        t0, why = time.monotonic(), ""
        try:
            f(c)
        except AssertionError as e:
            why = str(e) or traceback.format_exc().splitlines()[-2].strip()
        except Exception:   # the test itself went wrong: never an expected failure
            why, broken = traceback.format_exc().splitlines()[-1], True
        if why and is_open and not a.strict and not broken:
            state, known = "known", known + 1
        elif why:
            state, failures = "FAIL", failures + 1
        else:
            state = "FIXED" if is_open else "pass"
        secs = round(time.monotonic() - t0, 1)
        results.append(dict(name=name, ticket=ticket, state=state, seconds=secs, why=why, facts=facts))
        print(f"{state:6} {name:42} {ticket or '':6} {secs:5.1f}s  {why or ''}{'  ' + json.dumps(facts, default=str) if facts else ''}", flush=True)
    report = dict(exe=str(c.exe), sha256=hashlib.sha256(c.exe.read_bytes()).hexdigest(), open=OPEN, results=results,
                  media={p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(c.media.iterdir())})
    (c.out / "results.json").write_text(json.dumps(report, indent=1, default=str), encoding="utf-8")
    print(f"\n{len(results)} cases: {failures} failed, {known} known. {c.out / 'results.json'}")
    return failures


if __name__ == "__main__":
    sys.exit(main())
