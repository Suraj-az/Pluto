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


def read_run(path, count, idle, prestart=False):
    samples, mem, load, startup = [], {}, {}, None
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        if line.startswith("paint "):
            row = dict(x.split("=", 1) for x in line.split()[1:])
            if not samples or row["request"] != samples[-1]["request"] or "paint" in samples[-1]:
                raise ValueError("unmatched paint sample")
            timing = {k: number(row, k) for k in ("show_at_ms", "show_ms", "title_setup_ms",
                      "canvas_setup_ms", "paint_at_ms", "end_draw_ms", "submitted_at_ms")}
            # The worker clock starts after IPC. Only compare worker times
            # with each other. Allow for rounding to microseconds.
            if timing["paint_at_ms"] + timing["end_draw_ms"] > timing["submitted_at_ms"] + .002:
                raise ValueError("invalid paint interval")
            samples[-1]["paint"] = timing
            continue
        if line.startswith("load "):
            fields = dict(x.split("=", 1) for x in line.split()[1:])
            rep = int(fields["rep"])
            if rep in load:
                raise ValueError("duplicate CPU load record")
            # A fast reopen may fit within one Windows accounting tick.
            # The counter was sampled, but no percentage is measurable.
            load[rep] = None if fields["busy_pct"] == "unavailable" else number(fields, "busy_pct")
            if load[rep] is not None and load[rep] > 100:
                raise ValueError("invalid CPU load")
            continue
        if line.startswith("startup "):
            if startup is not None or samples or not prestart:
                raise ValueError("unexpected startup record")
            startup = number(dict(x.split("=", 1) for x in line.split()[1:]), "worker_ms")
            continue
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
    if len({"paint" in r for r in samples}) != 1:
        raise ValueError("incomplete paint breakdown")
    if samples[0]["cold"] != ("0" if prestart else "1") or any(r["cold"] != "0" for r in samples[1:count * 2]):
        raise ValueError("unexpected worker lifetime")
    if prestart:
        if startup is None:
            raise ValueError("missing worker startup")
        samples[0]["startup_ms"] = startup
    families = [r["provider"] for r in samples[:count]]
    if any(r["provider"] != families[i] for r, (_, i) in zip(samples, order)):
        raise ValueError("viewer changed between passes")
    if load:
        if set(load) != ({0, 1, -2, -1} if idle >= 15000 else {0, 1}):
            raise ValueError("incomplete CPU load records")
        samples[0]["load"] = load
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
        if "startup_ms" in samples[0]:
            metrics["startup_ms"].append(samples[0]["startup_ms"])
            metrics["prestarted_first_ms"].append(float(samples[0]["first_canvas_ms"]))
        else:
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
    starts = {"startup_ms" in rows[0] for pair in [*calibration, *pairs] for rows, mem in pair}
    if len(providers) != 1 or len(starts) != 1:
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

    def load_info(blocks):
        rows = []
        for (left, _), (right, _) in blocks:
            x, y = (s[0].get("load", {}) for s in (left, right))
            if x.keys() != y.keys():
                raise ValueError("inconsistent load reporting")
            row = {}
            for i, name in ((0, "initial"), (1, "warm"), (-2, "idle"), (-1, "reopen")):
                if i in x:
                    gap = None if x[i] is None or y[i] is None else round(abs(y[i] - x[i]), 2)
                    row[name] = {"baseline": x[i], "candidate": y[i], "gap_pp": gap}
            rows.append(row)
        return rows

    observed = load_info(pairs)
    # A diagnostic flag, not an adjustment. Retain every measured pair.
    # The 15 percentage point threshold is a review prompt, not a speed target.
    mismatches = [{"pair": i, "phase": k} for i, row in enumerate(observed)
                  for k, v in row.items() if v["gap_pp"] is None or v["gap_pp"] > 15]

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
    # A faster first file can move device setup to the next one. Surface
    # regressions at each position, even if pooled warm times look good.
    readers = list(next(iter(providers)))
    changes = {k: {s: verdict(k, s) for s in ("median", "p95")} for k in a}
    review = []
    for i, reader in enumerate(readers):
        phases = [("initial", f"initial_{i}_ms"), ("warm", f"file_{i}_ms")]
        if i == 0 and "reopen_ms" in a:
            phases.append(("reopen", "reopen_ms"))
        for phase, key in phases:
            for stat, change in changes[key].items():
                if change == "regression":
                    review.append(dict(phase=phase, file_index=i, provider=reader, statistic=stat,
                                       baseline_ms=a[key][stat], candidate_ms=b[key][stat]))
    return dict(scope="resolved selection, canvas submissions only", pairs=len(pairs),
                providers=readers, controls=len(controls), scores=scores, baseline=a, candidate=b,
                review_latency=review, changes=changes,
                system_load=dict(pairs=observed, controls=load_info(calibration), review=mismatches,
                                 recorded=all(observed)),
                matched={k: {s: paired(k, s) for s in ("median", "p95")} for k in a})


