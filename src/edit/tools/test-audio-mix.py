"""Compare the monitor byte for byte against independent full WAV exports."""
from array import array
import re
import wave

from audio_checks import root, session, signal


def hear(name, a, b):
    return [f"x:mark_range {a} {b}", f"x:listen {root/(name+'.pcm')}", "waitjob"]


def export(name):
    return [f"x:export 19 {name}.wav sr=48000 bits=16", "waitjob"]


def check(folder, name, wav, start, length):
    actual = (root/(name+".pcm")).read_bytes()
    with wave.open(str(root/folder/(wav+".wav"))) as f:
        assert (f.getnchannels(), f.getsampwidth(), f.getframerate()) == (2, 2, 48000)
        f.setpos(round(start*48000))
        expected = f.readframes(round(length*48000))
    print(name, len(actual)//4, len(expected)//4, "first difference",
          next((i for i, (a,b) in enumerate(zip(actual,expected)) if a!=b), -1), flush=True)
    assert 0 < len(actual) <= 5*48000*4 and actual == expected
    assert not list((root/folder).rglob("duck-*.wav"))
    return actual


speech = signal("speech.wav", 12, stereo=False)
music = signal("music.wav", 11, rate=44100)
voice = signal("voice.wav", 4, stereo=False)
layer = ["x:addtrack audio", f"x:additem A2 1 {music}", "x:itemprop 1 fadein 2",
         "x:itemprop 1 fadeout 2", "x:tracklevel A2 0.7", "x:itemprop 1 vol -3"]
both = [*layer, "x:addtrack audio", f"x:additem A3 4 {voice}", "x:voice 2 1"]
log = session(speech, "mix", [*both, "tool:Audio", "set:Fade in=2", "set:Fade out=2", "set:Volume=-3", "x:channels swap",
    "x:bleep_sound silence", "x:bleep 5 5.5", "x:duck 1 1 -14", "wait:500", "x:mix_state",
    *hear("early", 0, 2), *hear("inside", 4, 6), *hear("late", 10, 12), *export("all"),
    "x:duck 1 0", *hear("plain", 4, 6), *export("plain"), "x:trackoff A3 1",
    *hear("rowoff", 4, 6), *export("rowoff"), "set:Mute=on", *hear("music", 4, 6), *export("music"),
    "set:Mute=off", "x:loudness -16", "x:mix_state", "x:loudness off", "x:mix_state"])
assert re.findall("mixed=1 available=(.)", log)==["1","0","1"]
check("mix", "early", "all", 0, 2.25)
ducked = check("mix", "inside", "all", 3.75, 2.5)
check("mix", "late", "all", 9.75, 2.25)
plain, row, bed = (check("mix", name, name, 3.75, 2.5) for name in ("plain","rowoff","music"))
assert len({ducked,plain,row,bed}) == 4
assert float(re.search(r"duck 1 speech ([0-9.]+)", log)[1]) > 5
# The bleep applies to the main speech. Other voices and music must remain audible.
segment = slice(4*48000*13//10, 4*48000*17//10)
assert row[segment]==bed[segment] and any(bed[segment]) and plain[segment]!=row[segment]

log = session(speech, "restart", [*layer, "tool:Trim", "set:Loop sample=1", "snap:mix.png",
    "press:Listen to mix", "wait:500", "x:listen_state", "x:seek 3", "x:seek 6", "x:seek 8",
    "wait:300", "x:listen_state", "press:Listen to mix", "wait:250", "x:listen_state",
    "press:Stop listening", "wait:300", "x:listen_state", "press:Listen to mix"])
assert re.findall(r"listening=(\d) queued=(\d)", log)==[("1","0"),("0","0"),("1","0"),("0","0")]
session(speech, "bounded", ["set:Start=1", "set:End=11", *layer, *hear("bounded",2,10),
    *export("bounded")])
check("bounded", "bounded", "bounded", .75, 5)
# Crossing a main-track join must use sequence time, including the second
# clip's fade and a different sample rate on the extra track.
session(speech, "seq", ["x:trim 0 0 4", f"x:add_clip {voice}", "wait:500",
    "x:clip_prop 0 vol -4", "x:clip_prop 1 fadein 1", *layer, *hear("join",3,5),
    *export("join")])
check("seq", "join", "join", 2.75, 2.5)

# Independent checks on a section with only music. Gain belongs to the main
# recording. Ducking's attack and release must follow actual speech.
pauses = signal("pauses.wav", 12, stereo=False)
with wave.open(str(pauses), "rb") as f:
    params = f.getparams()
    frames = f.readframes(params.nframes)
with wave.open(str(pauses), "wb") as f:
    f.setparams(params)
    f.writeframes(bytes(48000*2*4) + frames[48000*2*4:48000*2*6] + bytes(48000*2*6))
session(pauses, "envelope", [*layer, "tool:Audio", "x:duck 1 1 -14", "wait:500",
    *hear("duck",3,7), *export("duck"), "x:duck 1 0", *hear("flat",3,7),
    "set:Volume=6", *hear("gain",3,7)])
fall = check("envelope","duck","duck",2.75,4.5)
flat = (root/"flat.pcm").read_bytes()
gain = (root/"gain.pcm").read_bytes()
def region(a,b):
    return slice(round(4*48000*(a-2.75)),round(4*48000*(b-2.75)))
for part in [region(3.2,3.7), region(6.9,7.2)]:
    assert flat[part] == gain[part] and any(fall[part])
    # Only the ducked graph resamples the gain curve. Away from speech this
    # may change rounding by one PCM unit. Monitor vs WAV stays byte exact.
    assert max(abs(x-y) for x,y in zip(array("h",fall[part]),array("h",flat[part]))) <= 1
for part in [region(3.97,4), region(6,6.3)]:
    assert sum(map(abs,array("h",fall[part]))) < .6*sum(map(abs,array("h",flat[part])))
assert gain[region(4.1,5)] != flat[region(4.1,5)]
print("PASS mixed fades, gain, overlapping voice, ducking, bleep, mute, limit, repeated seek and close")
