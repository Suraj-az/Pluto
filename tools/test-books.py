"""FictionBook, Mobipocket and Kindle books, made here from known text: every way they are packed, chapters, links, pictures, letters, locked and
damaged ones. usage: test-books.py <Pluto.exe> <new work folder>"""
import argparse, base64, concurrent.futures, hashlib, io, os, random, re, struct, subprocess, sys, threading, zipfile, zlib
from pathlib import Path

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []

def show(path, script="wait:150"):
    p = Path(path); before = p.read_bytes(); out = work / (hashlib.md5(str(p).encode()).hexdigest() + ".png")
    env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "GLIMPSE_TEST_NOLAUNCH": "1"}
    try: r = subprocess.run([str(exe), "--snap", str(p), str(out), "--script", script], capture_output=True, timeout=45, env=env)
    except subprocess.TimeoutExpired: return "", "too slow", None
    t = (r.stdout + r.stderr).decode("utf-8", "replace").replace("\r\n", "\n"); m = re.search(r"previewer=(\S+)", t)
    return t, r.returncode or p.read_bytes() != before, m and m[1]
def put(name, data): p = work / name; p.write_bytes(data if isinstance(data, bytes) else data.encode()); return p
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:1800] for m in more]), flush=True)
        if not ok: failed.append(name)
def words(t): return re.findall(r"^doc (?:para|heading|sub|title|label) = (.*?)\s*$", t, re.M)
def chapters(t): return [(int(x), int(y), z.strip()) for x, y, z in re.findall(r"^doc chapter = (\d+) (\d+) (.*)$", t, re.M)]
def png(w, h, c):
    chunk = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress((b"\0" + bytes(c) * w) * h)) + chunk(b"IEND", b"")

# ---------------------------------------------------------------- Kindle
def palm(d):   # looks back where it can
    o, i = bytearray(), 0
    while i < len(d):
        n = 0
        for k in range(min(10, len(d) - i), 2, -1):
            at = d.rfind(d[i:i + k], max(0, i - 2047), i)
            if at >= 0: n = k; break
        if n: o += struct.pack(">H", 0x8000 | (i - at) << 3 | (n - 3)); i += n
        elif d[i] == 32 and i + 1 < len(d) and 0x40 <= d[i + 1] < 0x80: o.append(d[i + 1] ^ 0x80); i += 2
        elif d[i] == 0 or 9 <= d[i] < 0x80: o.append(d[i]); i += 1
        else: o += bytes([1, d[i]]); i += 1
    return bytes(o)
def var(n):
    b = [n & 127 | 128]; n >>= 7
    while n: b.insert(0, n & 127); n >>= 7
    return bytes(b)
def index(kinds, entries, names=b""):   # kinds: (tag, values, mask); entries: name, {tag: values}
    body, at = b"", []
    for name, tags in entries:
        at.append(192 + len(body)); body += bytes([len(name)]) + name + bytes([sum(m for t, n, m in kinds if t in tags)]) + b"".join(var(v) for t, n, m in kinds if t in tags for v in tags[t])
    tagx = b"TAGX" + struct.pack(">II", 12 + 4 * (len(kinds) + 1), 1) + b"".join(bytes([t, n, m, 0]) for t, n, m in kinds) + b"\0\0\0\1"
    head = lambda n, start, count, cncx: (b"INDX" + struct.pack(">12I", n, 0, 1, 0, start, count, 65001, 0xFFFFFFFF, len(entries), 0, 0, 0) + struct.pack(">I", cncx)).ljust(192, b"\0")
    return [head(192, 0, 1, 1 if names else 0) + tagx, head(192, 192 + len(body), len(entries), 0) + body + b"IDXT" + b"".join(struct.pack(">H", x) for x in at)] + ([names] if names else [])
def huff(d):   # every letter 8 bits long, the dictionary the other way round
    h = b"HUFF\0\0\0\x18" + struct.pack(">IIII", 24, 24 + 1024, 0, 0) + b"".join(struct.pack(">I", 255 << 8 | 0x88) for _ in range(256)) + b"\0" * 256
    c = b"CDIC\0\0\0\x10" + struct.pack(">II", 256, 8) + b"".join(struct.pack(">H", 512 + i * 3) for i in range(256)) + b"".join(struct.pack(">H", 0x8001) + bytes([255 - i]) for i in range(256))
    return [h, c]
