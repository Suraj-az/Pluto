"""Compare ordered lexemes, source locations, preview state and exact saved bytes."""
import json
import re

from text_checks import root, save, session

raw = r'{"n":99999999999999999999999999,"n":-0.003400E+007,"q":"\u0020 \t\/\"\\","a":[false,null,true,{},[],{"🙂":-0}]}'
tokens = re.compile(r'"(?:[^"\\]|\\.)*"|[^\s"{},\[\]:]+|[{},\[\]:]')
apply = ["press:Apply JSON"]
fmt = ["press:Format…", "waitjob", "x:json_state"]
compact = ["press:Compact…", "waitjob", "x:json_state"]
validate = ["press:Validate", "waitjob", "x:json_state"]
for name, codec, bom, eol in [("utf8", "utf-8", b"", ""), ("utf16", "utf-16-le", b"\xff\xfe", "\r\n")]:
    data = bom + (raw + eol).encode(codec)
    log = session(name, data, [*validate, *fmt, "snap:preview.png", "expect:dirty=0", "press:Cancel preview",
        "expect:dirty=0", *fmt, *apply, "expect:dirty=1", "undo", "expect:dirty=0", "redo",
        *save(name, "formatted.json"), *compact, *apply, *save(name, "compact.json")], "json")
    assert log.count("preview=1") == 3
    formatted = (root/name/"formatted.json").read_bytes()
    assert formatted.startswith(bom)
    text = formatted[len(bom):].decode(codec)
    assert tokens.findall(text) == tokens.findall(raw) and json.loads(text) == json.loads(raw)
    assert (root/name/"compact.json").read_bytes() == data
    assert text.endswith("\n") == bool(eol) and "\n  " in text

bad = ['{"a": 1,\n  "b": [1,]}', '{"a":01}', '[1.2e+]', r'"\u123z"', 'true false',
       '"hi\nthere"', '[0, 2', '{"a" 1}', '/*comment*/null', '[' * 129 + '0' + ']' * 129]
for i, s in enumerate(bad):
    log = session("error"+str(i), s.encode(), [*fmt, "press:Go to error", "x:info",
        "expect:dirty=0", "snap:error.png", "type:Z", "x:json_state", "undo", "expect:dirty=0"], "json")
    assert "json error" in log and "json idle" in log
    if i == 0:
        assert "json error 2:10" in log and 'sel ","' in log, log[-1200:]
    if i == len(bad)-1:
        assert "128 nested" in log
log = session("scalar", b"  false  ", [*compact, *apply, *validate, *save("scalar", "value.json")], "json")
assert (root/"scalar"/"value.json").read_bytes() == b"false"
limit = ("["*120 + ("0,"*40000) + "0" + "]"*120).encode()
log = session("limit", limit, [*fmt, "expect:dirty=0"], "json")
assert "too large" in log
print("PASS JSON whitespace, ordered tokens, duplicates, malformed input, limits, stale results and undo")
