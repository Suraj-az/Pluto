"""Small sample files written byte by byte, for types no tool on a normal PC exports: tracker music, Flic, IFF, design packages, AutoCAD's
picture list, Windows compound files and camera RAW layouts. They follow the published layouts and hold nothing private, but they are not
files from those programs, and a report has to say so.

    make(ext, path, picture) -> bool      picture: an RGB Pillow image
"""
import ctypes as C, io, struct, zipfile, zlib
from ctypes import wintypes as W


def jpeg(im, **k): b = io.BytesIO(); im.save(b, "JPEG", quality=95, subsampling=0, **k); return b.getvalue()
def png(im): b = io.BytesIO(); im.save(b, "PNG"); return b.getvalue()
def bmp(im): b = io.BytesIO(); im.save(b, "BMP"); return b.getvalue()


# ---------------------------------------------------------------- compound files, written with Windows' own code
class Storage:
    def __init__(self, ptr): self.p = ptr
    def _call(self, i, *types):
        table = C.cast(C.cast(self.p, C.POINTER(C.c_void_p))[0], C.POINTER(C.c_void_p))
        return C.WINFUNCTYPE(C.c_long, C.c_void_p, *types)(table[i])
    @staticmethod
    def create(path):
        p = C.c_void_p()
        assert C.WinDLL("ole32").StgCreateDocfile(C.c_wchar_p(str(path)), 0x1012, 0, C.byref(p)) == 0
        return Storage(p)
    def stream(self, name, data):
        p = C.c_void_p()
        assert self._call(3, C.c_wchar_p, W.DWORD, W.DWORD, W.DWORD, C.c_void_p)(self.p, name, 0x1012, 0, 0, C.byref(p)) == 0
        s = Storage(p)
        assert s._call(4, C.c_char_p, W.ULONG, C.c_void_p)(p, data, len(data), None) == 0
        s.close()
    def storage(self, name):
        p = C.c_void_p()
        assert self._call(5, C.c_wchar_p, W.DWORD, W.DWORD, W.DWORD, C.c_void_p)(self.p, name, 0x1012, 0, 0, C.byref(p)) == 0
        return Storage(p)
    def close(self): self._call(2)(self.p)


def summary(clip):
    """A SummaryInformation property set whose only property is the thumbnail (17)."""
    clip += bytes(-len(clip) % 4)
    value = struct.pack("<II", 71, len(clip)) + clip
    section = struct.pack("<IIII", 16 + len(value), 1, 17, 16) + value
    fmt = bytes.fromhex("e0859ff2f94f6810ab9108002b27b3d9")
    return struct.pack("<HHI16sI", 0xFFFE, 0, 0x00020006, bytes(16), 1) + fmt + struct.pack("<I", 48) + section


def dib(im): return bmp(im)[14:]


def placed(im, inch=96):
    """The same with the header that says how large it is."""
    h = struct.pack("<IHhhhhHI", 0x9AC6CDD7, 0, 0, 0, im.width, im.height, inch, 0); c = 0
    for v in struct.unpack("<10H", h): c ^= v
    return h + struct.pack("<H", c) + wmf(im)


