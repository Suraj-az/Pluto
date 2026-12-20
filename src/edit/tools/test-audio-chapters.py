"""Actual PCM boundaries, marked audio, named chapters and interrupted exports."""
from array import array
import math
import re
import subprocess

from audio_checks import exe, root, session, signal


def ff(*args):
    return subprocess.run([exe.with_name("ffmpeg.exe"), "-nostdin", "-v", "error", *args],
                          stdout=subprocess.PIPE, timeout=45, check=True).stdout


def pcm(file):
    return ff("-i", file, "-ar", "48000", "-ac", "2", "-f", "s16le", "pipe:1")


def level(data):
    samples = array("h", data)
    return math.sqrt(sum(v*v for v in samples) / len(samples))


src = root / "voice.wav"
ff("-i", signal("raw.wav", 12), "-c", "copy", "-metadata", "title=Original recording", src)
original = pcm(src)
log = session(src, "quote", ["x:sound_select 7 2", "x:export_info", "set:Range start=2.12346",
    "set:Range end=6.78901", "set:Range end=1", "snap:selection.png", "press:Save range…",
    "x:export_info", "snap:range.png", "x:export_range quote.wav", "waitjob",
    "x:export 18 quote.m4a range=1 sr=48000", "waitjob", "expect:dirty=0"])
assert re.search(r"format=19 .*range=1", log), log[-1200:]
a, b = [round(t*48000) for t in (2.12346, 6.78901)]
actual = pcm(root/"quote"/"quote.wav")
expected = original[4*a:4*b]
print("samples", len(actual)//4, a, b, "first mismatch", next((i for i, (x, y) in
      enumerate(zip(actual, expected)) if x != y), None), flush=True)
assert actual == expected
lossy = pcm(root/"quote"/"quote.m4a")
assert abs(len(lossy) - len(expected)) <= 4 * 1024
assert level(lossy) > .9 * level(expected)

session(src, "short", ["press:Select cut", "set:Range start=1", "set:Range end=1.01",
    "x:export_range short.wav", "waitjob", "expect:dirty=0"])
assert pcm(root/"short"/"short.wav") == original[4*48000:4*48480]

markers = ["x:marker 3", "x:marker 8", "press:Chapters…"]
labels = ["set:Chapter name=Intro", "press:Next chapter", "set:Chapter name=Scene/2?",
          "press:Next chapter", "set:Chapter name=Scene/2?", "snap:chapters.png"]
log = session(src, "named", [*markers, *labels, "x:export 19 song.wav sr=48000 bits=16 split=markers",
    "waitjob", "x:output_report", "snap:interrupted.png", "x:retry_export", "waitjob", "x:output_report",
    "press:Show files", "snap:complete.png"], PLUTO_TEST_OUTPUT_STOP="c1")
assert "1 of 3 saved" in log and "3 of 3 saved" in log, log[-1800:]
names = ["song_01 - Intro.wav", "song_02 - Scene_2_.wav", "song_03 - Scene_2_.wav"]
files = sorted((root/"named").glob("song*.wav"))
print([p.name for p in files])
assert [p.name for p in files] == names
parts = [pcm(p) for p in files]
assert [len(p)//4 for p in parts] == [3*48000, 5*48000, 4*48000]
assert b"".join(parts) == original
session(src, "insert", [*markers, "press:Next chapter", "set:Chapter name=Verse",
    "x:marker 1", "x:export 19 track.wav split=markers", "waitjob"])
assert (root/"insert"/"track_03 - Verse.wav").is_file()

session(src, "levels", [*markers, "x:loudness -16", "x:export 19 track.wav split=markers sr=48000 bits=16",
    "waitjob", "x:export 19 full.wav sr=48000 bits=16", "waitjob"])
full = pcm(root/"levels"/"full.wav")
for i, (start, end) in enumerate([(0, 3), (3, 8), (8, 12)], 1):
    segment = pcm(root/"levels"/f"track_{i:02d}.wav")
    ratio = level(segment)/level(full[4*48000*start:4*48000*end])
    print("chapter", i, "relative gain", ratio, flush=True)
    assert .99 < ratio < 1.01
print("PASS audio selections, names, cancellation, retry, PCM, AAC and loudness")
