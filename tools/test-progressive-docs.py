"""Cross-window preview checks. All inputs are generated, clipboard output is intercepted."""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import zipfile
import zlib

import xlsxwriter

exe, root = (Path(arg).resolve() for arg in sys.argv[1:])
root.mkdir(parents=True, exist_ok=True)
env = dict(os.environ, PLUTO_TEST_CLIPBOARD="1", PLUTO_TEST_DUMP_INFO="1",
           PLUTO_TEST_LOCALE="en-US", PLUTO_TEST_NOLAUNCH="1", GLIMPSE_TEST_NOLAUNCH="1")
failures = []


def check(label, good):
    print("PASS" if good else "FAIL", label, flush=True)
    if not good:
        failures.append(label)


def show(name, script, label=""):
    path = root / name
    out = root / (name + label)
    digest = hashlib.sha256(path.read_bytes()).digest()
    run = subprocess.run([exe, "--snap", path, str(out) + ".png", "--wait", "0", "--script", script],
                         capture_output=True, timeout=60, env=env)
    assert digest == hashlib.sha256(path.read_bytes()).digest(), name + " changed"
    text = run.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
    Path(str(out) + ".txt").write_text(text, encoding="utf-8")
    check(name + label + " preview and input integrity", run.returncode == 0 and "ready_ms=" in text)
    return text


def positions(t):
    return [int(x) for x in re.findall(r"\bview (\d+)\.", t)]


