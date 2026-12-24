"""What an export keeps besides the frames: sound that begins late or ends early, the shape of the picture, chapters, cover pictures,
exact sound cuts, and the film itself after its sound was saved. usage: test-video-keeps.py <Pluto.exe> <new folder>"""
import http.server
import sys
import threading
sys.dont_write_bytecode = True
from video_lab import *

lab = Lab(sys.argv[1], sys.argv[2])
failed = []


def check(name, ok, *more):
    print("pass" if ok else "FAIL", name, *([] if ok else more), flush=True)
    if not ok: failed.append(name)


def session(name, *args):
    """On a busy PC another program can hold FFmpeg (it runs at low priority) up for longer than a session may take: once more, then."""
    try: return lab.session(name, *args)
    except subprocess.TimeoutExpired:
        (lab.out / name).rename(lab.out / f"{name}.held up")
        return lab.session(name, *args)


def export(name, source, steps, fmt, ext, extra=" gpu=0", after=()):
    out = lab.out / f"{name}.{ext}"
    run = session("run " + name, source, ["wait:900", "wait:300", *steps, f"saveas:{out}" if fmt is None else f'x:export {fmt} "{out}"{extra}', "waitjob", *after])
    return out, run


def loud(path, a, b):
    """Is there sound between a and b (seconds on the film's own time)?"""
    raw = lab.run([lab.ffmpeg, "-v", "error", "-i", path, "-vn", "-af", "aresample=async=1:first_pts=0", "-ac", "1", "-ar", "48000", "-f", "f32le", "pipe:1"])
    s = np.frombuffer(raw, "<f4")[int(a * 48000):int(b * 48000)]
    return len(s) > (b - a) * 40000 and float(np.sqrt((s ** 2).mean())) > .02


film, other = lab.numbered("film", RED, 6), lab.numbered("other", GREEN, 2, tone=300)
music = lab.media / "music.wav"
lab.ff("-f", "lavfi", "-i", "sine=frequency=900:sample_rate=48000:duration=6", music)

# Own sound of 2 s under music of 6 s.
short = lab.media / "short.mp4"
lab.ff("-i", film, "-f", "lavfi", "-i", "sine=duration=2", "-map", "0:v", "-map", "1:a", "-c:v", "copy", "-c:a", "aac", short)
out, _ = export("music", short, ["x:addtrack audio", f"x:additem A2 0 {music}"], 1, "mp4")
check("music goes on after the film's own sound", loud(out, 4, 5.8), lab.stream(out, "audio")["duration"])

# Sound that begins after 1.5 s: alone, joined with another clip, and as a layer's sound.
late = lab.media / "late.mp4"
lab.ff("-i", film, "-itsoffset", "1.5", "-f", "lavfi", "-i", "sine=duration=4", "-map", "0:v", "-map", "1:a", "-c:v", "copy", "-c:a", "aac", late)
for name, source, steps in (("alone", late, ["x:trim 0 0.5 6"]), ("joined", late, [f"x:add_clip {other}", "wait:900", "x:trim 0 0.5 6"]),
                            ("mixed", late, ["x:trim 0 0.5 6", "x:addtrack audio", f"x:additem A2 5 {music}"]),
                            ("layer", film, ["x:addtrack audio", f"x:additem A2 0 {late}", "x:trimitem 1 0 5.5 0.5"])):
    out, _ = export("late " + name, source, steps, 1, "mp4")
    check(f"late sound {name}", not loud(out, .1, .9) and loud(out, 1.1, 2), lab.stream(out, "audio")["duration"])

# A piece ends where it was cut, also when its sound or its picture begins late.
later = lab.media / "later.mp4"
lab.ff("-itsoffset", "1", "-i", film, "-f", "lavfi", "-i", "sine=duration=7", "-map", "0:v", "-map", "1:a", "-c:v", "copy", "-c:a", "aac", later)
for name, source, want, length in (("sound", late, {*range(60), *range(120, 180)}, 4), ("picture", later, {*range(30), *range(90, 180)}, 5)):
    out, _ = export("cut late " + name, source, ["x:seek 2", "key:s", "x:seek 4", "key:s", "x:select 1", "key:delete"], 1, "mp4")
    got, took = {m.number for m in lab.marks(out)}, float(lab.probe(out)["format"]["duration"])
    check(f"cut with late {name}", got == want and abs(took - length) < .1, sorted(got ^ want), took)

# Pixels that aren't square: a circle stays a circle.
wide = lab.media / "wide.mp4"
lab.ff("-f", "lavfi", "-i", "color=red:s=720x576:r=25:d=2", "-vf", "setsar=64/45", "-pix_fmt", "yuv420p", wide)
for name, steps, extra in (("cropped", ["x:crop 0.1 0.1 0.9 0.9"], ""), ("resized", [], " res=1280x720 fit=0"), ("joined", [f"x:add_clip {wide}", "wait:900"], "")):
    out, _ = export("shape " + name, wide, steps, 1, "mp4", " gpu=0" + extra)
    v = lab.stream(out)
    n, d = (int(x) for x in v.get("sample_aspect_ratio", "1:1").split(":"))
    check(f"shape {name}", abs(v["width"] * n / d / v["height"] - 16 / 9) < .02 and lab.frame_pixels(out, 5, v["width"], v["height"])[4, 4:-4].mean(0)[0] > 200, v["width"], v["height"], n, d)

