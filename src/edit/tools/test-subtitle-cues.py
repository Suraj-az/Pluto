"""Run with a local Pluto.exe and a fresh output directory."""
from text_checks import root, session, save

raw = ("WEBVTT Example\r\n\nNOTE metadata\n00:10.000 --> 00:11.000\r\nnot a cue\n\n"
       "STYLE\n::cue { color: yellow; }\n\nREGION\nid:top\n\n"
       "α-🎬\r\n  00:01.125  -->\t00:03.250  align:start position:40%\r\nHello 🌍\nשלום\r\n\n"
       "second\n00:02.000 --> 00:04.000\nOverlap\n\n"
       "00:12.500 --> 00:13.000\nFine\n\n00:XX.123 --> 00:14.000\nBad\n\n"
       "-00:01.000 --> 00:01.000\nNegative\n\n00:20.000 --> 00:18.100\nReversed\n")
data = raw.encode("utf-8-sig")
show = ["press:Cue list", "waitjob", "x:cue_state"]
apply = ["press:Apply cue", "waitjob", "x:cue_state"]
clean = "expect:dirty=0"
log = session("navigation", data, [*show, "snap:list.png", "key:down", "x:cue_state",
    "press:Next cue", "x:cue_state", "press:Next issue", "x:cue_state", "press:Raw text", "x:info",
    *show, "set:Cue=5", "x:cue_state", "press:Next issue", "x:cue_state", "theme:light", "snap:light.png",
    "press:Raw text", clean, *save("navigation", "copy.vtt")], "vtt")
for marker in ("cue 1/6 line=14 issues=5 invalid=3", "notes=1 styles=1 regions=1 Overlap",
               "cue 2/6", "cue 3/6", "cue 4/6", "Malformed cue", "Negative time", "End must follow start"):
    assert marker in log, (marker, log[-2000:])
assert log.count("cue 4/6") == 2
assert (root/"navigation"/"copy.vtt").read_bytes() == data
log = session("timing", data, [*show, "set:Start (s)=0.909", "set:End (s)=1.999", *apply, "expect:dirty=1",
    "undo", clean, "x:cue_state", "redo", *show, *save("timing", "copy.vtt")], "vtt")
assert "0.909..1.999 pending=0" in log and "raw subtitles" in log
assert (root/"timing"/"copy.vtt").read_bytes() == data.replace(b"01.125", b"00.909").replace(b"03.250", b"01.999")
srt = "20\r\n00:00:01,234 --> 00:00:02,000\r\nWord\r\n\r\n22\n00:00:02,000 --> 00:00:04,500\nTwo".encode("utf-16")
log = session("caption", srt, ["x:goto:7", *show, "set:Caption=हिन्दी 😀", "set:End (s)=3600,456", *apply,
    "undo", clean, "redo", *save("caption", "copy.srt")], "srt")
assert "cue 2/2 line=6 issues=0" in log
assert (root/"caption"/"copy.srt").read_bytes() == srt.decode("utf-16").replace(
    "00:00:04,500\nTwo", "01:00:00,456\nहिन्दी 😀").encode("utf-16")
log = session("invalid", srt, [*show, "set:Start (s)=-0.001", *apply, clean,
    "key:down", "x:cue_state", "set:Start (s)=1.0001", *apply, clean, "press:Discard",
    "set:End (s)=1.234", *apply, clean, "press:Discard", "press:Raw text", clean], "srt")
assert log.count("pending=1") == 4 and "cue 2/2" not in log
large = b"00:00:00,000 --> 00:00:00,001\nCaption\n\n" * 20000
log = session("large", large, ["presscancel:Cue list", "waitjob", "x:cue_state", "mem:raw", *show,
    "set:Cue=20000", "x:cue_state", "mem:list", "snap:last.png", "press:Raw text", "x:info", clean], "srt")
assert "raw subtitles" in log and "cue 20000/20000 line=59998 issues=20000" in log
print("PASS cue navigation, diagnostics, raw preservation, timing and caption undo, invalid input and cancellation")