def mobi(text, pack=2, cp=65001, version=6, extra=(), after=(), images=(), tails=0, lock_=0, contents=None, kf8=None, title="A Book"):
    parts = [text[i:i + 4096] for i in range(0, len(text), 4096)]
    body = [{1: bytes, 2: palm, 17480: bytes}[pack](p) + (b"\0" if tails & 1 else b"") + (b"abc\x84" if tails & 2 else b"") for p in parts]
    recs = [b""] + body; huffs = contents_ = pieces = frames = flows = 0xFFFFFFFF
    if tails & 2: assert tails & ~3 == 0
    if pack == 17480: huffs = len(recs); recs += huff(b"")
    if contents: contents_ = len(recs); recs += contents
    if kf8: frames = len(recs); recs += kf8[0]; pieces = len(recs); recs += kf8[1]; flows = len(recs); recs += [kf8[2]]
    first = len(recs); recs += list(images); name = title.encode("utf8" if cp == 65001 else "cp%d" % cp)
    exth = b"".join(struct.pack(">II", k, len(v) + 8) + v for k, v in extra); exth = b"EXTH" + struct.pack(">II", len(exth) + 12, len(extra)) + exth; exth += b"\0" * (-len(exth) % 4)
    h = bytearray(248 + 16 + 4 * 4); struct.pack_into(">HHIHHHH", h, 0, pack, 0, len(text), len(parts), 4096, lock_, 0); h[16:20] = b"MOBI"; n = len(h) - 16
    for at, v in ((20, n), (24, 2), (28, cp), (36, version), (84, len(h) + len(exth)), (88, len(name)), (108, first), (112, huffs), (116, 2 if pack == 17480 else 0), (128, 0x40), (192, flows), (244, contents_), (248, pieces), (252, frames)): struct.pack_into(">I", h, at, v & 0xFFFFFFFF)
    struct.pack_into(">H", h, 242, tails); recs[0] = bytes(h) + exth + name + b"\0\0"; recs += list(after)
    return recs
def book(recs, kind=b"BOOKMOBI"):
    at = 78 + 8 * len(recs) + 2; o = b"book".ljust(32, b"\0") + b"\0" * 28 + kind + b"\0" * 8 + struct.pack(">H", len(recs)); body = b""
    for i, r in enumerate(recs): o += struct.pack(">II", at + len(body), i); body += r
    return o + b"\0\0" + body

LONG = "".join(f"<p>Paragraph {i} says {i * i} and some more words to pack.</p>" for i in range(400))
def old():
    head = '<html><head><guide></guide></head><body><h1>One</h1><p width="1em">First é words</p><img recindex="00001"><p>See <a filepos=@@@@@@@@@@>the end</a>'
    tail = '<mbp:pagebreak/><h1>Two</h1><p align=center>Middle<p>Last words</body></html>'; whole = head + LONG + tail
    for cp, enc in ((65001, "utf8"), (1252, "cp1252")):
        raw = whole.encode(enc); end = raw.index("<h1>Two".encode()); raw = raw.replace(b"@@@@@@@@@@", b"%010d" % end)
        names = var(3) + b"One" + var(4) + "Zwö".encode(enc)[:4].ljust(4)
        toc = index([(1, 1, 1), (2, 1, 2), (3, 1, 4), (4, 1, 8)], [(b"000", {1: [raw.index(b"<h1>One")], 2: [9], 3: [0], 4: [0]}), (b"001", {1: [end], 2: [9], 3: [4], 4: [1]})], names)
        for pack in (1, 2, 17480):
            recs = mobi(raw, pack, cp, contents=toc, images=[png(40, 30, (200, 30, 30))], tails=3 if pack == 2 else 0, extra=[(100, b"Ann Writer"), (100, b"Bob Other"), (101, b"Press"), (201, struct.pack(">I", 0)), (103, b"<b>About</b> it")], title="Tïtle")
            t, rc, v = show(put(f"o{cp}{pack}.mobi", book(recs))); w = words(t)
            check(f"Mobipocket, code page {cp}, packing {pack}", not rc and v == "files.ebook" and w[:2] == ["One", "First é words"] and "Title = Tïtle" in t and "Author = Ann Writer, Bob Other" in t and "Description = About it" in t and "1 pictures" in t and "doc cut" not in t, t[:1500])
            c = chapters(t); check("  its chapters", [x[1:] for x in c] == [(0, "One"), (1, "Zwö")] and c[0][0] == 0 and c[1][0] == 404, c)
            check("  a link to a place in it", f"#p{end}" in t, w[:6])
    t, rc, v = show(put("plain.prc", book([struct.pack(">HHIHHHH", 1, 0, 30, 1, 4096, 0, 0), b"Only words & signs < here.\nSecond line."], b"TEXtREAd"))); check("plain Palm text", v == "files.ebook" and words(t)[:1] == ["Only words & signs < here.↵Second line."], t[:600])

