"""Join one broker debug session to independent frame observations. Never captures the desktop.

On an isolated Explorer test session use known fixtures, debug logging and a frame observer
using the same Windows 32-bit GetTickCount clock. Review the expected content and record
selection,first_tick,settled_tick,result in a CSV. Result is match, wrong_file, fallback,
partial or timeout. For video use the first decoded frame and confirmed motion. Run
python tools/measure-space.py broker.log --frames observations.csv > timing.json
Exclude the user's files and other sessions. Output contains no log messages or paths.
Provider readiness and D2D submission alone do not prove that the expected pixels appeared.
"""
import argparse
import csv
import json
import re
from pathlib import Path

EVENT = re.compile(r"\b(selection|request)=(\d+) stage=(\w+)((?: \w+=[0-9.]+)*)")
STAGES = ("selection", "handoff", "visible", "provider_ready", "canvas_draw", "close_requested", "hidden")


def correlate(lines, frames=()):
    selects, requests = {}, {}
    for line in lines:
        m = EVENT.search(line)
        if not m:
            continue
        kind, idx, stage, fields = m.groups()
        idx = int(idx)
        data = dict(pair.split("=") for pair in fields.split())
        if kind == "request":
            if stage in STAGES:
                req = requests.setdefault(idx, {})
                if stage == "handoff" and stage in req:
                    req["restarted"] = True
                req.setdefault(stage, int(data["key_ms"]))
        elif stage == "trigger":
            if idx in selects:
                raise ValueError("Use one broker session per trace")
            selects[idx] = dict(selection_id=idx, tick=int(data["tick"]), result="unresolved")
        elif idx in selects:
            row = selects[idx]
            if stage == "opened":
                row.update(request_id=int(data["request"]), result="unverified")
            elif stage in ("failed", "toggle"):
                row.update(result=stage)
    evidence = {}
    for frame in frames:
        idx = int(frame["selection"])
        if idx in evidence or idx not in selects or "request_id" not in selects[idx]:
            raise ValueError("Unexpected or duplicate frame observation")
        evidence[idx] = frame
    for idx, row in selects.items():
        if "request_id" not in row:
            continue
        trace = requests.get(row["request_id"], {})
        row["stage_ms"] = {k: trace[k] for k in STAGES if k in trace}
        if trace.get("restarted"):
            row["result"] = "restarted"
        elif idx in evidence:
            frame = evidence[idx]
            result = frame["result"]
            if result in ("wrong_file", "timeout", "partial", "fallback"):
                row["result"] = result
            elif result == "match":
                first, settled = ((int(frame[k]) - row["tick"]) % (1 << 32)
                                  for k in ("first_tick", "settled_tick"))
                if (0 <= trace.get("selection", -1) <= trace.get("handoff", -1) <= first <= settled
                        <= trace.get("hidden", -1) <= 600000 and "provider_ready" in trace):
                    row.update(result="match", first_useful_ms=first, settled_ms=settled)
                else:
                    row["result"] = "incomplete"
            else:
                raise ValueError("Unknown observation result")
    return list(selects.values())


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("log", type=Path)
    p.add_argument("--frames", type=Path)
    args = p.parse_args()
    with args.log.open(encoding="utf-8-sig") as src:
        if args.frames:
            with args.frames.open(encoding="utf-8-sig", newline="") as f:
                rows = correlate(src, csv.DictReader(f))
        else:
            rows = correlate(src)
    print(json.dumps(rows, indent=2))
    if not any(r["result"] == "match" for r in rows) or any(r["result"] not in ("match", "toggle") for r in rows):
        raise SystemExit(1)
