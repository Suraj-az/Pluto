"""Quick Edit long-line navigation. Pass Pluto.exe and a fresh output folder."""
import json
import re

from text_checks import root, save, session

points = [[-109 + i / 1000, 37 + i / 10000] for i in range(3000)]
geo = json.dumps({"type": "LineString", "coordinates": points}, separators=(",", ":")).encode()
log = session("long", geo, [
    "snap:single.png", "drag:0.08,0.992,0.94,0.992", "snap:scrolled.png", "click:0.45,0.01", "x:info",
    "statusclick:Wrap off", "snap:wrapped.png", "x:info", "x:expect:lines=1",
    "statusclick:Wrap on", "snap:restored.png", "x:info", "expect:dirty=0",
    "key:Home", "x:find:coordinates", "statusclick:Wrap off", "x:info",
    "testsize:720,480", "theme:light", "snap:narrow.png", "expect:dirty=0",
    "type:q", "expect:dirty=1", "undo", "expect:dirty=0", *save("long", "copy.geojson")
], "geojson")
cols = re.findall(r"caret 1:(\d+)", log)
assert len(cols) >= 3 and int(cols[0]) > len(geo) * .7 and len(set(cols[:3])) == 1, log
assert 'sel "coordinates"' in log
assert (root/"long"/"copy.geojson").read_bytes() == geo

# One token with no spaces must still wrap. Preserve the byte order mark and mixed endings.
data = b"\xef\xbb\xbf" + b"a"*8192 + b"\r\nz\n"
session("prose", data, ["statusclick:Wrap on", "key:End", "statusclick:Wrap off",
    "x:expect:lines=3", "expect:dirty=0", "snap:prose.png", "ckey:A", "snap:selected.png",
    "set:Text tools=Display",
    "set:Word wrap=0", "statusclick:Wrap off", "expect:dirty=0", *save("prose", "copy.txt")])
assert (root/"prose"/"copy.txt").read_bytes() == data