def newer():
    css = b"p.big{font-weight:bold}"; page = lambda n: f'<html><head><link rel="stylesheet" href="kindle:flow:0001?mime=text/css"/></head><body><div id="d{n}"></div></body></html>'.encode()
    texts = [b'<h1>Alpha</h1><p class="big">Words \xe2\x80\x94 one</p>', b'<p>Go <a href="kindle:pos:fid:0002:off:0000000000">on</a></p>', b'<h1>Beta</h1><p>Two</p><img src="kindle:embed:0001?mime=image/png"/>']
    raw, frames, pieces = b"", [], []
    for n, mine in enumerate(([0, 1], [2])):
        at = len(raw); f = page(n); into = at + f.index(b"</div>"); raw += f
        for k in mine: pieces.append((b"%010d" % into, {2: [0], 3: [n], 4: [k], 6: [0, len(texts[k])]})); into += len(texts[k]); raw += texts[k]
        frames.append((b"SKEL%010d" % n, {1: [len(mine)], 6: [at, len(f)]}))
    end = len(raw); raw += css; fdst = b"FDST" + struct.pack(">IIIIII", 12, 2, 0, end, end, len(raw))
    toc = index([(1, 1, 1), (3, 1, 2), (4, 1, 4), (6, 2, 8)], [(b"0", {1: [0], 3: [0], 4: [0], 6: [0, 0]}), (b"1", {1: [0], 3: [6], 4: [0], 6: [2, 0]})], var(5) + b"Alpha" + var(4) + b"Beta")
    kf8 = (index([(1, 1, 1), (6, 2, 2)], frames), index([(2, 1, 1), (3, 1, 2), (4, 1, 4), (6, 2, 8)], pieces), fdst)
    alone = mobi(raw, 2, version=8, contents=toc, kf8=kf8, images=[png(50, 20, (30, 30, 200))], extra=[(503, b"New Title"), (100, b"Me")]); old_ = mobi(b"<html><body><p>The old text</p></body></html>", 2, images=[png(50, 20, (30, 30, 200)), b"BOUNDARY"], extra=[(121, struct.pack(">I", 0))])
    k = len(old_); old_ = mobi(b"<html><body><p>The old text</p></body></html>", 2, images=[png(50, 20, (30, 30, 200)), b"BOUNDARY"], extra=[(121, struct.pack(">I", k))])
    for n, recs in (("azw3", alone), ("mobi", old_ + alone[:-1])):
        t, rc, v = show(put("n." + n, book(recs))); w = words(t)
        check(f"Kindle KF8 in .{n}: pieces in their places", not rc and v == "files.ebook" and [x for x in w if "picture" not in x] == ["Alpha", "Words — one", "Go on", "Beta", "Two"] and "Kindle (KF8)" in t and "1 pictures" in t and "doc cut" not in t, t[:1800])
        check("  chapters, links, style sheet", [x for x in chapters(t)] == [(0, 0, "Alpha"), (3, 0, "Beta")] and re.search(r"link #t1\.html#p\d+", t) and re.search(r"doc look = Words.*bold", t), chapters(t), t[:1500])
    t, rc, v = show(put("none.azw3", book(alone[:3] + [b"x"] * (len(alone) - 3)))); check("KF8 with broken lists: the text stays", v == "files.ebook" and "Alpha" in t, t[:600])

