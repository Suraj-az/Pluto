"""Exports opened with an independent reader: shape, size, facing, normals, UVs, pictures and materials, and an honest list of what is lost.
Usage: python test-model-fidelity.py <private Pluto.exe> <new output folder>"""
import base64
from io import BytesIO
import json
import logging
import struct

import numpy as np
from PIL import Image
import trimesh

from text_checks import root, save, session


def png(colour):
    stream = BytesIO(); Image.new("RGB", (8, 4), colour).save(stream, "PNG"); return stream.getvalue()


logging.disable()   # trimesh reports the optional packages it does without
PICTURES = [png(c) for c in ("red", "#8080ff", "#40c0ff", "#ffffff")]


def lopsided_box():
    """24 corners with a normal each: 1 x 2 x 3, one corner pulled out so a mirrored or turned copy can't pass for the original"""
    box = trimesh.creation.box((1, 2, 3)); v, f = box.vertices[box.faces].reshape(-1, 3), np.arange(36).reshape(-1, 3)
    v = np.where((v == v.max(0)).all(1)[:, None], v + [.4, .3, .2], v); n = np.cross(v[f][:, 1] - v[f][:, 0], v[f][:, 2] - v[f][:, 0]); n /= np.linalg.norm(n, axis=1)[:, None]
    return v.astype("f4"), np.repeat(n, 3, 0).astype("f4"), np.stack([v[:, 0] + v[:, 2], v[:, 1] - v[:, 2]], 1).astype("f4"), f.astype("u2")


V, N, UV, F = lopsided_box()


def source(materials, second=True):
    parts = [(V, "VEC3"), (N, "VEC3"), (UV, "VEC2"), (UV * 3, "VEC2"), (F[:6].ravel(), "SCALAR"), (F[6:].ravel(), "SCALAR")]; data, views, accessors = b"", [], []
    for values, kind in parts:
        raw = values.tobytes(); views.append({"buffer": 0, "byteOffset": len(data), "byteLength": len(raw)}); data += raw + b"\0" * (-len(raw) % 4)
        accessors.append({"bufferView": len(views) - 1, "componentType": 5123 if kind == "SCALAR" else 5126, "count": len(values), "type": kind} | ({"min": V.min(0).tolist(), "max": V.max(0).tolist()} if values is V else {}))
    attributes = {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2} | ({"TEXCOORD_1": 3} if second else {}); uri = lambda mime, raw: f"data:{mime};base64," + base64.b64encode(raw).decode()
    return json.dumps({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}], "materials": materials,
        "extensionsUsed": ["KHR_texture_transform", "KHR_materials_unlit", "KHR_materials_emissive_strength"], "samplers": [{"wrapS": 33648, "wrapT": 33071}, {}],
        "images": [{"uri": uri("image/png", p)} for p in PICTURES], "textures": [{"source": 0, "sampler": 0}, {"source": 1, "sampler": 1}, {"source": 2, "sampler": 1}, {"source": 3, "sampler": 1}],
        "meshes": [{"primitives": [{"attributes": attributes, "indices": 4, "material": 0}, {"attributes": attributes, "indices": 5, "material": 1}]}],
        "buffers": [{"uri": uri("application/octet-stream", data), "byteLength": len(data)}], "bufferViews": views, "accessors": accessors}).encode()


PLACE = {"offset": [.25, -.5], "rotation": .5, "scale": [2, 3]}
FULL = [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0, "extensions": {"KHR_texture_transform": PLACE}}, "metallicFactor": .8, "roughnessFactor": .3, "metallicRoughnessTexture": {"index": 2}},
         "normalTexture": {"index": 1, "texCoord": 1, "scale": .5}, "occlusionTexture": {"index": 3, "strength": .4}, "alphaMode": "MASK", "alphaCutoff": .25},
        {"pbrMetallicRoughness": {"baseColorFactor": [.2, .4, .6, .5], "metallicFactor": 0}, "alphaMode": "BLEND", "emissiveFactor": [1, .5, 0], "doubleSided": True,
         "extensions": {"KHR_materials_unlit": {}, "KHR_materials_emissive_strength": {"emissiveStrength": 3}}}]
