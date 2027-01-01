"""Repeatable local --bench timings. Does not launch resident mode or change settings.

For paired broker tests use --compare BASELINE CANDIDATE OUT FILE... --condition DESCRIPTION.
Use --inspect OUT to verify recorded pairs and report process-tree resources without launching Pluto.
See --compare --help and measure-space.py for the separate Explorer clock.
"""
import argparse
import json
import math
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path


def summary(rows):
    result = {}
    for family in sorted({r["file"] for r in rows}):
        group = [r for r in rows if r["file"] == family]
        good = [r for r in group if r.get("outcome") == "provider_ready"]
        stats = result[family] = {"requests": len(group), "failed": len(group) - len(good)}
        for field in ("provider_ms", "observed_ready_ms", "visible_ms", "first_canvas_ms", "hide_ms", "private_mb", "cpu_ms", "read_bytes"):
            values = sorted(float(r[field]) for r in good if float(r.get(field, -1)) >= 0)
            if values:
                stats[field] = dict(n=len(values), median=round(statistics.median(values), 2),
                                    p95=values[math.ceil(len(values) * .95) - 1])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("files", nargs="+", type=Path, help="Ordered local sample paths")
    parser.add_argument("--repeat", type=int, default=30)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("repeat must be positive")
    args.out.mkdir(parents=True, exist_ok=False)
    paths = [p.resolve(strict=True) for p in args.files]
    report = args.out.resolve() / "bench.txt"
    start = time.perf_counter()
    run = subprocess.run([args.exe.resolve(strict=True), "--bench", *paths, "--repeat", str(args.repeat),
                          "--timeout", "6000", "--out", report], timeout=60 + args.repeat * len(paths) * 8)
    seconds = time.perf_counter() - start
    log = report.read_text("utf-8-sig")
    rows = []
    for line in log.splitlines():
        if not line.startswith("sample "):
            continue
        row = dict(re.findall(r"(\w+)=(\S+)", line))
        index = int(row["file_index"])
        row["file"] = str(index) + paths[index].suffix
        row["cycle"] = "first" if row["rep"] == "0" else "repeat"
        rows.append(row)
    report_data = dict(seconds=seconds, first=summary([r for r in rows if r["cycle"] == "first"]),
                       warm=summary([r for r in rows if r["cycle"] == "repeat"]), samples=rows,
                       memory=[s for s in log.splitlines() if s.startswith("memory ")])
    (args.out / "measurements.json").write_text(json.dumps(report_data, indent=2), encoding="utf8")
    print(json.dumps(report_data["warm"], indent=2))
    expected = [(rep, i) for rep in range(args.repeat) for i in range(len(paths))]
    observed = [(int(r["rep"]), int(r["file_index"])) for r in rows]
    if run.returncode or observed != expected or any(r["outcome"] != "provider_ready" for r in rows):
        raise SystemExit("Missing or failed preview. Inspect the private bench log.")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--compare"]:
        from preview_pairs import main as compare
        compare(sys.argv[2:])
    elif sys.argv[1:2] == ["--inspect"]:
        from preview_pairs import inspect_run
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("folder", type=Path)
        print(json.dumps(inspect_run(parser.parse_args(sys.argv[2:]).folder), indent=2))
    else:
        main()
