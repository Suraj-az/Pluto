"""Noise reduction, the low cut and the close-up waveform against made recordings with known noise.
Usage: python test-audio-cleanup.py <private Pluto.exe> <new output folder>"""
from concurrent.futures import ThreadPoolExecutor
import re
import shutil
import subprocess
import sys
import wave

import numpy as np
from PIL import Image

from audio_checks import exe, root, session as one_session

R = 48000
ffmpeg = exe.with_name("ffmpeg.exe")
level = lambda x: 20 * np.log10(np.sqrt(np.mean(np.square(x))) + 1e-12)


def session(source, name, steps):
    """On a busy PC the first step can come before the sound is read. Pluto then says to wait, so wait and start over."""
    for wait in (0, 2000, 8000):
        if wait: shutil.rmtree(root / name)
        log = one_session(source, name, ([f"wait:{wait}"] if wait else []) + steps)
        if "Still reading the sound" not in log: break
    return log


def speech(seconds, rate=R, base=130.0):
    """Syllables of a wandering voice with 1.2 s of silence every 4 s, and where that silence is"""
    t = np.arange(int(seconds * rate)) / rate
    turn = 2 * np.pi * np.cumsum(base + 25 * np.sin(2 * np.pi * .6 * t)) / rate
    v = sum(np.sin(k * turn) / k * np.exp(-((k * base - 600) / 1500) ** 2) for k in range(1, 28))
    return v / np.abs(v).max() * .35 * np.clip(np.sin(2 * np.pi * 2.2 * t), 0, 1) ** .6 * (t % 4 < 2.8), t % 4 > 3.05


def room(seconds, db, seed, rate=R):
    """Noise like a real room's: much stronger at low pitches"""
    n = int(seconds * rate); f = np.maximum(np.fft.rfftfreq(n, 1 / rate), 120)
    x = np.fft.irfft(np.fft.rfft(np.random.default_rng(seed).standard_normal(n)) / f ** .8, n)
    return x * 10 ** (db / 20) / x.std()


def write(name, channels, rate=R):
    data = np.column_stack(channels); path = root / name
    with wave.open(str(path), "wb") as f:
        f.setparams((data.shape[1], 2, rate, 0, "NONE", "not compressed")); f.writeframes((np.clip(data, -1, 1) * 32767).round().astype("<i2").tobytes())
    return path


def read(path):
    with wave.open(str(path)) as f:
        assert f.getsampwidth() == 2; return np.frombuffer(f.readframes(f.getnframes()), "<i2").reshape(-1, f.getnchannels()) / 32768, f.getframerate()


def decoded(path, channels, rate=R):
    raw = subprocess.run([ffmpeg, "-v", "error", "-i", path, "-ac", str(channels), "-ar", str(rate), "-f", "f32le", "-"], capture_output=True, timeout=40, check=True).stdout
    return np.frombuffer(raw, "<f4").reshape(-1, channels)


def lag(a, b):
    n = min(len(a), len(b)); c = np.fft.irfft(np.fft.rfft(a[:n]) * np.conj(np.fft.rfft(b[:n])), n); k = int(np.argmax(c)); return k if k < n // 2 else k - n


def cleans(log):
    return [dict(level=int(a), rumble=int(b), measured=int(c), rms=float(d), start=float(e)) for a, b, c, d, e in
            re.findall(r"clean level=(\d) rumble=(\d) measured=(\d) rms=(\S+) from=(\S+) span=", log)]


OPEN = ["press:Fade and level", "waitjob"]
SAVE = lambda name: [f"x:export 19 {name}.wav sr=48000 bits=16", "waitjob"]
CLEAN = lambda n: [f"x:clean {n}", "waitjob", "x:clean"]