PLAIN = [{"pbrMetallicRoughness": {"baseColorFactor": [.7, .7, .7, 1], "metallicFactor": 0}}] * 2


def soup(path):
    """All triangles with their normals and UVs, whatever the file keeps"""
    scene = trimesh.load(path, process=False, maintain_order=True, force="scene"); out = []
    for mesh in scene.dump(concatenate=False):
        uv = getattr(mesh.visual, "uv", None); out.append((mesh.vertices[mesh.faces], mesh.vertex_normals[mesh.faces], None if uv is None else np.asarray(uv)[mesh.faces]))
    return [np.concatenate([o[k] for o in out]) if out[0][k] is not None else None for k in range(3)]


def same(path, matrix, scale, uv=True, up=np.eye(3)):
    """The exported triangles are the source's, transformed: positions, winding, normals and UVs"""
    want = (V @ np.asarray(matrix).T * scale @ up.T)[F]; normals = (N @ np.asarray(matrix).T @ up.T)[F]
    if np.linalg.det(matrix) < 0: want, normals = want[:, ::-1], normals[:, ::-1]
    got, got_n, got_uv = soup(path); assert got.shape == want.shape, (path.name, got.shape)
    rolls = [(want[:, [(k + i) % 3 for i in range(3)]], k) for k in range(3)]; size = np.ptp(want)
    for t, triangle in enumerate(got):
        near = [(np.abs(w - triangle).max(axis=(1, 2)), k) for w, k in rolls]; best, k = min(((d.min(), k) for d, k in near)); at = next(d for d, kk in near if kk == k).argmin()
        assert best < size * 1e-5, (path.name, "a triangle moved or turned over", t, best); face = np.cross(triangle[1] - triangle[0], triangle[2] - triangle[0]); face /= np.linalg.norm(face)
        assert (got_n[t] @ face > .999).all() and np.abs(np.linalg.norm(got_n[t], axis=1) - 1).max() < 1e-3 and np.abs(normals[at][0] - got_n[t][0]).max() < 2e-3, (path.name, "normals", t)
        if uv: order = [(k + i) % 3 for i in range(3)]; source_uv = (UV[F][:, ::-1] if np.linalg.det(matrix) < 0 else UV[F])[at][order]; assert np.abs(got_uv[t] - source_uv * [1, -1] - [0, 1]).max() < 1e-4, (path.name, "UVs", t)


def glb(path):
    data = path.read_bytes(); n, = struct.unpack_from("<I", data, 12); doc = json.loads(data[20:20 + n]); body = data[28 + n:]
    return doc, [body[(v := doc["bufferViews"][i["bufferView"]])["byteOffset"]:][:v["byteLength"]] for i in doc.get("images", [])]


def materials(path):
    """Every setting and picture of both materials"""
    doc, pictures = glb(path); a, b = doc["materials"]; pbr = a["pbrMetallicRoughness"]
    assert sorted(pictures) == sorted(PICTURES); picture = lambda t: PICTURES.index(pictures[doc["textures"][t["index"]]["source"]]); wrap = lambda t: tuple(doc["samplers"][doc["textures"][t["index"]]["sampler"]].get(k, 10497) for k in ("wrapS", "wrapT"))
    base, normal, rough, dark = pbr["baseColorTexture"], a["normalTexture"], pbr["metallicRoughnessTexture"], a["occlusionTexture"]
    assert [picture(t) for t in (base, normal, rough, dark)] == [0, 1, 2, 3] and wrap(base) == (33648, 33071) and wrap(normal) == wrap(rough) == (10497, 10497)
    placed = base["extensions"]["KHR_texture_transform"]; assert np.allclose(np.r_[placed["offset"], placed["rotation"], placed["scale"]], np.r_[PLACE["offset"], PLACE["rotation"], PLACE["scale"]], atol=1e-5), placed
    assert normal["texCoord"] == 1 and normal["scale"] == .5 and abs(dark["strength"] - .4) < 1e-4 and "extensions" not in normal and np.allclose([pbr["metallicFactor"], pbr["roughnessFactor"]], [.8, .3])
    assert (a["alphaMode"], a["alphaCutoff"], a.get("doubleSided", False)) == ("MASK", .25, False) and (b["alphaMode"], b["doubleSided"]) == ("BLEND", True)
    assert np.allclose(b["pbrMetallicRoughness"]["baseColorFactor"], [.2, .4, .6, .5]) and np.allclose(b["emissiveFactor"], [1, .5, 0]) and b["extensions"] == {"KHR_materials_unlit": {}, "KHR_materials_emissive_strength": {"emissiveStrength": 3}}
    assert set(doc["extensionsUsed"]) == {"KHR_texture_transform", "KHR_materials_unlit", "KHR_materials_emissive_strength"}


