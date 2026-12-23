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
# With a filter on, only the rows it shows change unless all rows are chosen
data = ("id,team,note\n" + "".join(f"{i:03}, {'Gold' if i % 3 else 'Blue'} ,{i % 2}\n" for i in range(30))).encode()
lines = data.splitlines(True)
gold = b"".join(l.replace(b" Gold ", b"Gold") for l in lines)
narrow = ["x:cell:1,1", "press:Find and filter", "set:Column contains=gold", "press:Apply filters", "waitjob", "x:cell:1,1", "press:Clean rows"]
log = session("shown", data, [*narrow, *review, "snap:shown.png", *apply, "x:filter_state", *save("shown", "some.csv"), "undo", *save("shown", "same.csv"),
    "redo", *save("shown", "again.csv")], "csv")
assert "cleanup changes=20" in log and "visible 20/30" in log, log
assert [(root/"shown"/f).read_bytes() for f in ("some.csv", "same.csv", "again.csv")] == [gold, data, gold]
log = session("hidden", data, [*narrow, "set:Rows to clean=All rows (30)", *review, *apply, *save("hidden", "all.csv")], "csv")
assert "cleanup changes=30" in log and (root/"hidden/all.csv").read_bytes() == gold.replace(b" Blue ", b"Blue")
# Repeated notes among the shown rows go; the same note on a hidden row stays
log = session("shown-dupes", data, ["x:cell:1,2", "press:Find and filter", "set:Filter column=B · team", "set:Column contains=gold", "press:Apply filters", "waitjob",
    "x:cell:1,2", "press:Clean rows", "set:Cleanup=Remove duplicates", *review, *apply, "x:filter_state", *save("shown-dupes", "some.csv"), "undo", *save("shown-dupes", "same.csv")], "csv")
kept, seen = [lines[0]], set()
for l in lines[1:]:
    if b"Gold" in l and l[-2:] in seen: continue
    if b"Gold" in l: seen.add(l[-2:])
    kept.append(l)
assert (root/"shown-dupes/some.csv").read_bytes() == b"".join(kept) and (root/"shown-dupes/same.csv").read_bytes() == data, log
print("PASS cleanup, preview, undo/redo, stable survivors, case, blanks, repeated headers and stale proposals")
