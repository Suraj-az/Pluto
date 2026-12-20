"""Use a private Pluto.exe, its FFmpeg and a new output directory."""
from array import array
from concurrent.futures import ThreadPoolExecutor
import math
import os
import re
import time
import subprocess
import wave

from audio_checks import exe, root, session, signal

rate = 48000
panel = ["press:Fade and level"]
measure = ["press:Check levels", "waitjob", "x:levels"]
pattern = r"levels=(?:none|error[^\r\n]*|ready reused=\d silent=\d risk=\d I=\S+ TP=\S+ S=\S+ LRA=\S+)"


def readings(log):
    states = []
    for s in re.findall(pattern, log):
        assert "levels=error" not in s, s
        states.append(dict(x.split("=") for x in s.split()))
    print(states, flush=True)
    return states


def compare(m, path):
    # A separate EBU R128 analysis on the finished WAV includes any effects
    # of the sample format and final sample-rate conversion.
    proc = subprocess.run([exe.with_name("ffmpeg.exe"),"-nostdin","-hide_banner","-i",path,
        "-af","ebur128=peak=true","-f","null","NUL"],timeout=45,stderr=subprocess.PIPE,check=True)
    summary = proc.stderr.decode("utf-8", "replace").rsplit("Summary:",1)[-1]
    for field, label in [("I","I"),("TP","Peak")]:
        number = float(re.search(r"\b"+label+r":\s+(-?[0-9.]+)",summary)[1])
        print(field, m[field], number)
        assert abs(number-float(m[field])) < .25, (path,summary,m)
    with wave.open(str(path)) as f:
        assert f.getsampwidth()==2
        samples = array("h", f.readframes(f.getnframes()))
        peak = 20*math.log10(max(abs(x) for x in samples)/32768)
    assert abs(peak-float(m["S"])) < .04, (peak,m)


src = signal("stereo.wav", 8)
log = session(src,"levels",[*panel, "x:levels",*measure,"expect:dirty=0",*measure,"set:Volume=6",
    "x:levels",*measure,"undo","x:levels","redo","x:levels","set:Channels=Swap",
    "set:Fade in=1", "set:Fade out=2",*measure,"snap:meter.png",
    "x:export 19 swap.wav sr=48000 bits=16","waitjob","x:loudness -16",*measure,
    "x:export 19 normal.wav sr=48000 bits=16","waitjob","press:Reset levels","x:levels",
    "undo","x:levels","set:Mute=on","x:levels","press:Reset levels","x:levels"])
states = readings(log)
assert len(states)==13 and states[0]==states[3]==states[9]==states[11]==states[12]=={"levels":"none"}
assert states[1]["reused"]=="0" and states[2]["reused"]=="1"
assert states[2]==states[5] and states[4]==states[6]
assert abs(float(states[4]["S"])-float(states[1]["S"])-6)<.02
assert states[7]["risk"]=="0" and states[7]["LRA"]!="na"
compare(states[7],root/"levels"/"swap.wav")
compare(states[8],root/"levels"/"normal.wav")
assert states[8]==states[10]
print("PASS level cache, edits, reset and independent WAV check")

mono = signal("single.wav", 4, stereo=False)
states = readings(session(mono,"mono",[*panel,*measure,"set:Channels=Stereo",*measure,
    "set:Channels=Mono",*measure,"press:Reset levels","x:levels"]))
assert len(states)==4 and states[0]==states[3] and all(m["I"]!="na" for m in states)
quiet = signal("quiet.wav", 2, silent=True)
q, = readings(session(quiet,"quiet",[*panel,*measure,"snap:silent.png"]))
assert q["silent"]=="1" and all(q[x]=="na" for x in ("TP","S","I","LRA")) and q["risk"]=="0"

for name, seconds, clipped in [("clipped",3,True), ("brief",.16,False)]:
    path = root/(name+".wav")
    with wave.open(str(path),"wb") as f:
        f.setparams((1,2,rate,0,"NONE","not compressed"))
        f.writeframes(array("h",(max(-32768,min(32767,int((46000 if clipped else 10500)*
            math.sin(i*2*math.pi*880/rate)))) for i in range(int(rate*seconds)))).tobytes())
    m, = readings(session(path,name,[*panel,*measure,"snap:result.png"]))
    assert m["silent"]=="0" and m["TP"]!="na" and m["S"]!="na"
    assert m["risk"]==str(int(clipped))
    if clipped:
        assert abs(float(m["S"]))<.002 and float(m["TP"])>.04
    else:
        assert m["I"]=="na" and m["LRA"]=="na"
data = readings(session(src,"cancel",[*panel,"presscancel:Check levels","waitjob","x:levels",
    "expect:dirty=0",*measure]))
assert data[0]=={"levels":"none"} and data[1]["levels"]=="ready"
# Metadata changes at a stable path also invalidate the process cache.
def retime():
    end = time.monotonic()+25
    while not (root/"revision"/"measured.png").exists():
        assert time.monotonic()<end
        time.sleep(.03)
    info = src.stat()
    os.utime(src, ns=(info.st_atime_ns, info.st_mtime_ns - 5000000000))


with ThreadPoolExecutor(1) as pool:
    changed = pool.submit(retime)
    data = readings(session(src,"revision",[*panel,*measure,*measure,"snap:measured.png","wait:900",*measure]))
    changed.result()
assert [m["reused"] for m in data]==["0","1","0"]
print("PASS mono, separated channels, silence, clipping risk, brief signal, cancellation and cache invalidation")