MIRROR, TURN, ZUP = np.diag([-1., 1, 1]), np.array([[1., 0, 0], [0, 0, -1], [0, 1, 0]]), np.array([[1., 0, 0], [0, 0, -1], [0, 1, 0]])
full, plain = source(FULL), source(PLAIN, second=False); show = lambda f: [f"set:Compare formats={f}", "x:manifest"]
log = session("full", full, ["press:Review export", *show("GLB"), *show("OBJ"), "snap:lost.png", *show("STL"), *show("PLY"),
    *save("full", "same.glb"), *save("full", "same.obj"), *save("full", "same.stl"), *save("full", "same.ply"),
    "x:mirrorx", "x:rotx", "x:scale1000", *save("full", "moved.glb"), *save("full", "moved.obj"), *save("full", "moved.stl"), *save("full", "moved.ply")], "gltf")
manifests = log.split("x:manifest")[1:]
assert "Nothing else this model uses is lost" in manifests[0], manifests[0]
for words in ("Roughness and metal maps (1 material)", "Occlusion maps (1", "Texture placement, repeats or second UV set (1", "Cut-out opacity (1", "Unlit shading (1", "The second UV set"): assert words in manifests[1], (words, manifests[1])
assert "Texture pictures (1" in manifests[2] and "Material colours (" in manifests[2] and "UV coordinates" in manifests[2] and "UV coordinates\n" not in manifests[3] and "Texture pictures (1" in manifests[3]
turn = TURN @ MIRROR
for name, matrix, scale in (("same", np.eye(3), 1), ("moved", turn, 1000)):
    materials(root / f"full/{name}.glb"); doc, _ = glb(root / f"full/{name}.glb"); assert len(doc["meshes"][0]["primitives"]) == 2 and all("TEXCOORD_1" in p["attributes"] for p in doc["meshes"][0]["primitives"])
    for kind in ("glb", "obj", "ply"): same(root / f"full/{name}.{kind}", matrix, scale, uv=kind == "glb")
    same(root / f"full/{name}.stl", matrix, scale, uv=False, up=ZUP)
again = session("again", (root / "full/moved.glb").read_bytes(), save("again", "second.glb"), "glb"); same(root / "again/second.glb", turn, 1000); materials(root / "again/second.glb")
log = session("plain", plain, ["press:Review export", *show("GLB"), *show("OBJ"), *show("PLY"), *save("plain", "a.stl")], "gltf"); assert log.count("Nothing else this model uses is lost") == 3, log
# Names: the materials keep theirs, and the list says that the objects don't. A picture of the model doesn't save the model.
names = json.loads(plain); names["nodes"][0]["name"] = names["meshes"][0]["name"] = "Box"; names["materials"][0]["name"] = "Rouge foncé"
log = session("named", json.dumps(names, ensure_ascii=False).encode(), ["press:Review export", *show("GLB"), *save("named", "n.glb"), "x:mirrorx", *save("named", "view.png"), "expect:dirty=1"], "gltf")
assert "Object names and groups" in log and "Nothing else this model uses is lost" not in log and "kept source" in log, log; assert glb(root / "named/n.glb")[0]["materials"][0]["name"] == "Rouge foncé"
print("PASS shape, size, facing, normals, UVs, pictures, materials and the list of losses in GLB, OBJ, STL and PLY")
