"""Export a deterministic, profile-independent inventory from a full developer build."""
import argparse
import json
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ALIASES = "jpg jpeg jpe jfif|tif tiff|htm html|md markdown mdown mkd mkdn|vcf vcard|eps epsf epsi|yml yaml|aif aiff|mpeg mpg|mov qt|blend blend1 blend2"
CANONICAL = {e: group.split()[0] for group in ALIASES.split("|") for e in group.split()}


def office_extensions():
    registry = (ROOT / "src/core/registry.cpp").read_text("utf8")
    policy = registry.split("static bool OfficeFile(", 1)[1].split("\n}", 1)[0]
    return set(re.findall(r'L"(\w+)"', policy))


def compiled_routes(exe):
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / "routes.tsv"
        subprocess.run([exe, "--capabilities", "--out", out], timeout=30, check=True)
        lines = out.read_text("utf-8-sig").splitlines()
    return lines


def inventory(exe):
    rows = {}
    generic = []

    def entry(ext):
        return rows.setdefault(ext, dict(format=CANONICAL.get(ext, ext), preview=[], edit=[], thumbnail=None))

    lines = compiled_routes(exe)
    for line in lines:
        kind, name, category, *fields = line.split("\t")
        if kind == "thumb":
            for e in fields[0].split():
                entry(e)["thumbnail"] = dict(content=category, explorer_group=name or None)
            continue
        if kind == "editor":
            for e in fields[0].split():
                entry(e)["edit"].append(dict(editor=name, operations=fields[1]))
            continue
        priority, enabled, exts = fields
        if not exts.strip():
            generic.append(name)
        for e in exts.split():
            entry(e)["preview"].append(dict(provider=name, priority=int(priority), category=category,
                                             default=bool(int(enabled))))
    native = {e for e, r in rows.items() if any(p["provider"] in ("files.word", "files.sheet", "files.slides", "files.message") for p in r["preview"])}
    saved = {e for e, r in rows.items() if any(p["provider"].startswith("image.saved") for p in r["preview"])} - native
    office = office_extensions()
    if not native or not native <= office:
        raise ValueError("Review Office handler policy against the native formats")
    handlers = office - native - saved
    for e in handlers:
        entry(e)["requires_handler"] = True
    for e, row in rows.items():
        row["preview"].sort(key=lambda x: -x["priority"])
        row["conditions"] = []
        row["level"] = "interactive" if row["preview"] else "metadata or generic fallback"
        if e in handlers:
            row["conditions"].append("requires enabled installed handler")
        if e in native:
            row["level"] = "formatted text, tables, cells or slides"
        if e in saved:
            row["level"] = "picture saved in the file"
            row["conditions"].append("only when the program saved one")
        if e in ("eps", "epsf", "epsi"):
            row["level"] = "embedded artwork"
            row["conditions"].append("requires TIFF or EPSI preview")
        if e == "mef":
            row["level"] = "camera preview or installed RAW codec"
        if e == "img":
            row["level"] = "directory listing"
            row["conditions"].append("requires ISO 9660 volume")
        if e == "torrent":
            row["level"] = "offline file list"
        if e == "p7s":
            row["level"] = "signer metadata without verification"
        if e in ("hip", "hipnc", "hiplc", "uasset", "umap"):
            row["level"] = "saved preview or summary"
        if e in ("psd", "psb"):
            row["level"] = "composite and supported layers"
        if e in ("heic", "heif", "hif", "jxl", "avif"):
            row["conditions"].append("codec dependent")
        if e in ("ts", "mts", "tsv", "mod", "ai", "db"):
            row["conditions"].append("content dependent")
        if e in ("psd", "psb"):
            row["conditions"].append("composite and supported layers")
        if e in ("hip", "hipnc", "hiplc"):
            row["conditions"].append("saved preview or summary")
        if e in native:
            row["conditions"].append("extracted reading view")
        if row["thumbnail"] and "camera" in row["thumbnail"]["content"]:
            row["conditions"].append("embedded camera preview")
    declared = {e for e, r in rows.items() if r["preview"]} - {"gseq"}
    readme = (ROOT / "README.md").read_text("utf8").split("Every file extension", 1)[1].split("</details>", 1)[0]
    documented = set(e.lstrip(".") for e in re.findall(r"\x60([^\x60\n ]+)\x60", readme))
    guide = (ROOT / "src/tray/tray_guide.cpp").read_text("utf8").lower()
    # Match the format table. A later help sentence ("by ear") once hid a missing EAR entry.
    guide = guide.split("table() {", 1)[1].split("return t;", 1)[0]
    missing_guide = [e for e in sorted(declared | handlers)
                     if not re.search(r"(?<![\w+])" + re.escape(e) + r"(?![\w+])", guide)]
    summary = dict(missing_guide=missing_guide, declared=len(declared), documented=len(documented),
                   thumbnails=sum(bool(r["thumbnail"]) for r in rows.values()),
                   explorer_candidates=sum(bool((r["thumbnail"] or {}).get("explorer_group")) for r in rows.values()),
                   undocumented=sorted(declared - documented),
                   undocumented_handler=sorted(handlers - documented),
                   handler_only=sorted(documented & handlers),
                   unexplained=sorted(documented - declared - handlers))
    return dict(summary=summary, generic=generic, extensions=rows,
                scope="Compiled routes, not guaranteed render results. Conditional on enabled providers, file contents and codecs.",
                unknown="Check enabled generic providers, then metadata only.",
                marked="Restricted snapshot. External handlers, helper programs and adjacent assets may be unavailable. "
                       "Edit is a separate user action.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    result = inventory(args.exe.resolve())
    args.output.write_text(json.dumps(result, sort_keys=True, indent=2) + "\n", encoding="utf8")
    print(json.dumps(result["summary"], indent=2))
    if args.check:
        if result != inventory(args.exe.resolve()):
            raise SystemExit("Unstable registry output")
        for key in ("undocumented", "unexplained", "undocumented_handler", "missing_guide"):
            if result["summary"][key]:
                raise SystemExit("Reconcile README, Guide and registry: " + key)
        if not result["summary"]["thumbnails"] or not result["summary"]["explorer_candidates"]:
            raise SystemExit("Missing thumbnail routes")
