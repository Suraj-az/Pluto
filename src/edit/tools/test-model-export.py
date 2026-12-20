"""Build a textured triangle and check the exported geometry and companion set."""
import base64
from hashlib import sha256
from io import BytesIO
import json, os, struct
from PIL import Image
from text_checks import session, root, save


def png(rgb):
    stream = BytesIO()
    Image.new("RGB", (3, 2), rgb).save(stream,"PNG")
    return stream.getvalue()


def uri(mime, payload):
    return "data:"+mime+";base64,"+base64.b64encode(payload).decode()


red, green = png("red"), png("green")
replacement = root/"chosen.png"
replacement.write_bytes(green)
bad = root/"bad.png"
bad.write_bytes(b"invalid")
geo = struct.pack("<15f3H", 0,0,0, 1,0,0, 0,2,0, 0,0, 1,0, 0,1, 0,1,2)
model = {
    "asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
    "buffers":[{"uri":uri("application/octet-stream",geo),"byteLength":len(geo)}],
    "bufferViews":[{"buffer":0,"byteOffset":offset,"byteLength":size} for offset,size in [(0,36),(36,24),(60,6)]],
    "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,2,0]},
                 {"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"},
                 {"bufferView":2,"componentType":5123,"count":3,"type":"SCALAR"}],
    "textures":[{"source":0}],"materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}],
    "meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"material":0}]}]
}


def fixture(source):
    return json.dumps(dict(model, images=[{"uri":source}])).encode()


def decode(file):
    data = file.read_bytes()
    n, = struct.unpack_from("<I",data,12)
    doc = json.loads(data[20:20+n])
    buf = data[28+n:]
    def view(i):
        v = doc["bufferViews"][i]
        start = v.get("byteOffset",0)
        return buf[start:start+v["byteLength"]]
    prim = doc["meshes"][0]["primitives"][0]
    def vector(attr):
        return view(doc["accessors"][prim["attributes"][attr]]["bufferView"])
    assert vector("POSITION") == geo[:36]
    assert vector("TEXCOORD_0") == geo[36:60]
    images = [view(img["bufferView"]) for img in doc.get("images",[])]
    return images


def obj(folder, stem, image):
    file = folder/(stem+".obj")
    lines = file.read_text().splitlines()
    assert "mtllib "+stem+".mtl" in lines
    assert [tuple(map(float,l.split()[1:3])) for l in lines if l.startswith("vt ")]==[(0,1),(1,1),(0,0)], lines
    material = (folder/(stem+".mtl")).read_text()
    path = folder/(stem+"_tex0.png")
    if image:
        assert path.read_bytes() == image and "map_Kd "+path.name in material
    else:
        assert not path.exists() and "map_Kd" not in material
    assert str(root) not in material
    print("verified",file.name,sha256(file.read_bytes()).hexdigest())


def stl(path):
    data = path.read_bytes()
    assert len(data)==134 and struct.unpack_from("<I",data,80)==(1,)
    assert struct.unpack_from("<9f",data,96)==(0,0,0, 1,0,0, 0,0,2)


review = ["press:Review export","set:Compare formats=OBJ","x:manifest"]
known, missing = fixture(uri("image/png",red)), fixture("unavailable.png")
log = session("source", known, [*review,"snap:review.png",*save("source","mesh.glb")], "gltf")
assert "3 files" in log
embedded = (root/"source/mesh.glb").read_bytes()
assert decode(root/"source/mesh.glb")==[red]
log = session("embedded", embedded, [*review,*save("embedded","result.obj"),*save("embedded","mesh.stl"),
                                    *save("embedded","again.glb")],"glb")
obj(root/"embedded","result",red)
stl(root/"embedded/mesh.stl")
assert decode(root/"embedded/again.glb")==[red]
assert "Saved 3 files together" in log

log = session("missing",missing,[*review,"snap:missing.png",*save("missing","original.obj"),
    *save("missing","original.glb"), *save("missing","original.stl"),
    "x:relink "+str(bad),"waitjob","expect:dirty=0","x:relink "+str(replacement),"waitjob","expect:dirty=1",
    "x:manifest","undo","x:manifest","expect:dirty=0","redo","x:manifest",*save("missing","linked.obj"),
    *save("missing","linked.glb")],"gltf")
assert "1 missing or unsupported" in log and "1 replacement texture" in log, log
obj(root/"missing","original",None)
obj(root/"missing","linked",green)
assert decode(root/"missing/original.glb")==[]
assert decode(root/"missing/linked.glb")==[green]
stl(root/"missing/original.stl")
assert replacement.read_bytes()==green

for collision in ["existing.mtl","existing_tex0.png"]:
    out = root/("out-"+collision)
    out.mkdir()
    protected = out/collision
    protected.write_bytes(b"belongs to someone else")
    log = session("blocked-"+collision, embedded, ["set:Width=5",*save(out.name,"existing.obj"),
        "expect:dirty=1",*save(out.name,"safe.obj"),"expect:dirty=0"],"glb")
    assert protected.read_bytes()==b"belongs to someone else"
    assert "Cannot create "+collision in log, log
    assert list(out.glob("existing*"))==[protected]
    assert not list(out.glob(".pluto-save-*"))
    obj(out,"safe",red)
session("cancel", embedded, ["set:Width=2","answer:cancel",*save("cancel","stop.obj"),"expect:dirty=1"],"glb")
assert not list((root/"cancel").glob("stop*"))
os.environ["PLUTO_TEST_STOP_AFTER_COMPANION"] = "1"
try:
    log = session("rollback", embedded, ["set:Height=3",*save("rollback","model.obj"),"expect:dirty=1"],"glb")
    assert "save started" in log and not list((root/"rollback").glob("model*"))
finally:
    del os.environ["PLUTO_TEST_STOP_AFTER_COMPANION"]
print("PASS OBJ material and texture collision safety, relink and undo, GLB buffers, UVs and STL")
