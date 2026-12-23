"""One small edit must leave everything else as it was: every encoding, line ending and delimiter, then files near the size limits.
Usage: python test-large-edits.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import csv
import io
import itertools
import re
import time

from docx import Document
from text_checks import root, save, session

ENCODINGS = {"utf8": ("utf-8", b""), "utf8bom": ("utf-8", b"\xef\xbb\xbf"), "utf16le": ("utf-16-le", b"\xff\xfe"), "utf16be": ("utf-16-be", b"\xfe\xff")}
csv.field_size_limit(1 << 30)


def table(encoding, eol, delimiter):
    """Leading zeros, quotes, line breaks inside a cell, a formula, an uneven row, blanks and no final line break"""
    name = f"{encoding}-{len(eol)}{ord(eol[-1])}-{ord(delimiter)}"; codec, bom = ENCODINGS[encoding]
    lines = ["code,name,note", '007,"Ana, B.",first', '0010,"said ""hi""","two' + "\n" + 'lines"', "0011,=1+1,'keep", "0012,edit me,Ünï 漢", '"0013",,', "0014,short"]
    text = "\n".join(lines).replace(",", "\x01").replace("Ana\x01 B.", "Ana" + delimiter + " B.").replace("\x01", delimiter).replace("\n", eol)
    data = bom + text.encode(codec); want = bom + text.replace("edit me", "001").encode(codec)
    session(name, data, ["press:Find and filter", "set:Find in all columns=edit me", "press:Apply filters", "waitjob", "x:cell:1,1", "x:paste_cells:001", *save(name, "copy.csv"), "press:Clear filters", "undo", *save(name, "same.csv")], "csv")
    got = (root / name / "copy.csv").read_bytes(); assert got == want, (name, got[:300], want[:300]); assert (root / name / "same.csv").read_bytes() == data, name
    read = lambda b: list(csv.reader(io.StringIO(b.decode(codec).lstrip("\ufeff"), newline=""), delimiter=delimiter)); a, b = read(data), read(got)
    assert [(r, c) for r in range(len(a)) for c in range(len(a[r])) if a[r][c] != b[r][c]] == [(4, 1)] and b[4][1] == "001"
    return name


def big_table():
    """A table just under the 64 MiB limit: one cell edited behind a filter"""
    row = "{:07},Customer {:07},00{},\"Street {}, House\",note with " + "some more words " * 5 + "to fill the line\r\n"; n = 390000
    data = ("id,name,code,place,note\r\n" + "".join(row.format(i, i, i % 97, i % 13) for i in range(n))).encode(); assert 55 << 20 < len(data) < 64 << 20, len(data)
    start = time.time(); log = session("big-table", data, ["mem:open", "press:Find and filter", "set:Find in all columns=Customer 0312345", "press:Apply filters", "waitjob", "x:cell:1,2", "x:paste_cells:0009", "mem:edited", *save("big-table", "copy.csv"), "mem:saved"], "csv")
    assert (root / "big-table/copy.csv").read_bytes() == data.replace(b"0312345,Customer 0312345,00%d," % (312345 % 97), b"0312345,Customer 0312345,0009,"); return times(log, len(data), start)


def big_text():
    """A text just under the 50 MB editing limit: 200,000 replacements, then Undo"""
    data = "".join(f"{i:07} the quick brown fox jumps over the lazy dog, {'colour' if i % 3 == 0 else 'shade'} Ünï\r\n" for i in range(600000)).encode()
    start = time.time(); log = session("big-text", data, ["mem:open", "x:replaceall:colour=color", "waitjob", "mem:replaced", *save("big-text", "copy.txt"), "undo", *save("big-text", "same.txt"), "mem:end"])
    assert (root / "big-text/copy.txt").read_bytes() == data.replace(b"colour", b"color") and (root / "big-text/same.txt").read_bytes() == data; return times(log, len(data), start)


def big_document():
    """A Word document with 30,000 paragraphs: replaced words keep their formatting, nothing else moves"""
    doc = Document()
    for i in range(30000):
        p = doc.add_paragraph(f"Paragraph {i} "); p.add_run("target" if i % 10 == 0 else "other").bold = i % 20 == 0; p.add_run(" end")
    raw = io.BytesIO(); doc.save(raw); data = raw.getvalue(); start = time.time()
    log = session("big-document", data, ["mem:open", "x:find=target", "waitjob", "x:replace=changed", "press:Replace all (3000)", "waitjob", "mem:replaced", *save("big-document", "copy.docx"), "mem:saved"], "docx")
    a, b = Document(io.BytesIO(data)).paragraphs, Document(root / "big-document/copy.docx").paragraphs
    shape = lambda ps, swap: [[(r.text.replace("target", "changed") if swap else r.text, r.bold) for r in p.runs] for p in ps]
    assert shape(a, True) == shape(b, False); return times(log, len(data), start)


def times(log, size, start):
    ready = re.search(r"content ready ([\d.]+) ms", log); memory = re.findall(r"mem \w+: ?private ([\d.]+)|mem (\w+)[^\n]*", log)
    return f"{size / 2**20:.0f} MiB, open {float(ready[1]):.0f} ms, all {time.time() - start:.0f} s, memory {[line.strip()[-60:] for line in log.splitlines() if ' mem ' in line][-3:]}"


if __name__ == "__main__":
    with ThreadPoolExecutor(3) as pool:
        for job in [pool.submit(f) for f in (big_table, big_text, big_document)]: print("PASS", job.result(), flush=True)
    combinations = list(itertools.product(ENCODINGS, ("\r\n", "\n", "\r"), ",;\t|"))
    with ThreadPoolExecutor(4) as pool: names = list(pool.map(lambda c: table(*c), combinations))
    print(f"PASS {len(names)} tables with one edited cell, compared byte for byte")
