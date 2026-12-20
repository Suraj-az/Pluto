"""Run with Pluto.exe, adjacent AV tools, Pillow and a fresh output folder."""
from PIL import Image
from audio_checks import exe, root, session
import hashlib
import shutil

frames = []
for color in ["red","lime","blue"]:
    im = Image.new("RGBA",(96,80),color)
    im.paste((0,0,0,0),(0,0,16,20))
    frames.append(im)

def check(name, i):
    with Image.open(name) as im:
        print(name, im.size, im.getpixel((50,50)), flush=True)
        assert im.convert("RGB").getpixel((50,50))[i] > 200

for ext in ["gif","png","webp"]:
    path = root/("unequal."+ext)
    frames[0].save(path, save_all=True,append_images=frames[1:],duration=[100,200,300],loop=0,lossless=True)
    out = root/ext
    log = session(path,ext,["x:motion","snap:choices.png","press:Edit animation","waitjob","wait:1300",
        "expect:windows=2","x:motion","x:info","snap:timeline.png","x:seek 0.17","wait:550","snap:chosen.png",
        f"x:extract_frame {out/'frame.png'}","waitjob","x:export 13 result.png fps=10 res=orig loop=1",
        "waitjob","x:mark_range 0.1 0.6 1","x:export 13 offset.png fps=10 res=orig loop=1 range=1",
        "waitjob","x:mark_range 0 0.3 1","x:export 11 short.gif fps=10 res=orig loop=0 range=1","waitjob"])
    assert "animated=1 fresh=1 3 frames" in log and "Variable delays" in log
    assert "animated=1 seq=0 count=3 first=0 duration=0.600 fresh=1" in log
    check(out/"frame.png",1)
    check(out/"offset.png",1)
    with Image.open(out/"chosen.png") as im:
        assert im.convert("RGB").getpixel((im.width//3, im.height//3))[1] > 200
    for file in ["result.png","short.gif"]:
        with Image.open(out/file) as im:
            delay = 0
            for i in range(im.n_frames):
                im.seek(i)
                delay += im.info.get("duration",0)
            print(file,im.n_frames,im.info.get("loop"),delay,im.convert("RGBA").getpixel((3,3)),flush=True)
            if file=="result.png":
                assert im.info.get("loop")==0 and abs(delay-600)<5
                assert im.convert("RGBA").getpixel((3,3))[3]==0
            else:
                assert im.info.get("loop")!=0 and abs(delay-300)<5

paths = [root/f"flower_{i:04d}.png" for i in (1,3,4)]
for im,path in zip(frames,paths):
    im.save(path)
before=[hashlib.sha256(p.read_bytes()).digest() for p in paths]
log=session(paths[1],"gap",["x:motion","press:Check for sequence","waitjob","x:motion","snap:sequence.png",
    "press:Edit sequence","waitjob","wait:1200","expect:windows=2","x:motion","x:info",
    f"x:extract_frame {root/'gap'/'frame.png'}","waitjob","x:export 14 output.png","waitjob"])
assert "3 frames · 24 fps · Frame 2 · 1 missing" in log and "seq=1 count=3 first=1 duration=0.125 fresh=1 gap=2" in log
check(root/"gap"/"frame.png",1)
for i in range(3):
    check(root/"gap"/f"output_{i+1:04d}.png",i)
assert before==[hashlib.sha256(p.read_bytes()).digest() for p in paths]
still=root/"plain.png"
frames[0].save(still)
assert "animated=0 fresh=0" in session(still,"still",["x:motion","expect:windows=1"])
import audio_checks
folder = root/"missing"
folder.mkdir()
shutil.copyfile(exe, folder/exe.name)
audio_checks.exe=folder/exe.name
log=session(root/"unequal.gif","missing-engine",["x:motion","press:Edit animation","waitjob","expect:windows=1"])
assert "animated=1 fresh=1" in log and "Animation needs" in log
print("PASS still, animation, frame, timing, alpha, loop, sequence gap and missing dependencies")
