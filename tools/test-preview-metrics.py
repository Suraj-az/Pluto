"""Offline benchmark contract tests. No Explorer, running Pluto or machine-speed assumptions."""
from pathlib import Path
import runpy
import tempfile
import unittest

from preview_pairs import compare, read_run, run_pair

correlate = runpy.run_path(str(Path(__file__).with_name("measure-space.py")))["correlate"]


def trial(value):
    def resources(t):
        return (f"resources idle_ms={t} elapsed_ms={max(0,t)} cpu_ms={50+t/10000} private_mb=100 worker_mb=90 "
                "working_mb=70 handles=1 active=2 processes=2 peak_mb=133 read_bytes=100 write_bytes=0\n")

    def sample(i, rep):
        return (f"sample request={i} rep={rep} file_index=0 cold={int(rep == 0)} provider=docs.text "
                f"outcome=canvas handoff_ms=0 provider_ms=2 observed_ready_ms=3 first_canvas_ms={value} hide_ms=1\n")
    return resources(-1) + sample(1, 0) + sample(3, 1) + "".join(
        resources(t) for t in (0, 15000, 17000, 60000)) + sample(5, -1)


class Metrics(unittest.TestCase):
    def read(self, text, prestart=False):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)/"input"
            path.write_text(text, encoding="utf8")
            return read_run(path, 1, 60000, prestart)

    def test_restart_only_complete_pairs(self):
        with tempfile.TemporaryDirectory() as d:
            folder, order = Path(d), []

            def launch(side, path):
                order.append(side)
                path.write_text(trial(5 + side), encoding="utf8")
                if len(order) == 2:
                    raise RuntimeError("interrupted after writing the second trace")

            def read(path):
                return read_run(path, 1, 60000)

            with self.assertRaises(RuntimeError):
                run_pair(folder, "ab-1", 1, launch, read)
            self.assertFalse((folder/"ab-1.complete").exists())
            expected = run_pair(folder, "ab-1", 1, launch, read)
            self.assertEqual(run_pair(folder, "ab-1", 1, launch, read), expected)
            self.assertEqual(order, [1, 0, 1, 0])
            self.assertTrue((folder/"ab-1-b.txt").exists())
            (folder/"ab-1-retry1-a.txt").write_text(trial(7), encoding="utf8")
            with self.assertRaises(ValueError):
                run_pair(folder, "ab-1", 1, launch, read)

    def test_machine_load(self):
        def measured(percent):
            return trial(5) + "".join(f"load rep={i} busy_pct={percent}\n" for i in (0, 1, -2, -1))

        quiet = self.read(measured(5))
        busy = self.read(measured(95))
        result = compare([(quiet, busy)], 1, 60000)
        self.assertTrue(result["system_load"]["recorded"])
        self.assertIn({"pair": 0, "phase": "warm"}, result["system_load"]["review"])
        self.assertEqual(result["system_load"]["pairs"][0]["warm"]["gap_pp"], 90)
        self.assertEqual(result["candidate"]["warm_ms"]["n"], 1)
        with self.assertRaises(ValueError):
            self.read(measured(101))
        with self.assertRaises(ValueError):
            self.read(measured(5).replace("load rep=-1 busy_pct=5\n", ""))
        with self.assertRaises(ValueError):
            compare([(quiet, self.read(trial(5)))], 1, 60000)

    def test_prestarted(self):
        hot = trial(6).replace("cold=1", "cold=0")
        header = "startup worker_ms=220.5\n"
        warm = self.read(header + hot, True)
        with self.assertRaises(ValueError):
            self.read(hot, True)
        with self.assertRaises(ValueError):
            self.read(header + hot)
        with self.assertRaises(ValueError):
            compare([(warm, self.read(trial(6)))], 1, 60000)
        result = compare([(warm, warm)], 1, 60000)["baseline"]
        self.assertNotIn("cold_ms", result)
        self.assertEqual((result["startup_ms"]["median"], result["prestarted_first_ms"]["median"]), (220.5, 6))

    def test_regression(self):
        a, b = self.read(trial(5)), self.read(trial(8))
        controls = [(a, a)] * 3
        result = compare([(a, b)] * 7, 1, 60000, controls)
        self.assertEqual(result["scores"]["M4"], dict(median="regression", p95="regression"))
        self.assertEqual(result["scores"]["M3"], "miss")
        result = compare([(a, a)] * 7, 1, 60000, controls)
        self.assertEqual(result["scores"]["M4"]["median"], "inconclusive")
        self.assertEqual(compare([(b, a)], 1, 60000, controls)["scores"]["M4"]["p95"], "inconclusive")

    def test_cost_shift_to_next_file(self):
        def two(first, second, warm):
            # Keep the reopened file stable while the initial sequence changes.
            s, mem = self.read(trial(10))
            rows = [dict(s[0], first_canvas_ms=first),
                    dict(s[0], request="2", file_index="1", provider="files.sheet", cold="0", first_canvas_ms=second),
                    dict(s[1], first_canvas_ms=warm),
                    dict(s[1], request="4", file_index="1", provider="files.sheet", first_canvas_ms=warm),
                    s[2]]
            return rows, mem

        a, b = two(200, 12, 12), two(65, 80, 10)
        result = compare([(a, b)] * 7, 2, 60000, [(a, a)] * 3)
        self.assertEqual(result["scores"]["M4"]["p95"], "improved")
        self.assertEqual(result["review_latency"], [
            dict(phase="initial", file_index=1, provider="files.sheet", statistic=stat,
                 baseline_ms=12, candidate_ms=80) for stat in ("median", "p95")])

    def test_matched_order_and_cleanup(self):
        a, b = self.read(trial(5)), self.read(trial(8))
        report = compare([(a, b), (b, a), (a, b)], 1, 60000, [(a, a)])
        matched = report["matched"]["warm_ms"]["median"]
        self.assertEqual(matched["deltas"], [3, -3, 3])
        self.assertEqual((matched["slower"], matched["faster"]), (2, 1))
        self.assertEqual(matched["controls"], [0])
        self.assertAlmostEqual(report["baseline"]["idle_tail_cpu_ms"]["median"], 4.3)
        self.assertEqual(report["baseline"]["total_cpu_ms"]["median"], 56)

    def test_idle_integrity(self):
        raw = trial(5)
        for original, replacement in (
            ("elapsed_ms=60000", "elapsed_ms=62001"),
            ("worker_mb=90", "worker_mb=0"),
            ("worker_mb=90", "worker_mb=120"),
            ("active=2", "active=1"),
            ("cold=1", "cold=0"),
            ("rep=-1 file_index=0 cold=0", "rep=-1 file_index=0 cold=1"),
        ):
            self.assertIn(original, raw)
            with self.subTest(replacement=replacement), self.assertRaises(ValueError):
                self.read(raw.replace(original, replacement))

    def test_missing(self):
        raw = trial(5)
        for line in raw.splitlines(True):
            with self.assertRaises(ValueError):
                self.read(raw.replace(line, ""))
        for bad in ("fallback", "provider_only", "timeout", "wrong_file", "protected_shown"):
            with self.assertRaises(ValueError):
                self.read(raw.replace("outcome=canvas", "outcome=" + bad))
        with self.assertRaises(ValueError):
            compare([(self.read(raw),)], 1, 60000)
        with self.assertRaises(ValueError):
            self.read(raw.replace("private_mb=100", "private_mb=0"))
        with self.assertRaises(ValueError):
            self.read(trial("nan"))
        with self.assertRaises(ValueError):
            compare([(self.read(raw), self.read(raw.replace("docs.text", "docs.csv")))], 1, 60000)

    def test_wraparound_and_evidence(self):
        events = ["selection=12 stage=trigger tick=4294967292 key_ms=0",
                  "request=1 stage=selection key_ms=3", "request=1 stage=handoff key_ms=4",
                  "selection=12 stage=opened request=1", "request=1 stage=provider_ready key_ms=5",
                  "request=1 stage=hidden key_ms=75", "selection=13 stage=trigger tick=90 key_ms=0",
                  "selection=13 stage=failed key_ms=300"]
        frame = dict(selection="12", first_tick=8, settled_tick=14, result="match")
        self.assertEqual(correlate(events)[0]["result"], "unverified")
        good, bad = correlate(events, [frame])
        self.assertEqual((good["first_useful_ms"], good["settled_ms"], bad["result"]), (12, 18, "failed"))
        self.assertEqual(correlate(events[:5], [frame])[0]["result"], "incomplete")
        frame["result"] = "wrong_file"
        self.assertNotIn("first_useful_ms", correlate(events, [frame])[0])


if __name__ == "__main__":
    unittest.main()
