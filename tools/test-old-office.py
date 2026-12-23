"""Documents and presentations of Word and PowerPoint 97 to 2003: what is read, where it stands, and files that are locked, cut or wrong.

    python tools/test-old-office.py <Pluto.exe> <new work folder>

The files are written here, record by record; none comes from anywhere else.
"""
import argparse, concurrent.futures, io, os, random, re, struct, subprocess, sys
from pathlib import Path
import numpy as np
from PIL import Image

P = struct.pack
def container(streams):
    """A compound file; every stream is made large enough to stand in whole sectors."""
    body, fat, places = b"", [], []
    def put(data):
        nonlocal body
        n = -(-len(data) // 512); at = len(fat); body += data.ljust(n * 512, b"\0")
        fat.extend([*range(at + 1, at + n), 0xFFFFFFFE]); return at
    for name, data in streams: data = data.ljust(4096, b"\0"); places.append((name, put(data), len(data)))
    def entry(name, kind, child=-1, right=-1, start=0, size=0):
        w = (name + "\0").encode("utf-16le") if name else b""
        return w.ljust(64, b"\0") + P("<HBBiii16sIQQIII", len(w), kind, 1, -1, right, child, b"\0" * 16, 0, 0, 0, start, size, 0)
    order = sorted(places, key=lambda x: (len(x[0]), x[0].upper()))   # each one points to the next
    d = entry("Root Entry", 5, 1, start=0xFFFFFFFE) + b"".join(entry(n, 2, right=i + 2 if i + 1 < len(order) else -1, start=a, size=s) for i, (n, a, s) in enumerate(order))
    folder = put(d.ljust(-(-len(d) // 512) * 512, b"\0"))
    n = 1
    while n * 128 < len(fat) + n: n += 1
    first = len(fat); fat += [0xFFFFFFFD] * n; body += P(f"<{n * 128}I", *fat, *[0xFFFFFFFF] * (n * 128 - len(fat)))
    head = bytes.fromhex("D0CF11E0A1B11AE1") + b"\0" * 16 + P("<HHHHH6sIIIIIIIIII", 0x3E, 3, 0xFFFE, 9, 6, b"\0" * 6, 0, n, folder, 0, 4096, 0xFFFFFFFE, 0, 0xFFFFFFFE, 0, first)
    head += P("<108I", *range(first + 1, first + n), *[0xFFFFFFFF] * (109 - n))
    assert n < 110; return head + body


# ---------------------------------------------------------------- Word
def sprm(op, fmt, *v): return P("<H", op) + P("<" + fmt, *v)
BOLD, ITALIC, RED, BIG, CENTRE, CAPS = sprm(0x0835, "B", 1), sprm(0x0836, "B", 1), sprm(0x6870, "I", 0x0000FF), sprm(0x4A43, "H", 48), sprm(0x2403, "B", 1), sprm(0x083B, "B", 1)
CELL = sprm(0x2416, "B", 1)
def row(*edges): body = P("<B", len(edges) - 1) + P(f"<{len(edges)}h", *edges) + b"\0" * 20 * (len(edges) - 1); return CELL + sprm(0x2417, "B", 1) + sprm(0xD608, "H", len(body) + 1) + body
def word(paras, wide=False, flags=0, feet=()):
    """paras: (text with its end mark, [(piece of it, instructions)...] or None, instructions of the paragraph, style)"""
    text, chars, spans = "", [], []
    for t, runs, g, style in (*paras, *feet):
        for s, c in runs or [(t, b"")]: chars.append((len(s), c))
        text += t; spans.append((len(t), P("<H", style) + g))
    assert sum(n for n, _ in chars) == len(text)
    each, start = (2 if wide else 1), 0x800
    raw = text.encode("utf-16le" if wide else "cp1252"); doc = bytearray(start) + raw; doc += b"\0" * (-len(doc) % 512)
    def pages(runs, box):   # as many runs as fit, page after page
        nonlocal doc
        at, out, i = start, [], 0
        while i < len(runs):
            fc, boxes, tail, k = [at], b"", b"", i
            while k < len(runs):
                g = runs[k][1]; g = (P("<BB", 0, (len(g) + 1) // 2) if box == 13 else P("<B", len(g))) + g if g else b""; g += b"\0" * (len(g) & 1)
                if (len(fc) + 1) * 4 + (len(boxes) + box) + len(tail) + len(g) > 500: break
                tail = g + tail; at += runs[k][0] * each; fc.append(at); boxes += P("<B", (510 - len(tail)) // 2 if g else 0).ljust(box, b"\0"); k += 1
            page = P(f"<{len(fc)}I", *fc) + boxes
            out.append((fc[0], len(doc) // 512)); doc += page.ljust(510 - len(tail), b"\0") + tail + P("<BB", 0, k - i); i = k
        return P(f"<{len(out) + 1}I", *[f for f, _ in out], at) + P(f"<{len(out)}I", *[n for _, n in out])
    papx, chpx = pages(spans, 13), pages(chars, 1)
    def style(id, name, para=b"", char=b"", base=0xFFF):
        s = P("<HHHHH", id, 1 | base << 4, 2, 0, 0) + P("<H", len(name)) + name.encode("utf-16le") + b"\0\0"
        for g in (b"\0\0" + para, char): s += P("<H", len(g)) + g + b"\0" * (len(g) & 1)
        return P("<H", len(s)) + s
    styles = P("<H", 18) + P("<HHHHHHHHH", 3, 10, 0, 0, 0, 0, 0, 0, 0) + style(0, "Normal", char=sprm(0x4A43, "H", 24)) + style(1, "heading 1", char=BIG + BOLD, base=0) + style(2, "heading 2", char=BOLD, base=0)
    fonts = P("<HH", 1, 0) + (lambda f: P("<B", len(f)) + f)(b"\0" * 39 + "Georgia\0".encode("utf-16le"))
    clx = P("<BIII", 2, 16, 0, len(text)) + P("<HIH", 0, start if wide else start * 2 | 0x40000000, 0)
    table = b""
    def at(i, b): nonlocal table; struct.pack_into("<II", doc, 154 + i * 8, len(table), len(b)); table += b
    at(1, styles); at(12, chpx); at(13, papx); at(15, fonts); at(33, clx)
    struct.pack_into("<HHHHHH", doc, 0, 0xA5EC, 0xC1, 0, 1033, 0, 0x200 | flags); struct.pack_into("<II", doc, 0x18, start, start + len(raw))
    foot = sum(len(t) for t, *_ in feet); struct.pack_into("<II", doc, 0x4C, len(text) - foot, foot)
    if feet:
        refs = [i for i, c in enumerate(text[:len(text) - foot]) if c == "\2"]; k, ends = 0, [0]
        for t, *_ in feet: k += len(t); ends.append(k)
        at(2, P(f"<{len(refs) + 1}I", *refs, len(text) - foot) + P(f"<{len(refs)}H", *range(1, len(refs) + 1))); at(3, P(f"<{len(ends)}I", *ends))
    return container([("WordDocument", bytes(doc)), ("1Table", table)])
def word95(text, page=1252, flags=0):
    doc = bytearray(0x300) + text.encode(f"cp{page}"); struct.pack_into("<HHHHHH", doc, 0, 0xA5DC, 104, 0, {1251: 1049, 1252: 1033}[page], 0, flags); struct.pack_into("<II", doc, 0x18, 0x300, len(doc)); struct.pack_into("<I", doc, 0x34, len(text))
    return container([("WordDocument", bytes(doc))])


# ---------------------------------------------------------------- PowerPoint
def rec(t, data=b"", inst=0, ver=0): return P("<HHI", inst << 4 | ver, t, len(data)) + data
def box(t, *parts, inst=0): return rec(t, b"".join(parts), inst, 15)
def options(d):
    more = b"".join(v for v in d.values() if isinstance(v, bytes))
    return rec(0xF00B, b"".join(P("<HI", k | (0x8000 if isinstance(v, bytes) else 0), len(v) if isinstance(v, bytes) else v & 0xFFFFFFFF) for k, v in sorted(d.items())) + more, len(d), 3)
def words(kind, text, style=b"", *more): return rec(0xF9F, P("<I", kind)) + rec(0xFA0, text.encode("utf-16le")) + (rec(0xFA1, style) if style else b"") + b"".join(more)
def shape(kind, x, y, w, h, props=None, text=b"", flags=0xA00, holder=None, id=1000, child=False):
    a = rec(0xF00F, P("<4i", x, y, x + w, y + h)) if child else rec(0xF010, P("<4h", y, x, x + w, y + h))
    return box(0xF004, rec(0xF00A, P("<II", id, flags), kind, 2), options(props or {}), a, box(0xF011, rec(0xBC3, P("<IBBH", 0, holder, 0, 0))) if holder is not None else b"", rec(0xF00D, text, 0, 15) if text else b"")
def drawing(*shapes, back=None):
    first = box(0xF004, rec(0xF009, P("<4i", 0, 0, 0, 0), 0, 1), rec(0xF00A, P("<II", 1, 5), 0, 2))
    return box(0x40C, box(0xF002, box(0xF003, first, *shapes), box(0xF004, rec(0xF00A, P("<II", 2, 0xC00), 1, 2), options(back)) if back else b""))
def group(outer, inner, *shapes): return box(0xF003, box(0xF004, rec(0xF009, P("<4i", *inner), 0, 1), rec(0xF00A, P("<II", 3, 0x201), 0, 2), rec(0xF010, P("<4h", outer[1], outer[0], outer[2], outer[3]))), *shapes)
SCHEME = (0xFFFFFF, 0x202020, 0x808080, 0x000080, 0x00C0FF, 0x00FF00, 0xFF00FF, 0x112233)
scheme = lambda c=SCHEME: rec(0x7F0, P("<8I", *[(v & 255) << 16 | v & 0xFF00 | v >> 16 for v in c]), 1)
def master_style(inst, *levels):   # (paragraph mask and values, letters' mask and values)
    return rec(0xFA3, P("<H", len(levels)) + b"".join((P("<H", i) if inst > 4 else b"") + p + c for i, (p, c) in enumerate(levels)), inst)
para = lambda mask=0, *v: P("<I", mask) + b"".join(v)
def slide(*shapes, master=0x80000000, notes=0, flags=7, back=None, hidden=False, more=b"", kind=0x3EE):
    return box(kind, rec(0x3EF, P("<I8sIIHH", 0, b"\0" * 8, master, notes, flags, 0), 0, 2), rec(0x3F9, P("<IIHHI", 0, 0, 0, 4 if hidden else 0, 0)) if hidden else b"", drawing(*shapes, back=back), scheme(), more)
def deck(slides, master, notes=(), outline=(), pictures=(), links=(), foot=None, size=(5760, 4320), locked=False, title=None):
    """slides: whole records; outline: the texts of each one that stand in the list"""
    parts, out, store, art = [None, master, *([title] if title else []), *slides, *notes], b"", b"", b""
    n0 = 3 if title else 2
    for b in pictures: blob = rec(0xF01E, b"\1" * 17 + b, 0x6E0); store += rec(0xF007, P("<BB16sHIIIBBBB", 6, 6, b"\1" * 16, 255, len(blob), 1, len(art), 0, 0, 0, 0), 6, 2); art += blob
    persist = lambda ref, id: rec(0x3F3, P("<IIIII", ref, 0, 0, id, 0))
    lists = box(0xFF0, persist(2, 0x80000000), persist(3, 0x80000001) if title else b"", inst=1) + box(0xFF0, *[persist(n0 + 1 + i, 256 + i) + (outline[i] if i < len(outline) else b"") for i in range(len(slides))]) + (box(0xFF0, *[persist(n0 + 1 + len(slides) + i, 500 + i) for i in range(len(notes))], inst=2) if notes else b"")
    fonts = box(0x7D5, *[rec(0xFB7, n.encode("utf-16le").ljust(64, b"\0") + b"\0" * 4, i) for i, n in enumerate(("Georgia", "Arial"))])
    parts[0] = box(0x3E8, rec(0x3E9, P("<iiIIIIIIHHI", *size, 5760, 4320, 1, 2, 0, 0, 1, 0, 0), 1), box(0x3F2, fonts), box(0x409, *[box(0xFD7, rec(0xFD3, P("<I", i + 1)), rec(0xFBA, u.encode("utf-16le"), 1)) for i, u in enumerate(links)]) if links else b"",
                   box(0x40B, box(0xF000, box(0xF001, store, inst=len(pictures)) if pictures else b"")), lists, foot or b"")
    at = []
    for p in parts: at.append(len(out)); out += p
    where = len(out); out += rec(0x1772, P("<I", len(at) << 20 | 1) + P(f"<{len(at)}I", *at)); edit = len(out)
    out += rec(0xFF5, P("<IIIIIIIHH", 256, 0, 0, where, 1, len(at) + 1, 1, 0, 0) + (P("<I", 9) if locked else b""))
    user = rec(0xFF6, P("<IIIHHBBH", 0x14, 0xF3D1C4DF if locked else 0xE391C05F, edit, 0, 0x3F4, 3, 0, 0))
    return container([("PowerPoint Document", out), ("Current User", user), *([("Pictures", art)] if art else [])])


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
    o = ap.parse_args(); exe = o.exe.resolve(strict=True); d = o.work.resolve(); d.mkdir(parents=True); sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    def check(what, ok, more=""):
        nonlocal failed
        failed += not ok; print("PASS" if ok else "FAIL", what, "" if ok else str(more)[:1500], flush=True)
    def view(name, data=None, script="wait:400", limit=60):
        p = d / name
        if data is not None: p.write_bytes(data)
        try: r = subprocess.run([str(exe), "--snap", str(p), str(d / (name + ".png")), "--log", "--script", script], env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1"}, timeout=limit, capture_output=True)
        except subprocess.TimeoutExpired as late: return "still working after %d s\n" % limit + (late.stdout or b"").decode("utf-8", "replace")[-1500:], "timeout"
        return re.sub(r"\r?\ndoc more = ", "", r.stdout.decode("utf-8", "replace")).replace("\r", ""), r.returncode

    # ---- Word
    letter = [("Café plans\r", None, b"", 1), ("Second\r", None, b"", 2),
              ("plain bold red\2 tail\r", [("plain ", b""), ("bold ", BOLD), ("red", RED + ITALIC), ("\2", sprm(0x0855, "B", 1) + sprm(0x2A48, "B", 1)), (" tail\r", b"")], CENTRE, 0), ("élan vital\r", [("élan vital\r", CAPS)], b"", 0),
              ("see \x13 HYPERLINK \"https://example.com/a\" \x14the page\x15 now\r", [("see ", b""), ("\x13", sprm(0x0855, "B", 1)), (" HYPERLINK \"https://example.com/a\" ", b""), ("\x14", sprm(0x0855, "B", 1)), ("the page", b""), ("\x15", sprm(0x0855, "B", 1)), (" now\r", b"")], b"", 0),
              ("secret\r", [("secret\r", sprm(0x083C, "B", 1))], b"", 0),
              ("one\7", None, CELL, 0), ("two\7", None, CELL, 0), ("\7", None, row(0, 3000, 6000), 0), ("three\7", None, CELL, 0), ("four\7", None, CELL, 0), ("\7", None, row(0, 3000, 6000), 0), ("The end\r", None, b"", 0)]
    feet = [("\2 a note below\r", [("\2", sprm(0x0855, "B", 1)), (" a note below\r", b"")], b"", 0), ("\r", None, b"", 0)]
    for name, wide in (("one-byte.doc", False), ("two-byte.doc", True)):
        t, rc = view(name, word(letter, wide, feet=feet))
        check(name + ": opens", rc == 0 and "previewer=files.word97" in t, t)
        check(name + ": headings", "doc heading = Café plans" in t and "doc sub = Second" in t, t)
        check(name + ": capitals with accents", "ÉLAN VITAL" in t, t)
        check(name + ": a link, not its code", "see the page now" in t and "HYPERLINK" not in t, t)
        check(name + ": hidden text stays hidden", "secret" not in t)
        check(name + ": table", [x.strip(" |") for x in re.findall(r"^doc row = (.*)$", t, re.M)] and "one" in " ".join(re.findall(r"^doc row = (.*)$", t, re.M)) and len(re.findall(r"^doc row = ", t, re.M)) == 2, t)
        check(name + ": footnote", "a note below" in t, t)
    check("a rich text file called doc", "Hello from RTF" in view("rich.doc", rb"{\rtf1\ansi Hello from RTF\par}")[0])
    check("Word 95, western", "Größe zählt" in view("w95.doc", word95("Größe zählt\rEnd\r"))[0])
    t, _ = view("w95ru.doc", word95("Привет мир\rКонец\r", 1251)); check("Word 95, Russian", "Привет мир" in t and "Конец" in t, t)
    t, rc = view("locked.doc", word(letter, flags=0x100)); check("a locked document says so", rc in (0, 1) and "password protected" in t.lower() and "Café" not in t, t)
    t, rc = view("text.doc", b"just some words\r\n"); check("words in a file called doc", rc == 0 and "previewer=docs.sniff" in t, t)

    # ---- PowerPoint
    png = io.BytesIO(); Image.new("RGB", (8, 8), (0, 200, 0)).save(png, "png")
    title_style = master_style(0, (para(0x800, P("<H", 1)), P("<IHHI", 0x70000 & ~0x40000 | 0x40000, 0, 40, 0x03000000)))
    body_style = master_style(1, (para(0x808F | 0x500, P("<HHhhH", 1, 0x2022, 216, 0, 576)), P("<IHHI", 0x70000, 1, 28, 0x01000000)), (para(0x80 | 0x500, P("<Hhh", 0x2013, 468, 288)), P("<IH", 0x20000, 24)))
    foot = lambda f, date="", text="": box(0xFD9, rec(0xFDA, P("<HH", 0, f)), rec(0xFBA, date.encode("utf-16le"), 0) if date else b"", rec(0xFBA, text.encode("utf-16le"), 2) if text else b"", inst=3)
    master = slide(shape(1, 0, 4000, 5760, 60, {385: 0x08000006, 447: 0x100010, 511: 0x80000}, id=1), shape(1, 300, 200, 5000, 700, text=words(0, "Click to edit the master"), holder=1, id=2), shape(1, 300, 1000, 5000, 2500, {129: 0, 135: 1}, words(1, "Master body"), holder=2, id=3),
                   shape(202, 4000, 4080, 1500, 200, text=words(4, "*", b"", rec(0xFD8, P("<I", 0))), holder=8, id=4), shape(202, 300, 4080, 1500, 200, text=words(4, "*", b"", rec(0xFFA, P("<I", 0))), holder=9, id=5), shape(202, 2000, 4080, 1500, 200, text=words(4, "*", b"", rec(0xFF8, P("<I", 0))), holder=7, id=6),
                   more=title_style + body_style, kind=0x3F8)
    refs = lambda i: rec(0xF9E, P("<I", i))
    runs = P("<IHI", 7, 0, 0) + P("<IHI", 7, 1, 0) + P("<II", 7, 0) + P("<IIHI", 6, 0x40001, 1, 0xFE0000FF) + P("<II", 1, 0)
    one = slide(shape(1, 300, 200, 5000, 700, text=refs(0), holder=0xD, id=11), shape(1, 300, 1000, 5000, 2500, {769: 3}, refs(1), holder=0xE, id=12), notes=500)
    link = box(0xFF2, rec(0xFF3, P("<IIBBBB4s", 0, 1, 4, 0, 0, 8, b"\0" * 4))) + rec(0xFDF, P("<II", 4, 8))
    two = slide(shape(1, 600, 600, 1200, 1200, {385: 0x0000FF, 447: 0x100010, 511: 0x80000}), shape(75, 3000, 600, 1200, 1200, {260: 1, 511: 0x80000}), shape(202, 600, 3000, 3000, 400, text=words(4, "see here now", b"", link)),
                group((3000, 2400, 4200, 3600), (0, 0, 100, 100), shape(1, 50, 50, 50, 50, {385: 0xFF0000, 447: 0x100010, 511: 0x80000}, child=True)), shape(1, 100, 100, 100, 100, {385: 0x00FFFF, 447: 0x100010}, flags=0xA08), back={384: 0, 385: 0x00FFFF, 447: 0x100010}, flags=0, hidden=True)
    three = slide(shape(1, 600, 600, 1200, 600, {385: 0x0000FF, 447: 0x100010, 511: 0x80000, 4: 90 << 16}), shape(0, 3000, 600, 1200, 1200, {320: 0, 321: 0, 322: 100, 323: 100, 325: P("<HHH8h", 4, 4, 0xFFF0, 0, 0, 100, 0, 100, 100, 0, 100), 326: P("<HHH4H", 4, 4, 2, 0x4000, 0x0003, 0x6001, 0x8000), 385: 0x08000005, 447: 0x100010, 511: 0x80000}), flags=0)
    note = box(0x3F0, rec(0x3F1, P("<II", 256, 0)), drawing(shape(1, 0, 0, 100, 100, text=words(2, "Say this aloud"))), scheme())
    show = deck([one, two, three], master, [note], [words(0, "Opening") + words(1, "First\rSecond\rred", runs[:0] + P("<IHI", 6, 0, 0) + P("<IHI", 11, 1, 0) + P("<II", 13, 0) + P("<IIHI", 4, 0x40001, 1, 0xFE0000FF))], [png.getvalue()], ["https://example.com/here"], foot(0x2A | 0x5, "June 2003", "Foot words"))
    t, rc = view("show.ppt", show, "size:900,800;wait:900")
    check("presentation opens", rc == 0 and "previewer=files.slides" in t and "slides = 3 of 960 x 720" in t, t)
    check("titles", "slide 1 = Opening" in t and "slide 2 = " in t and "| hidden" in t, t)
    check("levels with their signs", "doc para = • > First" in t and "doc para = – > Second" in t, t)
    check("fonts, sizes and colours", "Georgia 40.0 color 000080" in t and "Arial 28.0 color 202020" in t and re.search(r"> red\ndoc look = Arial 24\.0 color FF0000 bold", t), re.findall("doc look.*", t))
    check("notes", "slide notes = Say this aloud" in t, t)
    check("number, footer and date", all(f"doc para = {x}\n" in t for x in ("1", "Foot words", "June 2003")) and "master" not in t and "Master" not in t, t)
    check("deleted shapes stay away", t.count("slide shape = 17,17") == 0, t)
    check("a page of 16 to 9", "of 1280 x 720" in view("wide.ppt", deck([two], master, pictures=[png.getvalue()], size=(7680, 4320)))[0])
    def pixels(name, data):
        view(name, data, "size:996,900;wait:900"); a = np.asarray(Image.open(d / (name + ".png")).convert("RGB"), int); return a
    def share(a, c): return float((abs(a - c).max(axis=2) < 6).mean())
    a = pixels("two.ppt", deck([two], master, pictures=[png.getvalue()]))
    size = lambda c: share(a, c) / sum(share(a, q) for q in ((255, 255, 0), (255, 0, 0), (0, 200, 0), (0, 0, 255)))   # of the slide
    shown = [size(c) for c in ((255, 0, 0), (0, 200, 0), (0, 0, 255))]
    check("paper, a shape, a picture and one inside a group", all(abs(x - q) < q * .06 for x, q in zip(shown, (.0579, .0579, .0145))), shown)
    a = pixels("three.ppt", deck([three], master)); y, x = np.nonzero(abs(a - (255, 0, 0)).max(axis=2) < 6); q = np.nonzero(abs(a - (0, 255, 0)).max(axis=2) < 6)
    check("a turned box lies as it was drawn", len(y) and abs((np.ptp(x) + 1) / (np.ptp(y) + 1) - 2) < .05, (np.ptp(x), np.ptp(y)) if len(y) else "nothing red")
    check("a shape drawn by hand", len(q[0]) and abs((np.ptp(q[1]) + 1) / (np.ptp(q[0]) + 1) - 1) < .05, len(q[0]))
    t, rc = view("locked.ppt", deck([one], master, locked=True)); check("a locked presentation says so", "password protected" in t.lower() and "slides =" not in t, t)
    lost = bytearray(show); at = lost.index(P("<HHI", 0, 0xFF6, 20)); lost[at + 16:at + 20] = b"\xff\xff\xff\x7f"
    t, rc = view("lost.ppt", bytes(lost)); check("without the list of parts the slides are still found", "slides = 3 of" in t and "https" not in t, t)

    big = words(1, "word " * 200000); many = b"".join(shape(1, 10, 10, 100, 100, text=refs(0)) for _ in range(6000))
    t, rc = view("crowd.ppt", deck([slide(many, flags=0)], master, outline=[big]), "wait:300", 150); check("thousands of shapes with one huge text", rc == 0 and "previewer=files.slides" in t, t[-1500:])

    # ---- damaged on purpose: nothing may crash or hang
    rng = random.Random(11); jobs = []
    for kind, whole in (("doc", word(letter, feet=feet)), ("ppt", show)):
        for i in range(24):
            b = bytearray(whole)
            if i % 4 == 0: b = b[:rng.randrange(600, len(b))]
            else:
                for _ in range(rng.choice((3, 20, 120))): b[rng.randrange(512, len(b))] = rng.choice((0, 255, 1, 128, rng.randrange(256)))
            jobs.append((f"bad{i}.{kind}", bytes(b)))
    with concurrent.futures.ThreadPoolExecutor(6) as pool: ends = list(pool.map(lambda j: (j[0], view(*j, "wait:150", 40)), jobs))
    bad = [(n, rc) for n, (t, rc) in ends if rc not in (0, 1) or "previewer=" not in t]
    check(f"{len(ends)} damaged files", not bad, bad)
    print(f"{failed} failed"); return failed > 0


if __name__ == "__main__": sys.exit(main())
