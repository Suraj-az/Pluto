"""Check mapped edits, sort, history, search, saved copies and empty results."""
from text_checks import session, root, save

open_filter = ["press:Find and filter"]
apply = ["press:Apply filters", "waitjob", "x:filter_state"]
export = ["press:Export visible rows", "waitjob"]
clear = ["press:Clear filters", "x:filter_state"]
head = b"id,team,amount\r\n"
rows = [f"{i:06},{'Gold' if i % 100 == 7 else 'Blue'},{100000-i}\r\n".encode() for i in range(100000)]
data = head + b"".join(rows)
log = session("large", data, ["x:cell:1,1", *open_filter, "set:Column contains=gold", *apply, "expect:dirty=0",
    "x:expect:cell:1,0=000007", "x:expect:cell:1000,0=099907", "x:cell:2,2", "x:paste_cells:00001",
    "expect:dirty=1", "press:Sort ascending", "waitjob", "x:filter_state", "x:expect:cell:1,0=000107",
    "x:expect:cell:2,0=099907", "snap:sort.png", *export, *export, "expect:dirty=1",
    *save("large", "all.csv"), "expect:dirty=0", *clear, "x:expect:cell:8,0=000107", "x:expect:cell:9,0=000008",
    "undo", "x:expect:cell:108,2=00001", "undo", "x:expect:cell:108,2=99893", "expect:dirty=1",
    *save("large", "restored.csv")], "csv")
assert "visible 1000/100000 active 1,0 id 9" in log, log
assert "visible 1000/100000 active 1,2 id 109" in log, log
assert (root/"large/restored.csv").read_bytes() == data
rows[107] = b"000107,Gold,00001\r\n"
visible = sorted(rows[7::100], key=lambda line: int(line.split(b",")[2]))
rows[7::100] = visible
assert (root/"large/all.csv").read_bytes() == head + b"".join(rows)
for copy in ["source (visible).csv", "source (visible 2).csv"]:
    assert (root/"large"/copy).read_bytes() == head + b"".join(visible)
print("\n".join(line for line in log.splitlines() if "visible " in line or "content ready" in line))

data = "town\tstatus\titem\nDelhi\tOK\t02\nParis\tok\t03\nDELHI\tHold\t01\nDelhi\tOK\t04\n".encode()
log = session("combined", data, ["ckey:f", "set:Column contains=delhi", "set:Filter column=B · status",
    "set:Column contains=oK", *apply, "x:expect:cell:2,2=04", "set:Find in all columns=04",
    "press:Find next", "waitjob", "x:filter_state", "press:Previous", "waitjob", "x:filter_state",
    "type:0004", "key:Enter", "x:expect:cell:2,2=0004", "undo", "x:expect:cell:2,2=04",
    "redo", *export, *clear, "x:expect:cell:4,2=0004", "undo", "expect:dirty=0", *save("combined", "same.tsv")], "tsv")
assert log.count("visible 2/4 active 2,2 id 5") == 2, log
assert (root/"combined/same.tsv").read_bytes() == data
assert (root/"combined/source (visible).tsv").read_bytes() == b"town\tstatus\titem\nDelhi\tOK\t02\nDelhi\tOK\t0004\n"

data = b"01,first\n02,last\n"
log = session("empty", data, ["set:First row is a header=0", *open_filter, "set:Find in all columns=absent", *apply,
    "snap:empty.png", "key:Delete", "type:x", "expect:dirty=0", *save("empty", "same.csv"),
    "set:Find in all columns=first", *apply, "x:expect:cell:0,0=01", *clear, "expect:dirty=0"], "csv")
assert "visible 0/2" in log and "visible 1/2" in log, log
assert (root/"empty/same.csv").read_bytes() == data

data = b"key,value\n001,y\n002,x\n003,y\n"
session("structure", data, ["press:Insert row below", "x:expect:size=5x2", *open_filter,
    "set:Find in all columns=y", *apply, "undo", "x:expect:size=4x2", *clear, "x:expect:cell:1,0=001",
    "expect:dirty=0", *save("structure", "same.csv")], "csv")
assert (root/"structure/same.csv").read_bytes() == data
# Same dimensions and rows as the two-sort memory regression.
data = b"serial,name,kind,city,number,status\r\n" + b"".join(
    f"{i},Parcel{i:06d},Item,Mumbai,{i*17},Open\r\n".encode() for i in range(100000, 0, -1))
log = session("memory", data, ["x:cell:1,3", "wait:400", "mem:initial", *open_filter,
    "set:Column contains=Mumbai", *apply, "mem:filtered", *clear, "mem:cleared",
    "x:expect:cell:100000,1=Parcel000001", "expect:dirty=0"], "csv")
assert "visible 100000/100000" in log
print("\n".join(line for line in log.splitlines() if "mem " in line or "visible " in line or "content ready" in line))
print("PASS filter, find, wrap, stable IDs, hidden rows, undo, export, header and empty view")
