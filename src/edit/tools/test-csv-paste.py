"""Verify reviewed rectangular, irregular, filtered and formula-like clipboard data."""
from text_checks import session, root, save

def block(data):
    return ["x:paste_block:" + data.replace("\t", "⇥").replace("\n", "↵"), "waitjob", "x:paste_state"]

def check(name, data, action, expected, button="Paste block"):
    log = session(name, data, [*action, "snap:review.png", "press:Cancel paste", "expect:dirty=0",
        *action, "press:" + button, "expect:dirty=1", *save(name, "copy.csv"),
        "undo", *save(name, "undo.csv"), "redo", *save(name, "redo.csv")], "csv")
    for label, want in [("copy", expected), ("undo", data), ("redo", expected)]:
        got = (root/name/(label+".csv")).read_bytes()
        assert want == got, (name, got, want)
    return log

data = b"code,item,count\r\n001,book,9\r\n002,pen,5\r\n003,bag,1\r\n"
log = check("ragged", data, ["x:cell:1,1", *block('"paper\nclips"\t\nstapler\n"new,thing"\t00099')],
    b'code,item,count\r\n001,"paper\r\nclips",\r\n002,stapler,5\r\n003,"new,thing",00099\r\n')
assert "block 3x2 touched=5 overwritten=5 new=0x0 blank=1 missing=1" in log
log = check("grow", data, ["x:cell:3,2", *block("1\t0002\n3\t4\n5678901234567890123456789")],
    data[:-2] + b",0002\r\n,,3,4\r\n,,5678901234567890123456789\r\n")
assert "new=2x1" in log
short = b"one,two,three\nx\nY,Z,8"
check("empty", short, ["x:cell:1,0", *block("x\t\t")], b"one,two,three\nx,,\nY,Z,8")
formula = ["x:cell:1,0", *block(" =1+1\t+123\t-4\n@ref\tabc\t000")]
log = check("prefix", data, formula, b"code,item,count\r\n' =1+1,'+123,'-4\r\n'@ref,abc,000\r\n003,bag,1\r\n", "Prefix and paste")
assert "formulas=4" in log
check("preserve", data, formula, b"code,item,count\r\n =1+1,+123,-4\r\n@ref,abc,000\r\n003,bag,1\r\n", "Paste as is")
log = session("copy", b"=header,b\n-1,010\n\"@v\",+44\n", ["set:Table tools=Output","press:Export spreadsheet copy","waitjob",
    "expect:dirty=0", *save("copy", "same.csv")], "csv")
assert (root/"copy/source (spreadsheet).csv").read_bytes() == b"'=header,b\n'-1,010\n\"'@v\",'+44\n"
assert (root/"copy/same.csv").read_bytes() == (root/"copy/source.csv").read_bytes()

# Exercise the process-local clipboard through the actual grid shortcuts.
log = session("clipboard", data, ["x:cell:1,0", "skey:Right", "ckey:c", "x:cell:3,0", "ckey:v", "waitjob",
    "x:paste_state", "press:Paste block", *save("clipboard", "copy.csv")], "csv")
assert (root/"clipboard/copy.csv").read_bytes() == data.replace(b"003,bag", b"001,book")
log = session("busy", data, ["x:cell:1,0", "ckey:v", "x:paste_state", "expect:dirty=0"], "csv")
assert "Clipboard unavailable" in log and "no paste" in log
log = session("stale", data, ["x:cell:1,0", "x:paste_cells:006", *block("alpha\tbeta"),
    "undo", "x:paste_state", "expect:dirty=0", *save("stale","same.csv")], "csv")
assert "no paste" in log and (root/"stale/same.csv").read_bytes() == data
data = b"id,group\n000,x\n001,y\n002,x\n"
log = session("filtered", data, ["x:cell:1,1", "press:Find and filter", "set:Column contains=x",
    "press:Apply filters", "waitjob", *block("one\ntwo\nthree"), *block("one\ntwo"),
    "press:Paste block", *save("filtered","all.csv"), "undo", *save("filtered","undo.csv")], "csv")
assert "Clear the filters" in log
assert (root/"filtered/all.csv").read_bytes() == b"id,group\none,x\n001,y\ntwo,x\n"
assert (root/"filtered/undo.csv").read_bytes() == data
print("PASS paste review, text, growth, clipboard, missing and empty values, formulas, filter, cancel and history")