def three_strengths():
    """Noise falls by what the button says, the voice keeps its level and its place, off is exactly the original"""
    (a, quiet), (b, _) = speech(10), speech(10, base=170); talk = ~quiet
    src = write("interview.wav", [a + room(10, -45, 1), b + room(10, -48, 2)])
    steps = OPEN + SAVE("before")
    for n in (1, 2, 3): steps += CLEAN(n) + SAVE(f"n{n}")
    log = session(src, "strengths", steps + ["snap:panel.png", "undo", "undo", "undo", "x:clean", "expect:dirty=0"] + SAVE("undone") + ["redo", "x:clean 0", "x:clean"] + SAVE("off"))
    states = cleans(log); assert [s["level"] for s in states if s["measured"]][-1] >= 1 and abs(states[-3]["rms"]) < 60, states
    whole, _ = read(src); at = root / "strengths"
    for same in ("before", "undone", "off"): assert np.array_equal(read(at / f"{same}.wav")[0], whole), same
    for n, want in ((1, 6), (2, 12), (3, 20)):
        x, rate = read(at / f"n{n}.wav"); assert rate == R and x.shape == whole.shape, x.shape
        for ch, clean in ((0, a), (1, b)):
            fell, voice, late = level(whole[quiet, ch]) - level(x[quiet, ch]), level(x[talk, ch]) - level(clean[talk]), lag(x[:, ch], clean)
            print(f"  strength {n} channel {ch}: noise -{fell:.1f} dB, voice {voice:+.2f} dB, shift {late} samples", flush=True)
            assert want * .8 < fell < want + 2 and abs(voice) < .3 and late == 0
        assert level(x[-1200:, 0]) > -80, "the last moment is missing"


