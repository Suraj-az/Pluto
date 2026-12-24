"""OFF, 3D Studio, glTF and COLLADA models made here from known shapes: triangles, size, colours, placement, damaged and hostile files. Then the same
tools on every model: lengths between two points, parts on their own, and COLLADA as text. usage: test-models.py <Pluto.exe> <new work folder>"""
import argparse, concurrent.futures, json, math, os, re, struct, subprocess, sys, threading, time
from pathlib import Path
from PIL import Image

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:900] for m in more]), flush=True)
        if not ok: failed.append(name)

env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "PLUTO_TEST_LINKS": str(work / "links.txt"), "PLUTO_TEST_PICK_FOLDER": str(work / "pics/a/b/c")}
class Shown:
    """what the preview said about a file, and its picture"""
    def __init__(self, path, script=""):
        png = path.with_name(path.name + ".png"); steps = "wait:150;action:info.toggle;info" + (";" + script if script else ""); t = time.monotonic()
        try: r = subprocess.run([str(exe), "--snap", str(path), str(png), "--script", steps], capture_output=True, timeout=50, env=env); self.out = r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace"); self.rc = r.returncode
        except subprocess.TimeoutExpired: self.out, self.rc = "timeout", -1
        self.seconds = time.monotonic() - t; m = re.search(r"previewer=(\S+)", self.out); self.by = m and m[1]; self.png = png
        self.rows = {}
        for k, v in re.findall(r"^\s*info   (.+?) = (.*?)(?:  \(mono\).*)?$", self.out, re.M): self.rows.setdefault(k, []).append(v.strip())
    def row(self, k, i=-1): return self.rows.get(k, [None])[i if self.rows.get(k) else 0]
    def size(self): v = self.row("Size (W × H × D)"); return [float(x.replace(",", "")) for x in re.findall(r"[\d.,]+(?:e[-+]\d+)?", v)[:3]] if v else None
    def triangles(self): v = self.row("Triangles"); return v and int(v.replace(",", ""))
def save(name, data): p = work / name; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data if isinstance(data, bytes) else data.encode()); return p
def thumb(p, px=256):
    o = p.with_name(p.name + ".thumb.png"); subprocess.run([str(exe), "--thumb", str(p), str(o), "--px", str(px)], capture_output=True, timeout=50, env=env); return Image.open(o).convert("RGB") if o.exists() else None
def colours(im):
    """how much of the picture is clearly red, green, blue"""
    px = list(im.getdata()); hit = lambda f: sum(map(f, px)) / len(px)
    return [round(hit(lambda c, i=i: c[i] > 70 and all(c[i] > 1.7 * c[j] for j in range(3) if j != i)), 3) for i in range(3)]
close = lambda got, want, by=.01: got is not None and len(got) == len(want) and all(abs(g - w) <= max(abs(w) * by, 1e-6) for g, w in zip(got, want))
def model(name, data, triangles, size, by=.01, script="", **rows):
    s = Shown(save(name, data), script); ok = s.by == "model.d3d" and s.triangles() == triangles and close(s.size(), size, by) and all((s.row(k.replace("_", " ")) or "").find(v) >= 0 for k, v in rows.items())
    check(name, ok, s.by, s.triangles(), s.size(), {k: s.row(k.replace("_", " ")) for k in rows}, "" if s.by else s.out); return s

V = [(x, y, z) for z in (0, 4) for y in (0, 2) for x in (0, 1)]                      # 1 wide, 2 high, 4 deep
Q = [(0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)]
lines = lambda rows: "\n".join(" ".join(map(str, r)) for r in rows) + "\n"
off = lambda head="OFF", v=V, q=Q, vx="", fx=lambda i: "", counts=None: f"{head}\n{counts or f'{len(v)} {len(q)} 0'}\n" + "".join(" ".join(map(str, p)) + vx + "\n" for p in v) + "".join(f"{len(f)} " + " ".join(map(str, f)) + fx(i) + "\n" for i, f in enumerate(q))

