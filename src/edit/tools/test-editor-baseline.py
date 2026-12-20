"""Alternate fresh Quick Edit processes on identical local fixtures.

python test-editor-baseline.py before.exe after.exe fresh-out scan.pdf testdata
Use the scan.pdf from test-pdf-scans.py. Run without a concurrent compiler or test.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
from statistics import median
import subprocess


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def measure(exe, source, work):
    work.mkdir()
    script = work / "commands.txt"
    script.write_text("waitjob\nwait:250\nexpect:dirty=0\n", encoding="utf-8-sig")
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{work}",
               PLUTO_EDITS_DIR=str(work/"edits"), PLUTO_TEXT_RECOVERY_DIR=str(work/"recovery"),
               PLUTO_TEST_CLIPBOARD="1", TEMP=str(work), TMP=str(work))
    subprocess.run([exe, "--snap", source, work/"host.png", "--wait", "55000", "--timeout", "55000"],
                   timeout=60, check=True, env=env, cwd=work)
    log = (work/"edit-test.txt").read_text(encoding="utf-8-sig")
    assert "done: 0 failure(s)" in log and "FAIL" not in log and "TIMEOUT" not in log, log[-850:]
    assert not (work/"recovery").exists()

    def time(pattern):
        return float(re.search(pattern, log)[1])

    close = time(r"\[\s*([\d.]+)\]\s+window closed") - time(r"\[\s*([\d.]+)\]\s+PASS expect dirty=")
    return [time(r"content ready ([\d.]+)"), max(map(float, re.findall(r"private ([\d.]+) MB", log))), round(close, 1)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("before", "after", "out", "scan", "testdata"):
        parser.add_argument(arg, type=lambda p: Path(p).resolve())
    parser.add_argument("--only", nargs="+", choices=["txt", "pdf", "png", "wav"])
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    text = args.out/"draft.txt"
    text.write_bytes(("typed text 0123456789"*4 + "\r\n").encode()*8192)
    fixtures = [text, args.scan, args.testdata/"image"/"image.png", args.testdata/"audio"/"tone.wav"]
    data = {"binaries": [digest(args.before), digest(args.after)], "measurements": {}}
    for source in fixtures:
        if args.only and source.suffix[1:] not in args.only:
            continue
        before = digest(source)
        series = {"A": [], "B": []}
        for i in range(6):
            for key in ("AB" if i % 2 == 0 else "BA"):
                exe = args.before if key == "A" else args.after
                series[key].append(measure(exe, source, args.out/f"{source.name}-{key}{i}"))
                assert before == digest(source), source
        data["measurements"][source.name] = {"samples": series, "source": before}
        for key, rows in series.items():
            print(source.name, key, "median ready ms / max sampled private MB / final assertion to close ms",
                  [round(median(col), 2) for col in zip(*rows)], flush=True)
        (args.out/"summary.json").write_text(json.dumps(data, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
