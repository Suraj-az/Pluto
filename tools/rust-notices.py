#!/usr/bin/env python3
"""Write the licence notices of every Rust package inside Pluto.exe: rust/pluto_formats/NOTICES.txt.

usage: rust-notices.py [--check]     --check: only compare, exit 1 when the file is out of date
Uses cargo from the PATH, or from the folder PLUTO_RUST names. Run it after every change of Cargo.lock.
"""
import json, os, pathlib, re, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
CRATE = ROOT / "rust/pluto_formats"
OUT = CRATE / "NOTICES.txt"
OK = {"MIT", "Apache-2.0", "BSD-2-Clause", "BSD-3-Clause", "Zlib", "0BSD", "Unlicense", "Unicode-3.0"}
MIT = """Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation
files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify,
merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished
to do so, subject to the following conditions: The above copyright notice and this permission notice shall be included in all copies
or substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE."""

env = dict(os.environ)
cargo = "cargo"
if env.get("PLUTO_RUST"):
    home = pathlib.Path(env["PLUTO_RUST"])
    env.update(RUSTUP_HOME=str(home / "rustup"), CARGO_HOME=str(home / "cargo"))
    cargo = str(home / "cargo/bin/cargo.exe")
meta = json.loads(subprocess.run([cargo, "metadata", "--format-version", "1", "--locked", "--filter-platform", "x86_64-pc-windows-msvc"],
                                 cwd=CRATE, env=env, check=True, stdout=subprocess.PIPE).stdout)
packages = {p["id"]: p for p in meta["packages"]}
nodes = {n["id"]: n for n in meta["resolve"]["nodes"]}
macro = lambda i: any("proc-macro" in t["kind"] for t in packages[i]["targets"])
used, todo = set(), [meta["resolve"]["root"]]
while todo:     # what is linked in, not what only runs while building
    i = todo.pop()
    if i in used or macro(i): continue
    used.add(i)
    todo += [d["pkg"] for d in nodes[i]["deps"] if any(k["kind"] is None for k in d["dep_kinds"])]
used.discard(meta["resolve"]["root"])

lines = ["Rust packages compiled into Pluto.exe", "=====================================", "",
         "They draw SVG files that Windows' own renderer leaves incomplete. The exact versions and checksums are in",
         "rust/pluto_formats/Cargo.lock of Pluto's source. The source of each package is at",
         "https://crates.io/api/v1/crates/<name>/<version>/download", "",
         "The Rust standard library is Copyright (c) The Rust Project Contributors, MIT or Apache-2.0, https://github.com/rust-lang/rust", ""]
texts = {}
for p in sorted((packages[i] for i in used), key=lambda p: (p["name"], p["version"])):
    wanted = p["license"] or ""
    names = {n for n in re.split(r"[ ()/]+", wanted) if n and n not in ("OR", "AND")}
    if not names or not names <= OK: sys.exit(f"{p['name']}: look at its licence first: {wanted}")
    folder = pathlib.Path(p["manifest_path"]).parent
    files = sorted(f for f in folder.iterdir() if f.is_file() and re.match(r"(licen[cs]e|copying|copyright|notice|unlicense)", f.name, re.I))
    if "OR" in wanted or "/" in wanted:      # Pluto uses the MIT licence where there is a choice
        files = [f for f in files if "apache" not in f.name.lower() and "zlib" not in f.name.lower()] or files
    lines.append(f"{p['name']} {p['version']}  -  {wanted}  -  {p['repository'] or ''}")
    if files: found = "\n\n".join(f.read_text("utf-8", "replace").strip() for f in files)
    else:
        if "MIT" not in names: sys.exit(f"{p['name']} has no licence text")
        found = f"Copyright (c) {', '.join(re.sub(r' *<[^>]*>', '', a) for a in p['authors']) or 'the ' + p['name'] + ' authors'}\n\n{MIT}"
    texts.setdefault("\n".join(l.rstrip() for l in found.splitlines()), []).append(f"{p['name']} {p['version']}")
for text, who in texts.items():
    lines += ["", "=" * 72, ", ".join(who), "=" * 72, "", text]
text = "\n".join(lines) + "\n"
if "--check" in sys.argv:
    same = OUT.exists() and OUT.read_text("utf-8").replace("\r\n", "\n") == text
    print("Rust notices match" if same else "NOTICES.txt is out of date: run tools/rust-notices.py")
    sys.exit(0 if same else 1)
OUT.write_text(text, "utf-8", newline="\n")
print(f"{len(used)} packages, {len(texts)} licence texts")
