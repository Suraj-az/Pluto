# Pluto - Unreal Engine test data (testdata\unreal, git-ignored).
#
# 1) Real files first: searches this PC READ-ONLY for uncooked .uasset / .umap (Documents\Unreal Projects, Epic Games
#    engine folders Engine\Content and Engine\Plugins\*\Content, depth-limited) and copies a varied sample (textures,
#    meshes, materials, blueprints, levels, sounds; by engine version) to testdata\unreal\real\. Nothing is downloaded.
#    On the PC this was written on (28 Nov 2026) there were none: no engine installed, no projects.
# 2) Synthetic files for every engine layout Pluto reads: UE 4.27 and UE 5.0 ... 5.7, written the way the editor writes
#    them (FPackageFileSummary, name / import / export maps, tagged properties, FByteBulkData / FEditorBulkData, package
#    trailer, FCompressedBuffer with None / LZ4 / Oodle methods, thumbnails, asset registry tags). Expected pictures of
#    every texture source go to testdata\unreal\expected\<name>.png for pixel comparisons.
#
#   python -I tools\make-unreal-testdata.py [--out testdata\unreal] [--no-search]
import argparse, hashlib, math, os, shutil, struct, sys, wave, zlib, io, random

# ------------------------------------------------------------------ real files (read-only search)
def search_real(out):
    home = os.path.expanduser('~')
    roots = [os.path.join(home, 'Documents', 'Unreal Projects')]
    for pf in (os.environ.get('ProgramFiles', r'C:\Program Files'), os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')):
        eg = os.path.join(pf, 'Epic Games')
        if os.path.isdir(eg):
            for d in os.listdir(eg):
                roots.append(os.path.join(eg, d, 'Engine', 'Content'))
                roots.append(os.path.join(eg, d, 'Engine', 'Plugins'))
    found = []
    for r in roots:
        if not os.path.isdir(r):
            continue
        base = r.rstrip('\\').count('\\')
        for dp, dns, fns in os.walk(r):
            if dp.count('\\') - base >= 6:
                dns[:] = []
            for f in fns:
                if f.lower().endswith(('.uasset', '.umap')):
                    found.append(os.path.join(dp, f))
            if len(found) > 20000:
                break
    print(f'real files found: {len(found)}')
    if not found:
        return
    dst = os.path.join(out, 'real')
    os.makedirs(dst, exist_ok=True)
    keys = ['T_', 'SM_', 'M_', 'MI_', 'BP_', 'SW_', 'S_', 'SK_']
    picked = []
    for k in keys:
        picked += [f for f in found if os.path.basename(f).startswith(k)][:3]
    picked += [f for f in found if f.lower().endswith('.umap')][:3]
    for f in picked:
        shutil.copy2(f, os.path.join(dst, os.path.basename(f)))
    print(f'copied {len(picked)} real files to {dst}')

# ------------------------------------------------------------------ writers
class W:
    def __init__(self): self.b = bytearray()
    def i32(self, v): self.b += struct.pack('<i', v); return self
    def u32(self, v): self.b += struct.pack('<I', v & 0xFFFFFFFF); return self
    def i64(self, v): self.b += struct.pack('<q', v); return self
    def u64(self, v): self.b += struct.pack('<Q', v); return self
    def u16(self, v): self.b += struct.pack('<H', v); return self
    def u8(self, v): self.b += struct.pack('<B', v); return self
    def raw(self, d): self.b += d; return self
    def fstr(self, s):
        if s == '':
            return self.i32(0)
        try:
            e = s.encode('ascii') + b'\0'
            return self.i32(len(e)).raw(e)
        except UnicodeEncodeError:
            e = s.encode('utf-16-le') + b'\0\0'
            return self.i32(-(len(e) // 2)).raw(e)
    def __len__(self): return len(self.b)

def png_bytes(w, h, pixels, mode='RGBA', depth=8):
    # pixels: bytes in the given mode, rows top first (16-bit: big-endian samples, as PNG wants)
    ch = {'RGBA': 4, 'RGB': 3, 'L': 1}[mode]
    ct = {'RGBA': 6, 'RGB': 2, 'L': 0}[mode]
    stride = w * ch * depth // 8
    raw = b''.join(b'\0' + pixels[y * stride:(y + 1) * stride] for y in range(h))
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xFFFFFFFF)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, depth, ct, 0, 0, 0)) + \
        chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')

def lz4_block(src):
    out = bytearray()
    n, i, anchor, table = len(src), 0, 0, {}
    def emit(lit, off=0, mlen=0, last=False):
        L = len(lit)
        tok = (min(L, 15) << 4) | (0 if last else min(mlen - 4, 15))
        out.append(tok)
        if L >= 15:
            r = L - 15
            while r >= 255: out.append(255); r -= 255
            out.append(r)
        out.extend(lit)
        if last: return
        out.extend(struct.pack('<H', off))
        if mlen - 4 >= 15:
            r = mlen - 4 - 15
            while r >= 255: out.append(255); r -= 255
            out.append(r)
    while i + 12 < n:
        key = bytes(src[i:i + 4])
        c = table.get(key)
        table[key] = i
        if c is not None and i - c < 65536:
            m = 4
            while i + m < n - 5 and src[c + m] == src[i + m]: m += 1
            emit(src[anchor:i], i - c, m)
            i += m
            anchor = i
        else:
            i += 1
    emit(src[anchor:], last=True)
    return bytes(out)

