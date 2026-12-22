"""Reading views without Office: Outlook messages, rich text, contact cards and SQLite databases.

    python tools/test-reading-views.py <Pluto.exe> <new work folder>

Every sample is made here. Each file is opened with --snap, the words on the page are compared, and the file and its folder must be
exactly as they were. Wrong and damaged content has to end in the details card.
"""
import argparse, concurrent.futures, hashlib, os, sqlite3, struct, subprocess, sys
from pathlib import Path

from type_samples import Storage


def u(s): return s.encode("utf-16-le")


def msg(path, strings, binary=(), ansi=(), fixed=(), files=()):
    root = Storage.create(path)
    for k, v in strings.items(): root.stream(f"__substg1.0_{k:04X}001F", u(v))
    for k, v in dict(ansi).items(): root.stream(f"__substg1.0_{k:04X}001E", v)
    for k, v in dict(binary).items(): root.stream(f"__substg1.0_{k:04X}0102", v)
    props = bytes(32) + b"".join(struct.pack("<HHIQ", t, k, 6, v) for k, t, v in fixed)
    root.stream("__properties_version1.0", props)
    for i, (name, data) in enumerate(files):
        a = root.storage(f"__attach_version1.0_#{i:08X}")
        a.stream("__substg1.0_3707001F", u(name))
        if data is not None: a.stream("__substg1.0_37010102", data)
        a.stream("__properties_version1.0", bytes(8))
        a.close()
    root.close()


def lzfu(rtf):   # literals only
    body = b"".join(b"\0" + rtf[i:i + 8] for i in range(0, len(rtf), 8))
    return struct.pack("<IIII", len(body) + 12, len(rtf), 0x75465A4C, 0) + body


SENT = 134_100_000_000_000_000   # a FILETIME late in 2025


