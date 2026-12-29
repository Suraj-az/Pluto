"""The waveform in the player's bar: every kind of file with sound gets one that covers the whole track.

    python tools/test-waveform.py <Pluto.exe> <new work folder>

The samples are made with the FFmpeg next to the program: usual formats, recordings that don't state their length
(written to a pipe), channel layouts without a downmix, cover art, videos, a long track.
"""
import argparse, concurrent.futures, os, re, subprocess, sys
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument("exe"); ap.add_argument("work")
a = ap.parse_args()
sys.stdout.reconfigure(encoding="utf8")
exe, work = Path(a.exe).resolve(), Path(a.work).resolve()
work.mkdir(parents=True)
ff = exe.with_name("ffmpeg.exe")

TONE = ["-f", "lavfi", "-i", "aevalsrc=0.6*sin(2*PI*330*t)*(0.3+0.7*abs(sin(t))):s=48000:c=stereo:d=20"]
SHORT = ["-f", "lavfi", "-i", "aevalsrc=0.6*sin(2*PI*330*t):s=48000:c=stereo:d=10"]
VIDEO = ["-f", "lavfi", "-i", "testsrc2=s=320x240:r=25:d=10"]
LAYOUT9 = ["-f", "lavfi", "-i", "aevalsrc=" + "|".join(["0.5*sin(2*PI*330*t)"] * 9) + ":s=48000:d=10"]
X264 = ["-shortest", "-c:v", "libx264", "-pix_fmt", "yuv420p"]


def make(name, *args, pipe=None):
    p = work / name
    if pipe:   # no seeking back: the header keeps "length unknown"
        with open(p, "wb") as f: subprocess.run([ff, "-v", "error", *args, "-f", pipe, "-"], stdout=f, check=True, timeout=120)
    else:
        subprocess.run([ff, "-v", "error", "-y", *args, str(p)], check=True, timeout=120)
    return p


make("cover.jpg", "-f", "lavfi", "-i", "testsrc2=s=300x300:d=0.04", "-frames:v", "1")
COVER = ["-i", str(work / "cover.jpg"), "-map", "0", "-map", "1", "-c:v", "copy", "-disposition:v", "attached_pic"]
# file, expected length, script
cases = [
    (make("a.mp3", *TONE), 20, ""), (make("no-xing.mp3", *TONE, "-q:a", "4", "-write_xing", "0", "-id3v2_version", "0"), 20, ""),
    (make("a.wav", *TONE), 20, ""), (make("a.flac", *TONE), 20, ""), (make("a.m4a", *TONE), 20, ""), (make("a.opus", *TONE), 20, ""),
    (make("a.wma", *TONE), 20, ""), (make("cover.mp3", *TONE, *COVER), 20, ""),
    (make("pipe.flac", *TONE, "-c:a", "flac", pipe="flac"), 20, ""), (make("pipe.mka", *TONE, "-c:a", "libvorbis", pipe="matroska"), 20, ""),
    (make("pipe.webm", *TONE, "-c:a", "libopus", "-live", "1", pipe="webm"), 20, ""),
    (make("nine-channels.wav", *LAYOUT9), 10, ""), (make("tiny.wav", *SHORT, "-t", "0.05"), 0.05, ""),
    (make("v.mp4", *VIDEO, *SHORT, *X264), 10, ""), (make("v.mkv", *VIDEO, *SHORT, *X264), 10, ""),
    (make("pipe-video.mkv", *VIDEO, *SHORT, *X264, pipe="matroska"), 10, ""),
    (make("v.mov", *VIDEO, *SHORT, "-shortest", "-c:v", "prores", "-c:a", "pcm_s16le"), 10, ""),
    (make("long.mp3", "-f", "lavfi", "-i", "aevalsrc=0.5*sin(330*t):s=22050:d=3600", "-b:a", "32k"), 3600, ""),
    (make("silent-video.mp4", *VIDEO, "-c:v", "libx264", "-pix_fmt", "yuv420p"), None, ""),
]
env = dict(os.environ, PLUTO_TEST_NOLAUNCH="1")


def run(case):
    f, length, script = case
    # A silent file has no completion event. Observe it for an explicit
    # negative check. All other files finish on the actual waveform signal.
    step = "waitfor:waveform" if length is not None else "wait:2500"
    r = subprocess.run([exe, "--snap", str(f), str(work / (f.name + ".png")), "--log",
                        "--timeout", "60000", "--script", script or step],
                       capture_output=True, timeout=90, env=env)
    out = r.stdout.decode("utf8", "replace") + r.stderr.decode("utf8", "replace")
    (work / (f.name + ".txt")).write_text(out, encoding="utf8")
    return case, r.returncode, out


failed = checks = 0


def check(ok, what):
    global failed, checks
    checks += 1
    failed += not ok
    print(("PASS " if ok else "FAIL ") + what)


with concurrent.futures.ThreadPoolExecutor(3) as pool:
    for (f, length, _), rc, out in pool.map(run, cases):
        m = re.search(r"waveform ready, (\d+) of \d+ buckets of ([\d.]+) s, sound ([\d.]+) s, length ([\d.]+) s, max peak ([\d.]+)", out)
        if length is None:
            check(rc == 0 and not m and "audio analysis started" not in out, f"{f.name}: no sound, nothing decoded")
            continue
        got = m and [float(x) for x in m.groups()]
        ok = rc == 0 and got and abs(got[2] - length) < max(0.1, length * 0.01) and abs(got[3] - length) < max(0.3, length * 0.01) and got[4] > 0.3
        if ok and length > 1: ok = got[0] >= 700    # still fine enough for the bar
        check(bool(ok), f"{f.name}: a waveform over all of its {length} s" + ("" if ok else f" (got {got}, rc {rc})"))
# Downloads run in a different process that cannot start ffmpeg. Playback
# readiness alone used to pass even when analysis silently lost the waveform.
for f, length, _ in cases:
    if length is None:
        continue
    r = subprocess.run([exe, "--isolation-test", f], env=dict(env, PLUTO_TEST_ISOLATED_WAVE="1"),
                       capture_output=True, timeout=55)
    check(r.returncode == 0, f"{f.name}: protected preview has a full waveform (rc {r.returncode})")

print(f"{checks} checks, {failed} failed")
sys.exit(1 if failed else 0)
