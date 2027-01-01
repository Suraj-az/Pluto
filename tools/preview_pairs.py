"""Local paired broker trials, invoked via measure-preview.py --compare.

Use two equally instrumented builds in clean folders on a private desktop.
Results cover the resolved selection to D2D submission. For verified visible
content see measure-space.py. Run idle and loaded trials separately.
"""
import argparse
from collections import defaultdict
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import platform
from statistics import median
import subprocess


def digest(path):
    h = sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def profile(exe):
    return {"binary": digest(exe), "dependencies": {
        f.name.lower(): digest(f) for f in exe.parent.iterdir()
        if f.is_file() and (f.suffix.lower() in (".dll", ".ini") or
                            f.name.lower() in ("ffmpeg.exe", "ffprobe.exe"))}}


def number(row, key):
    x = float(row[key])
    if not math.isfinite(x) or x < 0:
        raise ValueError("invalid " + key)
    return x


def read_run(path, count, idle):
    samples, mem = [], {}
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        if not line.startswith(("sample ", "resources ")):
            continue
        row = dict(x.split("=", 1) for x in line.split()[1:])
        if line.startswith("sample "):
            if row["outcome"] != "canvas" or row["provider"] in ("files.info", "core.info", "unknown"):
                raise ValueError("unscored request " + row["request"] + " " + row["outcome"])
            for k in ("observed_ready_ms", "first_canvas_ms", "hide_ms", "handoff_ms", "provider_ms"):
                number(row, k)
            samples.append(row)
        else:
            t = int(row["idle_ms"])
            elapsed = number(row, "elapsed_ms")
            if t in mem or not max(0, t) - 1 <= elapsed <= max(0, t) + 1000:
                raise ValueError("missing timing boundary or duplicate idle sample")
            for k in ("cpu_ms", "private_mb", "worker_mb", "working_mb", "handles", "active",
                      "processes", "peak_mb", "read_bytes", "write_bytes"):
                number(row, k)
            mem[t] = row
    order = [(rep, i) for rep in (0, 1) for i in range(count)]
    if idle >= 15000:
        order.append((-1, 0))
    if [(int(r["rep"]), int(r["file_index"])) for r in samples] != order:
        raise ValueError("incomplete or reordered workload")
    if len(set(r["request"] for r in samples)) != len(order):
        raise ValueError("duplicate request")
    if samples[0]["cold"] != "1" or any(r["cold"] != "0" for r in samples[1:count * 2]):
        raise ValueError("unexpected worker lifetime")
    families = [r["provider"] for r in samples[:count]]
    if any(r["provider"] != families[i] for r, (_, i) in zip(samples, order)):
        raise ValueError("viewer changed between passes")
    if set(mem) != {t for t in (-1, 0, 15000, 17000, 60000, 300000, idle) if t <= idle}:
        raise ValueError("incomplete resource timeline")
    if any(float(r["private_mb"]) <= 0 or float(r["active"]) < 1 for r in mem.values()):
        raise ValueError("invalid process-tree accounting")
    for t, r in mem.items():
        if t >= 0 and (int(r["active"]) < 2 or not 0 < float(r["worker_mb"]) <= float(r["private_mb"])):
            raise ValueError("missing worker or inconsistent private memory")
    if idle >= 15000 and samples[-1]["cold"] != "0":
        raise ValueError("worker restarted during idle")
    for earlier, later in zip(sorted(mem), sorted(mem)[1:]):
        if float(mem[later]["cpu_ms"]) < float(mem[earlier]["cpu_ms"]):
            raise ValueError("process accounting restarted")
    return samples, mem


def summarize(runs, count, idle):
    metrics = defaultdict(list)
    for samples, mem in runs:
        # Keep the initial pass separate, including the first hardware transition.
        for r in samples[:count]:
            metrics["initial_" + r["file_index"] + "_ms"].append(float(r["first_canvas_ms"]))
        groups = defaultdict(list)
        for r in samples[count:2 * count]:
            ms = float(r["first_canvas_ms"])
            groups["warm"].append(ms)
            groups[r["provider"]].append(ms)
            metrics["file_" + r["file_index"] + "_ms"].append(ms)
        for key, group in groups.items():
            metrics[key + "_ms"].extend(group)
        metrics["cold_ms"].append(float(samples[0]["first_canvas_ms"]))
        if idle >= 15000:
            metrics["reopen_ms"].append(float(samples[-1]["first_canvas_ms"]))
        metrics["work_cpu_ms"].append(float(mem[0]["cpu_ms"]) - float(mem[-1]["cpu_ms"]))
        metrics["idle_cpu_ms"].append(float(mem[idle]["cpu_ms"]) - float(mem[0]["cpu_ms"]))
        metrics["total_cpu_ms"].append(float(mem[idle]["cpu_ms"]))
        if idle >= 60000:
            # Keep the transition in the headline total. Separating the tail
            # makes repeated wakeups distinct from one-time cleanup.
            metrics["cpu_through_trim_ms"].append(float(mem[17000]["cpu_ms"]))
            metrics["idle_tail_cpu_ms"].append(float(mem[60000]["cpu_ms"]) - float(mem[17000]["cpu_ms"]))
        for t, r in mem.items():
            metrics["private_mb_" + str(t)].append(float(r["private_mb"]))
    return {k: {"n": len(v), "median": round(median(v), 4),
                "p95": sorted(v)[math.ceil(len(v) * .95) - 1]} for k, v in metrics.items()}


