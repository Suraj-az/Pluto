"""Exact text, collision-safe multi-column grouping, stable survivors and reversible removal."""
from text_checks import root, session, save

review = ["press:Review changes", "waitjob", "x:cleanup_state"]
apply = ["press:Apply changes", "expect:dirty=1"]
begin = ["press:Clean rows"]
dupes = [*begin, "set:Cleanup=Remove duplicates"]

def check(name, source, expected, actions, count):
    log = session(name, source, [*actions, *review, "expect:dirty=0", "snap:review.png", *apply,
        *save(name, "changed.csv"), "undo", *save(name, "original.csv"), "redo", *save(name, "again.csv")], "csv")
    assert f"cleanup changes={count}" in log
    for file, want in (("changed", expected), ("original", source), ("again", expected)):
        got = (root/name/(file+".csv")).read_bytes()
        assert got == want, (name, file, got[:240], want[:240])
    return log

data = ' code ,name,notes\r\n" 001 ", Anna ,q\r\n001, anna ,q\r\n1,Anna,"  abc  "\r\n'.encode()
check("trim", data, data.replace(b" Anna ", b"Anna").replace(b" anna ", b"anna"), ["x:cell:1,1", *begin], 2)
check("literal", data, data.replace(b"Anna", b"001").replace(b"anna", b"001"),
      ["x:cell:1,1", *begin, "set:Cleanup=Replace text", "set:Find text=anna", "set:Replace with=001", "set:Match case=0"], 3)

header = b"id,note\n"
rows = ["001,first", '1,second', '"001",third', "Á,upper", "á,lower", "a,ascii",
        ",blank 1", ",blank 2", "id,note", "id,note", '001,"trailing\nnewline"']
def table(lines):
    return header + ("\n".join(lines) + "\n").encode()
src = table(rows)
log = check("exact", src, table([s for i,s in enumerate(rows) if i not in (2,9,10)]), dupes, 3)
assert "groups=2 skipped=2" in log, log
log = check("case", src, table([s for i,s in enumerate(rows) if i not in (2,4,7,9,10)]),
            [*dupes, "set:Match case=0", "set:Skip blank keys=0"], 5)
assert "groups=4 skipped=0" in log
check("all", src, table(rows[:9] + rows[10:]), [*dupes, "set:Use all columns=1"], 1)

data = b"key,other,ref\nab,c,1\na,bc,2\nab,c,3\nab,c,4\na,bc,5\n"
check("multiple", data, data.split(b"ab,c,3")[0], ["x:cell:1,0", "skey:Right", *dupes], 3)
log = session("cancel", src, [*dupes, *review, "press:Cancel cleanup", "expect:dirty=0",
    "x:cell:1,0", "x:paste_cells:20", *dupes, *review, "undo", "x:cleanup_state", "expect:dirty=0", *save("cancel","same.csv")], "csv")
assert "no proposal" in log and (root/"cancel/same.csv").read_bytes() == src

rows = [f"{i % 10000:05},{i}" for i in range(100000)]
log = check("large", table(rows), table(rows[:10000]), dupes, 90000)
assert "groups=10000 skipped=0" in log
print(next(line for line in log.splitlines() if "cleanup changes=" in line))
print("PASS cleanup, preview, undo/redo, stable survivors, case, blanks, repeated headers and stale proposals")
