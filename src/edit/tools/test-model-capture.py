"""Compare pose and sequence pixels using a two-clip synthetic glTF."""
from model_checks import fixture
from hashlib import sha256
import json, struct
from PIL import Image, ImageChops
from text_checks import session, root, save


def png(path, transparent=True):
    im = Image.open(path).convert("RGBA")
    alpha = im.getchannel("A")
    if transparent:
        assert alpha.getextrema()==(0,255) and alpha.getbbox(), (path,alpha.getextrema())
        assert alpha.getpixel((0,0))==0, path
    else:
        assert alpha.getextrema()==(255,255)
    print(path.name, im.size, sha256(path.read_bytes()).hexdigest())
    return im


def glb(path):
    data = path.read_bytes()
    n, = struct.unpack_from("<I",data,12)
    return json.loads(data[20:20+n])


review = ["press:Review export","set:Background=Transparent PNG"]
single = fixture(False)
movie = fixture(True)
log = session("still",single,[*review, "set:Snapshot size=1280 px long edge", "x:capture","snap:settings.png",
    "expect:dirty=0",*save("still","alpha.png"),"set:Background=Light studio",*save("still","light.png"),
    "set:Background=Dark studio",*save("still","dark.png")],"gltf")
path = root/"still"
alpha = png(path/"alpha.png")
assert max(alpha.size)==1280 and ("%d × %d px"%alpha.size) in log
light, dark = png(path/"light.png",False), png(path/"dark.png",False)
assert light.size==dark.size==alpha.size
assert light.getpixel((0,0))!=dark.getpixel((0,0))

frames = [*review,"set:Clip=Rise","set:In=3","set:Out=7","set:Frame size=Same as the view",
          "mem:before","x:capture"]
pose = ["set:GLB and PNG output=Current pose only","set:Snapshot size=Same as the view"]
log = session("motion",movie,[*frames,"snap:settings.png",*save("motion","range.png"),"mem:after",
    *save("motion","animation.glb"), *pose, "x:frame:3","x:capture",*save("motion","first.png"),
    "x:frame:7", "x:capture",*save("motion","last.png"), *save("motion","pose.glb")],"gltf")
path = root/"motion"
assert "Clip 2" in log and "5 frames at" in log and "Saved 5 PNG frames" in log, log
files = [path/"range.png"]+[path/f"range_{i:04}.png" for i in range(2,6)]
assert set(path.glob("range*.png"))==set(files) and len(files)==5
rendered = [png(p) for p in files]
assert len({im.size for im in rendered})==1 and ("%d × %d px"%rendered[0].size) in log
assert len({im.tobytes() for im in rendered})==5
for name,index in (("first",0),("last",-1)):
    still = png(path/(name+".png"))
    assert still.size==rendered[index].size
    a,b = still.getchannel("A").getbbox(),rendered[index].getchannel("A").getbbox()
    assert max(abs(i-j) for i,j in zip(a,b))<=2,(a,b)
    if still.size==rendered[index].size:
        assert all(not band.getbbox() for band in ImageChops.difference(still,rendered[index]).split())
assert glb(path/"animation.glb")["animations"]
assert not glb(path/"pose.glb").get("animations")

protected = root/"taken_0003.png"
protected.write_bytes(b"existing")
log = session("blocked",movie,[*frames,*save("","taken.png"),"expect:dirty=1"],"gltf")
assert list(root.glob("taken*"))==[protected] and protected.read_bytes()==b"existing"
assert "Cannot create taken_0003.png" in log
log = session("cancel",movie, [*review,"set:Frame size=3840 × 2160","mem:start",
    *[step for i in range(3) for step in ("saveas:"+str(root/f"cancel/interrupt{i}.png"),"wait:100",
       "cancel","waitjob","mem:cancelled"+str(i))],
    *pose,*save("cancel","retry.png"),"mem:retry"], "gltf")
assert log.count("cancel requested")==3 and not list((root/"cancel").glob("interrupt*")), log
assert not list(root.rglob(".pluto-save-*"))
png(root/"cancel/retry.png")
print("PASS alpha, size, background, second clip endpoints, exact frame count, pose GLB, conflicts and retry")
