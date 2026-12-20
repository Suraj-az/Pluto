"""Run separately from compiles. Requires local ffmpeg.exe and ffprobe.exe."""
from hashlib import sha256
import json, subprocess
from text_checks import exe, session, root, save
from model_checks import fixture

movie = fixture(True)
for ext, dims in (("mp4",(1280,720)),("gif",(480,270))):
    log = session(ext, movie, ["set:Clip=Rise","set:In=3","set:Out=7","opt:0",*save(ext,"excerpt."+ext)],"gltf")
    path = root/ext/("excerpt."+ext)
    assert path.is_file(), log
    info = subprocess.run([exe.with_name("ffprobe.exe"),"-v","error","-count_frames","-show_streams",
                           "-of","json",path],capture_output=True,check=True,timeout=25)
    stream = json.loads(info.stdout)["streams"][0]
    assert (stream["width"],stream["height"]) == dims and int(stream["nb_read_frames"])==5, stream
    print("verified",ext,dims,stream["nb_read_frames"],sha256(path.read_bytes()).hexdigest())
log = session("abort",movie,["opt:2","saveas:"+str(root/"abort/large.mp4"),"wait:150","cancel","waitjob",
    "set:GLB and PNG output=Current pose only", *save("abort","next.png")],"gltf")
assert "cancel requested" in log and not (root/"abort/large.mp4").exists()
assert (root/"abort/next.png").exists()
print("PASS MP4, GIF and interrupted video followed by a snapshot")