def samples(d):
    msg(d / "plain.msg", {0x1A: "IPM.Note", 0x37: "Größe — 新しい見積もり", 0xC1A: "Zoë Example", 0x5D01: "zoe@example.com", 0xE04: "Team; Боб", 0xE03: "Audit",
                          0x1000: "Hello,\r\nsecond line\r\n\r\nПривет, 世界\r\n"}, fixed=[(0x39, 0x40, SENT)],
        files=[("Rechnung März.pdf", b"x" * 20480), ("setup.exe", b"MZ" * 100), ("forwarded", None)])
    html = '<html><head><title>no</title><style>p{color:red}</style></head><body><p>Caf\u00e9 &amp; bar &#8364;5</p><script>alert("no")</script><div>next<br>line</div><img src="http://127.0.0.1:9/track.png"><ul><li>one</li></ul></body></html>'
    msg(d / "html.msg", {0x1A: "IPM.Note", 0x37: "Only HTML", 0xC1A: "A"}, binary={0x1013: html.encode("cp1252")}, fixed=[(0x3FDE, 3, 1252)])
    msg(d / "rich.msg", {0x1A: "IPM.Appointment", 0x37: "Only rich text", 0xC1A: "B"}, binary={0x1009: lzfu(rb"{\rtf1\ansi\ansicpg1251 \'cf\'f0\'e8\'e2\'e5\'f2\par two}")})
    msg(d / "old.msg", {}, ansi={0x1A: b"IPM.Note", 0x37: "Тест".encode("cp1251"), 0xC1A: b"C", 0x1000: "Тело".encode("cp1251")}, fixed=[(0x3FFD, 3, 1251)])
    msg(d / "other.msg", {})

    (d / "doc.rtf").write_bytes(
        rb"{\rtf1\ansi\ansicpg1252\deff0{\fonttbl{\f0\fswiss Arial;}{\f1\fnil\fcharset204 Arial Cyr;}{\f2\fnil\fcharset128 MS Mincho;}{\f3\ftech\fcharset2 Symbol;}}"
        rb"{\stylesheet{\s0 Normal;}{\s1\outlinelevel0 heading 1;}{\s2\outlinelevel1 heading 2;}}{\info{\title Secret title}}{\*\generator x;}"
        rb"\pard\s1 Quarterly \'fcber\'e4ll\par\pard\s2 Part two\par\pard\plain First\tab tab {\b bold}\~end \u8364?5 \emdash  dash\par"
        rb"{\f1 \'cf\'f0\'e8\'e2\'e5\'f2} {\f2 \'93\'fa\'96\'7b}\par{\listtext\f3\'b7\tab}item\par{\v hidden words}shown\line below\par"
        rb"{\field{\*\fldinst HYPERLINK http://127.0.0.1:9/x}{\fldrslt link text}}\par{\pict\pngblip 89504e47}{\object\objemb{\*\objdata 0102}{\result obj}}\par"
        rb"\trowd\cellx1000\cellx2000\pard\intbl A1\cell B1\cell\row\trowd\pard\intbl A2\cell B2\par more\cell\row\pard after {\bin4 }}}}the end\par}")
    (d / "empty.rtf").write_bytes(rb"{\rtf1\ansi }")
    (d / "wrong.rtf").write_bytes(b"\0\1\2 not rich text" * 20)
    (d / "deep.rtf").write_bytes(rb"{\rtf1 start\par " + b"{" * 100000)
    (d / "people.vcf").write_bytes(
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:Müller;Jürgen;;Dr.;\r\nFN:Dr. Jürgen Müller\r\nORG:Example GmbH;Research\r\nitem1.TEL;TYPE=CELL:+49 170 000\r\n"
        "EMAIL;TYPE=WORK:j@example.com\r\nADR;TYPE=HOME:;;Haupt\\, Str. 1;Köln;;50667;Germany\r\nNOTE:line one\\nline\r\n  two\r\nPHOTO;ENCODING=b:AAAA\r\n BBBB\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:=E5=B1=B1=\r\n=E7=94=B0;=E5=A4=AA=E9=83=8E\r\nTEL;HOME:03-0000\r\nEND:VCARD\r\n".encode())
    (d / "ansi.vcf").write_bytes("BEGIN:VCARD\nVERSION:2.1\nFN;CHARSET=WINDOWS-1251:Иван\nTEL:1\nEND:VCARD\n".encode("cp1251"))
    (d / "none.vcf").write_bytes(b"just words\n")
    (d / "win.contact").write_text('<?xml version="1.0"?><c:contact xmlns:c="http://schemas.microsoft.com/Contact"><c:Notes>Met in Oslo</c:Notes><c:NameCollection><c:Name>'
        '<c:FormattedName>Åse Example</c:FormattedName></c:Name></c:NameCollection><c:EmailAddressCollection><c:EmailAddress><c:Address>ase@example.com</c:Address></c:EmailAddress>'
        '</c:EmailAddressCollection><c:PhoneNumberCollection><c:PhoneNumber><c:Number>22 00</c:Number></c:PhoneNumber></c:PhoneNumberCollection></c:contact>', encoding="utf8")

    db = sqlite3.connect(d / "shop #1 %20.sqlite")
    db.executescript('CREATE TABLE "order items"(id INTEGER PRIMARY KEY, "naïve name" TEXT, price REAL, raw BLOB, "nothing");CREATE TABLE zlist(a);CREATE INDEX i ON zlist(a);'
                     'CREATE VIEW cheap AS SELECT id FROM "order items" WHERE price<5;CREATE TABLE empty(x,y);')
    db.executemany('INSERT INTO "order items" VALUES(?,?,?,?,NULL)', [(i, f"Ware {i} 世界", i / 2, b"\x89PNG" + bytes(200)) for i in range(1, 1235)])
    db.commit(); db.close()
    db = sqlite3.connect(d / "wal.db"); db.execute("PRAGMA journal_mode=WAL"); db.execute("CREATE TABLE t(a)"); db.execute("INSERT INTO t VALUES('in the file')"); db.commit()
    db.execute("PRAGMA wal_checkpoint(TRUNCATE)"); db.execute("INSERT INTO t VALUES('still waiting')"); db.commit()
    for x in ("", "-wal"): (d / ("held.db" + x)).write_bytes((d / ("wal.db" + x)).read_bytes())
    db.close(); (d / "wal.db").unlink()
    db = sqlite3.connect(d / "wide.db3"); db.execute("CREATE TABLE big(" + ",".join(f"c{i}" for i in range(80)) + ")")
    db.execute("INSERT INTO big VALUES(" + ",".join("?" * 80) + ")", ["x" * 5000] * 80); db.commit(); db.close()
    (d / "Thumbs.db").write_bytes(bytes.fromhex("d0cf11e0a1b11ae1") + bytes(2000))
    good = (d / "shop #1 %20.sqlite").read_bytes()
    (d / "broken.sqlite").write_bytes(good[:4096] + os.urandom(len(good) - 4096))