def run_pair(out, name, index, launch, read):
    # Checkpoint only after both arms exit successfully and parse. A partial
    # pair stays in its own files. Never combine it with a later retry.
    marker = out / f"{name}.complete"
    if marker.exists():
        record = json.loads(marker.read_text(encoding="utf8"))
        attempt = int(record["attempt"])
        if attempt < 0:
            raise ValueError("invalid checkpoint attempt")
    elif launch is None:
        raise ValueError(f"{name} has no complete pair")
    else:
        record, attempt = None, 0
    while True:
        prefix = name if not attempt else f"{name}-retry{attempt}"
        paths = [out / f"{prefix}-{side}.txt" for side in "ab"]
        if record is not None or not any(path.exists() for path in paths):
            break
        attempt += 1
    if record is not None:
        if record["hashes"] != [digest(path) for path in paths]:
            raise ValueError(f"{name} changed since completion")
        return [read(path) for path in paths]
    pair = [None, None]
    for side in ((1, 0) if index % 2 else (0, 1)):
        launch(side, paths[side])
        pair[side] = read(paths[side])
    staging = out / f"{prefix}.pending"
    with staging.open("x", encoding="utf8") as dest:
        json.dump(dict(attempt=attempt, hashes=[digest(path) for path in paths]), dest)
    staging.rename(marker)
    return pair


def inspect_run(folder):
    """Verify completed traces offline. Never run a binary from a recorded profile."""
    info = json.loads((folder / "profile.json").read_text(encoding="utf8"))
    saved = json.loads((folder / "comparison.json").read_text(encoding="utf8"))
    count, idle = len(info["fixtures"]), info["idle_ms"]
    if not count or not 0 <= idle <= 600000 or min(info["pairs"], info["controls"]) < 1:
        raise ValueError("invalid run profile")
    if info["baseline"]["dependencies"] != info["candidate"]["dependencies"]:
        raise ValueError("unmatched dependencies")

    def read(path):
        return read_run(path, count, idle, info.get("prestart", False))

    def blocks(label, n):
        return [run_pair(folder, f"{label}-{i}", i, None, read) for i in range(n)]

    controls = blocks("aa", info["controls"])
    pairs = blocks("ab", info["pairs"])
    checked = compare(pairs, count, idle, controls)
    for key in ("scope", "controls", "pairs", "providers", "baseline", "candidate", "scores", "changes", "matched"):
        if saved.get(key) != checked[key]:
            raise ValueError(f"saved {key} does not match the traces")
    for key in ("review_latency", "system_load"):
        if key in saved and saved[key] != checked[key]:
            raise ValueError(f"saved {key} does not match the traces")

    def snapshot(side, tick):
        rows = [pair[side][1][tick] for pair in pairs]
        return {key: median(number(r, key) for r in rows) for key in (
            "private_mb", "worker_mb", "working_mb", "peak_mb", "handles", "active",
            "processes", "cpu_ms", "read_bytes", "write_bytes")}

    # Memory and handle counts are live snapshots. CPU and I/O include exited
    # children. Never sum the worker column with the process-tree total.
    stages = [{"idle_ms": tick, "baseline": snapshot(0, tick), "candidate": snapshot(1, tick)}
              for tick in sorted(pairs[0][0][1])]
    # Older traces have no per-draw diagnostics. Report the first file
    # separately to expose a cold-start stall hidden by pooled warm data.
    first = {}
    for side, label in enumerate(("baseline", "candidate")):
        rows = [pair[side][0][0].get("paint") for pair in pairs]
        if all(rows):
            first[label] = {k: median(r[k] for r in rows) for k in rows[0]}
        elif any(rows):
            raise ValueError("inconsistent paint diagnostics")
    return dict(scope=checked["scope"], controls=len(controls), pairs=len(pairs), files=count,
                first_worker_paint_medians=first,
                prestarted=info.get("prestart", False), resource_medians=stages,
                scores=checked["scores"], review_latency=checked["review_latency"],
                system_load=checked["system_load"])


