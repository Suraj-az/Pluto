"""Pass the isolated Pluto.exe and a fresh output directory."""
import re
from audio_checks import session, signal


def states(log):
    return [tuple(map(float, m)) for m in re.findall(
        r"sound rate=\d+ in=([\d.]+) out=([\d.]+) window=([\d.]+) span=([\d.]+)", log)]


stereo = signal("recording.wav", 12)
rows = states(session(stereo, "stereo", ["x:sound", "set:Start=1.2345", "set:End=8.7654", "x:sound",
    "press:Zoom to cut", "x:sound", "snap:selection.png", "press:Fit",
    "x:sound_drag 1.2345 2.25", "x:sound_cancel 8.7654 6", "x:sound_drag 8.7654 7",
    "undo", "x:sound", "undo", "x:sound", "press:Fade and level", "snap:level.png",
    "set:Waveform=Bleep", "x:sound_drag 3 4", "press:Apply bleep", "expect:bleeps=1", "snap:bleep.png"]))
print(rows)
assert len(rows) == 9
assert rows[0] == (0, 12, 0, 12)
assert abs(rows[1][0] - 1.2345) <= 1/48000 and abs(rows[1][1] - 8.7654) <= 1/48000
assert 7.53 < rows[2][3] < 9 and rows[2][2] < rows[1][0]
assert abs(rows[3][0] - 2.25) <= 1/48000 and rows[3] == rows[4]
assert abs(rows[5][1] - 7) <= 1/48000
assert rows[6] == rows[3] and rows[7] == rows[1]

mono = signal("speech.wav", 6, 44100, False)
rows = states(session(mono, "mono", ["testsize:820,540", "theme:light", "wait:250", "x:sound_drag 0 1.234",
    "snap:compact.png", "x:sound_drag 6 3.789", "set:Start=5", "x:sound", "undo", "undo", "expect:dirty=0"]))
assert abs(rows[0][0] - round(1.234 * 44100)/44100) < 1/44100 and rows[1] == rows[2]
assert abs(rows[1][1] - 3.789) < 1/44100
long = signal("meeting.wav", 7200, 8000, False, True)
rows = states(session(long, "meeting", ["set:Start=3600", "set:End=3660", "press:Zoom to cut",
    "x:sound", "x:sound_drag 3660 3664.4", "snap:edge.png", "press:Fit", "x:sound"]))
assert rows[0][3] == 69 and rows[1][2] > rows[0][2] and 3664 < rows[1][1] < 3670
assert rows[-1][2:] == (0, 7200)
session(long, "close", ["expect:dirty=0"])
print("PASS waveform sample grid, zoom, edge scroll, cancellation and history")