def offs():
    jobs = [
        lambda: model("box.off", off(), 12, (1, 2, 4), Format="OFF", Units="Not stated"),
        lambda: model("no word.off", "# made by hand\n3 1 0\n0 0 0\n1 0 0 # corner\n\n0 1 0\n3 0 1 2\n", 1, (1, 1, 0)),
        lambda: model("six sides.off", off(v=[(round(math.cos(i * math.pi / 3), 6), round(math.sin(i * math.pi / 3), 6), 0) for i in range(6)], q=[range(6)]), 4, (2, 1.732, 0)),
        lambda: model("hollow side.off", off(v=[(0, 0, 0), (4, 0, 0), (4, 4, 0), (2, 1, 0), (0, 4, 0)], q=[range(5)]), 3, (4, 4, 0)),
        lambda: model("binary.off", b"OFF BINARY\n" + struct.pack(">3i", 8, 6, 0) + b"".join(struct.pack(">3f", *p) for p in V) + b"".join(struct.pack(">6i", 4, *f, 0) for f in Q), 12, (1, 2, 4)),
        lambda: model("wrong corners.off", off(q=Q + [(0, 1, 99), (0, -5, 2)]), 12, (1, 2, 4), Left_out="2 faces"),
        lambda: model("points.off", off(q=Q + [(0,), (0, 1)]), 12, (1, 2, 4), Not_shown="2 points and lines"),
        lambda: model("nan.off", off(v=V + [("nan", 0, 0), ("1e39", 0, 0)], q=Q + [(0, 1, 9)]), 12, (1, 2, 4), Left_out="1 face"),
    ]
    list(pool.map(lambda j: j(), jobs))
    for name, data in (("red corners", off("COFF", vx=" 1 0 0 1")), ("green sides", off(fx=lambda i: " 0 200 0")), ("blue sides", off(fx=lambda i: " 0.0 0.0 1.0"))):
        im = thumb(save(name + ".off", data)); c = im and colours(im); want = ["red", "green", "blue"].index(name.split()[0]); check(name + ".off", c and c[want] > .08 and sum(c) - c[want] < .01, c)
    whole = off()
    for name, data in (("cut.off", whole[:60]), ("empty.off", b""), ("only a word.off", "OFF\n"), ("too many.off", "OFF\n2000000000 2000000000 0\n0 0 0\n"), ("no faces.off", off(q=[])), ("noise.off", bytes(range(256)) * 40)):
        s = Shown(save(name, data)); check(name + " is refused quietly", s.rc in (0, 1) and s.by != "model.d3d" and s.seconds < 15, s.rc, s.by, s.out)
    # the same surface as OBJ: the same numbers and the same picture
    n = 90; P = [(x / 10, round(math.sin(x / 9) * math.cos(y / 7), 5), y / 10) for y in range(n) for x in range(n)]; F = [(y * n + x, (y + 1) * n + x, (y + 1) * n + x + 1, y * n + x + 1) for y in range(n - 1) for x in range(n - 1)]
    o = model("hills.off", off(v=P, q=F), 2 * (n - 1) ** 2, (8.9, 2, 8.9), .02); obj = save("hills.obj", "".join("v %s %s %s\n" % p for p in P) + "".join("f %d %d %d %d\n" % tuple(i + 1 for i in f) for f in F)); b = Shown(obj)
    x, y = thumb(o.png.with_name("hills.off")), thumb(obj); far = max(abs(p - q) for m, k in zip(x.getdata(), y.getdata()) for p, q in zip(m, k)) if x and y else None
    check("the same as OBJ", b.triangles() == o.triangles() and b.size() == o.size() and far is not None and far <= 40, b.triangles(), b.size(), o.size(), far)

chunk = lambda i, d: struct.pack("<HI", i, len(d) + 6) + d
def tds(objects, materials=(), extra=b""):
    """objects: (name, corners, triangles, material, hidden); corners as 3D Studio has them, Z up"""
    m = b"".join(chunk(0xAFFF, chunk(0xA000, n.encode() + b"\0") + chunk(0xA020, chunk(0x0011, bytes(c)))) for n, c in materials)
    o = b""
    for name, v, t, mat, hidden in objects:
        faces = struct.pack("<H", len(t)) + b"".join(struct.pack("<4H", *f, 0) for f in t) + (chunk(0x4130, mat.encode() + b"\0" + struct.pack(f"<H{len(t)}H", len(t), *range(len(t)))) if mat else b"")
        o += chunk(0x4000, name.encode() + b"\0" + (chunk(0x4010, b"") if hidden else b"") + chunk(0x4100, chunk(0x4110, struct.pack("<H", len(v)) + b"".join(struct.pack("<3f", *p) for p in v)) + chunk(0x4120, faces)))
    return chunk(0x4D4D, chunk(0x0002, struct.pack("<I", 3)) + chunk(0x3D3D, m + o) + extra)
