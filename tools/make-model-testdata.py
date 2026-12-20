# Generates 3D test files for the Glimpse model previewer (no downloads).
import json, math, os, struct, sys, zlib, zipfile

OUT = sys.argv[1]
os.makedirs(OUT, exist_ok=True)

def png(path, w, h, fn):
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            raw.extend(fn(x, y))
    def chunk(t, d):
        c = struct.pack('>I', len(d)) + t + d
        return c + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    data = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + \
        chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b'')
    if path:
        open(path, 'wb').write(data)
    return data

def checker(x, y):
    c = ((x // 32) + (y // 32)) % 2
    if c:
        return (230, 120, 40)
    return (245, 240, 230)

def uvgrid(x, y):
    # colourful UV test grid
    r = int(255 * x / 255); g = int(255 * y / 255); b = 160
    if x % 32 < 2 or y % 32 < 2:
        return (20, 20, 20)
    return (r, g, b)

# ---------------------------------------------------------------- geometry generators
def sphere(rad=1.0, seg=48, rings=24, center=(0, 0, 0)):
    V, N, T, F = [], [], [], []
    for i in range(rings + 1):
        th = math.pi * i / rings
        for j in range(seg + 1):
            ph = 2 * math.pi * j / seg
            n = (math.sin(th) * math.cos(ph), math.cos(th), math.sin(th) * math.sin(ph))
            V.append(tuple(center[k] + rad * n[k] for k in range(3)))
            N.append(n)
            T.append((j / seg, 1 - i / rings))
    for i in range(rings):
        for j in range(seg):
            a = i * (seg + 1) + j; b = a + seg + 1
            F.append((a, a + 1, b)); F.append((a + 1, b + 1, b))
    return V, N, T, F

def torus(R=1.0, r=0.35, seg=64, sides=24):
    V, N, T, F = [], [], [], []
    for i in range(seg + 1):
        u = 2 * math.pi * i / seg
        for j in range(sides + 1):
            v = 2 * math.pi * j / sides
            c = (math.cos(u), 0, math.sin(u))
            n = (math.cos(v) * c[0], math.sin(v), math.cos(v) * c[2])
            V.append((R * c[0] + r * n[0], r * n[1], R * c[2] + r * n[2]))
            N.append(n)
            T.append((i / seg, j / sides))
    for i in range(seg):
        for j in range(sides):
            a = i * (sides + 1) + j; b = a + sides + 1
            F.append((a, b, a + 1)); F.append((a + 1, b, b + 1))
    return V, N, T, F

def cube(s=1.0):
    # 24 vertices, per-face normals + uvs
    faces = [((1, 0, 0), (0, 0, -1), (0, 1, 0)), ((-1, 0, 0), (0, 0, 1), (0, 1, 0)),
             ((0, 1, 0), (1, 0, 0), (0, 0, -1)), ((0, -1, 0), (1, 0, 0), (0, 0, 1)),
             ((0, 0, 1), (1, 0, 0), (0, 1, 0)), ((0, 0, -1), (-1, 0, 0), (0, 1, 0))]
    V, N, T, F = [], [], [], []
    for n, u, v in faces:
        base = len(V)
        for (a, b) in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            V.append(tuple(s * (n[k] + a * u[k] + b * v[k]) for k in range(3)))
            N.append(n)
            T.append(((a + 1) / 2, 1 - (b + 1) / 2))
        F.append((base, base + 1, base + 2)); F.append((base, base + 2, base + 3))
    return V, N, T, F

def vase(seg=64, rows=40):
    # lathe profile (a teapot-ish body)
    prof = []
    for i in range(rows + 1):
        t = i / rows
        y = t * 2.0
        rad = 0.35 + 0.65 * math.sin(math.pi * min(1, t * 1.1)) ** 0.8 * (1 - 0.35 * t) + 0.08 * math.sin(t * 18)
        prof.append((max(rad, 0.05), y))
    V, F = [], []
    for i, (rad, y) in enumerate(prof):
        for j in range(seg):
            a = 2 * math.pi * j / seg
            V.append((rad * math.cos(a), y, rad * math.sin(a)))
    for i in range(rows):
        for j in range(seg):
            a = i * seg + j; b = i * seg + (j + 1) % seg
            c = a + seg; d = b + seg
            F.append((a, c, b)); F.append((b, c, d))
    return V, F

# ---------------------------------------------------------------- OBJ + MTL + texture
png(os.path.join(OUT, 'checker.png'), 256, 256, checker)
png(os.path.join(OUT, 'uvgrid.png'), 256, 256, uvgrid)

def write_obj(path, parts, mtllib=None, normals=True, uvs=True):
    with open(path, 'w') as f:
        f.write('# Glimpse test OBJ\n')
        if mtllib:
            f.write('mtllib %s\n' % mtllib)
        off = 0
        for name, mat, (V, N, T, F) in parts:
            f.write('o %s\n' % name)
            for v in V: f.write('v %.6f %.6f %.6f\n' % v)
            if normals and N:
                for n in N: f.write('vn %.6f %.6f %.6f\n' % n)
            if uvs and T:
                for t in T: f.write('vt %.6f %.6f\n' % t)
            if mat: f.write('usemtl %s\n' % mat)
            for tri in F:
                idx = [i + 1 + off for i in tri]
                if normals and N and uvs and T:
                    f.write('f %d/%d/%d %d/%d/%d %d/%d/%d\n' % (idx[0], idx[0], idx[0], idx[1], idx[1], idx[1], idx[2], idx[2], idx[2]))
                elif uvs and T:
                    f.write('f %d/%d %d/%d %d/%d\n' % (idx[0], idx[0], idx[1], idx[1], idx[2], idx[2]))
                else:
                    f.write('f %d %d %d\n' % tuple(idx))
            off += len(V)

open(os.path.join(OUT, 'scene.mtl'), 'w').write(
    'newmtl Checker\nKd 0.8 0.8 0.8\nNs 60\nmap_Kd checker.png\n\n'
    'newmtl Red\nKd 0.8 0.12 0.1\nNs 200\n\n'
    'newmtl Blue\nKd 0.15 0.35 0.85\nNs 20\n')
c = cube(0.6); c = ([(x, y + 0.6, z - 1.4) for x, y, z in c[0]], c[1], c[2], c[3])
sp = sphere(0.6, 48, 24, (1.5, 0.6, 0))
to = torus(0.7, 0.22); to = ([(x - 1.5, y + 0.22, z) for x, y, z in to[0]], to[1], to[2], to[3])
write_obj(os.path.join(OUT, 'scene.obj'), [('Cube', 'Checker', c), ('Sphere', 'Red', sp), ('Torus', 'Blue', to)], 'scene.mtl')

# OBJ without normals and with quads, no mtl (smooth normal generation path)
vv, vf = vase()
with open(os.path.join(OUT, 'vase_nonormals.obj'), 'w') as f:
    for v in vv: f.write('v %.5f %.5f %.5f\n' % v)
    seg = 64
    for i in range(40):
        for j in range(seg):
            a = i * seg + j + 1; b = i * seg + (j + 1) % seg + 1
            f.write('f %d %d %d %d\n' % (a, a + seg, b + seg, b))

# ---------------------------------------------------------------- STL
def stl_binary(path, tris):
    with open(path, 'wb') as f:
        f.write(b'Glimpse binary STL'.ljust(80, b' '))
        f.write(struct.pack('<I', len(tris)))
        buf = bytearray()
        for a, b, c in tris:
            buf += struct.pack('<12fH', 0, 0, 0, *a, *b, *c, 0)
            if len(buf) > 1 << 22:
                f.write(buf); buf = bytearray()
        f.write(buf)

def stl_ascii(path, tris):
    with open(path, 'w') as f:
        f.write('solid gear\n')
        for a, b, c in tris:
            f.write(' facet normal 0 0 0\n  outer loop\n')
            for p in (a, b, c): f.write('   vertex %.6e %.6e %.6e\n' % p)
            f.write('  endloop\n endfacet\n')
        f.write('endsolid gear\n')

def zup_tris(V, F):  # our generators are Y-up; STL/3MF are Z-up
    P = [(x, -z, y) for x, y, z in V]
    return [(P[a], P[b], P[c]) for a, b, c in F]

def gear(teeth=18, r0=1.0, r1=1.2, h=0.4, hole=0.35):
    # extruded gear outline (Z-up), triangulated as a ring between inner hole circle and the outline
    n = teeth * 4
    outer = []
    for i in range(n):
        a = 2 * math.pi * i / n
        rr = r1 if (i % 4) in (1, 2) else r0
        outer.append((rr * math.cos(a), rr * math.sin(a)))
    inner = [(hole * math.cos(2 * math.pi * i / n), hole * math.sin(2 * math.pi * i / n)) for i in range(n)]
    T = []
    for i in range(n):
        j = (i + 1) % n
        o0, o1, i0, i1 = outer[i], outer[j], inner[i], inner[j]
        for z, flip in ((h, False), (0, True)):
            t1 = ((*i0, z), (*o0, z), (*o1, z)); t2 = ((*i0, z), (*o1, z), (*i1, z))
            if flip: t1 = t1[::-1]; t2 = t2[::-1]
            T += [t1, t2]
        T += [((*o0, 0), (*o1, 0), (*o1, h)), ((*o0, 0), (*o1, h), (*o0, h))]
        T += [((*i1, 0), (*i0, 0), (*i0, h)), ((*i1, 0), (*i0, h), (*i1, h))]
    return T

stl_ascii(os.path.join(OUT, 'gear_ascii.stl'), gear())
sv, sn, st, sf = sphere(1.0, 64, 32)
stl_binary(os.path.join(OUT, 'sphere_binary.stl'), zup_tris(sv, sf))

# big: ~1M triangles (dense sphere, 1000 x 500 x 2 = 1,000,000)
bv, bn, bt, bf = sphere(10.0, 1000, 500)
# bumpy surface so shading has detail
bv = [(x * (1 + 0.03 * math.sin(7 * math.atan2(z, x)) * math.sin(5 * y / 10 * math.pi)), y, z * (1 + 0.03 * math.sin(7 * math.atan2(z, x)) * math.sin(5 * y / 10 * math.pi))) for x, y, z in bv]
stl_binary(os.path.join(OUT, 'big_1m.stl'), zup_tris(bv, bf))

# ---------------------------------------------------------------- PLY with vertex colours
tv, tn, tt, tf = torus(1.0, 0.4, 96, 48)
def col(v):
    x, y, z = v
    a = math.atan2(z, x)
    return (int(127 + 127 * math.cos(a)), int(127 + 127 * math.cos(a + 2.1)), int(127 + 127 * math.cos(a + 4.2)))
with open(os.path.join(OUT, 'torus_colors_ascii.ply'), 'w') as f:
    f.write('ply\nformat ascii 1.0\ncomment Glimpse test\nelement vertex %d\nproperty float x\nproperty float y\nproperty float z\n'
            'property uchar red\nproperty uchar green\nproperty uchar blue\nelement face %d\nproperty list uchar int vertex_indices\nend_header\n' % (len(tv), len(tf)))
    for v in tv: f.write('%.5f %.5f %.5f %d %d %d\n' % (v + col(v)))
    for a, b, c in tf: f.write('3 %d %d %d\n' % (a, b, c))
with open(os.path.join(OUT, 'torus_colors_binary.ply'), 'wb') as f:
    f.write(('ply\nformat binary_little_endian 1.0\nelement vertex %d\nproperty float x\nproperty float y\nproperty float z\n'
             'property float nx\nproperty float ny\nproperty float nz\nproperty uchar red\nproperty uchar green\nproperty uchar blue\nproperty uchar alpha\n'
             'element face %d\nproperty list uchar uint vertex_indices\nend_header\n' % (len(tv), len(tf) // 2)).encode())
    for v, n in zip(tv, tn): f.write(struct.pack('<6f4B', *v, *n, *col(v), 255))
    # quads (exercise fan triangulation)
    for k in range(0, len(tf), 2):
        a, b, c1 = tf[k]; _, _, d = tf[k + 1]
        f.write(struct.pack('<B4I', 4, a, b, d, c1))

# ---------------------------------------------------------------- GLB (textured cube + sphere child with transform)
def glb(path):
    bin_ = bytearray()
    views, accs = [], []
    def add(data, target=None):
        while len(bin_) % 4: bin_.append(0)
        off = len(bin_); bin_.extend(data)
        v = {'buffer': 0, 'byteOffset': off, 'byteLength': len(data)}
        if target: v['target'] = target
        views.append(v); return len(views) - 1
    def acc(vals, comp, typ, count, mn=None, mx=None, target=34962):
        fmt = {5126: 'f', 5123: 'H', 5125: 'I'}[comp]
        data = struct.pack('<%d%s' % (len(vals), fmt), *vals)
        a = {'bufferView': add(data, target), 'componentType': comp, 'type': typ, 'count': count}
        if mn is not None: a['min'] = mn; a['max'] = mx
        accs.append(a); return len(accs) - 1
    meshes = []
    for (V, N, T, F) in (cube(0.5), sphere(0.45, 40, 20)):
        flat = [c for v in V for c in v]
        pa = acc(flat, 5126, 'VEC3', len(V), [min(v[k] for v in V) for k in range(3)], [max(v[k] for v in V) for k in range(3)])
        na = acc([c for n in N for c in n], 5126, 'VEC3', len(N))
        ta = acc([c for t in T for c in (t[0], 1 - t[1])], 5126, 'VEC2', len(T))
        ia = acc([i for f in F for i in f], 5123, 'SCALAR', len(F) * 3, target=34963)
        meshes.append((pa, na, ta, ia))
    img = png(None, 256, 256, uvgrid)
    iv = add(img)
    doc = {
        'asset': {'version': '2.0', 'generator': 'Glimpse test'},
        'scene': 0,
        'scenes': [{'nodes': [0]}],
        'nodes': [{'name': 'Root', 'mesh': 0, 'children': [1], 'rotation': [0, 0.258819, 0, 0.9659258]},
                  {'name': 'Ball', 'mesh': 1, 'translation': [1.2, 0.0, 0], 'scale': [1, 1, 1]}],
        'meshes': [{'primitives': [{'attributes': {'POSITION': m[0], 'NORMAL': m[1], 'TEXCOORD_0': m[2]}, 'indices': m[3], 'material': k}]}
                   for k, m in enumerate(meshes)],
        'materials': [{'name': 'Grid', 'pbrMetallicRoughness': {'baseColorTexture': {'index': 0}, 'metallicFactor': 0.0, 'roughnessFactor': 0.6}},
                      {'name': 'Gold', 'pbrMetallicRoughness': {'baseColorFactor': [1.0, 0.76, 0.33, 1], 'metallicFactor': 1.0, 'roughnessFactor': 0.3}}],
        'textures': [{'source': 0, 'sampler': 0}],
        'samplers': [{'magFilter': 9729, 'minFilter': 9987}],
        'images': [{'bufferView': iv, 'mimeType': 'image/png'}],
        'accessors': accs,
        'bufferViews': views,
        'buffers': [{'byteLength': 0}],
    }
    while len(bin_) % 4: bin_.append(0)
    doc['buffers'][0]['byteLength'] = len(bin_)
    js = json.dumps(doc, separators=(',', ':')).encode()
    while len(js) % 4: js += b' '
    total = 12 + 8 + len(js) + 8 + len(bin_)
    with open(path, 'wb') as f:
        f.write(struct.pack('<III', 0x46546C67, 2, total))
        f.write(struct.pack('<II', len(js), 0x4E4F534A)); f.write(js)
        f.write(struct.pack('<II', len(bin_), 0x004E4942)); f.write(bin_)
glb(os.path.join(OUT, 'textured.glb'))

# ---------------------------------------------------------------- 3MF (two objects, base material colours, one per-triangle colour group)
def tmf(path):
    gv = []; gt = []
    # object 1: gear (Z-up already)
    T = gear()
    idx = {}
    for tri in T:
        ids = []
        for p in tri:
            if p not in idx: idx[p] = len(gv); gv.append(p)
            ids.append(idx[p])
        gt.append(ids)
    cv = cube(0.5)
    cubeV = [(x, -z, y + 0.5) for x, y, z in cv[0]]  # Z-up, sitting on z=0
    xml = ['<?xml version="1.0" encoding="UTF-8"?>',
           '<model unit="millimeter" xml:lang="en-US" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02" '
           'xmlns:m="http://schemas.microsoft.com/3dmanufacturing/material/2015/02">',
           '<resources>',
           '<basematerials id="1"><base name="Orange" displaycolor="#F08020"/><base name="Grey" displaycolor="#8A9099"/></basematerials>',
           '<m:colorgroup id="5"><m:color color="#2060E0"/><m:color color="#20C060"/></m:colorgroup>',
           '<object id="2" type="model" pid="1" pindex="0"><mesh><vertices>']
    xml += ['<vertex x="%.4f" y="%.4f" z="%.4f"/>' % v for v in gv]
    xml.append('</vertices><triangles>')
    xml += ['<triangle v1="%d" v2="%d" v3="%d"/>' % tuple(t) for t in gt]
    xml.append('</triangles></mesh></object>')
    xml.append('<object id="3" type="model" pid="1" pindex="1"><mesh><vertices>')
    xml += ['<vertex x="%.4f" y="%.4f" z="%.4f"/>' % v for v in cubeV]
    xml.append('</vertices><triangles>')
    for k, t in enumerate(cv[3]):
        extra = ' pid="5" p1="%d"' % (k // 4 % 2) if k < 4 else ''
        xml.append('<triangle v1="%d" v2="%d" v3="%d"%s/>' % (t[0], t[1], t[2], extra))
    xml.append('</triangles></mesh></object>')
    xml.append('<object id="4" type="model"><components><component objectid="3" transform="1 0 0 0 1 0 0 0 1 2.2 0 0"/></components></object>')
    xml.append('</resources><build><item objectid="2"/><item objectid="4" transform="1 0 0 0 1 0 0 0 1 0 0 0"/></build></model>')
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr('[Content_Types].xml', '<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                   '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
                   '<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        z.writestr('_rels/.rels', '<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                   '<Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')
        z.writestr('3D/3dmodel.model', '\n'.join(xml))
tmf(os.path.join(OUT, 'parts.3mf'))

# ---------------------------------------------------------------- FBX 7.4 ASCII cube (polygon quads, normals by polygon vertex)
def fbx(path):
    s = 0.5
    verts = [(-s, -s, -s), (s, -s, -s), (s, s, -s), (-s, s, -s), (-s, -s, s), (s, -s, s), (s, s, s), (-s, s, s)]
    quads = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4), (2, 3, 7, 6), (1, 2, 6, 5), (0, 4, 7, 3)]
    pvi = []
    for q in quads:
        pvi += [q[0], q[1], q[2], -q[3] - 1]
    vstr = ','.join('%g' % c for v in verts for c in v)
    istr = ','.join(str(i) for i in pvi)
    txt = '''; FBX 7.4.0 project file
; Glimpse test cube
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7400
	Creator: "Glimpse test generator"
}
GlobalSettings:  {
	Version: 1000
	Properties70:  {
		P: "UpAxis", "int", "Integer", "",1
		P: "UpAxisSign", "int", "Integer", "",1
		P: "FrontAxis", "int", "Integer", "",2
		P: "FrontAxisSign", "int", "Integer", "",1
		P: "CoordAxis", "int", "Integer", "",0
		P: "CoordAxisSign", "int", "Integer", "",1
		P: "UnitScaleFactor", "double", "Number", "",1
	}
}
Definitions:  {
	Version: 100
	Count: 3
	ObjectType: "Model" { Count: 1 }
	ObjectType: "Geometry" { Count: 1 }
	ObjectType: "Material" { Count: 1 }
}
Objects:  {
	Geometry: 1000, "Geometry::Cube", "Mesh" {
		Vertices: *%d {
			a: %s
		}
		PolygonVertexIndex: *%d {
			a: %s
		}
		GeometryVersion: 124
		LayerElementMaterial: 0 {
			Version: 101
			Name: ""
			MappingInformationType: "AllSame"
			ReferenceInformationType: "IndexToDirect"
			Materials: *1 {
				a: 0
			}
		}
		Layer: 0 {
			Version: 100
			LayerElement:  {
				Type: "LayerElementMaterial"
				TypedIndex: 0
			}
		}
	}
	Model: 2000, "Model::Cube", "Mesh" {
		Version: 232
		Properties70:  {
			P: "Lcl Rotation", "Lcl Rotation", "", "A",0,30,0
		}
		Shading: T
		Culling: "CullingOff"
	}
	Material: 3000, "Material::Teal", "" {
		Version: 102
		ShadingModel: "phong"
		MultiLayer: 0
		Properties70:  {
			P: "DiffuseColor", "Color", "", "A",0.1,0.6,0.6
			P: "Shininess", "double", "Number", "",40
		}
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",1000,2000
	C: "OO",3000,2000
}
''' % (len(verts) * 3, vstr, len(pvi), istr)
    open(path, 'w', newline='\n').write(txt)
fbx(os.path.join(OUT, 'cube_ascii.fbx'))
print('done')

# External buffer and an animated translation, with an alpha-blended material.
# At t=0 the triangle starts at x=0; at t=1 it has moved exactly one metre.
def animated_triangle(folder):
    streams = [
        struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 1, 0),
        struct.pack("<2f", 0, 1),
        struct.pack("<6f", 0, 0, 0, 1, 0, 0),
    ]
    views, offset = [], 0
    for stream in streams:
        views.append({"buffer": 0, "byteOffset": offset, "byteLength": len(stream)})
        offset += len(stream)
    scene = {
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}], "buffers": [{"uri": "motion.bin", "byteLength": offset}],
        "bufferViews": views,
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
            {"bufferView": 1, "componentType": 5126, "count": 2, "type": "SCALAR", "min": [0], "max": [1]},
            {"bufferView": 2, "componentType": 5126, "count": 2, "type": "VEC3"},
        ],
        "materials": [{"alphaMode": "BLEND", "doubleSided": True, "pbrMetallicRoughness": {"baseColorFactor": [1, 0, 0, 0.5]}}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]}],
        "animations": [{"name": "Move one metre", "samplers": [{"input": 1, "output": 2}],
                        "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}],
    }
    with open(os.path.join(folder, "motion.bin"), "wb") as binary:
        binary.write(b"".join(streams))
    with open(os.path.join(folder, "motion.gltf"), "w", encoding="utf-8") as manifest:
        json.dump(scene, manifest)


animated_triangle(OUT)