def compare(pairs, count, idle, calibration=()):
    if not pairs or count < 1 or any(len(p) != 2 for p in [*calibration, *pairs]):
        raise ValueError("missing pairs")
    providers = {tuple(r["provider"] for r in rows[:count])
                 for pair in [*calibration, *pairs] for rows, mem in pair}
    if len(providers) != 1:
        raise ValueError("unmatched comparison")
    a, b = [summarize([p[side] for p in pairs], count, idle) for side in (0, 1)]
    # Use the largest observed A/A paired difference as a conservative
    # repeatability band. A result inside it needs more evidence.
    controls = [[summarize([run], count, idle) for run in pair] for pair in calibration]

    measurements = [[summarize([run], count, idle) for run in pair] for pair in pairs]

    def paired(key, stat):
        # A pooled median can hide order effects. Keep the signed changes
        # within each matched block, including every slow run.
        def deltas(blocks):
            return [round(y[key][stat] - x[key][stat], 4) for x, y in blocks]
        observed, noise = deltas(measurements), deltas(controls)
        return dict(deltas=observed, median_delta=median(observed), controls=noise,
                    faster=sum(d < 0 for d in observed), slower=sum(d > 0 for d in observed))

    def verdict(key, stat="median", ratio=1.):
        if key not in a:
            return "unmeasured"
        delta = b[key][stat] - ratio * a[key][stat]
        noise = max((abs(x[key][stat] - y[key][stat]) for x, y in controls), default=0)
        if delta > noise:
            return "regression" if ratio == 1 else "miss"
        if len(pairs) < 7 or len(controls) < 3 or delta >= -noise:
            return "inconclusive"
        return "improved" if ratio == 1 else "met"

    scores = {"M1": "requires verified CSV series", "M2": "requires verified log series",
              "M3": verdict("private_mb_60000", ratio=.7),
              "M4": {key: verdict("warm_ms", key) for key in ("median", "p95")},
              "M5": {k: verdict(k) if idle >= 60000 else "short trial"
                     for k in ("work_cpu_ms", "idle_cpu_ms", "total_cpu_ms")}}
    return dict(scope="resolved selection, canvas submissions only", pairs=len(pairs),
                providers=list(next(iter(providers))), controls=len(controls), scores=scores, baseline=a, candidate=b,
                matched={k: {s: paired(k, s) for s in ("median", "p95")} for k in a},
                changes={k: {s: verdict(k, s) for s in ("median", "p95")} for k in a})


def main(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("candidate", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("files", type=Path, nargs="+")
    p.add_argument("--trial", choices=("trim", "light", "warm", "standby", "staged"),
                   help="broker experiment for candidate only")
    p.add_argument("--pairs", type=int, default=7)
    p.add_argument("--controls", type=int, default=3)
    p.add_argument("--idle-ms", type=int, default=60000)
    p.add_argument("--condition", required=True, help="power, GPU, DPI, display geometry, load and input location")
    args = p.parse_args(argv)
    if min(args.pairs, args.controls) < 1 or not 0 <= args.idle_ms <= 600000:
        p.error("use positive counts and an idle interval from 0 to 600000 ms")
    a, b = (x.resolve(strict=True) for x in (args.baseline, args.candidate))
    paths = [x.resolve(strict=True) for x in args.files]

    def fingerprint():
        return dict(platform=platform.platform(), processor=platform.processor(), cpus=os.cpu_count(),
                    condition=args.condition, idle_ms=args.idle_ms, trial=args.trial, baseline=profile(a), candidate=profile(b),
                    fixtures=[dict(bytes=x.stat().st_size, sha256=digest(x)) for x in paths])

    info = fingerprint()
    if info["baseline"]["dependencies"] != info["candidate"]["dependencies"]:
        p.error("use matching dependencies and settings")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    (out/"profile.json").write_text(json.dumps(info, indent=2), encoding="utf8")

    def trials(label, n, second):
        pairs = []
        for i in range(n):
            pair = [None, None]
            for side in ((1, 0) if i % 2 else (0, 1)):
                path = out/f"{label}-{i}-{'ab'[side]}.txt"
                env = os.environ.copy()
                env.pop("PLUTO_TEST_GRAPHICS", None)
                if label == "ab" and side and args.trial:
                    env["PLUTO_TEST_GRAPHICS"] = args.trial
                subprocess.run([second if side else a, "--broker-bench", *paths, "--repeat", "2",
                                "--timeout", "6000", "--wait", str(args.idle_ms), "--out", path],
                               check=True, env=env, timeout=40 + len(paths) * 20 + args.idle_ms / 1000)
                pair[side] = read_run(path, len(paths), args.idle_ms)
            pairs.append(pair)
        return pairs

    controls = trials("aa", args.controls, a)
    runs = trials("ab", args.pairs, b)
    if info != fingerprint():
        raise SystemExit("Build, settings or inputs changed")
    result = compare(runs, len(paths), args.idle_ms, controls)
    (out/"comparison.json").write_text(json.dumps(result, indent=2), encoding="utf8")
    print(json.dumps(result["scores"], indent=2))