def compressed_buffer(raw, method):
    # FCompressedBuffer: 64-byte big-endian header, then (None) the data or (LZ4 / Oodle) block sizes + blocks.
    exp = 16
    bs = 1 << exp
    blocks = []
    if method == 0:
        body = raw
        count = 1
    elif method == 4:
        for k in range(0, len(raw), bs):
            part = raw[k:k + bs]
            c = lz4_block(part)
            blocks.append(c if len(c) < len(part) else part)
        count = len(blocks)
        body = b''.join(struct.pack('>I', len(b)) for b in blocks) + b''.join(blocks)
    else:  # Oodle: the header is right, the blocks are noise (Pluto never unpacks Oodle)
        count = max(1, (len(raw) + bs - 1) // bs)
        noise = bytes(random.Random(7).getrandbits(8) for _ in range(min(4096, len(raw))))
        blocks = [noise] * count
        body = b''.join(struct.pack('>I', len(b)) for b in blocks) + b''.join(blocks)
    hdr = struct.pack('>IIBBBBIQQ', 0xB7756362, 0, method, 0 if method == 0 else 1, 0, exp if method else 0, count, len(raw),
                      64 + len(body)) + hashlib.sha256(raw).digest()
    return hdr + body

def ue4_serialize_compressed(raw, chunk=131072):
    parts = [zlib.compress(raw[k:k + chunk], 6) for k in range(0, len(raw), chunk)]
    w = W().i64(0x9E2A83C1).i64(chunk).i64(sum(len(p) for p in parts)).i64(len(raw))
    for k, p in enumerate(parts):
        w.i64(len(p)).i64(min(chunk, len(raw) - k * chunk))
    return bytes(w.b) + b''.join(parts)

def wav_bytes(seconds, rate, channels, freqs):
    bio = io.BytesIO()
    with wave.open(bio, 'wb') as wv:
        wv.setnchannels(channels); wv.setsampwidth(2); wv.setframerate(rate)
        frames = bytearray()
        for i in range(int(seconds * rate)):
            t = i / rate
            env = min(1.0, t * 20, (seconds - t) * 20)
            for c in range(channels):
                v = sum(math.sin(2 * math.pi * f * (1 + 0.5 * c) * t) for f in freqs) / len(freqs)
                frames += struct.pack('<h', int(v * env * 12000))
        wv.writeframes(bytes(frames))
    return bio.getvalue()

# ------------------------------------------------------------------ pictures
def picture(kind, w, h):
    """Procedural source pictures. Returns (rgba8 rows for the expected PNG / thumbnail, raw source bytes, tsf)."""
    rgba = bytearray(w * h * 4)
    for y in range(h):
        for x in range(w):
            u, v = x / max(1, w - 1), y / max(1, h - 1)
            if kind == 'brick':
                row = int(v * 8)
                off = 0.5 if row % 2 else 0
                bx = (u * 4 + off) % 1
                mortar = bx < 0.05 or (v * 8) % 1 < 0.08
                c = (200, 200, 190) if mortar else (160 + int(40 * math.sin(row * 3 + int(u * 4 + off) * 7)), 60, 40)
                a = 255
            elif kind == 'gradient':
                c = (int(255 * u), int(255 * v), int(255 * (1 - u)))
                a = int(255 * (0.25 + 0.75 * (1 - v))) if x > w // 2 else 255
            elif kind == 'rings':
                d = math.hypot(u - 0.5, v - 0.5)
                g = int(127 + 127 * math.cos(d * 40))
                c = (g, g, g)
                a = 255
            elif kind == 'logo':
                d = math.hypot(u - 0.5, v - 0.5)
                inside = d < 0.35
                c = (30, 95, 220) if inside else (240, 240, 245)
                if inside and abs(u - 0.5) < 0.05: c = (255, 255, 255)
                a = 255 if d < 0.45 else 0
            elif kind == 'checker':
                c = (230, 230, 230) if (int(u * 8) + int(v * 8)) % 2 else (40, 40, 40)
                if 0.4 < u < 0.6: c = (220, 40, 40)
                a = 255
            else:  # noise-ish
                g = int(127 + 60 * math.sin(x * 0.37) * math.cos(y * 0.23) + 60 * math.sin((x + y) * 0.05))
                c = (g, g, g)
                a = 255
            o = (y * w + x) * 4
            rgba[o:o + 4] = bytes((c[0], c[1], c[2], a))
    return bytes(rgba)

def to_format(rgba, w, h, tsf):
    out = bytearray()
    for i in range(w * h):
        r, g, b, a = rgba[i * 4:i * 4 + 4]
        if tsf == 'TSF_BGRA8': out += bytes((b, g, r, a))
        elif tsf == 'TSF_G8': out += bytes((r,))
        elif tsf == 'TSF_G16': out += struct.pack('<H', r * 257)
        elif tsf == 'TSF_RGBA16F':
            def lin(c):
                s = c / 255
                return s / 12.92 if s <= 0.04045 else ((s + 0.055) / 1.055) ** 2.4
            out += struct.pack('<eeee', lin(r), lin(g), lin(b), a / 255)
        else: raise ValueError(tsf)
    return bytes(out)

def mip_chain(rgba, w, h, tsf, mips):
    data = bytearray(to_format(rgba, w, h, tsf))
    cw, chh, cur = w, h, rgba
    for _ in range(1, mips):
        nw, nh = max(1, cw // 2), max(1, chh // 2)
        nxt = bytearray(nw * nh * 4)
        for y in range(nh):
            for x in range(nw):
                o = ((y * 2) * cw + x * 2) * 4
                nxt[(y * nw + x) * 4:(y * nw + x) * 4 + 4] = cur[o:o + 4]
        data += to_format(bytes(nxt), nw, nh, tsf)
        cw, chh, cur = nw, nh, bytes(nxt)
    return bytes(data)

def downscale(rgba, w, h, n):
    k = min(1.0, n / max(w, h))
    tw, th = max(1, int(w * k)), max(1, int(h * k))
    out = bytearray(tw * th * 4)
    for y in range(th):
        for x in range(tw):
            sx, sy = int(x * w / tw), int(y * h / th)
            out[(y * tw + x) * 4:(y * tw + x) * 4 + 4] = rgba[(sy * w + sx) * 4:(sy * w + sx) * 4 + 4]
    return bytes(out), tw, th

def thumb_png(rgba, w, h, n=256):
    t, tw, th = downscale(rgba, w, h, n)
    return png_bytes(tw, th, t), tw, th

def tile_thumb(color, n=256, glyph='mesh'):
    px = bytearray(n * n * 4)
    for y in range(n):
        for x in range(n):
            u, v = x / n - 0.5, y / n - 0.5
            if glyph == 'mesh':
                inside = abs(u) + abs(v) < 0.3
            elif glyph == 'sphere':
                inside = math.hypot(u, v) < 0.32
            else:
                inside = abs(u) < 0.3 and abs(v) < 0.2
            shade = 1.0 - (u + v) * 0.8 if inside else 0
            c = tuple(min(255, int(ch * shade)) for ch in color) if inside else (36, 36, 40)
            px[(y * n + x) * 4:(y * n + x) * 4 + 4] = bytes((c[0], c[1], c[2], 255))
    return png_bytes(n, n, bytes(px)), n, n

# ------------------------------------------------------------------ package writer
class Ver:
    def __init__(self, label, legacy, ue4, ue5, eng):
        self.label, self.legacy, self.ue4, self.ue5, self.eng = label, legacy, ue4, ue5, eng

VERSIONS = {
    '4.27': Ver('4.27', -7, 522, 0, (4, 27, 2, 18319896, '++UE4+Release-4.27')),
    '5.0': Ver('5.0', -8, 522, 1004, (5, 0, 3, 20979098, '++UE5+Release-5.0')),
    '5.1': Ver('5.1', -8, 522, 1008, (5, 1, 1, 23901901, '++UE5+Release-5.1')),
    '5.2': Ver('5.2', -8, 522, 1009, (5, 2, 1, 26001984, '++UE5+Release-5.2')),
    '5.3': Ver('5.3', -8, 522, 1009, (5, 3, 2, 29314046, '++UE5+Release-5.3')),
    '5.4': Ver('5.4', -8, 522, 1012, (5, 4, 4, 35576357, '++UE5+Release-5.4')),
    '5.5': Ver('5.5', -8, 522, 1014, (5, 5, 1, 38667860, '++UE5+Release-5.5')),
    '5.6': Ver('5.6', -9, 522, 1017, (5, 6, 1, 43139311, '++UE5+Release-5.6')),
    '5.7': Ver('5.7', -9, 522, 1018, (5, 7, 0, 46000000, '++UE5+Release-5.7')),
}

class Pkg:
    def __init__(self, ver, path, is_map=False):
        self.v, self.path, self.is_map = ver, path, is_map
        self.names, self.nidx = [], {}
        self.imports, self.exports = [], []   # imports: (clsPkg, cls, outer, name); exports: dict
        self.thumb = None                     # (png, w, h, class, objname)
        self.registry = []                    # (path, class, [(k, v)])
        self.trailer = []                     # (hash20, compressed bytes, raw size)
        self.bulk = bytearray()               # UE4 bulk area / UE5.0 payload area
        self.soft = []
        self.name(self.path); self.name('None')
    def name(self, s):
        if s not in self.nidx:
            self.nidx[s] = len(self.names); self.names.append(s)
        return self.nidx[s]
    def fname(self, w, s):
        base, num = s, 0
        w.i32(self.name(base)).i32(num)
    def imp(self, clspkg, cls, outer, name):
        for n in (clspkg, cls, name): self.name(n)
        self.imports.append((clspkg, cls, outer, name))
        return -len(self.imports)
    def package_import(self, p): return self.imp('/Script/CoreUObject', 'Package', 0, p)
    def class_import(self, mod, cls):
        m = next((-(i + 1) for i, im in enumerate(self.imports) if im[3] == mod and im[1] == 'Package'), None) or self.package_import(mod)
        return self.imp('/Script/CoreUObject', 'Class', m, cls)
    def exp(self, name, cls, outer=0, is_asset=False, data=b'', template=0):
        self.name(name)
        self.exports.append(dict(name=name, cls=cls, outer=outer, asset=is_asset, data=data, template=template))
        return len(self.exports)

    # ---- tagged properties
    def tag_head(self, w, name, typ, size, sub=None, boolval=None, nodes=None):
        v = self.v
        self.fname(w, name)
        if v.ue5 >= 1012:
            nodes = nodes or [(typ, 0)]
            for n, inner in nodes:
                self.fname(w, n); w.i32(inner)
            w.i32(size)
            flags = 0x10 if boolval else 0
            w.u8(flags)
        else:
            self.fname(w, typ); w.i32(size).i32(0)
            if typ == 'StructProperty': self.fname(w, sub); w.raw(b'\0' * 16)
            elif typ == 'BoolProperty': w.u8(1 if boolval else 0)
            elif typ in ('ByteProperty', 'EnumProperty'): self.fname(w, sub or 'None')
            w.u8(0)                      # no property GUID
            if v.ue5 >= 1011: w.u8(0)    # no tag extensions
    def p_int(self, w, name, val): self.tag_head(w, name, 'IntProperty', 4); w.i32(val)
    def p_float(self, w, name, val): self.tag_head(w, name, 'FloatProperty', 4); w.raw(struct.pack('<f', val))
    def p_bool(self, w, name, val): self.tag_head(w, name, 'BoolProperty', 0, boolval=val)
    def p_enum8(self, w, name, enum, val):
        self.name(val)
        self.tag_head(w, name, 'ByteProperty', 8, sub=enum, nodes=[('ByteProperty', 1), (enum, 1), ('/Script/Engine', 0)])
        self.fname(w, val)
    def p_struct(self, w, name, struct_name, inner):
        self.tag_head(w, name, 'StructProperty', len(inner), sub=struct_name,
                      nodes=[('StructProperty', 1), (struct_name, 1), ('/Script/Engine', 0)])
        w.raw(inner)
    def none(self, w): self.fname(w, 'None')
    def obj_start(self, w):
        if self.v.ue5 >= 1011: w.u8(0)   # serialization control extension

    # ---- bulk data
    def bulk_header(self, w, payload, ue4_zlib=False, virtualized=False, legacy_inline=False):
        """Writes the bulk data header for payload; returns a fix-up function for absolute offsets (applied later)."""
        v = self.v
        if v.ue5 == 0:
            stored = ue4_serialize_compressed(payload) if ue4_zlib else payload
            off = len(self.bulk)
            self.bulk += stored
            w.u32(0x1 | (0x2 if ue4_zlib else 0)).i32(len(payload)).i32(len(stored)).i64(off)   # relative to BulkDataStart
            return
        h = hashlib.sha1(payload).digest()
        guid = hashlib.md5(payload).digest()
        if virtualized:
            w.u32(0x1).raw(guid).raw(h).i64(len(payload))
            return
        if v.ue5 <= 1004 or legacy_inline:
            buf = self.cbuf(payload)
            pos = len(self.bulk)
            self.bulk += buf
            w.u32(0).raw(guid).raw(h).i64(len(payload))
            self.fixups.append((len(w.b), pos))   # absolute offset written later
            w.i64(0)
            return
        self.trailer.append((h, self.cbuf(payload), len(payload)))
        w.u32(0x100).raw(guid).raw(h).i64(len(payload))
    def cbuf(self, payload):
        return compressed_buffer(payload, self.method)

    # ---- the file
    def build(self):
        v = self.v
        ue4, ue5 = v.ue4, v.ue5
        saved_hash = ue5 >= 1016
        # names used by the tables are already registered
        def summary(o):
            w = W()
            w.u32(0x9E2A83C1).i32(v.legacy)
            if v.legacy != -4: w.i32(864)
            w.i32(ue4)
            if v.legacy <= -8: w.i32(ue5)
            w.i32(0)
            if saved_hash: w.raw(b'\x11' * 20).i32(o['total'])
            cvs = [(bytes(range(i, i + 16)), 10 + i) for i in range(5)]
            w.i32(len(cvs))
            for g, ver in cvs: w.raw(g).i32(ver)
            if not saved_hash: w.i32(o['total'])
            w.fstr(self.path)
            flags = 0x20000 if self.is_map else 0
            w.u32(flags)
            w.i32(len(self.names)).i32(o['names'])
            if ue5 >= 1008: w.i32(0).i32(o['softpaths'])
            w.fstr('')   # localization id (empty)
            w.i32(0).i32(0)   # gatherable text
            w.i32(len(self.exports)).i32(o['exports'])
            w.i32(len(self.imports)).i32(o['imports'])
            if ue5 >= 1015: w.i32(0).i32(o['depends']).i32(0).i32(o['depends'])
            if ue5 >= 1014: w.i32(0)
            w.i32(o['depends'])
            w.i32(len(self.soft)).i32(o['soft'])
            w.i32(0)  # searchable names
            w.i32(o['thumbtable'])
            if not saved_hash: w.raw(hashlib.md5(self.path.encode()).digest())
            w.raw(hashlib.md5((self.path + 'p').encode()).digest())   # persistent GUID
            w.i32(1).i32(len(self.exports)).i32(len(self.names))
            maj, mi, pa, cl, br = v.eng
            for _ in range(2): w.u16(maj).u16(mi).u16(pa).u32(cl).fstr(br)
            w.u32(0).i32(0).u32(0x1F2E3D4C).i32(0)
            if v.legacy > -7: w.i32(0)
            w.i32(o['registry']).i64(o['bulkstart']).i32(0)
            w.i32(0)   # chunk ids
            w.i32(0).i32(0)   # preload
            if ue5 >= 1001: w.i32(0)
            if ue5 >= 1002: w.i64(o['trailer'])
            if ue5 >= 1009: w.i32(-1)
            return bytes(w.b)
        self.fixups = []
        # export data first (names get registered)
        datas = []
        for e in self.exports:
            d = e['data']
            datas.append(d() if callable(d) else d)
        for n in ('/Script/CoreUObject',): self.name(n)
        def tables(o):
            w = W()
            pos = {}
            pos['names'] = o['base']
            for n in self.names:
                w.fstr(n)
                if ue4 >= 504: w.u16(0).u16(0)
            pos['softpaths'] = o['base'] + len(w)
            pos['imports'] = o['base'] + len(w)
            for cp, c, outer, n in self.imports:
                self.fname(w, cp); self.fname(w, c); w.i32(outer); self.fname(w, n)
                if ue4 >= 520: self.fname(w, 'None')
                if ue5 >= 1003: w.i32(0)
            pos['exports'] = o['base'] + len(w)
            for i, e in enumerate(self.exports):
                w.i32(e['cls']).i32(0).i32(e['template']).i32(e['outer'])
                self.fname(w, e['name'])
                w.u32(0x1 | 0x8 if e['outer'] == 0 else 0x8)
                w.i64(len(datas[i])).i64(o['data'][i])
                w.i32(0).i32(0).i32(0)
                if ue5 < 1005: w.raw(b'\0' * 16)
                if ue5 >= 1006: w.i32(0)
                w.u32(0)
                w.i32(0)
                w.i32(1 if e['asset'] else 0)
                if ue5 >= 1003: w.i32(0)
                w.i32(-1).i32(0).i32(0).i32(0).i32(0)
                if ue5 >= 1010: w.i64(0).i64(len(datas[i]))
            pos['depends'] = o['base'] + len(w)
            for _ in self.exports: w.i32(0)
            pos['soft'] = o['base'] + len(w)
            for s in self.soft: self.fname(w, s)
            # thumbnails: data, then the table
            tt = 0
            if self.thumb:
                png, tw, th, cls, obj = self.thumb
                at = o['base'] + len(w)
                w.i32(tw).i32(th).i32(len(png)).raw(png)
                tt = o['base'] + len(w)
                w.i32(1).fstr(cls).fstr(obj).i32(at)
            pos['thumbtable'] = tt
            pos['registry'] = o['base'] + len(w)
            if ue4 >= 521: w.i64(0)
            w.i32(len(self.registry))
            for p, c, tags in self.registry:
                w.fstr(p); w.fstr(c); w.i32(len(tags))
                for k, val in tags: w.fstr(k); w.fstr(val)
            return bytes(w.b), pos
        # pass 1: sizes
        o = dict(total=0, names=0, softpaths=0, exports=0, imports=0, depends=0, soft=0, thumbtable=0, registry=0, bulkstart=0,
                 trailer=0, base=0, data=[0] * len(self.exports))
        tables(o)   # registers every name the tables use, so the name map is complete before sizing
        ssize = len(summary(o))
        o['base'] = ssize
        tb, pos = tables(o)
        o.update(pos)
        total = ssize + len(tb)
        o['total'] = total
        offs, at = [], total
        for d in datas: offs.append(at); at += len(d)
        o['data'] = offs
        o['bulkstart'] = at
        bulk_at = at
        trailer_at = at + len(self.bulk) if self.trailer else 0
        o['trailer'] = trailer_at
        tb, pos = tables(o)
        o.update(pos)
        head = summary(o)
        assert len(head) == ssize, (len(head), ssize)
        body = bytearray(head + tb)
        assert len(body) == total
        # absolute offsets of UE5.0 payloads (stored inside export data)
        for i, d in enumerate(datas):
            d = bytearray(d)
            for fx, p in getattr(self, 'fix_by_export', {}).get(i, []):
                d[fx:fx + 8] = struct.pack('<q', bulk_at + p)
            body += d
        body += self.bulk
        if self.trailer:
            ent = W()
            off = 0
            for h, c, rs in self.trailer:
                ent.raw(h).i64(off).u64(len(c)).u64(rs).u8(0)
                off += len(c)
            hdr_len = 28 + len(ent)
            tr = W().u64(0xD1C43B2E80A5F697).i32(1).u32(hdr_len).u64(off).i32(len(self.trailer)).raw(ent.b)
            for h, c, rs in self.trailer: tr.raw(c)
            tlen = len(tr) + 20
            tr.u64(0x29BFCA045138DE76).u64(tlen).u32(0x9E2A83C1)
            body += tr.b
        return bytes(body)

# ------------------------------------------------------------------ assets
def texture_pkg(ver, name, kind, w, h, tsf='TSF_BGRA8', png=False, mips=1, ue4_zlib=False, method=0, virtualized=False,
                with_thumb=True, srgb=True, comp='TC_Default'):
    p = Pkg(VERSIONS[ver], f'/Game/Textures/{name}')
    p.method = method
    eng = p.package_import('/Script/Engine')
    cls = p.imp('/Script/CoreUObject', 'Class', eng, 'Texture2D')
    tmpl = p.imp('/Script/Engine', 'Texture2D', eng, 'Default__Texture2D')
    rgba = picture(kind, w, h)
    if png:
        mode_rgba = rgba
        payload = png_bytes(w, h, mode_rgba) if tsf == 'TSF_BGRA8' else png_bytes(w, h, bytes(rgba[i * 4] for i in range(w * h)), 'L')
    else:
        payload = mip_chain(rgba, w, h, tsf, mips)
    fix = []
    def data():
        dw = W()
        p.obj_start(dw)
        src = W()
        p.p_int(src, 'SizeX', w); p.p_int(src, 'SizeY', h); p.p_int(src, 'NumSlices', 1); p.p_int(src, 'NumMips', mips)
        p.p_enum8(src, 'Format', 'ETextureSourceFormat', tsf)
        if png:
            if p.v.ue5 >= 1000: p.p_enum8(src, 'CompressionFormat', 'ETextureSourceCompressionFormat', 'TSCF_PNG')
            else: p.p_bool(src, 'bPNGCompressed', True)
        p.none(src)
        p.p_struct(dw, 'Source', 'TextureSource', bytes(src.b))
        if not srgb: p.p_bool(dw, 'SRGB', False)
        if comp != 'TC_Default': p.p_enum8(dw, 'CompressionSettings', 'TextureCompressionSettings', comp)
        p.p_enum8(dw, 'LODGroup', 'TextureGroup', 'TEXTUREGROUP_World')
        p.none(dw)
        dw.i32(0)            # UObject: no GUID
        dw.u8(0).u8(0)       # FStripDataFlags
        p.fixups = []
        p.bulk_header(dw, payload, ue4_zlib=ue4_zlib, virtualized=virtualized)
        fix.extend(p.fixups)
        dw.i32(0)            # cooked platform data count etc.
        return bytes(dw.b)
    p.exp(name, cls, 0, True, data(), tmpl)
    p.fix_by_export = {0: fix}
    if with_thumb:
        t, tw, th = thumb_png(rgba, w, h)
        p.thumb = (t, tw, th, 'Texture2D', name)
    p.registry.append((f'{p.path}.{name}', '/Script/Engine.Texture2D' if p.v.ue5 >= 1007 else 'Texture2D',
                       [('Dimensions', f'{w}x{h}'), ('Format', tsf.replace('TSF_', 'PF_')), ('SRGB', 'True' if srgb else 'False'),
                        ('CompressionSettings', comp), ('HasAlphaChannel', 'True' if tsf == 'TSF_BGRA8' else 'False')]))
    return p, rgba

def sound_pkg(ver, name, seconds, rate, channels, freqs, method=0):
    p = Pkg(VERSIONS[ver], f'/Game/Audio/{name}')
    p.method = method
    eng = p.package_import('/Script/Engine')
    cls = p.imp('/Script/CoreUObject', 'Class', eng, 'SoundWave')
    p.imp('/Script/Engine', 'SoundClass', p.package_import('/Engine/EngineSounds/Master'), 'Master')
    wav = wav_bytes(seconds, rate, channels, freqs)
    fix = []
    def data():
        dw = W()
        p.obj_start(dw)
        p.p_float(dw, 'Duration', seconds); p.p_int(dw, 'NumChannels', channels); p.p_int(dw, 'SampleRate', rate)
        p.p_int(dw, 'TotalSamples', int(seconds * rate))
        p.none(dw)
        dw.i32(0)        # UObject GUID flag
        dw.i32(0)        # bCooked
        p.fixups = []
        p.bulk_header(dw, wav)
        fix.extend(p.fixups)
        dw.raw(b'\x42' * 16)   # CompressedDataGuid
        return bytes(dw.b)
    p.exp(name, cls, 0, True, data())
    p.fix_by_export = {0: fix}
    p.registry.append((f'{p.path}.{name}', 'SoundWave', [('Duration', f'{seconds:.2f}'), ('SampleRate', str(rate)), ('NumChannels', str(channels))]))
    return p, wav

def simple_obj(p, props=()):
    def data():
        dw = W()
        p.obj_start(dw)
        for kind, n, val in props:
            if kind == 'int': p.p_int(dw, n, val)
            elif kind == 'bool': p.p_bool(dw, n, val)
            elif kind == 'float': p.p_float(dw, n, val)
        p.none(dw)
        dw.i32(0)
        return bytes(dw.b)
    return data

def mesh_pkg(ver, name, color, glyph='mesh', skeletal=False, with_thumb=True):
    p = Pkg(VERSIONS[ver], f'/Game/Meshes/{name}')
    p.method = 0
    eng = p.package_import('/Script/Engine')
    cls = p.imp('/Script/CoreUObject', 'Class', eng, 'SkeletalMesh' if skeletal else 'StaticMesh')
    mat = p.package_import('/Game/Materials/M_Base')
    p.imp('/Script/Engine', 'Material', mat, 'M_Base')
    p.exp(name, cls, 0, True, simple_obj(p, [('int', 'LightMapResolution', 64)])())
    bsc = p.class_import('/Script/Engine', 'BodySetup')
    p.exp('BodySetup_0', bsc, 1, False, simple_obj(p)())
    if with_thumb:
        t, tw, th = tile_thumb(color, glyph=glyph)
        p.thumb = (t, tw, th, 'SkeletalMesh' if skeletal else 'StaticMesh', name)
    p.registry.append((f'{p.path}.{name}', 'StaticMesh', [('Triangles', '1240'), ('Vertices', '702'), ('Materials', '1'), ('LODs', '3')]))
    return p

def material_pkg(ver, name, color):
    p = Pkg(VERSIONS[ver], f'/Game/Materials/{name}')
    p.method = 0
    eng = p.package_import('/Script/Engine')
    cls = p.imp('/Script/CoreUObject', 'Class', eng, 'Material')
    tex = p.package_import('/Game/Textures/T_Brick')
    p.imp('/Script/Engine', 'Texture2D', tex, 'T_Brick')
    p.exp(name, cls, 0, True, simple_obj(p, [('bool', 'TwoSided', True)])())
    ec = p.class_import('/Script/Engine', 'MaterialExpressionTextureSample')
    p.exp('MaterialExpressionTextureSample_0', ec, 1, False, simple_obj(p)())
    t, tw, th = tile_thumb(color, glyph='sphere')
    p.thumb = (t, tw, th, 'Material', name)
    return p

def blueprint_pkg(ver, name):
    p = Pkg(VERSIONS[ver], f'/Game/Blueprints/{name}')
    p.method = 0
    eng = p.package_import('/Script/Engine')
    bp = p.imp('/Script/CoreUObject', 'Class', eng, 'Blueprint')
    bgc = p.imp('/Script/CoreUObject', 'Class', eng, 'BlueprintGeneratedClass')
    p.imp('/Script/CoreUObject', 'Class', eng, 'Actor')
    p.imp('/Script/CoreUObject', 'Class', eng, 'StaticMeshComponent')
    m = p.package_import('/Game/Meshes/SM_Chair')
    p.imp('/Script/Engine', 'StaticMesh', m, 'SM_Chair')
    eg = p.class_import('/Script/Engine', 'EdGraph')
    p.exp(name, bp, 0, True, simple_obj(p)())
    p.exp(name + '_C', bgc, 0, False, simple_obj(p)())
    p.exp('Default__' + name + '_C', 2, 0, False, simple_obj(p)())   # class: the generated class (export 2)
    p.exp('EventGraph', eg, 1, False, simple_obj(p)())
    p.soft.append('/Game/Audio/SW_Beep')
    p.registry.append((f'{p.path}.{name}', 'Blueprint', [('ParentClass', "/Script/CoreUObject.Class'/Script/Engine.Actor'"),
                                                        ('NumReplicatedProperties', '0'), ('BlueprintType', 'BPTYPE_Normal')]))
    return p

def level_pkg(ver, name):
    p = Pkg(VERSIONS[ver], f'/Game/Maps/{name}', is_map=True)
    p.method = 0
    eng = p.package_import('/Script/Engine')
    world = p.imp('/Script/CoreUObject', 'Class', eng, 'World')
    level = p.imp('/Script/CoreUObject', 'Class', eng, 'Level')
    sma = p.imp('/Script/CoreUObject', 'Class', eng, 'StaticMeshActor')
    light = p.imp('/Script/CoreUObject', 'Class', eng, 'DirectionalLight')
    for mesh in ('SM_Chair', 'SM_Rock'):
        pk = p.package_import('/Game/Meshes/' + mesh)
        p.imp('/Script/Engine', 'StaticMesh', pk, mesh)
    p.exp(name, world, 0, True, simple_obj(p)())
    p.exp('PersistentLevel', level, 1, False, simple_obj(p)())
    for i in range(3): p.exp(f'StaticMeshActor_{i}', sma, 2, False, simple_obj(p)())
    p.exp('DirectionalLight_0', light, 2, False, simple_obj(p)())
    t, tw, th = tile_thumb((90, 160, 90), glyph='box')
    p.thumb = (t, tw, th, 'World', name)
    return p

# ------------------------------------------------------------------ main
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'testdata', 'unreal'))
    ap.add_argument('--no-search', action='store_true')
    ap.add_argument('--big', action='store_true', help='also 4K textures (needs numpy)')
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    if not a.no_search:
        search_real(out)
    exp_dir = os.path.join(out, 'expected')
    os.makedirs(exp_dir, exist_ok=True)

    made = []
    def save(rel, data):
        path = os.path.join(out, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f: f.write(data)
        made.append((rel, len(data)))
    def tex(ver, name, kind, w, h, **kw):
        p, rgba = texture_pkg(ver, name, kind, w, h, **kw)
        save(f'ue{ver}/{name}.uasset', p.build())
        with open(os.path.join(exp_dir, f'ue{ver}_{name}.png'), 'wb') as f:
            tsf = kw.get('tsf', 'TSF_BGRA8')
            if tsf in ('TSF_G8', 'TSF_G16'):
                f.write(png_bytes(w, h, bytes(rgba[i * 4] for i in range(w * h)), 'L'))
            else:
                f.write(png_bytes(w, h, rgba))

    # UE 4.27: PNG source, zlib-compressed raw G8, mesh, sound, level
    tex('4.27', 'T_Brick', 'brick', 512, 256, png=True)
    tex('4.27', 'T_Mask', 'rings', 256, 256, tsf='TSF_G8', ue4_zlib=True, srgb=False, comp='TC_Masks')
    save('ue4.27/SM_Chair.uasset', mesh_pkg('4.27', 'SM_Chair', (180, 120, 60)).build())
    p, _ = sound_pkg('4.27', 'SW_Beep', 1.0, 44100, 1, [880]); save('ue4.27/SW_Beep.uasset', p.build())
    save('ue4.27/Minimal.umap', level_pkg('4.27', 'Minimal').build())
    # 5.0: raw BGRA8 with alpha (payload after the exports, uncompressed buffer), material, blueprint
    tex('5.0', 'T_Gradient', 'gradient', 256, 256)
    save('ue5.0/M_Base.uasset', material_pkg('5.0', 'M_Base', (200, 60, 60)).build())
    save('ue5.0/BP_Door.uasset', blueprint_pkg('5.0', 'BP_Door').build())
    # 5.1: PNG in the package trailer, sound in the trailer, mesh
    tex('5.1', 'T_Logo', 'logo', 512, 512, png=True)
    p, _ = sound_pkg('5.1', 'SW_Chime', 2.0, 48000, 2, [523.25, 659.25, 783.99]); save('ue5.1/SW_Chime.uasset', p.build())
    save('ue5.1/SM_Rock.uasset', mesh_pkg('5.1', 'SM_Rock', (120, 120, 130)).build())
    # 5.2: RGBA16F (HDR) with LZ4
    tex('5.2', 'T_HDR', 'gradient', 256, 128, tsf='TSF_RGBA16F', method=4, srgb=False, comp='TC_HDR')
    # 5.3: G16 heightmap (LZ4), Oodle (thumbnail fallback), level
    tex('5.3', 'T_Height', 'rings', 256, 256, tsf='TSF_G16', method=4, srgb=False, comp='TC_Grayscale')
    tex('5.3', 'T_Oodle', 'checker', 512, 512, method=3)
    save('ue5.3/L_Arena.umap', level_pkg('5.3', 'L_Arena').build())
    # 5.4: complete type names: PNG, virtualized (thumbnail), sound, blueprint
    tex('5.4', 'T_Albedo', 'brick', 1024, 512, png=True)
    tex('5.4', 'T_Virtual', 'logo', 256, 256, virtualized=True)
    p, _ = sound_pkg('5.4', 'SW_Voice', 1.5, 22050, 1, [220, 330]); save('ue5.4/SW_Voice.uasset', p.build())
    save('ue5.4/BP_Character.uasset', blueprint_pkg('5.4', 'BP_Character').build())
    # 5.5: BGRA8 with a mip chain (LZ4), material
    tex('5.5', 'T_Mips', 'checker', 512, 256, mips=10, method=4)
    save('ue5.5/M_Glass.uasset', material_pkg('5.5', 'M_Glass', (80, 160, 220)).build())
    # 5.6: saved-hash summary (legacy -9): PNG, sound, level
    tex('5.6', 'T_Icon', 'logo', 128, 128, png=True)
    p, _ = sound_pkg('5.6', 'SW_Loop', 3.0, 48000, 2, [110, 165]); save('ue5.6/SW_Loop.uasset', p.build())
    save('ue5.6/L_Map.umap', level_pkg('5.6', 'L_Map').build())
    # 5.7: G8 (uncompressed buffer), skeletal mesh without thumbnail (type tile)
    tex('5.7', 'T_Noise', 'noise', 256, 256, tsf='TSF_G8', srgb=False)
    save('ue5.7/SK_Mannequin.uasset', mesh_pkg('5.7', 'SK_Mannequin', (0, 0, 0), skeletal=True, with_thumb=False).build())
    for rel, n in made: print(f'{n:>9}  {rel}')
    print(f'{len(made)} files in {out}')
    if a.big:
        make_big(out)


# ------------------------------------------------------------------ big textures (display-size decoding, zoom, memory)
#   python -I tools\make-unreal-testdata.py --big      (needs numpy; 4K PNG source and 4K raw BGRA8 with LZ4)
def make_big(out):
    import numpy as np
    n = 4096
    y, x = np.mgrid[0:n, 0:n].astype(np.float32) / n
    rgba = np.zeros((n, n, 4), np.uint8)
    rgba[..., 0] = (127 + 127 * np.sin(x * 60)).astype(np.uint8)
    rgba[..., 1] = (127 + 127 * np.sin(y * 45 + x * 10)).astype(np.uint8)
    rgba[..., 2] = (255 * x * y).astype(np.uint8)
    rgba[..., 3] = 255
    rgba[(np.arange(n) % 512) < 2, :, :3] = 255        # a grid every 512 px: easy to check at 100 %
    rgba[:, (np.arange(n) % 512) < 2, :3] = 255
    flat = rgba.tobytes()
    global picture
    keep = picture
    picture = lambda kind, w, h: flat
    try:
        for ver, name, kw in (('5.4', 'T_Big4K_PNG', dict(png=True)), ('5.3', 'T_Big4K_Raw', dict(method=4))):
            p, _ = texture_pkg(ver, name, 'big', n, n, **kw)
            path = os.path.join(out, f'big/{name}.uasset')
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'wb') as f: f.write(p.build())
            print(os.path.getsize(path), path)
    finally:
        picture = keep

if __name__ == '__main__':
    main()
