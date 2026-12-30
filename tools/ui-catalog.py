"""Check, export and compile reviewed UI strings. Runs offline with the Python standard library."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src/ui/strings.def"


def english():
    out = {}
    for number, line in enumerate(SOURCE.read_text(encoding="utf-8").splitlines(), 1):
        if not line or line.startswith("//"):
            continue
        match = re.fullmatch(r'PLUTO_MESSAGE\(([A-Z][a-zA-Z0-9]+), L(".*")\)', line)
        if not match or match[1] in out:
            raise ValueError(f"Malformed or duplicate entry at line {number}")
        out[match[1]] = json.loads(match[2])
    return out


def unique(pairs):
    data = dict(pairs)
    if len(data) != len(pairs):
        raise ValueError("Duplicate string ID")
    return data


def check(source, strings, strict=False):
    if not isinstance(strings, dict) or set(strings) - set(source):
        raise ValueError("Unexpected string ID or file structure")
    missing = sorted(set(source) - set(strings))
    if strict and missing:
        raise ValueError(f"Missing strings {missing}")
    hotkeys = set()
    for key, original in source.items():
        value = strings.get(key, original)
        if not isinstance(value, str) or not value.strip() or len(value) > 2048:
            raise ValueError(f"{key} must be non-empty text of at most 2048 characters")
        value.encode("utf-8", errors="strict")
        if any(ord(c) < 32 and c != "\n" for c in value) or value.count("\n") != original.count("\n"):
            raise ValueError(f"Changed control characters in {key}")
        if ("{" in value.replace("{count}", "") or "}" in value.replace("{count}", "") or
                value.count("{count}") != original.count("{count}")):
            raise ValueError(f"Changed count field in {key}")
        if key.startswith("Tray"):
            keys = re.findall(r"&([^\s&])", value.replace("&&", ""))
            if len(keys) != 1 or value.replace("&&", "").count("&") != 1 or keys[0].casefold() in hotkeys:
                raise ValueError(f"Invalid or duplicate tray accelerator in {key}")
            hotkeys.add(keys[0].casefold())
        if key.startswith("Menu") and "&" in value.replace("&&", ""):
            raise ValueError(f"Escape literal menu ampersands in {key}")
        if key.endswith("One"):
            other = key[:-3] + "Other"
            if other not in source or (key in strings) != (other in strings):
                raise ValueError(f"Incomplete plural pair for {key}")
    return missing


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--export", type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--input", type=Path)
    group.add_argument("--pseudo", action="store_true")
    parser.add_argument("--emit", type=Path)
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args()
    source = english()
    check(source, source, True)
    paths = [path.resolve() for path in (args.input, args.export, args.emit) if path]
    if SOURCE.resolve() in paths or len(set(paths)) != len(paths):
        raise ValueError("Choose separate files for input, export and generated output")
    if args.export:
        args.export.write_text(json.dumps(source, ensure_ascii=False, indent=2)+"\n", encoding="utf8")
    data = source
    if args.input:
        data = json.loads(args.input.read_text(encoding="utf-8-sig"), object_pairs_hook=unique)
    if args.pseudo:
        data = {k: "⟦" + v + " " + "ø" * max(1,len(v)//3) + "⟧" for k,v in source.items()}
    missing = check(source, data, args.strict)
    if args.emit:
        args.emit.write_text("".join(f"PLUTO_MESSAGE({k}, L{json.dumps(data[k],ensure_ascii=False)})\n"
                                     for k in source if k in data),encoding="utf-8")
    print("English entries", len(source), "overrides",len(data),"English fallbacks",len(missing))
    print("By surface",dict(Counter(re.match("[A-Z][a-z]+",key)[0] for key in source)))


if __name__ == "__main__":
    main()