def wmf(im):
    """A metafile that only copies a bitmap: what old programs store as a preview."""
    w, h = im.size; d = dib(im); rec = []
    R = lambda f, a: rec.append(struct.pack("<IH", (6 + len(a)) // 2, f) + a)
    R(0x020B, struct.pack("<hh", 0, 0)); R(0x020C, struct.pack("<hh", h, w))
    R(0x0F43, struct.pack("<IHhhhhhhhh", 0x00CC0020, 0, h, w, 0, 0, h, w, 0, 0) + d)
    R(0, b""); body = b"".join(rec)
    return struct.pack("<HHHIHIH", 1, 9, 0x300, 9 + len(body) // 2, 0, max(len(r) for r in rec) // 2, 0) + body


def compound(path, im, how):
    s = Storage.create(path)
    if how == "png": s.stream("PreviewPNG", png(im))
    elif how == "wmf": s.stream("\x05SummaryInformation", summary(struct.pack("<iIHHHH", -1, 3, 8, im.width * 26, im.height * 26, 0) + wmf(im)))
    elif how == "dib": s.stream("\x05SummaryInformation", summary(struct.pack("<iI", -1, 8) + dib(im)))
    elif how == "jpeg": s.stream("\x05SummaryInformation", summary(struct.pack("<iI", -1, 0x4A504547) + jpeg(im)))
    s.stream("Contents", b"private words " * 400)
    s.close()
    return True


COMPOUND = {"sldprt": "png", "sldasm": "png", "slddrw": "dib", "max": "wmf", "ppt": "wmf", "pps": "jpeg", "doc": "wmf", "xls": "dib", "vsd": "wmf"}

# ---------------------------------------------------------------- packages: (small picture, large picture)
def xmp_packet(*pages):
    import base64
    t = [base64.b64encode(jpeg(im)).decode() for im in pages]
    return ("<?xpacket begin=''?><x:xmpmeta xmlns:x='adobe:ns:meta/'><xmp:Thumbnails><rdf:Alt>" + "".join(
        "<rdf:li><xmpGImg:format>JPEG</xmpGImg:format><xmpGImg:image>" + "&#xA;".join(x[i:i + 76] for i in range(0, len(x), 76)) + "</xmpGImg:image></rdf:li>" for x in t)
        + "</rdf:Alt></xmp:Thumbnails></x:xmpmeta>").encode()


def ai_without_pdf(im):
    """What Illustrator writes with "Create PDF Compatible File" off: one page that says so, and a small JPEG in the XMP packet."""
    xmp = xmp_packet(im)
    text = b"BT /F1 12 Tf 40 700 Td (This is an Adobe Illustrator File that was) Tj 0 -14 Td (saved without PDF Content.) Tj ET"
    objs = [b"<</Type/Catalog/Pages 2 0 R/Metadata 6 0 R>>", b"<</Type/Pages/Kids[3 0 R]/Count 1>>",
            b"<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]/Contents 4 0 R/Resources<</Font<</F1 5 0 R>>>>>>",
            b"<</Length %d>>stream\n%s\nendstream" % (len(text), text), b"<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>",
            b"<</Type/Metadata/Subtype/XML/Length %d>>stream\n%s\nendstream" % (len(xmp), xmp)]
    out, at = b"%PDF-1.5\n", []
    for i, o in enumerate(objs): at.append(len(out)); out += b"%d 0 obj\n%s\nendobj\n" % (i + 1, o)
    x = len(out)
    return out + b"xref\n0 7\n0000000000 65535 f \n" + b"".join(b"%010d 00000 n \n" % a for a in at) + b"trailer<</Size 7/Root 1 0 R>>\nstartxref\n%d\n%%%%EOF\n" % x


PACKAGE = {"kra": ("preview.png", "mergedimage.png"), "ora": ("Thumbnails/thumbnail.png", "mergedimage.png"), "sketch": (None, "previews/preview.png"),
           "xd": ("thumbnail.png", "preview.png"), "fig": (None, "thumbnail.png"), "xmind": (None, "Thumbnails/thumbnail.png"),
           "procreate": (None, "QuickLook/Thumbnail.png"), "pages": ("preview-micro.jpg", "preview.jpg"), "numbers": ("preview-web.jpg", "preview.jpg"),
           "key": (None, "QuickLook/Thumbnail.jpg"), "cdr": (None, "previews/thumbnail.png"), "fcstd": (None, "thumbnails/Thumbnail.png"),
           "ods": (None, "Thumbnails/thumbnail.png"), "odp": (None, "Thumbnails/thumbnail.png"), "odg": (None, "Thumbnails/thumbnail.png"),
           "vsdx": (None, "docProps/thumbnail.jpeg")}


def package(path, im, small, large):
    enc = lambda n, i: jpeg(i) if n.endswith(("jpg", "jpeg")) else png(i)
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("mimetype", "application/x-sample"); z.writestr("layers/private.xml", "<x>private words</x>" * 500)
        if small: z.writestr(small, enc(small, im.resize((im.width * 4 // 5, im.height * 4 // 5))))
        z.writestr(large, enc(large, im))
    return True


def dwg(path, im):
    head = b"AC1032" + bytes(7) + struct.pack("<I", 512) + bytes(495)
    mark = bytes.fromhex("1f256d07d43628289d57ca3f9d44102b"); d = png(im); junk = b"\0" * 80
    at = 512 + 21 + 18
    return open(path, "wb").write(head + mark + struct.pack("<IB", 0, 2) + struct.pack("<BII", 1, at, 80) + struct.pack("<BII", 6, at + 80, len(d)) + junk + d + bytes(999)) > 0


def affinity(path, im):     # an embedded picture first, the preview last
    d = png(im)
    return open(path, "wb").write(b"\0\xffKA\x0b\0\x08\0nsrP#Inf" + bytes(900) + png(im.convert("L").resize((90, 60))) + b"#FAT" + bytes(300) + b"\xff" * 4 + b"Thmb\1\0\0\0"
                                  + struct.pack("<IIII", len(d) + 41, 29, 0, len(d) + 28) + b"\0\0\1" + d + bytes(8)) > 0


def indd(path, im):         # the second copy of the first page is the newer one; the first points at the wrong place
    other = im.rotate(180)
    head = lambda turn, pages: (bytes.fromhex("0606edf5d81d46e5bd31efe7fe74b71d") + b"DOCUMENT\1" + bytes(239) + struct.pack("<QII", turn, 0, 0) + struct.pack("<I", pages)).ljust(4096, b"\0")
    obj = lambda d: bytes.fromhex("de3939795188 4b6c8e63eef8aee0dd38".replace(" ", "")) + struct.pack("<IIII", 1, 0, len(d), 0) + d + bytes.fromhex("fdcedb70f786 4b4fa4d3c728b3417106".replace(" ", "")) + bytes(16)
    xmp = xmp_packet(im, other)
    return open(path, "wb").write(head(4, 2) + head(5, 3) + bytes(4096) + obj(b"private words " * 50) + obj(struct.pack("<I", len(xmp)) + xmp)) > 0


def idml(path, im):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("mimetype", "application/vnd.adobe.indesign-idml-package"); z.writestr("Stories/Story_u1.xml", "<x>private words</x>" * 500); z.writestr("META-INF/metadata.xml", xmp_packet(im))
    return True


def clip(path, im):
    import os, sqlite3
    tmp = path + ".tmp"
    db = sqlite3.connect(tmp); db.execute("CREATE TABLE Project(a)"); db.executemany("INSERT INTO Project VALUES(?)", [("private words " * 20,)] * 300)
    db.execute("CREATE TABLE CanvasPreview(_PW_ID INTEGER PRIMARY KEY, CanvasId INTEGER, ImageData BLOB)"); db.execute("INSERT INTO CanvasPreview VALUES(1, 1, ?)", (png(im),)); db.commit(); db.close()
    data = open(tmp, "rb").read(); os.remove(tmp)
    chunk = lambda n, d: b"CHNK" + n + struct.pack(">Q", len(d)) + d
    body = chunk(b"Head", bytes(40)) + chunk(b"Exta", b"x" * 7001) + chunk(b"SQLi", data) + chunk(b"Foot", b"")
    return open(path, "wb").write(b"CSFCHUNK" + struct.pack(">QQ", len(body) + 24, 24) + body) > 0


def pdn(path, im):
    import base64
    x = f'<pdnImage width="{im.width}" height="{im.height}" layers="1" savedWithVersion="4.21.1.1"><custom><thumb png="{base64.b64encode(png(im)).decode()}" /></custom></pdnImage>'.encode()
    return open(path, "wb").write(b"PDN3" + struct.pack("<I", len(x))[:3] + x + b"\0\1" + bytes(900)) > 0


SAVED = {"afdesign": affinity, "afphoto": affinity, "afpub": affinity, "af": affinity, "indd": indd, "idml": idml, "clip": clip, "pdn": pdn}


def skp(path, im):
    return open(path, "wb").write(b"\xff\xfe\xff\x0e" + "SketchUp Model".encode("utf-16-le") + bytes(300) + png(im.resize((32, 20))) + bytes(77) + png(im) + bytes(5000)) > 0


# ---------------------------------------------------------------- old pictures and animations
def seven(path, files):   # a 7z archive, stored, small enough for one-byte numbers
    data = b"".join(files.values()); names = "".join(n + "\0" for n in files).encode("utf-16-le"); u32 = lambda v: struct.pack("<I", v & 0xFFFFFFFF)
    assert len(data) < 128 and len(names) < 127
    head = bytes((1, 4, 6, 0, 1, 9, len(data), 0, 7, 11, 1, 0, 1, 1, 0, 12, len(data), 0, 8, 13, len(files), 9, *[len(v) for v in list(files.values())[:-1]], 10, 1))
    head += b"".join(u32(zlib.crc32(v)) for v in files.values()) + bytes((0, 0, 5, len(files), 17, len(names) + 1, 0)) + names + b"\0\0"
    start = struct.pack("<QQI", len(data), len(head), zlib.crc32(head))
    path.write_bytes(b"7z\xbc\xaf\x27\x1c\0\4" + u32(zlib.crc32(start)) + start + data + head)


def palette(im): q = im.quantize(256); p = (q.getpalette() or []) + [0] * 768; return q.tobytes(), bytes(p[:768])


def flic(path, im, fli):
    w, h = (320, 200) if fli else im.size; pix, pal = palette(im.resize((w, h)))
    chunk = lambda t, d: struct.pack("<IH", 6 + len(d), t) + d
    copy = chunk(16, pix); colour = chunk(11, struct.pack("<HBB", 1, 0, 0) + bytes(v >> 2 for v in pal)) if fli else chunk(4, struct.pack("<HBB", 1, 0, 0) + pal)
    frame = lambda cs: struct.pack("<IHH8x", 16 + sum(map(len, cs)), 0xF1FA, len(cs)) + b"".join(cs)
    fr = [frame([colour, copy])] + [frame([copy]) for _ in range(20)]
    size = 128 + sum(map(len, fr))
    head = struct.pack("<IHHHHHHI", size, 0xAF11 if fli else 0xAF12, 20, w, h, 8, 3, 5 if fli else 70)
    head += bytes(80 - len(head)) + struct.pack("<II", 128, 128 + len(fr[0])); head += bytes(128 - len(head))
    return open(path, "wb").write(head + b"".join(fr)) > 0


def iff(path, im, chunky):
    w, h = im.size; pix, pal = palette(im); ck = lambda n, d: n + struct.pack(">I", len(d)) + d + bytes(len(d) & 1)
    if chunky: body = b"".join(pix[y * w:(y + 1) * w] + bytes(w & 1) for y in range(h))
    else:
        body = bytearray(); rb = (w + 15) // 16 * 2
        for y in range(h):
            row = pix[y * w:(y + 1) * w]
            for b in range(8):
                line = bytearray(rb)
                for x, v in enumerate(row):
                    if v >> b & 1: line[x >> 3] |= 128 >> (x & 7)
                body += line
    d = (b"PBM " if chunky else b"ILBM") + ck(b"BMHD", struct.pack(">HHhhBBBBHBBhh", w, h, 0, 0, 8, 0, 0, 0, 0, 1, 1, w, h)) + ck(b"CMAP", pal) + ck(b"BODY", bytes(body))
    return open(path, "wb").write(ck(b"FORM", d)) > 0


# ---------------------------------------------------------------- camera RAW layouts, the sensor data replaced by noise
def tiff(ifds, blobs, le=True, magic=42, base=8):
    """ifds: [[(tag, type, count, value or ('blob', i) or ('ifd', i))]]; the first one is the root, chained ones follow by name."""
    e = "<" if le else ">"; at = base; where = []
    for d in ifds: where.append(at); at += 2 + 12 * len(d) + 4
    pos = []
    for b in blobs: pos.append(at); at += len(b) + (len(b) & 1)
    o = (b"II" if le else b"MM") + struct.pack(e + "HI", magic, base)
    for i, d in enumerate(ifds):
        o += struct.pack(e + "H", len(d))
        for tag, ty, n, v in sorted(d):
            v = pos[v[1]] if isinstance(v, tuple) and v[0] == "blob" else where[v[1]] if isinstance(v, tuple) else v
            o += struct.pack(e + "HHI", tag, ty, n) + (struct.pack(e + "HH", v, 0) if ty == 3 and n == 1 else struct.pack(e + "I", v))
        o += struct.pack(e + "I", 0)
    for b in blobs: o += b + bytes(len(b) & 1)
    return o


def raw(ext, path, im):
    from PIL import Image
    big, small, noise = jpeg(im.resize((im.width * 2, im.height * 2), 0)), jpeg(im.resize((160, 120))), bytes(range(256)) * 200
    turned = jpeg(im.resize((im.width * 2, im.height * 2), 0).transpose(Image.Transpose.ROTATE_90))   # stored on its side, tag 6 turns it upright
    lossless = b"\xff\xd8\xff\xc3" + struct.pack(">HBHHB", 11, 14, 4000, 6000, 1) + b"\1\x11\0" + noise
    if ext == "raf":
        d = b"FUJIFILMCCD-RAW 0201FF000000Sample".ljust(84, b"\0") + struct.pack(">II", 160, len(big)); return open(path, "wb").write(d.ljust(160, b"\0") + big + noise) > 0
    if ext == "cr3":
        box = lambda n, d: struct.pack(">I", 8 + len(d)) + n + d
        cmt = tiff([[(0x112, 3, 1, 6)]], [])
        moov = box(b"moov", box(b"uuid", bytes.fromhex("85c0b687820f11e08111f4ce462b6a48") + box(b"CMT1", cmt) + box(b"THMB", bytes(12) + small)))
        prvw = box(b"uuid", bytes.fromhex("eaf42b5e1c984b88b9fbb7dc406e4d16") + bytes(8) + box(b"PRVW", bytes(12) + struct.pack(">I", len(turned)) + turned))
        return open(path, "wb").write(box(b"ftyp", b"crx \0\0\0\1crx isom") + moov + prvw + box(b"mdat", noise)) > 0
    if ext == "x3f":   # Sigma: sections, with the directory at the end; stored on its side, the header says by how much
        sec = lambda kind, w, h, b: b"SECi" + struct.pack("<6I", 0x20000, 2, kind, w, h, 0) + b
        a, b, c = sec(11, 160, 120, small), sec(18, im.height * 2, im.width * 2, turned), sec(30, 6000, 4000, noise); at = [64, 64 + len(a), 64 + len(a) + len(b)]
        d = (b"FOVb" + struct.pack("<I", 0x20002) + bytes(16) + struct.pack("<IIII", 0, im.width * 2, im.height * 2, 90)).ljust(64, b"\0") + a + b + c
        return open(path, "wb").write(d + b"SECd" + struct.pack("<II", 0x20000, 3) + b"".join(struct.pack("<II", o, len(s)) + b"IMA2" for o, s in zip(at, (a, b, c))) + struct.pack("<I", len(d))) > 0
    if ext == "mos":   # Leaf: the sensor's bare values as the TIFF picture, the JPEG among named packets
        pk = lambda n, b: b"PKTS" + struct.pack(">I", 1) + n.ljust(40, b"\0") + struct.pack(">I", len(b)) + b
        leaf = pk(b"camera_profile", pk(b"CamProf_name", b"Sample\0")) + pk(b"JPEG_preview_info", b"8\n640\n400\n1\0") + pk(b"JPEG_preview_data", big); bare = bytes([0, 9]) * (600 * 400)
        d = tiff([[(0x100, 4, 1, 600), (0x101, 4, 1, 400), (0x102, 3, 1, 16), (0x103, 3, 1, 1), (0x106, 3, 1, 1), (0x111, 4, 1, ("blob", 1)), (0x115, 3, 1, 1), (0x116, 4, 1, 400), (0x117, 4, 1, len(bare)),
                   (0x8606, 2, len(leaf), ("blob", 0))]], [leaf, bare], le=False)
        return open(path, "wb").write(d) > 0
    if ext in ("ori", "orf"):   # Olympus: the maker's note has its own directory, which points at the JPEG
        note = bytearray(b"OLYMPUS\0II\3\0" + struct.pack("<H", 1) + struct.pack("<HHII", 0x2020, 13, 1, 30) + bytes(4) + struct.pack("<H", 2) + struct.pack("<HHII", 0x101, 4, 1, 60) + struct.pack("<HHII", 0x102, 4, 1, len(big)) + bytes(4)).ljust(60, b"\0") + big
        d = tiff([[(0x112, 3, 1, 1), (0x8769, 4, 1, ("ifd", 1))], [(0x927C, 7, len(note), ("blob", 0))]], [bytes(note), noise]); return open(path, "wb").write(b"IIRS" + d[4:]) > 0
    if ext == "rw2": d = tiff([[(0x2E, 7, len(big), ("blob", 0)), (0x112, 3, 1, 1)]], [big, noise], magic=0x55)
    elif ext == "cr2":
        d = tiff([[(0x103, 3, 1, 6), (0x111, 4, 1, ("blob", 0)), (0x117, 4, 1, len(turned)), (0x112, 3, 1, 6), (0x14A, 4, 1, ("ifd", 1))],
                  [(0x103, 3, 1, 6), (0x111, 4, 1, ("blob", 1)), (0x117, 4, 1, len(lossless))]], [turned, lossless])
    else:   # NEF, ARW, DNG, PEF, SRW ...: a small JPEG in the first directory, a large one in a sub-directory
        d = tiff([[(0x112, 3, 1, 1), (0x201, 4, 1, ("blob", 0)), (0x202, 4, 1, len(small)), (0x14A, 4, 1, ("ifd", 1))],
                  [(0x103, 3, 1, 7), (0x111, 4, 1, ("blob", 1)), (0x117, 4, 1, len(big)), (0x14A, 4, 1, ("ifd", 2))],
                  [(0x103, 3, 1, 7), (0x111, 4, 1, ("blob", 2)), (0x117, 4, 1, len(lossless))]], [small, big, lossless], le=ext not in ("nef", "pef"))
    return open(path, "wb").write(d) > 0


RAWS = "cr2 cr3 nef nrw arw srf sr2 dng rw2 raf pef srw 3fr erf kdc iiq rwl raw x3f mos ori orf dcr".split()


# ---------------------------------------------------------------- icons, cursors and metafiles
def icns(im, small=False):
    """A Mac icon: 32 pixels as packed colours with a mask, 256 as PNG, and a JPEG 2000 entry nothing here can read."""
    ent = lambda n, b: n + struct.pack(">I", 8 + len(b)) + b
    s = im.convert("RGB").resize((32, 32), 0); px = s.tobytes(); body = b""
    for c in range(3):   # runs of one colour, up to 130 long
        p, i = px[c::3], 0
        while i < len(p):
            n = 1
            while i + n < len(p) and n < 130 and p[i + n] == p[i]: n += 1
            if n >= 3: body += bytes([n + 125, p[i]])
            else: body += bytes([n - 1]) + p[i:i + n]
            i += n
    d = ent(b"il32", body) + ent(b"l8mk", bytes([255] * 512 + [128] * 512))
    if not small: d += ent(b"ic08", png(im.resize((256, 256), 0))) + ent(b"ic09", b"\0\0\0\x0cjP  \r\n\x87\n" + bytes(200))
    return b"icns" + struct.pack(">I", 8 + len(d)) + d


def ani(pics, order=(0, 1, 0, 2), rates=(6, 12, 6, 30)):
    """An animated cursor: an icon per picture, an order and a time (sixtieths of a second) for each step."""
    ck = lambda n, b: n + struct.pack("<I", len(b)) + b + bytes(len(b) & 1)
    def ico(im): b = io.BytesIO(); im.save(b, "ICO", sizes=[im.size], bitmap_format="bmp"); return b.getvalue()
    body = b"ACON" + ck(b"anih", struct.pack("<9I", 36, len(pics), len(order), 0, 0, 32, 1, 6, 3)) + ck(b"rate", struct.pack(f"<{len(rates)}I", *rates)) + ck(b"seq ", struct.pack(f"<{len(order)}I", *order))
    body += ck(b"LIST", b"fram" + b"".join(ck(b"icon", ico(p)) for p in pics)); return b"RIFF" + struct.pack("<I", len(body)) + body


def ase(size, frames, layers=(("Pixels", 1, 0, 255, 0),), depth=32, colours=(), tags=(), clear=0, ratio=(1, 1), extra=b""):
    """An Aseprite sprite. frames: [(ms, [(layer, x, y, opacity, z, picture or frame number)])]; a picture is (w, h, bytes). layers: (name, flags, mode, opacity, level)."""
    ck = lambda t, b: struct.pack("<IH", 6 + len(b), t) + b
    s = lambda t: struct.pack("<H", len(t.encode())) + t.encode()
    out = b""
    for i, (ms, cels) in enumerate(frames):
        c = []
        if not i:
            if colours: c.append(ck(0x2019, struct.pack("<III", len(colours), 0, len(colours) - 1) + bytes(8) + b"".join(struct.pack("<H4B", 0, *x) for x in colours)))
            c += [ck(0x2004, struct.pack("<HHHHHHB3x", f, 0, lv, 0, 0, mode, op) + s(n)) for n, f, mode, op, lv in layers]
            if tags: c.append(ck(0x2018, struct.pack("<H8x", len(tags)) + b"".join(struct.pack("<HHBH6x4x", a, b, w, 0)[:17] + s(n) for n, a, b, w in tags)))
            if extra: c.append(extra)
        for lay, x, y, op, z, pic in cels:
            c.append(ck(0x2005, struct.pack("<HhhBHh5x", lay, x, y, op, 1 if isinstance(pic, int) else 2, z) + (struct.pack("<H", pic) if isinstance(pic, int) else struct.pack("<HH", *pic[:2]) + zlib.compress(pic[2]))))
        body = b"".join(c); out += struct.pack("<IHHH2xI", 16 + len(body), 0xF1FA, len(c), ms, len(c)) + body
    head = struct.pack("<IHHHHHIHIIB3xHBB", 128 + len(out), 0xA5E0, len(frames), *size, depth, 1, 100, 0, 0, clear, len(colours), *ratio)
    return head.ljust(128, b"\0") + out


def emf(im):
    """An enhanced metafile that only copies a bitmap, 160 x 100 mm."""
    w, h = im.size; d = dib(im); head, bits = d[:40], d[40:]
    rec = struct.pack("<II4i6i4IIIii", 81, 80 + len(d), 0, 0, w - 1, h - 1, 0, 0, 0, 0, w, h, 80, 40, 120, len(bits), 0, 0x00CC0020, w, h) + d
    eof = struct.pack("<5I", 14, 20, 0, 16, 20); size = 88 + len(rec) + len(eof)
    return struct.pack("<II4i4iIIIIHHIIIiiii", 1, 88, 0, 0, w - 1, h - 1, 0, 0, 16000, 10000, 0x464D4520, 0x10000, size, 3, 1, 0, 0, 0, 0, 1920, 1200, 960, 600) + rec + eof


# ---------------------------------------------------------------- tracker music: one square wave, a few notes
def tracker(ext, path):
    wave = bytes([60] * 32 + [196] * 32) * 32; n = len(wave); title = b"sample song"
    if ext == "mod":
        o = title.ljust(20, b"\0") + b"square".ljust(22, b"\0") + struct.pack(">HBBHH", n // 2, 0, 64, 0, n // 2) + (bytes(22) + struct.pack(">HBBHH", 0, 0, 0, 0, 1)) * 30
        o += bytes([4, 127]) + bytes(128) + b"M.K."
        p = bytearray(1024)
        for r in range(0, 64, 8): p[r * 16:r * 16 + 4] = struct.pack(">HH", 428 - r, 0x1000)
        return o + p + wave
    if ext == "s3m":
        head = title.ljust(28, b"\0") + b"\x1a\x10\0\0" + struct.pack("<HHHHHH", 2, 1, 1, 0, 0x1320, 2) + b"SCRM" + bytes([64, 6, 125, 48, 0, 0]) + bytes(10) + bytes([0] + [255] * 31)
        head += bytes([0, 255]) + struct.pack("<HH", 0x80 // 16, 0x100 // 16)
        ins = bytes([1]) + b"SQUARE.SMP".ljust(12, b"\0") + bytes([0]) + struct.pack("<H", 0x200 // 16) + struct.pack("<III", n, 0, n) + bytes([64, 0, 0, 1]) + struct.pack("<I", 8363) + bytes(12) + b"square".ljust(28, b"\0") + b"SCRS"
        rows = b"".join((bytes([0x20, 0x40 + r // 8, 1]) if r % 8 == 0 else b"") + b"\0" for r in range(64))
        pat = struct.pack("<H", len(rows) + 2) + rows
        return (head.ljust(0x80, b"\0") + ins).ljust(0x100, b"\0") + pat.ljust(0x100, b"\0") + bytes(b ^ 128 for b in wave)
    if ext == "xm":
        head = b"Extended Module: " + title.ljust(20, b" ") + b"\x1a" + b"sample".ljust(20, b" ") + struct.pack("<HI", 0x104, 276) + struct.pack("<HHHHHHHH", 1, 0, 2, 1, 1, 1, 6, 125) + bytes(256)
        cells = b"".join((bytes([49 + r // 8, 1, 0x50, 0, 0]) if r % 8 == 0 else b"\x80") + b"\x80" for r in range(64))
        pat = struct.pack("<IBHH", 9, 0, 64, len(cells)) + cells
        ins = struct.pack("<I", 263) + b"square".ljust(22, b"\0") + b"\0" + struct.pack("<HI", 1, 40) + bytes(263 - 33)
        smp = struct.pack("<IIIBbBBbB", n, 0, n, 64, 0, 1, 128, 0, 0) + b"square".ljust(22, b"\0")
        d = bytes([wave[0]] + [(wave[i] - wave[i - 1]) & 255 for i in range(1, n)])
        return head + pat + ins + smp + d
    if ext == "it":
        head = b"IMPM" + title.ljust(26, b"\0") + b"\x04\x10" + struct.pack("<HHHHHHHH", 2, 0, 1, 1, 0x214, 0x200, 9, 0) + bytes([128, 48, 6, 125, 128, 0]) + bytes(10) + bytes([32] * 64) + bytes([64] * 64)
        head += bytes([0, 255]); s_at = len(head) + 8; p_at = s_at + 80
        rows = b"".join((bytes([0x81, 3, 60 + r // 8, 1]) if r % 8 == 0 else b"") + b"\0" for r in range(64))
        pat = struct.pack("<HHI", len(rows), 64, 0) + rows; d_at = p_at + len(pat)
        smp = b"IMPS" + b"SQUARE.SMP".ljust(12, b"\0") + bytes([0, 64, 0x11, 64]) + b"square".ljust(26, b"\0") + bytes([1, 32]) + struct.pack("<IIIIIII", n, 0, n, 8363, 0, 0, d_at) + bytes(4)
        return head + struct.pack("<II", s_at, p_at) + smp + pat + wave
    if ext == "stm":
        head = title.ljust(20, b"\0") + b"!Scream!" + bytes([0x1A, 2, 2, 21, 0x60, 1, 64]) + bytes(13)
        ins = b"SQUARE.SMP".ljust(12, b"\0") + bytes(2) + struct.pack("<HHHHBBHIH", 1168 // 16 + 1024 // 16, n, 0, n, 64, 0, 8363, 0, 0)
        ins += (bytes(12) + bytes(2) + struct.pack("<HHHHBBHIH", 0, 0, 0, 0xFFFF, 0, 0, 8363, 0, 0)) * 30
        order = bytes([0]) + bytes([99] * 127); p = bytearray([251, 0, 0, 0] * 256)   # 251: an empty cell
        for r in range(0, 64, 8): p[r * 16:r * 16 + 4] = bytes([0x30 + r // 8, 1 << 3 | 1, 0x80, 0])
        p = bytes(b"".join(bytes(p[i:i + 4]) if p[i] != 251 else bytes([255, 1, 0x80, 0]) for i in range(0, 1024, 4)))
        body = head + ins + order
        return body + p + bytes(-(len(body) + len(p)) % 16) + wave
    if ext == "mtm":
        head = b"MTM\x10" + title.ljust(20, b"\0") + struct.pack("<HBBHBBBB", 1, 0, 0, 0, 1, 0, 64, 4) + bytes([8] * 32)
        smp = b"square".ljust(22, b"\0") + struct.pack("<IIIBBB", n, 0, n, 0, 64, 0)
        t = bytearray(192)
        for r in range(0, 64, 8): pitch = 24 + r // 8; t[r * 3:r * 3 + 3] = bytes([pitch << 2 | 0, 1 << 4, 0])
        return head + smp + bytes(128) + bytes(t) + struct.pack("<32H", 1, *[0] * 31) + bytes(b ^ 128 for b in wave)
    if ext == "669":
        head = b"if" + title.ljust(108, b" ") + bytes([1, 1, 0]) + bytes([0]) + bytes([255] * 127) + bytes([4] * 128) + bytes([63] * 128)
        smp = b"SQUARE.SMP\0\0\0" + struct.pack("<III", n, 0, n)
        cell = lambda on, note: bytes([note << 2, 0x0F, 0xFF]) if on else bytes([0xFE, 0, 0xFF])
        pat = b"".join(cell(c == 0 and r % 8 == 0, 20 + r // 8) for r in range(64) for c in range(8))
        return head + smp + pat + bytes(b ^ 128 for b in wave)


TRACKERS = "mod s3m xm it stm mtm 669".split()


def make(ext, path, im):
    path = str(path)
    if ext in PACKAGE: return package(path, im, *PACKAGE[ext])
    if ext in COMPOUND: return compound(path, im, COMPOUND[ext])
    if ext in RAWS: return raw(ext, path, im)
    if ext in TRACKERS: return open(path, "wb").write(tracker(ext, path)) > 0
    if ext in SAVED: return SAVED[ext](path, im)
    if ext == "dwg": return dwg(path, im)
    if ext == "skp": return skp(path, im)
    if ext in ("flc", "fli"): return flic(path, im, ext == "fli")
    if ext in ("iff", "ilbm", "lbm"): return iff(path, im, ext == "lbm")
    if ext == "ai": im.save(path, "PDF", resolution=72); return True
    return False