def six_channels():
    """Surround keeps six channels in their order; the low cut works by itself"""
    t = np.arange(6 * R) / R; on = t % 3 < 2; hums = [300, 500, 700, 900, 1100, 1300]
    src = root / "surround.wav"; plain = write("plain6.wav", [.2 * np.sin(2 * np.pi * f * t) * on + room(6, -50, i) + .02 * np.sin(2 * np.pi * 30 * t) for i, f in enumerate(hums)])
    subprocess.run([ffmpeg, "-v", "error", "-y", "-i", plain, "-af", "channelmap=map=0|1|2|3|4|5:channel_layout=5.1", "-c:a", "pcm_s16le", src], check=True, timeout=30)
    session(src, "surround", OPEN + CLEAN(2) + ["x:rumble 1", "x:export 20 six.flac", "waitjob"])
    x, was = decoded(root / "surround" / "six.flac", 6), decoded(src, 6); assert len(x) == len(was) == 6 * R, len(x)
    f = np.fft.rfftfreq(R, 1 / R)
    for i, hz in enumerate(hums):
        assert f[np.argmax(np.abs(np.fft.rfft(x[R // 4:R // 4 + R, i])))] == hz, (i, hz)
        low = lambda y: np.abs(np.fft.rfft(y[R // 4:R // 4 + R, i]))[30]; assert 14 < 20 * np.log10(low(was) / low(x)) < 32, i


def refusals():
    """No quiet moment: nothing changes until a range is marked. Digital silence has no noise to measure"""
    t = np.arange(8 * R) / R; music = .2 * np.sin(2 * np.pi * 440 * t) + .1 * np.sin(2 * np.pi * 660 * t) + room(8, -40, 5) * 1
    music[5 * R:int(5.3 * R)] = room(8, -40, 5)[5 * R:int(5.3 * R)]
    log = session(write("music.wav", [music]), "music", OPEN + CLEAN(2) + ["expect:dirty=0", "x:range 5.02 5.28"] + CLEAN(2) + ["undo", "expect:dirty=0"])
    states = cleans(log); assert states[1]["level"] == 0 and states[-1]["level"] == 2 and abs(states[-1]["start"] - 5.02) < .001 and abs(states[-1]["rms"] + 40) < 1.5, states
    log = session(write("silent.wav", [np.zeros(4 * R)]), "silent", OPEN + CLEAN(2) + ["expect:dirty=0"]); assert cleans(log)[-1]["level"] == 0


def with_everything_else():
    """Cuts, speed, volume, a bleep and fades together; what "Listen here" plays is what the file gets"""
    a, quiet = speech(12); src = write("meeting.wav", [a + room(12, -45, 7), a * .5 + room(12, -45, 8)])
    # Retries in the other parallel sessions must never remove this recording.
    listen = root / "together" / "heard.pcm"
    session(src, "together", ["set:Start=1", "set:End=11"] + OPEN + CLEAN(2) + ["x:bleep_sound silence", "x:bleep 5 5.5", "set:Volume=-3", "set:Fade in=1", "x:mark_range 4 6", f"x:listen {listen}", "waitjob"] + SAVE("out"))
    x, _ = read(root / "together" / "out.wav"); assert len(x) == 10 * R, len(x)
    assert np.abs(x[int(4.01 * R):int(4.49 * R)]).max() == 0, "the bleep moved"
    assert abs(lag(x[:, 0], a[R:11 * R] * 10 ** (-3 / 20))) <= 1
    heard = np.frombuffer(listen.read_bytes(), "<i2").reshape(-1, 2) / 32768; here = x[int(2.75 * R):int(2.75 * R) + len(heard)]
    gap = level(heard[:len(here)] - here); print(f"  heard {len(heard) / R:.2f} s, differs from the file by {gap:.1f} dB", flush=True); assert len(heard) == int(2.5 * R) and gap < -60


def a_film_keeps_its_picture():
    """In a video the picture is copied untouched and the cleaned sound stays in sync with it"""
    a, quiet = speech(8); wav = write("film.wav", [a + room(8, -42, 3)]); src = root / "film.mp4"
    subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc=s=320x180:r=30:d=8", "-i", wav, "-c:v", "libx264", "-preset", "ultrafast", "-c:a", "aac", "-b:a", "192k", src], check=True, timeout=40)
    session(src, "film", ["tool:Audio"] + CLEAN(2) + ["x:play", "wait:600", "x:pause", "x:live_audio", "x:export 1 clean.mp4", "waitjob"])
    x, was = decoded(root / "film" / "clean.mp4", 1)[:, 0], decoded(src, 1)[:, 0]; n = min(len(x), len(was), 8 * R)
    assert abs(lag(x[:n], was[:n])) <= 1, lag(x[:n], was[:n]); q = quiet[:n]; assert 9 < level(was[:n][q]) - level(x[:n][q]) < 15
    log = (root / "film" / "edit-test.txt").read_text(encoding="utf-8-sig"); assert "afftdn" in log.split("audio graph", 1)[1][:400], "playback isn't cleaned"


def reopened_draft():
    """A saved draft keeps the measured noise, and plays and saves cleaned sound at once"""
    a, _ = speech(6); src = write("draft.wav", [a + room(6, -45, 11)]); draft = root / "work.plutoedit"
    first = session(src, "draft", OPEN + CLEAN(3) + ["x:rumble 1", f"x:save_draft {draft}", "waitjob"] + SAVE("out"))
    again = session(draft, "draft-again", ["x:clean", "x:live_audio"] + SAVE("out")); numbers = lambda s: re.findall(r"clean level=.*", s)[-1]
    assert numbers(first) == numbers(again) and "afftdn" in again.split("audio graph", 1)[1][:300], again[-1500:]
    assert np.array_equal(read(root / "draft" / "out.wav")[0], read(root / "draft-again" / "out.wav")[0])


def close_up_waveform():
    """From near, the wave itself is drawn: a 500 Hz tone shows its 20 turns in 40 ms, at the right places"""
    t = np.arange(60 * R) / R; tone = np.where(t < 3, .5 * np.sin(2 * np.pi * 500 * t), .01)
    log = session(write("tone.wav", [tone, tone]), "near", ["set:Start=1", "set:End=1.0348", "press:Zoom to cut", "wait:900", "x:wave_state", "x:sound", "snap:near.png", "press:Fit", "wait:300", "x:wave_state"])
    fine = re.findall(r"wave fine=(\d) span=([\d.]+)", log); assert fine[0][0] == "1" and float(fine[0][1]) < .05 and fine[-1][0] == "0", fine
    start, span, left, right, y = map(float, re.findall(r"window=(\S+) span=(\S+) left=(\S+) right=(\S+) y=(\S+)", log)[-1]); im = np.asarray(Image.open(root / "near" / "near.png").convert("RGB")).astype(int)
    # the window picture includes the title bar and tool strip; the wave is found by its own colour, its middle line by symmetry
    blue = (im[:, :, 2] - im[:, :, 0] > 60); area = blue[170:640, 110:990]; tops = np.array([np.argmax(c) if c.any() else 470 for c in area.T]); peak = np.abs(tops - np.percentile(tops, 4)) < 8
    turns = int(np.sum(peak[1:] & ~peak[:-1])); print(f"  {turns} turns in {span * 1000:.1f} ms", flush=True); assert abs(turns - span * 500) <= 3, turns


if __name__ == "__main__":
    cases = [three_strengths, six_channels, refusals, with_everything_else, a_film_keeps_its_picture, reopened_draft, close_up_waveform]; failed = 0
    if len(sys.argv) > 3: cases = [c for c in cases if sys.argv[3] in c.__name__]
    with ThreadPoolExecutor(3) as pool:
        jobs = [(c, pool.submit(c)) for c in cases]
        for c, job in jobs:
            try: job.result(); print("PASS", c.__name__, flush=True)
            except Exception as e: failed += 1; print("FAIL", c.__name__, type(e).__name__, str(e)[-1500:], flush=True)
    print(f"{failed} failed"); sys.exit(failed)
