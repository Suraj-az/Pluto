"""Preview save choices, count bytes, preserve mixing and refuse lossy conversions."""
import ctypes
from text_checks import root, session, save

raw = "a\r\nb🙂\n文字\rc"
encodings = [("utf8", "UTF-8", "utf-8", b""),
             ("bom", "UTF-8 with BOM", "utf-8", b"\xef\xbb\xbf"),
             ("le", "UTF-16 LE", "utf-16-le", b"\xff\xfe"),
             ("be", "UTF-16 BE", "utf-16-be", b"\xfe\xff")]
apply = ["press:Apply conversion"]
cancel = ["press:Cancel conversion", "expect:dirty=0"]


def convert(label):
    return ["set:Text tools=File", f"set:Encoding={label}", "waitjob", "x:conversion", "expect:dirty=0"]


for i, (name, _, codec, bom) in enumerate(encodings):
    src = bom + raw.encode(codec)
    _, label, target, prefix = encodings[(i + 1) % len(encodings)]
    want = prefix + raw.encode(target)
    log = session(name, src, [*convert(label), *cancel, *save(name, "untouched.txt"),
        *convert(label), "snap:review.png", *apply, "expect:dirty=1", "undo", "expect:dirty=0", "redo",
        *save(name, "copy.txt")])
    assert f"conversion bytes={len(want)} error=0" in log
    assert (root/name/"untouched.txt").read_bytes() == src
    assert (root/name/"copy.txt").read_bytes() == want
    session(name+"-reopen", want, ["expect:dirty=0", *save(name+"-reopen", "same.txt")])
    assert (root/(name+"-reopen")/"same.txt").read_bytes() == want

for name, eol, label in [("windows", b"\r\n", "Windows (CRLF)"), ("unix", b"\n", "Unix (LF)")]:
    data = raw.encode()
    expected = eol.join(data.splitlines())
    log = session(name, data, ["set:Text tools=File", "set:Line endings="+label, "waitjob", "x:conversion", "expect:dirty=0",
        *apply, *save(name, "uniform.txt")])
    assert f"conversion bytes={len(expected)} error=0" in log
    assert (root/name/"uniform.txt").read_bytes() == expected

cp = ctypes.create_unicode_buffer(16)
ctypes.windll.kernel32.GetLocaleInfoEx("!x-sys-default-locale", 0x1004, cp, 16)
if cp.value == "1252":
    data = b"caf\xe9\r\nna\xefve"
    session("ansi", data, [*save("ansi", "same.txt"), *convert("UTF-8"), *apply, *save("ansi", "unicode.txt")])
    assert (root/"ansi"/"same.txt").read_bytes() == data
    assert (root/"ansi"/"unicode.txt").read_bytes() == data.decode("cp1252").encode()
    data = b"\xef\xbb\xbf" + raw.encode()
    log = session("loss", data, [*convert("ANSI"), "press:Show character", "x:info", "snap:refused.png",
        "press:Use UTF-8", "waitjob", "expect:dirty=0", *apply, *save("loss", "copy.txt")])
    assert "error=1 bad=2:2" in log and 'sel "🙂"' in log
    assert (root/"loss"/"copy.txt").read_bytes() == raw.encode()

log = session("stale", raw.encode(), [*convert("UTF-16 BE"), "type:Z", "wait:200", "x:conversion",
    "undo", "expect:dirty=0", *save("stale", "same.txt")])
assert "conversion idle" in log and (root/"stale"/"same.txt").read_bytes() == raw.encode()
print("PASS conversion review, byte counts, loss checks, mixed endings, cancel, stale and unchanged bytes", cp.value)
