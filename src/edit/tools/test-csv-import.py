"""Decide how to parse before changing any data. Use isolated files only."""
import ctypes
from text_checks import root, session, save

review = ["press:Review import", "waitjob", "x:import_state"]
use = ["press:Use this view", "waitjob", "expect:dirty=0", "x:import_state"]
raw = ["set:View as text=1", "waitjob", "set:View as text=0", "waitjob", "expect:dirty=0"]
for label, sep, ext in [("comma", ",", "csv"), ("semicolon", ";", "csv"), ("tab", "\t", "tsv"), ("pipe", "|", "csv")]:
    src = sep.join(["id", "name", "notes"]) + "\r\n" + sep.join(["00123", '"Jörg"', '"a""b,\r\nc"']) + "\n00004" + sep + "🙂"
    data = src.encode()
    log = session(label, data, [*review, "snap:review.png", "set:Sample column=3",
        "snap:third.png", *use, "x:expect:size=3x3", "x:expect:cell:1,0=00123", "x:expect:cell:2,2=",
        "x:cell:1,0", "set:Column display=Number", *raw, *save(label, "same."+ext),
        "x:cell:1,0", "x:paste_cells:00987", "expect:dirty=1", "undo", "expect:dirty=0", "redo", *save(label, "edit."+ext)], ext)
    assert "sample 3 x 3 quoted 2 shorter 1" in log, log
    assert (root/label/("same."+ext)).read_bytes() == data
    assert (root/label/("edit."+ext)).read_bytes() == data.replace(b"00123", b"00987")

decimal = b"code;price\r\n001;1,234,567\r\n002;2,345,678"
log = session("decimal", decimal, ["x:expect:size=3x2", *review, "set:Read delimiter=Comma", "waitjob",
    "x:import_state", "press:Cancel import", "x:expect:size=3x2", "expect:dirty=0", *save("decimal", "same.csv")], "csv")
assert "sample 3 x 3" in log and (root/"decimal/same.csv").read_bytes() == decimal

data = b'id;value\r\n001;word"quote\r\n'
log = session("literal", data, ["x:import_state", "snap:read-only.png", *review, "set:Read delimiter=Semicolon", "waitjob",
    "set:Read quotes=Literal quotes", "waitjob", "set:Use first row as header=0", *use, 'x:expect:cell:1,1=word"quote',
    *raw, *save("literal", "same.csv")], "csv")
assert "raw 1" in log and "Line 2" in log and "raw 0 literal 1 header 0" in log, log
assert (root/"literal/same.csv").read_bytes() == data

data = b"a,b\n" + b'good,002\n'*19 + b'"no,end'
log = session("beyond", data, [*review, "press:Use this view", "waitjob", "x:import_state", "press:Cancel import",
    "x:import_state", "expect:dirty=0"], "csv")
assert "sample 16 x 2" in log and "Line 21" in log and "raw 1" in log

data = b"one;two\n0001;002"
session("override", data, [*review, "set:Read delimiter=Semicolon", "waitjob", *use, "x:expect:cell:1,1=002",
    *save("override", "same.tsv")], "tsv")
assert (root/"override/same.tsv").read_bytes() == data

for name, enc, bom in [("utf8bom", "utf-8", b"\xef\xbb\xbf"), ("utf16", "utf-16-be", b"\xfe\xff")]:
    data = bom + "id,name\r\n0001,हिन्दी\r\n".encode(enc)
    session(name, data, [*review, *use, *save(name, "same.csv")], "csv")
    assert (root/name/"same.csv").read_bytes() == data

cp = ctypes.create_unicode_buffer(16)
ctypes.windll.kernel32.GetLocaleInfoEx("!x-sys-default-locale", 0x1004, cp, 16)
if cp.value == "1252":
    data = "id,name\r\n001,café".encode()
    log = session("cp1252", data, [*review, "set:Read encoding=Windows 1252", "waitjob", *use,
        "x:expect:cell:1,1=cafÃ©", *save("cp1252", "same.csv")], "csv")
    assert "encoding ANSI" in log and (root/"cp1252/same.csv").read_bytes() == data
print("PASS import, delimiter, display, header, missing cells, quotes, encoding, cancellation and round-trip", cp.value)