T = [t for f in Q for t in ((f[0], f[1], f[2]), (f[0], f[2], f[3]))]
def studio():
    up = [(x, z, y) for x, y, z in V]; right = [(x + 5, y, z) for x, y, z in up]          # 1 wide, 4 deep, 2 high
    model("two boxes.3ds", tds([("One", up, T, None, False), ("Two", right, T, None, False)]), 24, (6, 2, 4), Up_axis="Z up", Format="version 3", Two="1.00")
    model("hidden box.3ds", tds([("One", up, T, None, False), ("Two", right, T, None, True)]), 12, (1, 2, 4), Hidden="1 object")
    model("wrong corner.3ds", tds([("One", up, T + [(0, 1, 900)], None, False)]), 12, (1, 2, 4), Left_out="1 triangle")
    im = thumb(save("green.3ds", tds([("One", up, T, "leaf", False)], [("leaf", (0, 220, 0))]))); c = im and colours(im); check("green.3ds", c and c[1] > .08 and c[0] + c[2] < .01, c)
    whole = tds([("One", up, T, None, False)])
    s = Shown(save("cut.3ds", whole[:200])); check("cut.3ds says so", s.rc == 0 and (s.by != "model.d3d" or s.row("Damaged")), s.by, s.out)
    for name, data in (("empty.3ds", b""), ("head only.3ds", whole[:6]), ("long chunk.3ds", b"\x4d\x4d\xff\xff\xff\xff\x3d\x3d\xff\xff\xff\xff" + bytes(50)), ("noise.3ds", bytes(range(256)) * 40), ("itself.3ds", struct.pack("<HI", 0x4D4D, 0) * 40)):
        s = Shown(save(name, data)); check(name + " is refused quietly", s.rc in (0, 1) and s.by != "model.d3d" and s.seconds < 15, s.rc, s.by, s.out)