# ---------------------------------------------------------------- FictionBook
def fb2(enc="utf-8"):
    pic = base64.b64encode(png(30, 40, (20, 160, 20))).decode()
    return f'''<?xml version="1.0" encoding="{enc}"?>
<FictionBook xmlns="http://www.gribuser.ru/xml/fictionbook/2.0" xmlns:l="http://www.w3.org/1999/xlink"><description><title-info><genre>prose</genre><author><first-name>Лев</first-name><last-name>Толстой</last-name></author><author><nickname>Nick</nickname></author><book-title>Книга &amp; Co</book-title><annotation><p>О чём <strong>она</strong></p></annotation><date>1869</date><coverpage><image l:href="#c.png"/></coverpage><lang>ru</lang><sequence name="Ряд" number="2"/></title-info><document-info><author><nickname>Somebody</nickname></author></document-info><publish-info><publisher>Дом</publisher><isbn>123</isbn></publish-info></description>
<body><title><p>Книга</p><p>вторая</p></title><epigraph><p>Эпиграф</p><text-author>Он</text-author></epigraph><section id="s1"><title><p>Глава 1</p></title><section><title><p>Часть А</p></title><p>Слово<a l:href="#n1" type="note">[1]</a> и <emphasis>дело</emphasis></p><empty-line/><poem><stanza><v>Строка раз</v><v>Строка два</v></stanza></poem></section></section>
<section><title><p>Глава 2</p></title><table><tr><th>A</th><th>B</th></tr><tr><td>1</td><td>2</td></tr></table><p>1 &lt; 2</p></section></body>
<body name="notes"><title><p>Примечания</p></title><section id="n1"><title><p>1</p></title><p>Сноска</p></section></body><binary id="c.png" content-type="image/png">{pic}</binary></FictionBook>'''
def fiction():
    z = io.BytesIO(); f = zipfile.ZipFile(z, "w"); f.writestr("book.fb2", fb2()); f.close()
    for n, d in (("a.fb2", fb2().encode()), ("b.fb2", fb2("windows-1251").encode("cp1251")), ("c.fb2", fb2("koi8-r").encode("koi8-r")), ("d.fb2", fb2("utf-16").encode("utf-16")), ("e.fb2.zip", z.getvalue()), ("f.fbz", z.getvalue())):
        t, rc, v = show(put(n, d)); w = words(t)
        check(f"FictionBook {n}: words", not rc and v == "files.ebook" and "Книга↵вторая" in w and "Эпиграф" in w and any("Слово[1] и дело" in x for x in w) and any("Строка раз↵Строка два" in x for x in w) and "1 < 2" in w and "Сноска" in w and "1 tables, 1 pictures" in t, w, t[:600])
        check("  about it", all(x in t for x in ("Title = Книга & Co", "Author = Лев Толстой, Nick\n", "Series = Ряд 2", "Date = 1869", "Publisher = Дом", "ISBN = 123", "Description = О чём она")), t[-900:])
        check("  chapters", [x[1:] for x in chapters(t)] == [(0, "Книга вторая"), (0, "Глава 1"), (1, "Часть А"), (0, "Глава 2"), (0, "Notes"), (0, "Примечания")] and "link #book.html#n1" in t, chapters(t))
    t, rc, v = show(put("not.fb2", "just words\n" * 5)); check("words named .fb2: text", (v or "").startswith("docs."), v)

def others():
    raw = b"<html><body><p>secret words</p></body></html>"
    t, rc, v = show(put("locked.azw", book(mobi(raw, 1, lock_=2)))); check("locked by a shop: details, not the text", v == "files.info" and "secret words" not in t, v)
    for n, d in (("kfx.azw", b"CONT\2\0" + b"\0" * 200), ("words.mobi", b"nothing here"), ("cut.mobi", book(mobi(raw, 2))[:300]), ("strange.mobi", book([struct.pack(">HHIHHHH", 7, 0, 30, 1, 4096, 0, 0), b"x" * 40], b"TEXtREAd"))):
        t, rc, v = show(put(n, d)); check(f"{n}: says what it can", not rc and v and v != "files.ebook", v)
    t, rc, v = show(put("rm.mobi", book(mobi((b"<html><body>" + LONG.encode() + b"</body></html>"), 2))), "wait:200;key:end;wait:200;key:home;ckey:right;poke;wait:200"); check("moving about", not rc, rc)
    good = [book(mobi((b"<html><body><h1>One</h1>" + LONG.encode()[:9000] + b"</body></html>"), p, tails=3 if p == 2 else 0, images=[png(9, 9, (1, 2, 3))])) for p in (1, 2, 17480)] + [(work / "n.azw3").read_bytes() if (work / "n.azw3").exists() else b"x" * 99, fb2().encode()]
    bad = []
    def one(i):
        q = random.Random(i); b = bytearray(good[i % 5])
        for _ in range(q.randint(1, 25)): b[q.randrange(min(len(b), 3000) if q.random() < .5 else len(b))] = q.choice((0, 255, 128, q.randrange(256)))
        if i % 7 == 0: b = b[:q.randrange(80, len(b))]
        if show(put(f"x{i}." + ("fb2" if i % 5 == 4 else "azw3"), bytes(b)))[1]: bad.append(i)
    with concurrent.futures.ThreadPoolExecutor(4) as ex: list(ex.map(one, range(75)))
    check("75 damaged books", not bad, bad)
    for n, d in (("p.mobi", good[1]), ("p.fb2", good[4])): r = subprocess.run([str(exe), "--isolation-test", str(put(n, d))], capture_output=True, timeout=50); check("protected viewer: " + n, r.returncode == 0, r.returncode)

newer()
with concurrent.futures.ThreadPoolExecutor(3) as ex:
    for f in [ex.submit(g) for g in (old, fiction, others)]:
        try: f.result()
        except Exception as e: failed.append(repr(e)); print("FAIL", repr(e), flush=True)
print(f"{len(failed)} failed" if failed else "all passed"); sys.exit(len(failed))
