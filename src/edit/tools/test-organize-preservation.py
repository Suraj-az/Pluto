"""Run with a freshly built Pluto.exe and a new evidence directory."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zipfile


def run(exe, root, source, steps):
    evidence = root / (source.suffix[1:] + "-session")
    evidence.mkdir()
    script = evidence / "steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    source_bytes = source.read_bytes()
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{evidence}")
    subprocess.run([str(exe), "--snap", str(source), str(evidence / "host.png"),
                    "--wait", "60000", "--timeout", "60000"], env=env, timeout=75, check=True)
    log = (evidence / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert "FAIL" not in log and "unknown command" not in log and "TIMEOUT" not in log, log
    assert source.read_bytes() == source_bytes, source


def compressed_member(path, name):
    with zipfile.ZipFile(path) as archive:
        info = archive.getinfo(name)
        data = archive.read(name)
    with path.open("rb") as handle:
        handle.seek(info.header_offset + 26)
        filename, extra = struct.unpack("<HH", handle.read(4))
        handle.seek(filename + extra, 1)
        return data, info.compress_type, handle.read(info.compress_size)


def tables(path):
    data = path.read_bytes()
    result = {}
    for i in range(struct.unpack_from(">H", data, 4)[0]):
        tag, _, offset, length = struct.unpack_from(">4sIII", data, 12 + 16 * i)
        assert offset + length <= len(data)
        result[tag] = data[offset:offset + length]
    return result


def names(table):
    _, count, storage = struct.unpack_from(">HHH", table)
    result = {}
    for i in range(count):
        *key, length, offset = struct.unpack_from(">6H", table, 6 + 12 * i)
        assert storage + offset + length <= len(table)
        result[tuple(key)] = table[storage + offset:storage + offset + length]
    return result


def main():
    exe, root = (Path(arg).resolve() for arg in sys.argv[1:])
    root.mkdir(parents=True, exist_ok=False)
    source, edited = root / "original.zip", root / "edited.zip"
    with zipfile.ZipFile(source, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        archive.writestr("keep.txt", "unchanged line\\n" * 1000)
        archive.writestr("old.txt", "rename me")
    run(exe, root, source, ["x:select old.txt", "x:rename new.txt", "waitjob", f"saveas:{edited}", "waitjob"])
    assert compressed_member(source, "keep.txt") == compressed_member(edited, "keep.txt")
    with zipfile.ZipFile(edited) as archive:
        assert set(archive.namelist()) == {"keep.txt", "new.txt"}
        assert archive.read("new.txt") == b"rename me"
    # one small selection must not extract the unrelated large member.
    indexed = root / "indexed"
    indexed.mkdir()
    source, edited = indexed / "large.zip", indexed / "changed.zip"
    destination = indexed / "selected"
    with zipfile.ZipFile(source, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("bulk.dat", b"0123456789" * 1000000)
        archive.writestr("folder/note.txt", "wanted")
        archive.writestr("folder/extra.txt", "sibling")
        archive.writestr("folder2/other.txt", "different folder")
    run(exe, indexed, source, ["expect:files 4", "expect:staged 0", r"x:select folder\note.txt",
        f"x:extract_selected {destination}", "waitjob", "press:Extract now", "waitjob", "expect:staged 0",
        "x:select folder", f"x:extract_selected {destination}", "waitjob", "press:Extract now", "waitjob", "expect:staged 0",
        r"x:select folder\note.txt", "x:delete", "waitjob", "expect:files 3", "undo", "waitjob",
        "expect:files 4", "redo", "waitjob", "expect:files 3", f"saveas:{edited}", "waitjob"])
    assert (destination / "note.txt").read_bytes() == b"wanted"
    assert (destination / "folder" / "extra.txt").read_bytes() == b"sibling"
    assert not (destination / "bulk.dat").exists() and not (destination / "folder2").exists()
    assert compressed_member(source, "bulk.dat") == compressed_member(edited, "bulk.dat")
    with zipfile.ZipFile(edited) as archive:
        assert archive.testzip() is None
        assert "folder/note.txt" not in archive.namelist()
        assert archive.read("folder2/other.txt") == b"different folder"
    # Saving directly from a partly prepared index must include even unopened
    # entries. Hit the entry-count threshold with a small, stored ZIP.
    partial = root / "partial"
    partial.mkdir()
    source, copied = partial / "many.zip", partial / "copy.zip"
    with zipfile.ZipFile(source, "w", zipfile.ZIP_STORED) as archive:
        archive.writestr("empty/", b"")
        for i in range(255):
            archive.writestr(f"row{i:03d}.txt", f"entry {i}")
    run(exe, partial, source, ["expect:files 255", "expect:staged 0", "x:select row001.txt",
        f"x:extract_selected {partial / 'selected'}", "waitjob", "press:Extract now", "waitjob", "expect:staged 0",
        f"saveas:{copied}", "waitjob"])
    assert (partial / "selected" / "row001.txt").read_bytes() == b"entry 1"
    with zipfile.ZipFile(source) as original, zipfile.ZipFile(copied) as copy:
        assert copy.testzip() is None and copy.namelist() == original.namelist()
        for name in original.namelist():
            assert compressed_member(source, name) == compressed_member(copied, name), name
    source, edited = root / "original.url", root / "edited.url"
    source.write_bytes(b"[InternetShortcut]\r\nURL=https://old.invalid/\r\nIconIndex=7\r\n"
                       b"Vendor=value\r\n[Extra]\r\nKeep=yes\r\n")
    run(exe, root, source, ["x:Web address=https://new.invalid/", f"saveas:{edited}", "waitjob"])
    result = edited.read_bytes().decode("ascii").splitlines()
    for line in ("URL=https://new.invalid/", "IconIndex=7", "Vendor=value", "[Extra]", "Keep=yes"):
        assert line in result, result
    assert all(not line.startswith("IconFile=") for line in result)
    source, edited = root / "original.ttf", root / "edited.ttf"
    shutil.copyfile(Path(os.environ["WINDIR"]) / "Fonts" / "arial.ttf", source)
    run(exe, root, source, ["x:Family=Pluto Preview Test", f"saveas:{edited}", "waitjob"])
    before, after = tables(source), tables(edited)
    assert before.keys() == after.keys()
    for tag in before:
        if tag == b"name":
            continue
        if tag == b"head":
            assert before[tag][:8] + before[tag][12:] == after[tag][:8] + after[tag][12:]
        else:
            assert before[tag] == after[tag], tag
    old_names, new_names = names(before[b"name"]), names(after[b"name"])
    for key, value in old_names.items():
        platform, encoding, language, field = key
        if not (platform == 3 and encoding in (1, 10) and language == 0x409 and field == 1):
            assert new_names[key] == value, key
    assert "Pluto Preview Test".encode("utf-16-be") in [
        value for (platform, encoding, language, field), value in new_names.items()
        if platform == 3 and language == 0x409 and field == 1]
    print("Passed ZIP, URL and TrueType preservation checks.")


if __name__ == "__main__":
    main()
