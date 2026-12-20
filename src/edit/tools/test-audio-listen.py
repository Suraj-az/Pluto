"""Compare the monitor PCM with the same time interval of a decoded WAV export."""
from pathlib import Path
import re
import subprocess

from audio_checks import exe, root, session, signal

rate = 48000


def samples(path):
    return subprocess.run([exe.with_name("ffmpeg.exe"), "-v", "error", "-nostdin", "-i", path, "-ar", "48000",
                           "-ac", "2", "-f", "s16le", "pipe:1"], timeout=60, check=True,
                          stdout=subprocess.PIPE).stdout


def check(name, whole, at, length):
    actual = (root/(name+".pcm")).read_bytes()
    expected = whole[round(at * rate)*4:round((at+length)*rate)*4]
    diff = next((i for i, (x,y) in enumerate(zip(actual, expected)) if x != y), -1)
    print(name, len(actual)//4, len(expected)//4, "first different byte", diff, flush=True)
    assert len(actual) <= rate*5*4 and actual == expected, name


def capture(name):
    return [f"x:listen {root/(name+'.pcm')}", "waitjob"]


source = signal("speech.wav", 140)
log = session(source, "edits", ["set:Start=1", "set:End=139", "set:Fade in=1", "set:Fade out=2",
    "x:channels swap", "x:bleep_sound silence", "x:bleep 130.2 130.6",
    "x:mark_range 1 2", *capture("start"), "x:mark_range 130 131", *capture("middle"),
    "set:Listen to=Original", *capture("original"), "set:Listen to=Edited",
    "x:mark_range 138 139", *capture("end"), "snap:listen.png",
    "x:export 19 edited.wav sr=48000 bits=16", "waitjob"])
edited = samples(root/"edits"/"edited.wav")
raw = samples(source)
check("start", edited, 0, 1.25)
check("middle", edited, 128.75, 1.5)
check("end", edited, 136.75, 1.25)
check("original", raw, 129.75, 1.5)

short = signal("short.wav", 9)
log = session(short, "here", ["x:seek 3", "x:listen_state", *capture("cursor"), "x:listen_state",
    "set:Loop sample=1", "press:Listen here", "wait:450", "x:listen_state",
    "set:Listen to=Original", "set:Listen to=Edited", "set:End=8", "wait:450", "x:listen_state",
    "press:Listen here", "wait:450", "x:listen_state"])
states = re.findall(r"listening=(\d) queued=(\d).*?time=([\d.]+)", log)
print("listen states", states, flush=True)
assert [s[0:2] for s in states] == [("0", "0"), ("0", "0"), ("1", "0"), ("0", "0"), ("1", "0")]
assert abs(float(states[0][2]) - float(states[1][2])) < .001
check("cursor", samples(short), 2.5, 5)
session(short, "reverse", ["x:clip_reverse 0 1", "wait:1200", "x:mark_range 3 4", *capture("reverse"),
        "x:export 19 reversed.wav sr=48000 bits=16", "waitjob"])
check("reverse", samples(root/"reverse"/"reversed.wav"), 2.75, 1.5)
quiet = signal("quiet.wav", 2, silent=True)
session(quiet, "quiet", [*capture("silence")])
assert (root/"silence.pcm").read_bytes() == bytes(2*rate*4)
print("PASS listening at the playhead, original, processed, silence, fades, bleep, reverse, loop and cancellation")