V, S, INFO = "files.message", "files.sqlite", "info"
CASES = {   # file: (viewer, words that must be there, words that must not)
    "plain.msg": (V, ["heading = Größe — 新しい見積もり", "From | Zoë Example  <zoe@example.com>", "To | Team; Боб", "Cc | Audit", "Sent | ", "para = Hello,↵second line", "para = Привет, 世界",
                      "3 ATTACHMENTS", "Rechnung März.pdf | 20.0 KB", "setup.exe | 200 bytes", "forwarded | message or object"], []),
    "html.msg": (V, ["Café & bar €5", "next↵line", "• one"], ["alert", "color", "track.png", "para = no"]),
    "rich.msg": (V, ["status = Outlook appointment", "para = Привет", "para = two"], []),
    "old.msg": (V, ["heading = Тест", "para = Тело"], []),
    "other.msg": (INFO, [], []),
    "doc.rtf": (V, ["heading = Quarterly überäll", "sub = Part two", "para = First tab bold\u00a0end €5 — dash", "para = Привет 日本", "para = • item", "para = shown↵below", "para = link text",
                    "row = A1 | B1 | ", "row = A2 | B2 more | ", "para = after the end"], ["hidden", "HYPERLINK", "Secret", "generator", "89504e47", "0102", "Arial", "heading 1"]),
    "empty.rtf": (V, ["no text"], []), "wrong.rtf": (INFO, [], []), "deep.rtf": (V, ["para = start"], []),
    "people.vcf": (V, ["2 contacts", "heading = Dr. Jürgen Müller", "Company | Example GmbH, Research", "Phone (mobile) | +49 170 000", "Email (work) | j@example.com",
                       "Address (home) | Haupt, Str. 1, Köln, 50667, Germany", "para = line one↵line two", "heading = 太郎 山田", "Phone (home) | 03-0000"], ["AAAA", "BBBB"]),
    "ansi.vcf": (V, ["heading = Иван"], []), "none.vcf": (INFO, [], []),
    "win.contact": (V, ["heading = Åse Example", "Email | ase@example.com", "Phone | 22 00", "para = Met in Oslo"], []),
    "shop #1 %20.sqlite": (S, ["sheet = empty", "sheet = order items", "sheet = zlist", "sheet = cheap  (view)", "para = No rows. Columns: x, y", "CREATED WITH", "Tables = 3", "Views = 1", "Indexes = 1"], []),
    "held.db": (S, ["row = in the file", "Another program has changes", "Write-ahead log"], ["still waiting"]),
    "wide.db3": (S, ["40 columns", "xxx…"], []), "Thumbs.db": (INFO, [], []), "broken.sqlite": (None, [], []),
}


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
    a = ap.parse_args(); exe = a.exe.resolve(strict=True); d = a.work.resolve() / "files"; out = a.work.resolve() / "out"
    d.mkdir(parents=True); out.mkdir()
    sys.stdout.reconfigure(encoding="utf-8")
    samples(d)
    state = lambda: {f.name: (hashlib.sha256(f.read_bytes()).hexdigest(), f.stat().st_mtime_ns) for f in d.iterdir()}
    before = state()

    def run(name, script=""):
        rep = out / (name + (".2" if script else "") + ".txt")
        cmd = [str(exe), "--snap", str(d / name), str(rep.with_suffix(".png")), "--out", str(rep)] + (["--script", script] if script else [])
        p = subprocess.run(cmd, timeout=60, env={**os.environ, "PLUTO_TEST_DUMP_INFO": "1"}, capture_output=True)
        return p.returncode, p.stdout.decode("utf-8", "replace") + (rep.read_text(encoding="utf-8-sig") if rep.exists() else "")

    failed = 0
    def check(name, res, viewer, need, never):
        nonlocal failed
        code, text = res
        bad = [n for n in need if n not in text] + ["NOT " + n for n in never if n in text]
        seen = text.split("previewer=")[-1].split()[0] if "previewer=" in text else "?"
        if code or (viewer and not (seen.endswith(".info") if viewer == INFO else seen == viewer)): bad.append(f"viewer {seen}, exit {code}")
        failed += bool(bad)
        print("FAIL" if bad else "PASS", name, bad or "", ("\n" + text[:3000]) if bad else "")

    with concurrent.futures.ThreadPoolExecutor(4) as ex:
        jobs = {n: ex.submit(run, n) for n in CASES}
        second = ex.submit(run, "shop #1 %20.sqlite", "menu:order items;rclick:300,300;wait:500")
        for n, j in jobs.items(): check(n, j.result(), *CASES[n])
        check("another table", second.result(), S, ["heads = id | naïve name | price | raw | nothing | ", "row = 1 | Ware 1 世界 | 0.5 | PNG picture  ·  204 bytes | NULL | ", "row = 200 | ", "rows  ·  5 columns"], ["row = 201 | "])
    if state() != before:
        failed += 1
        print("FAIL files changed or appeared:", {k for k in state().keys() ^ before.keys()} or "content")
    else: print("PASS sources unchanged, nothing written beside them")
    return failed


if __name__ == "__main__":
    sys.exit(main())