# Chapters: kept with the whole film and moved with a copied trim.
notes = lab.media / "notes.txt"
notes.write_text(";FFMETADATA1\n" + "".join(f"[CHAPTER]\nTIMEBASE=1/1\nSTART={a}\nEND={a + 3}\ntitle=Part {a}\n" for a in (0, 3)), encoding="utf-8")
book = lab.media / "book.mkv"
lab.ff("-i", film, "-i", notes, "-map_metadata", "1", "-map_chapters", "1", "-c", "copy", book)


def chapters(p): return [c["tags"]["title"] for c in json.loads(lab.run([lab.ffprobe, "-v", "error", "-show_chapters", "-of", "json", p]))["chapters"]]


for name, steps, fmt, ext, extra in (("copy", [], 0, "mkv", ""), ("again", [], 1, "mp4", " gpu=0"), ("stripped", [], 1, "mp4", " gpu=0 strip=1")):
    out, _ = export("chapters " + name, book, steps, fmt, ext, extra)
    check("chapters " + name, chapters(out) == ([] if name == "stripped" else ["Part 0", "Part 3"]), chapters(out))

# Music keeps its cover, and cuts of lossless sound are exact.
cover = lab.media / "cover.png"
Image.new("RGB", (64, 64), (200, 30, 90)).save(cover)
for ext, codec in (("mp3", ["-c:a", "libmp3lame"]), ("flac", ["-c:a", "flac"]), ("m4a", ["-c:a", "aac"])):
    song = lab.media / f"song.{ext}"
    lab.ff("-i", music, "-i", cover, "-map", "0:a", "-map", "1:v", *codec, "-c:v", "copy", "-disposition:v", "attached_pic", song)
    for name, steps in (("trim", ["x:trim 0 1 4"]), ("filtered", ["x:rumble 1"])):
        out, _ = export(f"cover {ext} {name}", song, steps, None, ext)
        kinds = sorted(s["codec_name"] for s in lab.probe(out)["streams"] if s["codec_type"] == "video")
        check(f"cover {ext} {name}", kinds == ["png"] and lab.probe(out)["streams"][-1]["disposition"]["attached_pic"] == 1, kinds)
noise = (np.random.default_rng(3).normal(0, 4000, 48000 * 4)).astype("<i2")
for ext in ("wav", "flac"):
    song = lab.media / f"noise.{ext}"
    lab.ff("-f", "s16le", "-ar", "48000", "-ac", "1", "-i", "pipe:0", song, data=noise.tobytes())
    out, _ = export("exact " + ext, song, ["x:trim 0 1.2346 2.5"], 0, ext, "")
    got = np.frombuffer(lab.run([lab.ffmpeg, "-v", "error", "-i", out, "-f", "s16le", "pipe:1"]), "<i2")
    a, b = round(1.2346 * 48000), round(2.5 * 48000)
    check("exact cut " + ext, abs(len(got) - (b - a)) <= 1 and np.array_equal(got[:b - a - 1], noise[a:b - 1]) and abs(float(lab.probe(out)["format"]["duration"]) - (b - a) / 48000) < .001, len(got), b - a)

# The sound saved from a film is a copy of a part: the film is still being edited.
out = lab.out / "sound only.mp3"
run = session("run sound only", other, ["wait:900", "wait:300", "x:trim 0 0.5 1.5", f"saveas:{out}", "waitjob", "wait:300", "expect:dirty=1"])
check("saving the sound keeps the film open", "kept source" in run.log and out.exists(), run.log[-600:])

# A file with a film's name that only lists other files opens nothing else.
asked = []


class Seen(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        asked.append(self.path)
        self.send_error(404)

    def log_message(self, *a): pass


web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Seen)
threading.Thread(target=web.serve_forever, daemon=True).start()
stream = ('<?xml version="1.0"?><MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static" mediaPresentationDuration="PT6S" minBufferTime="PT2S" '
          'profiles="urn:mpeg:dash:profile:isoff-on-demand:2011"><Period><AdaptationSet mimeType="video/mp4"><Representation id="1" bandwidth="1000" '
          'codecs="avc1.42c00d" width="64" height="64"><BaseURL>{}</BaseURL></Representation></AdaptationSet></Period></MPD>')
for i, text in enumerate(("#EXTM3U\n{}\n", "[playlist]\nFile1={}\nNumberOfEntries=1\n", stream, stream)):
    p, d = lab.media / f"list{i}.mp4", lab.out / f"list{i}"
    d.mkdir()
    p.write_text(text.format(film if i == 3 else f"http://127.0.0.1:{web.server_port}/a.mp4"))
    subprocess.run([lab.exe, "--snap", film, d / "host.png", "--wait", "9000", "--timeout", "20000"], timeout=40,
                   env=dict(os.environ, PLUTO_EDIT_TEST=f"{p}|wait:3500;x:info|{d}", PLUTO_EDITS_DIR=str(d / "recovery"), TEMP=str(d), TMP=str(d)))
    try: session(f"list {i} joined", film, ["wait:900", f"x:add_clip {p}", "wait:2500", "x:info"])
    except AssertionError: pass     # (it may be refused, but not opened)
    log = (d / "edit-test.txt").read_text(encoding="utf-8-sig")
    check(f"list {i} opens nothing else", not asked and "x:info" in log and "probed=0" in log, asked)

print("FAILED: " + ", ".join(failed) if failed else "all passed")
sys.exit(bool(failed))
