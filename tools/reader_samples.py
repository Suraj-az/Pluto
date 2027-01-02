"""Small locally generated preview fixtures keyed by the compiled reader id."""
import io
import json
import os
from pathlib import Path
import runpy
import sqlite3
import struct
import subprocess
import zipfile

from PIL import Image
import type_samples as types
from sample_certificate import CERT


def helpers(name):
    return runpy.run_path(str(Path(__file__).with_name(name + ".py")))


def make(folder, exe):
    import docx
    import openpyxl

    folder.mkdir(parents=True)
    routes = {}

    def put(reader, name, data=None):
        assert reader not in routes, reader
        path = folder / name
        if data is not None:
            path.write_bytes(data if isinstance(data, bytes) else data.encode("utf8"))
        routes[reader] = path
        return path

    def archive(reader, name, entries):
        with zipfile.ZipFile(put(reader, name), "w") as z:
            for key, value in entries.items():
                z.writestr(key, value)

    def encode(name, source, *options):
        subprocess.run([exe.with_name("ffmpeg.exe"), "-nostdin", "-loglevel", "error", "-f", "lavfi",
                        "-i", source, "-t", "0.4", *options, name], timeout=20, check=True)

    im = Image.new("RGB", (180, 130), "#d45624")
    im.paste("#518fed", (0, 0, 60, 80))
    png = types.png(im)
    put("image.wic", "picture.jpeg", types.jpeg(im))
    encode(put("media.video", "clip.mp4"), "color=blue:size=160x120:rate=10", "-c:v", "mpeg4")
    encode(put("media.audio", "audio.wav"), "anullsrc=r=16000:cl=mono")
    frames = []
    for n in range(4):
        p = folder / f"frame{n:03}.png"
        p.write_bytes(png)
        frames.append(str(p))
    put("media.sequence", "frames.gseq", "#pluto-sequence 1\nfps=24\n" + "\n".join(frames) + "\n")
    im.save(put("media.still", "raw.tga"), "TGA")
    vfx = helpers("test-vfx-previews")
    put("image.exr", "layers.exr", vfx["exr"]())
    put("image.range", "depth.pfm", b"Pf\n64 32\n-1.0\n" + struct.pack("<64f", *(i / 64 for i in range(64))) * 32)
    tiff = io.BytesIO()
    im.save(tiff, "TIFF")
    ps = b"%!PS-Adobe-3.0 EPSF-3.0\n%%BoundingBox: 0 0 180 130\n%%EOF\n"
    put("image.eps", "drawing.epsf", struct.pack("<7IH", 0xc6d3d0c5, 30, len(ps), 0, 0, 30+len(ps),
                                                  len(tiff.getvalue()), 0xffff) + ps + tiff.getvalue())
    for kind, ext in (("image.saved", "kra"), ("image.saved_office", "vsdx")):
        types.make(ext, put(kind, "art." + ext), im)
    cel = (im.width, im.height, im.convert("RGBA").tobytes())
    put("image.sprite", "sprite.aseprite", types.ase(im.size, [(100, [(0, 0, 0, 255, 0, cel)])]))
    put("image.svg", "icon.svg", '<svg xmlns="http://www.w3.org/2000/svg" width="80" height="80"><circle r="30" cx="40" cy="40"/></svg>')
    a = helpers("test-lottie")
    layer = a["layer"](1, a["rect"](1, 2, 31, 36), a["fill"]((10, 90, 200)))
    put("image.lottie", "animation.lottie", json.dumps(a["doc"](layer)))
    put("image.metafile", "drawing.emf", types.emf(im))
    put("image.cad", "drawing.dxf", "0\nSECTION\n2\nENTITIES\n0\nLINE\n8\n0\n10\n0\n20\n0\n11\n50\n21\n40\n0\nENDSEC\n0\nEOF\n")
    im.save(put("docs.pdf", "document.pdf"), "PDF")
    put("docs.palette", "red.aco", struct.pack(">7H", 1, 1, 0, 65535, 0, 0, 0))
    put("docs.lut", "color.cube", "LUT_3D_SIZE 2\n" + "".join(f"{i&1} {i>>1&1} {i>>2}\n" for i in range(8)))
    put("docs.markdown", "notes.mkdn", "# Heading\n\nText **in bold**\n")
    put("docs.csv", "table.tsv", "a\tb\n1\t2\n2\t3\n")
    put("docs.json", "items.json", '{"items":[{"id":1},{"id":2}]}')
    put("docs.text", "notes.txt", "a short text document\nnext line\n")
    put("docs.sniff", "plain.unknownreader", "detected as text\n" * 6)
    put("files.diagram", "figure.drawio", '<mxfile><diagram name="Page 1"><mxGraphModel><root><mxCell id="0"/><mxCell id="1" parent="0"/><mxCell id="2" value="Test" vertex="1" parent="1"><mxGeometry x="40" y="40" width="180" height="80" as="geometry"/></mxCell></root></mxGraphModel></diagram></mxfile>')
    put("files.route", "track.gpx", '<gpx version="1.1"><trk><trkseg><trkpt lat="40" lon="-2"/><trkpt lat="41" lon="-3"/></trkseg></trk></gpx>')
    old = helpers("test-old-office")
    put("files.word97", "example.doc", old["word95"]("Sample paragraph\r"))
    slide = old["slide"](old["shape"](1, 200, 200, 4800, 900, text=old["words"](0, "Sample template")))
    put("files.slides", "template.pot", old["deck"]([slide], old["slide"](kind=0x3f8)))
    doc = docx.Document()
    doc.add_paragraph("A new document")
    doc.save(put("files.word", "office.docx"))
    put("files.message", "someone.vcard", "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Example Person\r\nEND:VCARD\r\n")
    put("files.calendar", "availability.ifb", "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VFREEBUSY\r\nFREEBUSY:20260101T000000Z/20260101T010000Z\r\nEND:VFREEBUSY\r\nEND:VCALENDAR\r\n")
    book = openpyxl.Workbook()
    book.active.append(["Name", "Price"])
    book.active.append(["Apple", 2])
    book.save(put("files.sheet", "book.xlsx"))
    db = sqlite3.connect(put("files.sqlite", "rows.sqlite"))
    db.execute("CREATE TABLE numbers (val INTEGER)")
    db.execute("INSERT INTO numbers VALUES(42)")
    db.commit()
    db.close()
    archive("files.archive", "app.war", {"WEB-INF/web.xml": "<web-app/>"})
    put("files.torrent", "entry.torrent", b"d4:infod6:lengthi8e4:name8:file.txt12:piece lengthi8e6:pieces20:abcdefghijklmnopqrstee")
    archive("files.comic", "book.cbz", {"001.png": png, "002.png": png})
    archive("files.epub", "story.epub", {
        "mimetype": "application/epub+zip",
        "META-INF/container.xml": '<container><rootfiles><rootfile full-path="book.opf"/></rootfiles></container>',
        "book.opf": '<package><metadata><title>Chapter</title></metadata><manifest><item id="a" href="a.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="a"/></spine></package>',
        "a.xhtml": "<html><body><h1>Chapter one</h1><p>First line</p></body></html>"})
    put("files.notebook", "work.ipynb", json.dumps(dict(nbformat=4, nbformat_minor=4, metadata={},
        cells=[dict(cell_type="markdown", metadata={}, source=["# Chapter one\n"])])))
    put("files.ebook", "story.fb2", "<FictionBook><body><section><title><p>Title</p></title><p>A story</p></section></body></FictionBook>")
    put("files.program", "app.exe", exe.read_bytes())
    put("files.certificate", "example.cer", CERT)
    put("files.key", "private.key", "-----BEGIN PRIVATE KEY-----\nQUJD\n-----END PRIVATE KEY-----\n")
    put("files.font", "font.ttf", (Path(os.environ["SystemRoot"])/"Fonts"/"arial.ttf").read_bytes())
    p = put("files.folder", "folder")
    p.mkdir()
    (p/"hello.txt").write_text("preview")
    put("files.shortcut", "link.url", "[InternetShortcut]\r\nURL=https://example.invalid/\r\n")
    put("files.appledouble", "._picture.jpeg", struct.pack(">II16xH", 0x51607, 0x20000, 0))
    put("files.info", "binary.unrecognized", bytes(range(256))*8)
    put("model.d3d", "triangle.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n")
    put("model.cloud", "points.xyz", "".join(f"{i%10} {i//10} {i%7}\n" for i in range(100)))
    put("project.pureref", "ideas.pur", vfx["board"](folder, png))
    projects = helpers("test-project-inspection")["fixtures"]()
    for name, key in (("timeline.prproj", "premiere"), ("composition.aep", "aftereffects"), ("template.mogrt", "mogrt")):
        put("project."+key, name, projects[name][0])
    put("project.houdini", "scene.hip", vfx["scene"](png))
    texture, _ = helpers("make-unreal-testdata")["texture_pkg"]("5.4", "T_Example", "brick", 64, 64, png=True)
    put("unreal.asset", "texture.uasset", texture.build())
    routes["core.info"] = p
    return routes