def main(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("candidate", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("files", type=Path, nargs="+")
    p.add_argument("--trial", choices=("trim", "light", "warm", "standby", "staged"),
                   help="broker experiment for candidate only")
    p.add_argument("--prestart", action="store_true", help="launch the worker before the first selection, like the resident")
    p.add_argument("--resume", action="store_true", help="reuse verified complete pairs from an interrupted run")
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
                    condition=args.condition, idle_ms=args.idle_ms, trial=args.trial, prestart=args.prestart,
                    controls=args.controls, pairs=args.pairs, baseline=profile(a), candidate=profile(b),
                    fixtures=[dict(bytes=x.stat().st_size, sha256=digest(x)) for x in paths])

    info = fingerprint()
    if info["baseline"]["dependencies"] != info["candidate"]["dependencies"]:
        p.error("use matching dependencies and settings")
    out = args.out.resolve()
    if args.resume:
        if (out/"comparison.json").exists():
            p.error("comparison already finished")
        if json.loads((out/"profile.json").read_text(encoding="utf8")) != info:
            p.error("cannot resume with changed settings, builds, conditions or fixtures")
    else:
        out.mkdir(parents=True, exist_ok=False)
        (out/"profile.json").write_text(json.dumps(info, indent=2), encoding="utf8")

    def trials(label, n, second):
        def launch(side, path):
            env = os.environ.copy()
            env.pop("PLUTO_TEST_GRAPHICS", None)
            if label == "ab" and side and args.trial:
                env["PLUTO_TEST_GRAPHICS"] = args.trial
            prep = ["--prestart"] if args.prestart else []
            subprocess.run([second if side else a, "--broker-bench", *prep, *paths, "--repeat", "2",
                            "--timeout", "6000", "--wait", str(args.idle_ms), "--out", path],
                           check=True, env=env, timeout=40 + len(paths) * 20 + args.idle_ms / 1000)

        def read(path):
            return read_run(path, len(paths), args.idle_ms, args.prestart)

        return [run_pair(out, f"{label}-{i}", i, launch, read) for i in range(n)]

    controls = trials("aa", args.controls, a)
    runs = trials("ab", args.pairs, b)
    if info != fingerprint():
        raise SystemExit("Build, settings or inputs changed")
    result = compare(runs, len(paths), args.idle_ms, controls)
    (out/"comparison.json").write_text(json.dumps(result, indent=2), encoding="utf8")
    print(json.dumps(result["scores"], indent=2))
    if result["review_latency"]:
        print("Slower previews outside the control range (zero-based file index, ms)")
        for x in result["review_latency"]:
            print(f"  {x['phase']} [{x['file_index']}] {x['provider']} {x['statistic']} "
                  f"{x['baseline_ms']:.2f} -> {x['candidate_ms']:.2f}")
    load = result["system_load"]
    if not load["recorded"]:
        print("System load unavailable. Review the conditions before interpreting timing.")
    elif load["review"]:
        print("System load was unavailable or differed by over 15 percentage points. Review system_load in comparison.json.")