def documents():
    for encoding in ("utf-8", "utf-16-le", "utf-16-be"):
        n = (128 << 10) - len("\ufeff".encode(encoding))
        unit = len("x".encode(encoding))
        head = "First line\r\n" + "one\rtwo\n" * 200
        lead = "x" * ((n - len(head.encode(encoding))) // unit - 1)
        data = head + lead + "\U0001f4cdneedleboundary\r\n" + "row\r\n" * 105000 + "Last line"
        name = encoding + ".txt"
        (root / name).write_bytes(("\ufeff" + data).encode(encoding))
        t = show(name, "wait:600;view;ckey:f;wait:120;type:needleboundary;wait:700;view;key:esc;key:end;wait:300;view")
        crc = "%08x" % zlib.crc32(data.encode("utf-16-le"))
        check(encoding + " intact character, mixed endings and search", "sum " + crc in t and "find 0 of 1" in t)
        check(encoding + " top and end", "First line" in t and "Last line" in t)


    # Place CR at the very end of each 1 MiB offset block. The following
    # LF belongs to the same logical break, even after jumping to another part.
    block = b"\n" + b"A\rB\nC\r\n".ljust(64, b"x") * 16383 + b"z" * 62 + b"\r"
    assert len(block) == 1 << 20
    path = root / "mixed.log"
    data = block * 12 + b"\nTail marker"
    path.write_bytes(data)
    t = show(path.name, "wait:1100;view;key:home;wait:850;view;key:end;wait:1100;view")
    counts = re.findall(r"text part (\d+) \d+ of \d+ lines \d+ before (-?\d+)", t)
    check("sparse offset counts survive Home and End", len(counts) == 3 and int(counts[0][0]) > 0 and
          int(counts[1][0]) == 0 and counts[0] == counts[-1] and
          all(int(n) == len(data[:int(start)].splitlines()) for start, n in counts))


def tables():
    for name, delim, encoding in (("cells.csv", ";", "utf-8-sig"), ("cells.tsv", "\t", "utf-16")):
        start = ("sep=;\r\n" if delim == ";" else "") + "id" + delim + "notes\r\n"
        rows = "".join(f"{i}{delim}ordinary\r\n" for i in range(18000))
        # Split a doubled quote at a 256 KiB boundary inside a multi-line cell.
        prefix = start + "1" + delim + '"'
        unit = len(("x").encode(encoding)) - len("".encode(encoding))
        size = ((256 << 10) - len(prefix.encode(encoding))) // unit - 1
        long_cell = "a" * size + '"quoted\r\nsecond line' + delim + "end"
        data = prefix + long_cell.replace('"', '""') + '"\r\n' + rows + "last" + delim + "finalneedle"
        (root / name).write_bytes(data.encode(encoding))
        t = show(name, "wait:600;click:160,40;ckey:c;wait:350;ckey:f;wait:150;type:finalneedle;wait:850;view;key:esc;key:end;wait:200;view")
        check(name + " exact multi-line copy", "copied = " + long_cell + "\n" in t)
        check(name + " search last record and End", len(positions(t)) == 2 and min(positions(t)) > 17900)

    # Source copy uses the original delimiters and line endings beyond the initial sample.
    source = "key,value\r\n" + "0,unmodified\r\n" * 12000 + "1,end"
    (root / "original.csv").write_bytes(source.encode())
    t = show("original.csv", "wait:700;menu:Copy source text;rclick:150,70;wait:500")
    check("source matches original through the last record", "copied = " + source + "\n" in t)

    broken = 'id,comment\n' + '2,whole\n' * 19000 + '3,"unterminated\nthis is not a row\n'
    (root / "partial.csv").write_bytes(broken.encode())
    t = show("partial.csv", "wait:700;key:end;wait:200;view")
    check("unclosed final field is excluded with a visible limit", "19,000 rows" in t and "preview limit" in t)

    with (root / "million.csv").open("wb") as out:
        out.write(b"key,value\n")
        row = b"0123,normal".ljust(63) + b"\n"
        for _ in range(64):
            out.write(row * 16384)
    t = show("million.csv", "key:end;wait:1700;view;key:home;wait:250;view;key:e;wait:100")
    check("large table still offers Quick Edit", "quick edit:" in t)
    check("64 MiB table navigates both ends", len(positions(t)) == 2 and positions(t)[0] > 1048450 and positions(t)[1] == 0)


def binary_book():
    def rec(code, body=b""):
        head = bytes([code]) if code < 128 else bytes([128 | (code & 127), code >> 7])
        assert len(body) < 128
        return head + bytes([len(body)]) + body

    def word(s):
        return struct.pack("<I", len(s)) + s.encode("utf-16-le")

    def row(n, text):
        return rec(0, struct.pack("<I", n) + bytes(13)) + rec(6, bytes(8) + word(text))

    rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"
    with zipfile.ZipFile(root / "tabs.xlsb", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("xl/_rels/workbook.bin.rels", "<Relationships>" + "".join(
            f'<Relationship Id="r{i}" Type="{rel}worksheet" Target="s{i}.bin"/>' for i in range(3)) + "</Relationships>")
        book = rec(131) + rec(158, bytes(24) + struct.pack("<I", 2) + bytes(1))
        for i, name in enumerate(("First", "Hidden", "Active")):
            book += rec(156, struct.pack("<II", int(i == 1), i + 1) + word(f"r{i}") + word(name))
        z.writestr("xl/workbook.bin", book)
        z.writestr("xl/s0.bin", row(0, "other"))
        z.writestr("xl/s1.bin", row(0, "secret"))
        z.writestr("xl/s2.bin", b"".join(row(i, "binary" + str(i)) for i in range(20000)))


def sheets():
    with xlsxwriter.Workbook(root / "tabs.xlsx") as book:
        first = book.add_worksheet("First")
        hidden = book.add_worksheet("Hidden")
        active = book.add_worksheet("Active")
        book.add_worksheet("Next").write(0, 0, "other")
        book.add_worksheet("Last").write(0, 0, "last selected")
        hidden.hide()
        active.activate()
        active.freeze_panes(1, 1)
        for i in range(25000):
            first.write(i, 0, f"early shared string {i}")
        active.merge_range("A1:B1", "late string", book.add_format({"bold": True}))
        active.write_formula("C1", "=1+2", None, 3)
        for i in range(1, 45001):
            active.write(i, 0, "record" + str(i))
    binary_book()
    for ext, final in (("xlsx", "record45000"), ("xlsb", "binary19999")):
        name = "tabs." + ext
        t = show(name, f"ckey:f;wait:120;type:{final};wait:1600;view")
        check(name + " active visible tab", "doc sheet = Active *" in t and "doc sheet = Hidden" not in t)
        check(name + " staged rows then last match", "sheet opening rows" in t and
              re.search(r"sheet select = A\d+ \| " + final + r" \|", t))
        if ext == "xlsx":
            check("late shared string, cached formula and formatting", t.count("doc row = late string |  | 3") >= 2 and
                  "frozen 1 x 1, merged 1" in t and "sheet look = A1" in t)
    t = show("tabs.xlsx", "click:60,80;key:down;view;wait:1400;view", "-selection")
    states = re.findall(r"  view ([\d. -]+)", t)
    check("early selection survives expansion", len(states) == 2 and states[0] == states[1] and
          float(states[0].split()[3]) >= 1 and float(states[0].split()[5]) == 1)
    t = show("tabs.xlsx", "click:60,80;ckey:end;wait:1500;view", "-end")
    check("end reaches the final workbook row", "sheet select = C45001" in t)
    t = show("tabs.xlsx", "ckey:pgdn;ckey:pgdn;wait:1400;view", "-switch")
    check("last sheet request wins", positions(t) == [3] and "doc row = last selected" in t)


documents()
tables()
sheets()
if failures:
    sys.exit("Failed " + ", ".join(failures))
