"""Review individual changes, verify whole-file bytes and undo history."""
from text_checks import root, save, session

before = "🙂alpha\talpha  \r\nbeta\t \nalpha🙂\rend\t"
after = "🙂longer\talpha  \r\nbeta\t \nlonger🙂\rend\t"
query = ["x:review_all:alpha=longer", "waitjob", "x:review_state"]
apply = ["press:Apply selected", "waitjob"]
for name, enc, bom in [("plain", "utf-8", b""), ("bom", "utf-8", b"\xef\xbb\xbf"),
                       ("le", "utf-16le", b"\xff\xfe"), ("be", "utf-16be", b"\xfe\xff")]:
    data = bom + before.encode(enc)
    log = session(name, data, [*query, "expect:dirty=0", "press:Next change", "set:Include this change=0",
        "x:review_state", "press:Next change", "snap:review.png", *apply, "expect:dirty=1",
        "undo", "expect:dirty=0", *save(name, "unchanged.txt"), "redo", *save(name, "changed.txt")])
    assert "review 3 of 3 on 2 lines at 1" in log and "review 2 of 3 on 2 lines at 2" in log, log[-1600:]
    assert (root/name/"unchanged.txt").read_bytes() == data
    assert (root/name/"changed.txt").read_bytes() == bom + after.encode(enc)
    session(name+"-reopen", (root/name/"changed.txt").read_bytes(), ["x:expect:text~longer", "expect:dirty=0"])

session("trim", before.encode(), ["set:Text tools=File", "press:Trim trailing whitespace", "waitjob", "expect:dirty=0",
    "testsize:800,550", "theme:light", "press:Select none", "set:Include this change=1",
    "press:Next change", "set:Include this change=1", "snap:trim.png", *apply,
    "undo", "expect:dirty=0", "redo", *save("trim", "result.txt")])
assert (root/"trim"/"result.txt").read_bytes() == "🙂alpha\talpha\r\nbeta\nalpha🙂\rend\t".encode()
log = session("stale", before.encode(), [*query, "press:Cancel review", "expect:dirty=0",
    *query, "type:Z", "wait:200", "x:review_state", "undo", "expect:dirty=0"])
assert "review closed" in log
log = session("many", b"alpha " * 50001, [*query, "expect:dirty=0"])
assert "50,000" in log and "review closed" in log
session("emoji", "a🙂b🙂\n".encode(), ["x:review_all:🙂=abc", "waitjob", "press:Next change",
    "set:Include this change=0", *apply, *save("emoji", "result.txt")])
assert (root/"emoji"/"result.txt").read_bytes() == "aabcb🙂\n".encode()
print("PASS selective replacements, whitespace, emoji, BOM, newline mix, stale review and grouped history")
