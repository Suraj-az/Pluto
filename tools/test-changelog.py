"""The version history (src/core/changelog.h): released entries keep their order, dates and every bullet, word for word.

    python tools/test-changelog.py

Only the order of the bullets inside a version may change. Each row below is (version, date, bullets, the first 16
digits of the SHA-256 of the sorted source strings). After a release, add its row: the failure message prints it.
"""
import hashlib
import pathlib
import re
import sys

RELEASED = [
    ('2.1.0', '2 January 2027', 15, '900267e3174cf8f6'),
    ('2.0.0', '31 December 2026', 14, 'e9c6bce9df640207'),
    ('1.9.0', '31 December 2026', 14, 'd947ecda27d565b9'),
    ('1.8.0', '29 December 2026', 21, '644f8de4b8c91b6e'),
    ('1.7.0', '25 December 2026', 20, 'e4baa3776ba780f1'),
    ('1.6.0', '24 December 2026', 13, '7f71427dede8fe37'),
    ('1.5.0', '24 December 2026', 10, '6dd4e7dae8ebd4fe'),
    ('1.4.0', '23 December 2026', 11, 'b3bc50fe282cf59e'),
    ('1.3.0', '23 December 2026', 14, '4510f22bed670348'),
    ('1.2.0', '23 December 2026', 13, 'e774236383818483'),
    ('1.1.0', '22 December 2026', 9, '297c29fa0d209184'),
    ('1.0.2', '20 December 2026', 6, '2bc259cd61974d5e'),
    ('1.0.1', '20 December 2026', 3, 'e749602d90ce6756'),
    ('1.0.0', '20 December 2026', 7, 'f3bd1b6700503b8c'),
]

STRING = r'L"(?:[^"\\]|\\.)*"'
ENTRY = re.compile(r'\{L"([^"]+)", L"([^"]+)", \{\r?\n(.*?),?\s*\}\},?(?=\r?\n)', re.S)


def row(entry):
    items = re.findall(STRING, entry[3])
    digest = hashlib.sha256("\n".join(sorted(items)).encode("utf-8")).hexdigest()[:16]
    return entry[1], entry[2], len(items), digest


def number(version):
    return [int(x) for x in version.split(".")]


def main():
    path = pathlib.Path(__file__).resolve().parent.parent / "src/core/changelog.h"
    text = path.read_text(encoding="utf-8")
    rows = [row(m) for m in ENTRY.finditer(text)]
    failed = 0

    def check(ok, what):
        nonlocal failed
        print(("PASS  " if ok else "FAIL  ") + what)
        failed += not ok

    versions = [r[0] for r in rows]
    listed = len(re.findall(r'^\s+\{L"[\d.]+", L"', text, re.M))
    check(len(rows) == listed and listed >= len(RELEASED), f"every entry is read ({len(rows)} versions, {sum(r[2] for r in rows)} bullets)")
    check(versions == sorted(versions, key=number, reverse=True) and len(set(versions)) == len(versions), "newest first, no version twice")
    known = {r[0] for r in RELEASED}
    check([r for r in rows if r[0] in known] == RELEASED, "released versions: same order, dates and bullets")
    for want in RELEASED:
        have = next((r for r in rows if r[0] == want[0]), None)
        if have != want:
            print(f"      {want[0]}: expected {want}\n             found {have}")
    for new in (r for r in rows if r[0] not in known):
        print(f"info  not released yet, or missing from RELEASED: {new}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
