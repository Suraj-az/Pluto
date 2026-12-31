"""Exercise the shared waveform, recording controls and audio export summary.
Run with the path to Pluto.exe and a new output directory. No live devices.
"""
import re
import wave

from audio_checks import root, session, signal


def check_wav(path, channels, seconds):
    with wave.open(str(path), "rb") as f:
        assert f.getnchannels() == channels, (path, f.getparams())
        assert abs(f.getnframes() / f.getframerate() - seconds) < .002, (path, f.getparams())


src = signal("source.wav", 8)
layer = signal("overdub.wav", 2, stereo=False)
tight = ["testsize:780,550", "x:toolbar", "describe:all"]
log = session(src, "keys", ["x:pause", *tight, "x:seek 2.013", "wait:300", "key:tab", "key:tab",
    "control:Set in", "key:space", "key:esc", "x:sound", "undo", "x:expect:clips 1",
    "x:seek 3", "wait:300", "key:s", "x:expect:clips 2", "undo", "key:m", "x:expect:markers 1",
    "undo", "x:expect:markers 0", "x:sound_select 5 1", "x:toolbar", "snap:keys.png"])
# mpv may report the sample immediately preceding the requested seek.
at = float(re.search(r"sound rate=48000 in=([\d.]+)", log)[1])
assert abs(round(at * 48000) - round(2.013 * 48000)) <= 1, log[-1200:]

# Activate commands through the accessible rectangles at compact width.
log = session(src, "navigation", ["testsize:780,550", "x:pause", "x:seek 2", "wait:250",
    "x:sound_select 1 4", "wait:150", *(["key:tab"] * 8), "control:Loop range",
    "key:space", "describe:all", "key:tab", "control:Zoom to selection", "key:space",
    "x:sound", "snap:zoom.png", "key:tab", "control:Fit timeline", "key:space",
    "x:sound", "key:esc", "press:Clear range", "describe:all"])
assert "Stop looping" in log and "Select cut" in log, log[-1200:]
spans = [float(x) for x in re.findall(r"span=([0-9.]+) left=", log)]
assert spans[-2:] == [3.45, 8.0], log[-900:]

# Going to Record alone must leave the device closed. Use an injected
# endpoint throughout, including when the dialog is dismissed during count-in.
record = ["x:pause", "tool:Audio", "set:Waveform=Record", "x:vo_level"]
tone = dict(PLUTO_VO_INJECT="tone:440")
log = session(src, "takes", [*record, "x:vo_countin 1", "press:Record at the playhead", "wait:350",
    "x:vo_level", "describe:all", "snap:countdown.png", "press:Cancel count-in", "waitjob",
    "x:expect:items 0", "x:vo_countin 0", "press:Record at the playhead", "wait:500", "x:vo_level",
    "describe:all", "snap:recording.png", "press:Discard take", "waitjob", "x:expect:items 0",
    "x:vo_countin 1", "press:Record at the playhead", "wait:3550", "x:vo_level",
    "press:Stop recording", "waitjob",
    "x:expect:items 1", "x:toolbar", "undo", "x:expect:items 0"], **tone)
assert re.findall(r"secs [\d.]+ phase (\d)", log) == ["0", "1", "2", "2"], log[-1400:]
assert "Test input" in log and "Stop recording" in log
meter = re.findall(r"level ([0-9.]+) secs [0-9.]+ phase [12]", log)
assert len(meter) == 3 and all(float(x) > 0 for x in meter), meter
assert len(list((root/"takes"/"edits").rglob("*.wav"))) == 1

log = session(src, "unavailable", [*record, "x:vo_countin 0", "press:Record at the playhead",
    "wait:700", "waitjob", "x:vo_level", "describe:all", "snap:error.png", "x:expect:items 0"],
    PLUTO_VO_INJECT=str(root/"absent.wav"))
assert "Recording problem" in log and "the test input file is missing" in log, log[-1100:]
assert not list((root/"unavailable"/"edits").rglob("*.wav"))

log = session(src, "quality", ["x:pause", "tool:Export", "x:export_info", "describe:all",
    "tool:Audio", "set:Waveform=Effects", "describe:all", "snap:effects.png",
    "set:Waveform=Mix", "set:Volume=-3", "set:Channels=Mono", "tool:Export", "x:export_info",
    "x:format 19", "describe:all", "x:export 19 mono.wav", "waitjob",
    "tool:Audio", "set:Mute=on", "tool:Export", "describe:all", "undo"])
assert re.findall(r"copied=(\d) lossless=(\d)", log) == [("1", "1"), ("0", "0")], log[-1400:]
assert "No audio in this selection" in log and "Main track" in log and "Mono" in log
check_wav(root/"quality"/"mono.wav", 1, 8)

draft = root/"mix.plutoedit"
log = session(src, "mix", ["x:pause", "x:addtrack audio", f"x:additem A2 4 {layer}",
    "waitjob", "x:sound_select 1 3", "tool:Trim", "press:Save range…", "describe:all", "x:export_info",
    "x:export 19 range.wav range=1", "waitjob", "set:Length=Whole timeline", "describe:all",
    "x:export_info", "snap:mix.png", "x:export 19 complete.wav", "waitjob",
    f"x:save_draft {draft}", "waitjob"])
assert "Main track + A2" not in log.split("format=")[0], log[-1200:]
assert "Main track + A2" in log, log[-1200:]
assert re.findall(r"secs=([0-9.]+) bytes=", log) == ["2.000", "8.000"], log[-1000:]
check_wav(root/"mix"/"range.wav", 2, 2)
check_wav(root/"mix"/"complete.wav", 2, 8)
session(src, "restored", [f"x:open_draft {draft}", "waitjob", "x:expect:items 1", "x:toolbar",
    "x:export 19 copy.wav", "waitjob"])
assert (root/"restored"/"copy.wav").read_bytes() == (root/"mix"/"complete.wav").read_bytes()

log = session(src, "sequence", ["x:pause", f"x:add_clip {layer}", "waitjob", "wait:650", "x:expect:multi 1",
    "x:mark_range 6 9 0", "tool:Trim", "x:toolbar", "describe:all", "snap:multi.png",
    "press:Save range…", "x:format 19", "x:export_info", "x:export 19 part.wav range=1", "waitjob"])
assert "secs=3.000" in log and "range=1" in log
check_wav(root/"sequence"/"part.wav", 2, 3)

# Compact controls must also work with independently enlarged system text.
log = session(src, "large-type", ["x:pause", "testsize:770,530", "x:toolbar", "tool:Audio", "describe:all",
    "snap:mix.png", "set:Waveform=Record", "describe:all", "snap:input.png", "x:vo_level",
    "x:toolbar", "tool:Export", "describe:all", "snap:export.png"],
    PLUTO_TEST_TEXT_SCALE="200", PLUTO_TEST_SCALE="1.5", **tone)
assert "phase 0" in log and "Record at the playhead" in log
print("PASS audio keyboard editing, takes, unavailable input, range, mix, channels and draft")
