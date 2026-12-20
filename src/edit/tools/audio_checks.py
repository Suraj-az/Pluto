"""Shared isolated sessions for the Quick Edit audio tests."""
from array import array
from hashlib import sha256
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import wave

exe, root = (Path(arg).resolve() for arg in sys.argv[1:3])
root.mkdir(parents=True)


def signal(name, seconds, rate=48000, stereo=True, silent=False):
    path = root / name
    with wave.open(str(path), "wb") as output:
        output.setparams((2 if stereo else 1, 2, rate, 0, "NONE", "not compressed"))
        if silent:
            block = bytes(rate * 2 * (2 if stereo else 1))
            for _ in range(seconds):
                output.writeframesraw(block)
        else:
            # Distinct seconds and channels make a timing or channel error visible.
            for second in range(seconds):
                samples = array("h")
                for i in range(rate):
                    v = int((3000 + 170 * (second % 40)) * math.sin(2 * math.pi * (220 + second) * i / rate))
                    samples.append(v)
                    if stereo:
                        samples.append(-v // 2)
                output.writeframesraw(samples.tobytes())
    return path


def session(source, name, steps, **extra):
    work = root / name
    work.mkdir()
    script = work / "steps.txt"
    script.write_text("\n".join(["waitjob", "testsize:1140,760", "theme:dark", "wait:700", *steps]), encoding="utf-8-sig")
    original = sha256(source.read_bytes()).digest()
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}", PLUTO_EDITS_DIR=str(work / "edits"),
               TEMP=str(work), TMP=str(work), PLUTO_TEST_CLIPBOARD="1")
    env.update(extra)
    subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                   env=env, cwd=work, timeout=60, check=True)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and not re.search("FAIL|TIMEOUT|unknown command", log), log[-2400:]
    assert original == sha256(source.read_bytes()).digest()
    assert not list(work.rglob(".pluto-save-*"))
    print("pass", name, "source", original.hex(), log.splitlines()[-1], flush=True)
    return log
