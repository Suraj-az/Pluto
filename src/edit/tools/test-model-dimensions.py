"""Verify dimensions with independent OBJ, STL, PLY and glTF readers."""
from base64 import b64decode
from hashlib import sha256
from math import isclose
from pathlib import Path
import json, re, struct
from text_checks import root, session, save

box = b"""v 0 0 0
v 10 0 0
v 10 20 0
v 0 20 0
v 0 0 30
v 10 0 30
v 10 20 30
v 0 20 30
f 4 3 2 1
f 5 6 7 8
f 1 2 6 5
f 2 3 7 6
f 3 4 8 7
f 4 1 5 8
"""


def geometry(file):
    data = file.read_bytes()
    print(file.name, sha256(data).hexdigest())
    if file.suffix == ".obj":
        return [tuple(map(float, l.split()[1:4])) for l in data.splitlines() if l.startswith(b"v ")]
    if file.suffix == ".stl":
        size, = struct.unpack_from("<I", data, 80)
        assert len(data) == 84 + size*50
        points = [struct.unpack_from("<3f", data, 96 + i*50 + j*12) for i in range(size) for j in range(3)]
        return [(x,z,-y) for x,y,z in points]  # Convert native Z-up records to editor axes
    if file.suffix == ".ply":
        header, binary = data.split(b"end_header\n")
        n = int(re.search(rb"element vertex (\d+)", header)[1])
        stride = header.split(b"element face")[0].count(b"property float ")*4
        return [struct.unpack_from("<3f", binary, i*stride) for i in range(n)]
    if file.suffix == ".glb":
        magic, version, length, n, code = struct.unpack_from("<4sIII4s",data)
        assert (magic, version, length, code) == (b"glTF",2,len(data),b"JSON")
        doc = json.loads(data[20:20+n])
        binary = data[28+n:]
    else:
        doc = json.loads(data)
        binary = b64decode(doc["buffers"][0]["uri"].split(",")[1])
    ref = doc["meshes"][0]["primitives"][0]["attributes"]["POSITION"]
    acc = doc["accessors"][ref]
    view = doc["bufferViews"][acc["bufferView"]]
    start = view.get("byteOffset",0) + acc.get("byteOffset",0)
    assert acc["componentType"] == 5126 and acc["type"] == "VEC3"
    points = [struct.unpack_from("<3f", binary, start+i*view.get("byteStride",12)) for i in range(acc["count"])]
    close(acc["min"], map(min,zip(*points)))
    close(acc["max"], map(max,zip(*points)))
    return points


def close(values, reference):
    values, reference = tuple(values), tuple(reference)
    assert len(values)==len(reference)==3
    assert all(isclose(float(a),b,abs_tol=1e-8,rel_tol=2e-5) for a,b in zip(values,reference)), (values,reference)


def dims(log):
    return re.findall(r"dimensions ([0-9.e+-]+) ([0-9.e+-]+) ([0-9.e+-]+) (\S+) scale", log)


def check(file, expected):
    points = geometry(file)
    close([max(v)-min(v) for v in zip(*points)],expected)


# Presets are relative, and just navigating the list must never resize the file.
presets = [("Half size", .5), ("Double size", 2), ("One tenth", .1), ("Ten times", 10),
           ("One thousandth", .001), ("One thousand times", 1000), ("25.4 times", 25.4)]
steps = ["set:File units=mm", "testsize:780,550", "describe:all", "walk"]
for label, factor in presets:
    steps += ["set:Scale relative to current size=" + label, "expect:dirty=0", "press:Apply scale",
              "x:dimensions", "undo", "expect:dirty=0"]
steps += ["press:Apply scale", "press:Apply scale", "x:dimensions", "press:Reset transforms", "x:dimensions"]
values = dims(session("presets", box, steps, "obj"))
expected = [factor for _, factor in presets] + [25.4 ** 2, 1]
assert len(values) == len(expected), values
for row, factor in zip(values, expected):
    close(row[:3], [n * factor for n in (10, 20, 30)])

formats = ("obj","stl","glb","gltf","ply")
log = session("box", box, ["x:dimensions","snap:unknown.png","set:File units=mm","x:dimensions",
    "set:Width=25.4","x:dimensions","set:Measure in=in","x:dimensions","snap:inches.png",
    "set:Height=4","x:dimensions","x:rotx","x:dimensions","undo","x:dimensions","redo","x:dimensions",
    "x:center","x:ground","x:dimensions","mem:resized",
    *[step for fmt in formats for step in save("box","scaled."+fmt)]], "obj")
assert "dimensions unavailable" in log, log
actual = dims(log)
assert len(actual)==8, actual
for v, expected in zip(actual, [(10,20,30),(25.4,50.8,76.2),(1,2,3),(2,4,6),(2,6,4),(2,4,6),(2,6,4),(2,6,4)]):
    close(v[:3],expected)
for fmt in formats:
    f = root/"box"/("scaled."+fmt)
    check(f, (.0508,.1524,.1016) if fmt in ("glb","gltf") else (50.8,152.4,101.6))
    assert min(p[1] for p in geometry(f)) >= -1e-7

for fmt in ("obj","stl","glb"):
    log = session("reopen-"+fmt, (root/"box"/("scaled."+fmt)).read_bytes(),
                  [*(["set:File units=mm"] if fmt!="glb" else []),"set:Measure in=in","x:dimensions",
                   "set:Depth=2","x:dimensions","undo","x:dimensions","expect:dirty=0"], fmt)
    actual = dims(log)
    assert len(actual)==3 and all(v[3]=="in" for v in actual), log
    for v, expected in zip(actual, [(2,6,4),(1,3,2),(2,6,4)]): close(v[:3], expected)

bad = ["0","-23","12.3.4","NaN","infinity","1e999","123mm","1e-48","1e32"]
log = session("invalid", box, ["set:File units=in", *["set:Width="+b for b in bad], "x:dimensions",
    "expect:dirty=0","set:Width=1,5","x:dimensions","press:Reset transforms","x:dimensions","undo","x:dimensions",
    *save("invalid","inch.glb")], "obj")
assert len(dims(log))==4, log
for v, expected in zip(dims(log),[(10,20,30),(1.5,3,4.5),(10,20,30),(1.5,3,4.5)]): close(v[:3],expected)
check(root/"invalid/inch.glb",(.0381,.0762,.1143))
flat = b"v 0 0 0\nv 4 0 0\nv 0 2 0\nf 1 2 3\n"
log = session("flat", flat, ["set:File units=cm","set:Depth=4","expect:dirty=0","set:Width=8",
    "x:dimensions","theme:light","testsize:820,580","snap:flat.png",*save("flat","twice.stl")], "obj")
assert "axis is flat" in log
close(dims(log)[0][:3], (8,4,0))
check(root/"flat/twice.stl",(8,4,0))

animated = Path(__file__).resolve().parents[3]/"testdata/model/external/gltf/AnimatedMorphCube/AnimatedMorphCube.glb"
if animated.exists():
    log = session("pose", animated.read_bytes(), ["press:Measure this pose","waitjob","x:dimensions",
        "set:Width=3","x:dimensions","x:frame:2","x:dimensions","press:Measure this pose","waitjob","x:dimensions",
        *save("pose","posed.stl")], "glb")
    assert len(dims(log))==3 and "dimensions unavailable" in log, log
    assert isclose(float(dims(log)[1][0]),3.)
    check(root/"pose/posed.stl", tuple(map(float,dims(log)[2][:3])))
else:
    print("SKIP optional AnimatedMorphCube fixture")
print("PASS unit selection, exact linked dimensions, independent readers, undo, rotation and flat geometry")
