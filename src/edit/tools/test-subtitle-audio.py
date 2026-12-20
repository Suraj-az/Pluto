"""Local playback and failure handling using a null output device."""
from array import array
import math
import re
import shutil
import subprocess
import sys
import wave

import text_checks
from text_checks import root, exe, session

data = b"1\n00:00:00,050 --> 00:00:00,750\nOne\n\n2\n00:00:01,250 --> 00:00:01,750\nTwo\n\n3\n00:00:02,000 --> 00:00:02,750\nThree\n\n4\n00:00:10,000 --> 00:00:11,000\nOutside\n"
media = root/"count with markers.wav"
with wave.open(str(media), "wb") as f:
    f.setparams((1,2,16000,0,"NONE","not compressed"))
    for i in range(4):
        f.writeframes(array("h",(int(6000*math.sin((i+1)*330*2*math.pi*j/16000)) if j<11500 else 0
                                for j in range(16000))).tobytes())
if len(sys.argv)>3:
    shutil.copyfile(sys.argv[3],media)
show = ["press:Cue list","waitjob"]
read = "x:cue_audio"
play = "press:Loop cue"
def pair(path):
    return [f"x:cue_media:{path}", "waitjob", read]
def states(log):
    rows = re.findall(r"media=(\d) engine=(\d) loop=(\d+)\.\.(\d+) time=(-?[\d.]+) restarts=(\d+) error=(\d)",log)
    print(rows,flush=True)
    return rows

log = session("follow",data,[read,*show,*pair(media),play,"wait:1750",read,"snap:loop.png",
    "press:Next cue","press:Next cue","press:Previous cue","wait:1200",read,
    "set:End (s)=1.85",read,"press:Apply cue","waitjob",play,"wait:600",read,
    "press:Stop loop",read,"press:Raw text",read],"srt")
a,b,c,d,e,f,g,h=states(log)
assert a[:2]==h[:2]==("0","0") and b[:2]==e[:2]==g[:2]==("1","0")
for row,ab in ((c,("0","750")),(d,("1000","1750")),(f,("1000","1850"))):
    assert row[2:4]==ab and int(ab[0])-50<=float(row[4])*1000<=int(ab[1])+50 and row[-1]=="0"
assert int(c[5])>=2 and int(d[5])>=1
quiet=root/"quiet.wav"
with wave.open(str(quiet),"wb") as f:
    f.setparams((1,2,16000,0,"NONE","not compressed"))
    f.writeframes(bytes(16000*2*4))
log=session("quiet",data,[*show,*pair(quiet),play,"wait:900",read,"set:Cue=4",read,
    "set:Cue=2",play,"wait:250",read,"expect:dirty=0"],"srt")
assert [x[1] for x in states(log)]==["0","1","0","1"]
movie = root/"video.mp4"
subprocess.run([exe.with_name("ffmpeg.exe"),"-nostdin","-v","error","-f","lavfi","-i",
    "color=c=black:s=96x96:d=4","-i",media,"-c:v","mpeg4","-c:a","aac",movie],timeout=40,check=True)
log=session("video",data,[*show,*pair(movie),play,"wait:1000",read,"press:Shift range",read],"srt")
assert [x[1] for x in states(log)]==["0","1","0"]
log=session("missing",data,[*show,*pair(root/"absent.wav"),*pair(r"\\invalid\share\audio.wav"),*pair(media),
    play,"press:Raw text",read],"srt")
assert [x[-1] for x in states(log)]==["1","1","0","0"]
private=root/"no-engine"
private.mkdir()
for path in [exe,exe.with_name("ffprobe.exe")]:
    shutil.copyfile(path,private/path.name)
text_checks.exe=private/exe.name
log=session("engine",data,[*show,*pair(media),play,"wait:900",read,"snap:error.png","press:Raw text","expect:dirty=0"],"srt")
assert states(log)[-1][1::5]==("0","1")
print("PASS cue playback, pre-roll, loop, retiming, video audio, silence, close and missing files/engine")
