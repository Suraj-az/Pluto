"""Every pluto.ini key in the source is either exported (core/prefs.cpp Prefs) or left out with a reason.
python test_prefs.py"""
import re
from pathlib import Path

src = Path(__file__).resolve().parents[2]
text = (src/"core/prefs.cpp").read_text(encoding="utf-8")
prefs, rest = text.split("PrefsLeftOut()", 1)
listed = set(re.findall(r'\{L"([a-z_.0-9]+)", P::', prefs))
left = set(re.findall(r'\{L"([a-z_.0-9]+)", L"', rest.split("namespace {")[0]))
groups = set(re.findall(r'\{L"(thumbs_\w+)"', (src/"core/thumb_types.h").read_text(encoding="utf-8")))

used = {}
for f in [*src.rglob("*.cpp"), *src.rglob("*.h")]:
    if "tools" in f.parts or f.name == "prefs.cpp":
        continue
    for key in re.findall(r'\b(?:Cfg(?:Set|SetInt|Str|Int|Bool)|SetBool|Lower)\(\s*L"([a-z_.0-9]+)"', f.read_text(encoding="utf-8", errors="replace")):
        used.setdefault(key, f.relative_to(src))
used.pop("retry.test", None)
known = listed | left | groups
new = {k: str(v) for k, v in used.items() if k not in known and not k.startswith("key.")}
assert not listed & left, listed & left
assert not new, f"not in Prefs() or PrefsLeftOut(): {new}"
gone = (listed | left) - set(used)
print(f"PASS {len(used)} keys in the source: {len(listed)} exported, {len(left)} left out" + (f"; listed but not used: {sorted(gone)}" if gone else ""))
