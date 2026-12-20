"""Run with a local Pluto.exe and a fresh output directory."""
from text_checks import root, session, save

doc = ("WEBVTT 🌏\r\n\nNOTE do not shift\n00:10.000 --> 00:13.000\r\nfake\n\n"
       "STYLE\n::cue { color: yellow; }\n\nREGION\nid:h\n\n"
       "a\r\n00:00.500 --> 00:01.250\nFirst\n\n"
       "b\n59:57.000 --> 59:58.000 align:start position:40%\r\n<v Name>Hi <b>you</b></v> &amp; me\nline two\n\n"
       "c\n  59:59.000  -->\t59:59.990\nC\n\n"
       "last\n01:00:10.000 --> 01:00:12.000\nLast\n")
data = doc.encode("utf-8-sig")
show = ["press:Cue list", "waitjob"]
middle = [*show, "set:Cue=2", "press:Shift range…", "set:Last cue=3"]
apply = ["press:Apply shift", "waitjob"]
clean = "expect:dirty=0"
state = "x:shift_state"
changed = "expect:dirty=1"
log = session("hour", data, [*middle, "set:Offset (s)=+3.125", state, "snap:preview.png", clean,
    *apply, changed, "undo", clean, "redo", changed, *save("hour", "copy.vtt")], "vtt")
assert "shift 2-3 offset=3125 valid=1 outside=0 crossing=0 fit=0 allowed=1" in log
shifted = doc.replace("59:57.000", "01:00:00.125").replace("59:58.000", "01:00:01.125").replace(
    "59:59.000", "01:00:02.125").replace("59:59.990", "01:00:03.115")
assert (root/"hour"/"copy.vtt").read_bytes() == shifted.encode("utf-8-sig")
log = session("fit", data, [*middle, "set:Offset (s)=-3598.010", state, "press:Fit between cues", state,
    "press:Restore offset", state, clean, "press:Fit between cues", "theme:light", "snap:fit.png",
    *apply, "undo", clean, "redo", *save("fit", "copy.vtt")], "vtt")
assert log.count("offset=-3598010 valid=1 outside=1 crossing=1 fit=0 allowed=0") == 2
assert "offset=-3595750 valid=1 outside=0 crossing=0 fit=1 allowed=1" in log
fitted = doc.replace("59:57.000", "00:01.250").replace("59:58.000", "00:02.250").replace(
    "59:59.000", "00:03.250").replace("59:59.990", "00:04.240")
assert (root/"fit"/"copy.vtt").read_bytes() == fitted.encode("utf-8-sig")
log = session("cross", data, [*middle, "set:Offset (s)=-3596,123", state, "answer:cancel", *apply, clean,
    "answer:ok", *apply, changed, "undo", clean, *middle, "set:Offset (s)=11.000", state,
    "set:Offset (s)=0.1234", state, "set:First cue=4", state, "press:Cancel shift", clean], "vtt")
assert "offset=-3596123 valid=1 outside=0 crossing=1" in log and "offset=11000 valid=1 outside=0 crossing=1" in log
assert log.count("valid=0") >= 2
log = session("all", data, ["set:Shift by=-1", "press:Shift all timings…", "waitjob", state, "press:Fit between cues",
    state, *apply, "undo", clean, "redo", *save("all", "copy.vtt")], "vtt")
assert "shift 1-4 offset=-500" in log
copy = (root/"all"/"copy.vtt").read_bytes()
assert b"00:00.000 --> 00:00.750" in copy and b"00:10.000 --> 00:13.000" in copy
log = session("loss", data, ["x:sub_shift=2", changed, "answer:cancel", *save("loss", "cancel.srt"),
    "x:subtitle_review", "answer:Create copy", *save("loss", "copy.srt"), changed, "undo", clean, "x:info"], "vtt")
assert not (root/"loss"/"cancel.srt").exists()
for s in ("NOTE blocks", "STYLE blocks", "REGION blocks", "cue identifiers", "cue settings", "unsupported markup",
          "header metadata", "exported copy, kept source"):
    assert s in log, (s, log[-2300:])
srt = (root/"loss"/"copy.srt").read_bytes()
assert srt.count(b" --> ") == 4 and b"fake" not in srt and b"position" not in srt
assert b"00:59:59,000 --> 01:00:00,000\r\nHi <b>you</b> & me\r\nline two" in srt
plain = "1\r\n00:00:01,000 --> 00:00:03,500\nHi <i>you</i> & me 🌍\r\n\r\n2\n01:02:03,004 --> 01:02:05,000\nSecond".encode("utf-16")
log = session("plain", plain, ["x:sub_shift=2", *save("plain", "copy.vtt"), "x:expect:text~WEBVTT",
    *save("plain", "again.vtt"), "x:info", clean], "srt")
vtt = (root/"plain"/"copy.vtt").read_bytes()
assert vtt == (root/"plain"/"again.vtt").read_bytes()
assert vtt.startswith(b"WEBVTT\n\n1\n00:00:03.000 --> 00:00:05.500\nHi <i>you</i> &amp; me")
assert b"\r" not in vtt and b"01:02:05.004" in vtt
bad = data + b"\n00000000000000000000:10.000 --> 00:20.000\nbroken"
log = session("bad", bad, [*save("bad", "reject.srt"), "press:Shift all timings…", "waitjob", state, clean], "vtt")
assert not (root/"bad"/"reject.srt").exists() and "Malformed cue" in log and "valid=0" in log
existing = root/"taken.srt"
existing.write_bytes(b"KEEP")
part = root/"out.srt.part"
part.write_bytes(b"KEEP PART")
source = root/"quick"/"source.vtt"
log = session("quick", data, [f"saveas:{existing}", "waitjob",
    f"quick:subshift|{source}|{root/'later.vtt'}|0.125", f"quick:!subshift|{source}|{root/'bad.vtt'}|-2",
    f"quick:!subconvert|{source}|{existing}", f"quick:subconvert|{source}|{root/'out.srt'}", clean], "vtt")
assert existing.read_bytes() == b"KEEP" and part.read_bytes() == b"KEEP PART"
assert not (root/"bad.vtt").exists() and (root/"out.srt").read_bytes().count(b" --> ") == 4
later = (root/"later.vtt").read_bytes()
assert b"00:00.625 --> 00:01.375" in later and b"00:10.000 --> 00:13.000" in later
print("PASS timing range, bounds, correction, undo, conversions, loss review, cancellation and quick copies")