def gltf():
    """glTF whose numbers don't fit the data that is there: refused, or drawn without the wrong part"""
    f = lambda *n: struct.pack(f"<{len(n)}f", *n); tri = f(0, 0, 0, 1, 0, 0, 0, 2, 0); F, U = 5126, 5125
    view = lambda at, size, **k: dict(buffer=0, byteOffset=at, byteLength=size, **k); acc = lambda n, t="VEC3", c=F, v=0, **k: dict({} if v is None else dict(bufferView=v), componentType=c, type=t, count=n, **k)
    def glb(b, views, accessors, indices=None, node=None, prim=None, **more):
        j = json.dumps(dict(asset=dict(version="2.0"), scene=0, scenes=[dict(nodes=[0])], nodes=[dict(mesh=0, **(node or {}))], meshes=[dict(primitives=[dict(dict(attributes=dict(POSITION=0)), **(dict(indices=indices) if indices else {}), **(prim or {}))])],
                            buffers=[dict(byteLength=len(b))], bufferViews=views, accessors=accessors, **more)).encode(); j += b" " * (-len(j) % 4); b += bytes(-len(b) % 4)
        return struct.pack("<4s2I", b"glTF", 2, 28 + len(j) + len(b)) + struct.pack("<I4s", len(j), b"JSON") + j + struct.pack("<I4s", len(b), b"BIN\0") + b
    plain = view(0, 36); sparse = lambda n, v=0, **k: acc(3, v=v, sparse=dict(count=n, indices=dict(bufferView=1, componentType=U), values=dict(bufferView=2)), **k)
    loose = b"".join(tri[i * 12:i * 12 + 12] + bytes(12 * (i < 2)) for i in range(3))   # 24 bytes apart, nothing after the last
    three = tri + struct.pack("<3I", 0, 1, 2); far = struct.pack("<I", 0x7FFFFFFF // 12); on = lambda *a: [plain, view(36, 12), *a]
    moving = lambda times, n=3, m=3, **k: glb(tri + f(*times) + f(*[0] * 9), [plain, view(36, 12), view(48, 36)], [acc(3), acc(n, "SCALAR", v=1), acc(m, v=2)], animations=[dict(samplers=[dict(input=1, output=2, **k)], channels=[dict(sampler=0, target=dict(node=0, path="translation"))])])
    skin = lambda **m: glb(tri + bytes(12) + f(*[1, 0, 0, 0] * 3) + f(*[1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]), [plain, view(36, 12), view(48, 48), view(96, 64)], [acc(3), acc(3, "VEC4", 5121, 1), acc(3, "VEC4", v=2), {**acc(1, "MAT4", v=3), **m}],
                           node=dict(skin=0), prim=dict(attributes=dict(POSITION=0, JOINTS_0=1, WEIGHTS_0=2)), skins=[dict(joints=[0], inverseBindMatrices=3)])
    good = {"plain": glb(tri, [plain], [acc(3)]), "indexed": glb(three, on(), [acc(3), acc(3, "SCALAR", U, 1)], 1), "apart": glb(loose, [view(0, 60, byteStride=24)], [acc(3)]),
            "corrected": glb(tri[:24] + f(0, 9, 0) + struct.pack("<I", 2) + tri[24:], [plain, view(36, 4), view(40, 12)], [sparse(1)]),
            "apart and corrected": glb(loose[:48] + f(9, 9, 9) + struct.pack("<2I", 0, 2) + tri[:12] + tri[24:], [view(0, 60, byteStride=24), view(60, 8), view(68, 24)], [sparse(2)]),
            "only corrections": glb(struct.pack("<2I", 1, 2) + tri[12:], [plain, view(0, 8), view(8, 24)], [sparse(2, None)]),
            "moving": moving((0, 1, 2)), "skinned": skin(), "wrong correction": glb(tri + far + f(1, 2, 3), [plain, view(36, 4), view(40, 12)], [sparse(1)]),
            "times that are none": moving((0, 1, math.nan)), "only such times": moving([math.nan] * 3), "too many times": moving((0, 1, 2), 300000000), "too few places": moving((0, 1, 2), m=2),
            "short matrices": skin(type="SCALAR"), "matrices outside": skin(byteOffset=2000000000),
            "picture outside": glb(tri, [plain, view(4000000000, 4000000000)], [acc(3)], images=[dict(bufferView=1, mimeType="image/png")], textures=[dict(source=0)], materials=[dict(pbrMetallicRoughness=dict(baseColorTexture=dict(index=0)))], prim=dict(material=0)),
            "target outside": glb(tri, [plain], [acc(3), acc(3, byteOffset=2000000000)], prim=dict(targets=[dict(POSITION=1)]))}
    bad = {"count": glb(tri, [plain], [acc(30000000)]), "offset": glb(tri, [plain], [acc(3, byteOffset=2000000000)]), "place": glb(tri, [view(3000000000, 36)], [acc(3)]), "length": glb(tri, [view(0, 3000000000)], [acc(200000000)]),
           "step": glb(tri, [view(0, 36, byteStride=1000000000)], [acc(3)]), "corrections": glb(tri + far + f(1, 2, 3), [plain, view(36, 4), view(40, 12)], [sparse(500000000)]), "nothing but a count": glb(tri, on(view(36, 12)), [sparse(1, None) | dict(count=2 ** 40)]),
           "corners": glb(three, on(), [acc(3), acc(300000000, "SCALAR", U, 1)], 1), "corner": glb(tri + struct.pack("<3I", 0, 1, 4000000000), on(), [acc(3), acc(3, "SCALAR", U, 1)], 1)}
    def ok(name): model(name + ".glb", good[name], 1, (1, 2, 0), by=1e-4)
    def refused(name): s = Shown(save("wrong " + name + ".glb", bad[name])); check("wrong " + name + ".glb is refused quietly", s.rc in (0, 1) and s.by not in (None, "model.d3d") and s.seconds < 15, s.rc, s.by, s.out)
    list(pool.map(ok, good)); list(pool.map(refused, bad))

GEO = lambda i="box", mat=' material="m"': f'<geometry id="{i}" name="{i} mesh"><mesh><source id="{i}-p"><float_array id="{i}-a" count="24">{" ".join(str(c) for p in V for c in p)}</float_array><technique_common><accessor source="#{i}-a" count="8" stride="3"><param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/></accessor></technique_common></source><vertices id="{i}-v"><input semantic="POSITION" source="#{i}-p"/></vertices><polylist count="6"{mat}><input semantic="VERTEX" source="#{i}-v" offset="0"/><vcount>4 4 4 4 4 4</vcount><p>{" ".join(str(c) for f in Q for c in f)}</p></polylist></mesh></geometry>'
def dae(scene, up="Y_UP", geo=None, unit='<unit name="centimeter" meter="0.01"/>', head="", nodes="", effects="", materials="", images="", root='xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1"'):
    return f'<?xml version="1.0" encoding="utf-8"?>{head}<COLLADA {root}><asset>{unit}<up_axis>{up}</up_axis></asset>{images}<library_effects>{effects}</library_effects><library_materials>{materials}</library_materials><library_geometries>{GEO() if geo is None else geo}</library_geometries><library_nodes>{nodes}</library_nodes><library_visual_scenes><visual_scene id="s">{scene}</visual_scene></library_visual_scenes><scene><instance_visual_scene url="#s"/></scene></COLLADA>'
USE = '<instance_geometry url="#box"/>'
N = lambda inner, xf="", name="": f'<node{f" name={chr(34)}{name}{chr(34)}" if name else ""}>{xf}{inner}</node>'
def collada():
    paint = lambda rgb: dict(effects=f'<effect id="e"><profile_COMMON><technique sid="c"><lambert><diffuse><color>{rgb} 1</color></diffuse></lambert></technique></profile_COMMON></effect>', materials='<material id="red"><instance_effect url="#e"/></material>')
    bound = '<instance_geometry url="#box"><bind_material><technique_common><instance_material symbol="m" target="#red"/></technique_common></bind_material></instance_geometry>'
    ring = '<node id="a"><instance_geometry url="#box"/><instance_node url="#b"/></node><node id="b"><instance_node url="#a"/></node>'
    commas = dae(N(USE, "<translate>1,5 0,5 0,25</translate>")).replace("0 0 0 1 0 0 0 2 0", "0,0 0 0 1,0 0 0 0,0 2,0 0,0")
    jobs = [
        lambda: model("y up.dae", dae(N(USE)), 12, (1, 2, 4), Units="centimet", Up_axis="Y up"),
        lambda: model("z up.dae", dae(N(USE), "Z_UP"), 12, (1, 4, 2), Up_axis="Z up"),
        lambda: model("x up.dae", dae(N(USE), "X_UP"), 12, (2, 1, 4), Up_axis="X up"),
        lambda: model("inches.dae", dae(N(USE), unit='<unit name="inch" meter="0.0254"/>'), 12, (1, 2, 4), Units="inch"),
        lambda: model("no unit.dae", dae(N(USE), unit=""), 12, (1, 2, 4)),
        lambda: model("stretched.dae", dae(N(N(USE, "<scale>2 1 0.5</scale>"), "<scale>3 3 3</scale>")), 12, (6, 6, 6)),
        lambda: model("turned.dae", dae(N(USE, "<rotate>0 0 1 90</rotate>")), 12, (2, 1, 4)),
        lambda: model("matrix.dae", dae(N(USE, "<matrix>0 0 1 10 0 1 0 0 -1 0 0 0 0 0 0 1</matrix>") + N(USE)), 24, (14, 2, 5)),
        lambda: model("leaning.dae", dae(N(USE, "<skew>45 0 1 0 1 0 0</skew>")), 12, (3, 2, 4)),
        lambda: model("again and again.dae", dae(N('<instance_node url="#pair"/>') + N('<instance_node url="#pair"/>', "<translate>0 0 10</translate>"), nodes='<node id="pair">' + USE + N(USE, "<translate>3 0 0</translate>") + "</node>"), 48, (4, 2, 14)),
        lambda: model("missing material.dae", dae(N(bound)), 12, (1, 2, 4)),
        lambda: model("commas.dae", commas, 12, (1, 2, 4)),
        lambda: model("wide letters.dae", dae(N(USE)).replace("utf-8", "utf-16").encode("utf-16"), 12, (1, 2, 4)),
        lambda: model("elsewhere.dae", dae(N(USE) + N('<instance_geometry url="other.dae#box"/>')), 12, (1, 2, 4), In_other_files="1 part"),
        lambda: model("newer.dae", dae(N(USE), root='xmlns="http://www.collada.org/2008/03/COLLADASchema" version="1.5.0"'), 12, (1, 2, 4), Format="1.5"),
    ]
    list(pool.map(lambda j: j(), jobs))
    s = Shown(save("ring.dae", dae(N('<instance_node url="#a"/>'), nodes=ring))); check("a node inside itself ends", s.by == "model.d3d" and s.seconds < 15, s.by, s.seconds)
    im = thumb(save("red.dae", dae(N(bound), **paint("0.9 0 0")))); c = im and colours(im); check("red.dae", c and c[0] > .08 and c[1] + c[2] < .01, c)
    rig = dae(N(N("", "<translate>0 1 0</translate>")).replace("<node>", '<node type="JOINT" sid="j">'), geo="")
    bomb = '<!DOCTYPE COLLADA [' + "".join(f'<!ENTITY {chr(98 + i)} "{("&" + chr(97 + i) + ";") * 10}">' for i in range(9)) + '<!ENTITY a "0 0 0 ">]>'
    for name, data in (("only bones.dae", rig), ("other xml.dae", "<?xml version='1.0'?><shopping><milk/></shopping>"), ("cut.dae", dae(N(USE))[:700]), ("no scene.dae", dae("", geo=""))):
        s = Shown(save(name, data)); check(name + " opens as text", s.rc == 0 and s.by and s.by.startswith("docs."), s.rc, s.by, s.out)
    s = Shown(save("entities.dae", dae(N(USE), head=bomb).replace("0 0 0 1 0 0", "&j; 0 0 0 1 0 0"))); check("entities.dae is quick", s.rc == 0 and s.seconds < 15, s.rc, s.seconds)
    # a picture on another computer: named, not fetched
    tex = dict(images='<library_images><image id="i"><init_from>file://pluto-test.invalid/share/skin.png</init_from></image></library_images>', effects='<effect id="e"><profile_COMMON><newparam sid="f"><surface type="2D"><init_from>i</init_from></surface></newparam><newparam sid="t"><sampler2D><source>f</source></sampler2D></newparam><technique sid="c"><lambert><diffuse><texture texture="t" texcoord="U"/></diffuse></lambert></technique></profile_COMMON></effect>', materials='<material id="red"><instance_effect url="#e"/></material>')
    s = Shown(save("far picture.dae", dae(N(bound), **tex))); check("a picture on another computer", s.by == "model.d3d" and s.row("Missing") == "skin.png" and "pluto-test.invalid" in s.row("Expected at") and s.seconds < 8, s.by, s.row("Missing"), s.seconds)
    p = work / "y up.dae"; s = Shown(p, "menu:Show as text;rclick:300,300;wait:900;info;menu:Show as 3D model;rclick:300,300;wait:1500;info")
    check("COLLADA as text and back", p.exists() and len(s.rows.get("Triangles", [])) == 2 and re.search(r"docs\.|Lines = ", s.out), s.by, s.out[-1500:])

def files():
    """a model's pictures: where it says, somewhere near, and nowhere. Nothing is written next to it."""
    d = work / "files"; pic = lambda n, c: (n.parent.mkdir(parents=True, exist_ok=True), Image.new("RGB", (8, 8), c).save(n))
    pic(d / "here.png", (200, 0, 0)); pic(d / "textures" / "wall.png", (0, 200, 0))
    save("files/room.mtl", "".join(f"newmtl {n}\nKd 1 1 1\nmap_Kd {p}\n" for n, p in (("a", "here.png"), ("b", r"C:\pluto test nowhere\wall.png"), ("c", r"C:\pluto test nowhere\gone.png"))))
    parts = obj().split("o "); p = save("files/room.obj", "mtllib room.mtl\n" + "".join(f"o {b.replace(chr(10), chr(10) + 'usemtl ' + 'abc'[i] + chr(10), 1)}" for i, b in enumerate(parts[1:])))
    was = {f: f.read_bytes() for f in d.rglob("*") if f.is_file()}; s = Shown(p); now = {f: f.read_bytes() for f in d.rglob("*") if f.is_file() and f.name != "room.obj.png"}
    check("files a model uses", s.row("Textures", 0) and "2 files" in s.rows["Textures"] and s.row("Found elsewhere", 0) == "1, not where the model says" and s.rows.get("Missing") == ["gone.png"] and s.row("Expected at").endswith(r"nowhere\gone.png"), {k: s.rows.get(k) for k in ("Textures", "Found elsewhere", "Missing", "Expected at")}, s.out[-900:])
    check("nothing is written next to it", now == was, sorted(map(str, set(now) ^ set(was))))
    # one picture connected by hand: found again the next time, the model and everything else as before
    pic(work / "pics/a/b/c/lost.png", (0, 0, 200)); save("lost/one.mtl", "newmtl a\nKd 1 1 1\nmap_Kd C:\\pluto test nowhere\\lost.png\n")
    q = save("lost/one.obj", "mtllib one.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nusemtl a\nf 1/1 2/2 3/3 4/4\n"); same = q.read_bytes()
    a, b, c = Shown(q), Shown(q, "action:info.toggle;size:900,700;wait:400;key:L;wait:400;click:120,487;wait:1200;action:info.toggle;info"), Shown(q)
    check("a missing picture is connected only when asked, and remembered", a.rows.get("Missing") == ["lost.png"] and "Found elsewhere" in b.rows and "Missing" not in c.rows and "Found elsewhere" in c.rows and q.read_bytes() == same and len(list(q.parent.glob("*"))) == 3,
          a.rows.get("Missing"), b.out[-700:], c.rows.get("Missing"), [f.name for f in q.parent.glob("*")])

BOXES = [("Base", (0, 0, 0), (100, 40, 20)), ("Left post", (0, 40, 0), (20, 60, 20)), ("Right post", (80, 40, 0), (20, 60, 20))]
def obj(word="o"):
    o, n = "", 0
    for name, at, d in BOXES: o += f"{word} {name}\n" + "".join("v %g %g %g\n" % tuple(at[k] + (i >> k & 1) * d[k] for k in range(3)) for i in range(8)) + "".join("f " + " ".join(str(n + i + 1) for i in f) + "\n" for f in Q); n += 8
    return o
def tools():
    floats = lambda s: [float(x) for x in s.split(", ")]
    def lengths():
        s = Shown(save("measure.obj", obj()), "key:M;wait:100;click:380,250;wait:500;click:640,480;wait:500;info"); A, B = s.row("From"), s.row("To"); on = lambda p: any(all(at[k] - .05 <= p[k] <= at[k] + d[k] + .05 for k in range(3)) and any(min(abs(p[k] - at[k]), abs(p[k] - at[k] - d[k])) < .05 for k in range(3)) for _, at, d in BOXES)
        check("both points are on the model", A and B and on(floats(A)) and on(floats(B)), A, B, s.out[-1200:])
        got = float((s.row("Measured") or "0").split()[0]); check("the length between them", A and B and abs(got - math.dist(floats(A), floats(B))) < .03 and "file units" in s.row("Measured"), got, A, B)
        s = Shown(work / "measure.obj", "key:M;key:N;key:0;wait:900;key:ENTER;wait:200;ckey:UP;ckey:UP;wait:900;key:ENTER;wait:300;info;key:ESC;wait:100;info"); n = s.rows.get("Measured", [])
        check("with the keyboard", len(n) == 1 and s.rows.get("Parts shown", [""])[0] == "1 of 3", n, s.out[-1500:])
    def parts():
        s = Shown(save("groups.obj", obj("g")), "key:N;wait:60;info;key:N;key:N;wait:60;info;key:N;wait:60;info;skey:N;wait:60;info;key:A;wait:60;info"); r = s.rows
        check("parts one after another", r.get("Parts shown") == ["1 of 3"] * 3 and r.get("Size of those") == ["100.0 × 40.00 × 20.00 (file units)"] + ["20.00 × 60.00 × 20.00 (file units)"] * 2, r.get("Parts shown"), r.get("Size of those"), s.out[-1500:])
        check("names of the parts", all(n in r for n, *_ in BOXES), list(r))
        s = Shown(work / "groups.obj", "menu:Left post;rclick:20,20;wait:200;info;menu:Show all parts;rclick:20,20;wait:200;info"); check("a part in the menu", s.rows.get("Parts shown") == ["2 of 3"], s.rows.get("Parts shown"), s.out[-1500:])
        s = Shown(save("one.off", off()), "key:N;wait:60;info"); check("a model of one piece", "one piece" in s.out and not s.row("Parts shown"), s.out[-600:])
    before = {}
    list(pool.map(lambda j: j(), [lengths, parts])); check("the files are as they were", (work / "groups.obj").read_text() == obj("g") and (work / "measure.obj").read_text() == obj())

with concurrent.futures.ThreadPoolExecutor(5) as pool, concurrent.futures.ThreadPoolExecutor(4) as groups:
    for f in [groups.submit(g) for g in (offs, studio, gltf, collada, files, tools)]: f.result()
print(f"{len(failed)} failed" + "".join("\n  " + f for f in failed)); sys.exit(bool(failed))
