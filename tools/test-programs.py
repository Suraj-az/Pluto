"""App packages, programs, installers and certificates: what they say about themselves, compared with files made here and with Windows' own answer.
Nothing is run or installed; private keys never appear. usage: test-programs.py <Pluto.exe> <new work folder>"""
import argparse, base64, concurrent.futures, datetime as dt, gzip, hashlib, io, json, lzma, os, random, re, struct, subprocess, sys, tarfile, threading, zipfile
from pathlib import Path

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []

def show(path, script="wait:150"):
    p = Path(path); before = (p.stat().st_mtime_ns, p.stat().st_size)
    out = work / (hashlib.md5(str(p).encode()).hexdigest() + ".png")
    env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "GLIMPSE_TEST_NOLAUNCH": "1"}
    try: r = subprocess.run([str(exe), "--snap", str(p), str(out), "--script", script], capture_output=True, timeout=45, env=env)
    except subprocess.TimeoutExpired: return "", "too slow", {}, None
    t = (r.stdout + r.stderr).decode("utf-8", "replace").replace("\r\n", "\n"); rows = {}
    for k, v in re.findall(r"^(?:doc row|info  ) (?:= )?(.*?)(?: \| | = )(.*?)(?: \| ?)?$", t, re.M): rows.setdefault(k.strip(), v.replace("↵", "\n").strip())
    m = re.search(r"previewer=(\S+)", t)
    return t, r.returncode or (p.stat().st_mtime_ns, p.stat().st_size) != before, rows, m and m[1]
def put(name, data): p = work / name; p.write_bytes(data if isinstance(data, bytes) else data.encode()); return p
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:1500] for m in more]), flush=True)
        if not ok: failed.append(name)
def zipped(files): b = io.BytesIO(); z = zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED); [z.writestr(n, d) for n, d in files.items()]; z.close(); return b.getvalue()

# ---------------------------------------------------------------- packages
MANIFEST = '<?xml version="1.0"?><Package xmlns="x" xmlns:rescap="r"><Identity Name="Test.App" Publisher="CN=Test &amp; Co" Version="2.3.4.0" ProcessorArchitecture="arm64"/><Properties><DisplayName>Test App</DisplayName><PublisherDisplayName>Test &amp; Co</PublisherDisplayName></Properties><Dependencies><TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.19041.0" MaxVersionTested="1"/></Dependencies><Capabilities><rescap:Capability Name="runFullTrust"/><DeviceCapability Name="webcam"/></Capabilities></Package>'
def axml(utf8):
    words = ["manifest", "package", "versionName", "uses-permission", "name", "org.test.app", "1.2-β", "android.permission.CAMERA"]
    pool = b""; offs = []
    for w in words: offs.append(len(pool)); pool += (bytes([len(w), len(w.encode())]) + w.encode() + b"\0") if utf8 else struct.pack("<H", len(w)) + w.encode("utf-16le") + b"\0\0"
    pool += b"\0" * (-len(pool) % 4); start = 28 + 4 * len(words)
    sp = struct.pack("<HHIIIIII", 1, 28, start + len(pool), len(words), 0, 0x100 if utf8 else 0, start, 0) + struct.pack(f"<{len(words)}I", *offs) + pool
    def tag(n, *at): return struct.pack("<HHIIIIIHHHHHH", 0x102, 16, 36 + 20 * len(at), 1, 0xFFFFFFFF, 0xFFFFFFFF, n, 20, 20, len(at), 0, 0, 0) + b"".join(struct.pack("<IIIHBBI", 0xFFFFFFFF, k, v, 8, 0, 3, v) for k, v in at)
    body = sp + tag(0, (1, 5), (2, 6)) + tag(3, (4, 7))
    return struct.pack("<HHI", 3, 8, 8 + len(body)) + body
def ar(*files): return b"!<arch>\n" + b"".join(f"{n:<16}{0:<12}{0:<6}{0:<6}{'100644':<8}{len(d):<10}`\n".encode() + d + b"\n" * (len(d) & 1) for n, d in files)
def tar(files, pack): b = io.BytesIO(); t = tarfile.open(fileobj=b, mode="w"); [t.addfile(*(lambda i: (setattr(i, "size", len(d)), (i, io.BytesIO(d)))[1])(tarfile.TarInfo(n))) for n, d in files.items()]; t.close(); return pack(b.getvalue())
CONTROL = "Package: test-pkg\nVersion: 1:2.0-3\nArchitecture: amd64\nMaintainer: Test <t@example.com>\nInstalled-Size: 2048\nDepends: libc6, git\nDescription: short words\n More words here.\n .\n The end.\n"
def rpm(name=b"testrpm"):
    vals = [(1000, 6, name + b"\0"), (1001, 6, b"3.1\0"), (1002, 6, b"2.fc40\0"), (1004, 9, b"A summary\0"), (1022, 6, b"x86_64\0"), (1011, 6, b"Maker\0")]; idx = data = b""
    for t, k, v in vals: idx += struct.pack(">IIII", t, k, len(data), 1); data += v
    head = lambda i, d: b"\x8e\xad\xe8\x01\0\0\0\0" + struct.pack(">II", len(i) // 16, len(d)) + i + d
    return b"\xed\xab\xee\xdb\x03\0" + b"\0" * 90 + head(struct.pack(">IIII", 1000, 6, 0, 1), b"sig\0") + b"\0" * 4 + head(idx, data) + gzip.compress(cpio(("./usr/bin/tool", b"hello"), ("./usr/readme", b"words")))

def cpio(*files):
    o = b""
    for n, d in (*files, ("TRAILER!!!", b"")):
        name = n.encode() + b"\0"; o += b"070701" + b"".join(b"%08x" % v for v in (1, 0o100644, 0, 0, 1, 0, len(d), 0, 0, 0, 0, len(name), 0)) + name
        o += b"\0" * (-len(o) % 4) + d; o += b"\0" * (-len(o) % 4)
    return o

def packages():
    p = put("a.msix", zipped({"AppxManifest.xml": MANIFEST, "app.exe": b"x"})); t, rc, r, v = show(p)
    check("msix: name, version, processor, publisher, rights", not rc and v == "files.archive" and (r.get("Name"), r.get("Version"), r.get("Made for")) == ("Test App", "2.3.4.0", "ARM64") and r["Publisher"].startswith("Test & Co") and "not checked" in r["Publisher"] and r.get("Asks for") == "runFullTrust, webcam" and r.get("Files") == "2", r)
    p = put("b.msixbundle", zipped({"AppxMetadata/AppxBundleManifest.xml": '<Bundle><Identity Name="B" Publisher="CN=P" Version="1.0.0.0"/><Packages><Package Type="application" Version="1.0.0.0" Architecture="x64" FileName="x.msix"/><Package Type="application" Architecture="arm64" FileName="y.msix"/><Package Type="resource" FileName="z.msix"/></Packages></Bundle>', "x.msix": b"1"})); t, rc, r, v = show(p)
    check("bundle: every processor in it", (r.get("Made for"), r.get("Apps in it"), r.get("Languages and sizes")) == ("ARM64, x64", "2", "1 package"), r)
    for u in (True, False):
        p = put(f"c{u}.apk", zipped({"AndroidManifest.xml": axml(u), "lib/arm64-v8a/a.so": b"1"})); t, rc, r, v = show(p); check(f"apk, words as {'UTF-8' if u else 'UTF-16'}", (r.get("Name"), r.get("Version"), r.get("Made for"), r.get("Asks for")) == ("org.test.app", "1.2-β", "ARM64", "CAMERA"), r)
    for n, pack in (("gz", gzip.compress), ("xz", lzma.compress), ("", bytes)):
        ext = "tar." + n if n else "tar"; p = put(f"d{n}.deb", ar(("debian-binary", b"2.0\n"), ("control." + ext, tar({"./control": CONTROL.encode()}, pack)), ("data." + ext, tar({"./usr/bin/tool": b"hello tool", "./usr/größe.txt": b"x"}, pack)))); t, rc, r, v = show(p)
        check(f"deb, {n or 'not packed'}: fields and the files in it", (r.get("Name"), r.get("Version"), r.get("Made for"), r.get("Installed size"), r.get("Files")) == ("test-pkg", "1:2.0-3", "x64", "2.00 MB", "2") and "The end." in t, r)
    p = put("e.rpm", rpm()); t, rc, r, v = show(p); check("rpm: from its header", (r.get("Name"), r.get("Version"), r.get("Made for"), r.get("Summary"), r.get("Files")) == ("testrpm", "3.1-2.fc40", "x64", "A summary", "2"), r, t[-400:])
    p = put("f.nupkg", zipped({"T.nuspec": '<package><metadata><id>T.Lib</id><version>4.5.6</version><authors>Some One</authors><dependencies><dependency id="Other" version="1"/></dependencies></metadata></package>'})); t, rc, r, v = show(p); check("nupkg", (r.get("Name"), r.get("Version"), r.get("Needs")) == ("T.Lib", "4.5.6", "Other"), r)
    p = put("g.whl", zipped({"t-1.0.dist-info/METADATA": "Metadata-Version: 2.1\nName: t\nVersion: 1.0\nSummary: Words\n\nVersion: 9\n", "t-1.0.dist-info/WHEEL": "Tag: cp312-cp312-win_amd64\n"})); t, rc, r, v = show(p); check("whl", (r.get("Name"), r.get("Version"), r.get("Made for")) == ("t", "1.0", "win_amd64"), r)
    for n, d in (("none.msix", zipped({"a.txt": b"1"})), ("broken.msix", zipped({"AppxManifest.xml": "<Package><Identity Name='"})), ("bad.apk", zipped({"AndroidManifest.xml": axml(True)[:90]})), ("other.deb", ar(("x", b"1")))):
        t, rc, r, v = show(put(n, d)); check(f"{n}: still opens, says nothing it doesn't know", not rc and "Version" not in r, r, t[-300:])
    t, rc, r, v = show(put("plain.zip", zipped({"AppxManifest.xml": MANIFEST}))); check("an ordinary ZIP stays one", "Version" not in r and v == "files.archive", r)

# ---------------------------------------------------------------- programs
def offline():
    # Check local platform samples without asking PowerShell for a trust verdict
    # (its certificate provider could use the network). Catalogs vary per OS.
    system = Path(os.environ["SystemRoot"]) / "System32"
    for f in [exe, system/"cmd.exe", system/"ntdll.dll"]:
        if not f.exists(): continue
        t, rc, r, v = show(f, "wait:1800")
        result = r.get("Windows signature", "")
        check(f.name + " has an offline result", not rc and result.startswith((
            "Verified offline", "Inconclusive", "No signature found locally", "Unavailable", "Certificate expired", "Rejected by Windows")), result)
        if result.startswith("Verified offline"):
            check(f.name + " identifies the signature source", "embedded" in result or "Windows catalog" in result, result)
        if "Verified offline" in result and "embedded" in result and f != exe:
            data = bytearray(f.read_bytes())
            data[8192] ^= 1   # change a hashed section, leaving the signature table intact
            t, rc, other, v = show(put("changed.bin.dll", bytes(data)), "wait:1800")
            check("changed file is never verified from its certificate name",
                  not rc and other.get("Windows signature", "").startswith("Signature mismatch"), other.get("Windows signature"))
def programs():
    offline()
    win = Path(os.environ["SystemRoot"]); files = [win / "System32/notepad.exe", win / "System32/kernel32.dll", win / "SysWOW64/kernel32.dll", win / "regedit.exe", win / "System32/drivers/ntfs.sys", win / "System32/cmd.exe", win / "Microsoft.NET/Framework64/v4.0.30319/System.dll", exe]
    files = [f for f in files if f.exists()]
    ps = "[Console]::OutputEncoding=[Text.Encoding]::UTF8; @(" + ",".join(f"'{f}'" for f in files) + ") | % { $v=[Diagnostics.FileVersionInfo]::GetVersionInfo($_); [pscustomobject]@{n=$v.FileDescription;f=($v.FileMajorPart,$v.FileMinorPart,$v.FileBuildPart,$v.FilePrivatePart -join '.');p=$v.ProductName;c=$v.CompanyName;o=$v.OriginalFilename} } | ConvertTo-Json"
    ref = json.loads(subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, timeout=60).stdout.decode("utf8"))
    for f, w in zip(files, ref):
        t, rc, r, v = show(f); d = f.open("rb"); d.seek(0x3C); d.seek(struct.unpack("<I", d.read(4))[0] + 4); arch = {0x8664: "x64 (64-bit)", 0x14C: "x86 (32-bit)", 0xAA64: "ARM64 (64-bit)"}[struct.unpack("<H", d.read(2))[0]]
        head = re.search(r"doc heading = (.*)", t); same = lambda x, y: (x or "").strip() == (y or "").strip()
        check(f"{f.parent.name}/{f.name}: as Windows says it", not rc and v == "files.program" and head and same(head[1], w["n"] or w["p"] or f.name) and (r.get("File version", "").split(" ")[0] + ".0.0").startswith(w["f"]) and same(r.get("Company"), w["c"]) and (r.get("Processor") == arch or ".NET" in r.get("Processor", "")), w, r)
    msi = next(iter(sorted((win / "Installer").glob("*.msi"))), None) if (win / "Installer").exists() else None
    if msi:
        try:
            t, rc, r, v = show(msi); check("an installer on this PC", not rc and v == "files.program" and r.get("Version") and r.get("Kind") == "Windows Installer package", r)
        except PermissionError: print("skip installer: not readable")
    def elf(cls, end, kind, machine, interp=b""):
        w = cls == 2; e = "<" if end == 1 else ">"; h = b"\x7fELF" + bytes([cls, end, 1]) + b"\0" * 9; off = 64 + 56 if w else 52 + 32
        ph = struct.pack(e + "IIQQQQQQ", 3, 4, off, 0, 0, len(interp), len(interp), 1) if w else struct.pack(e + "IIIIIIII", 3, off, 0, 0, len(interp), len(interp), 4, 1)
        return h + struct.pack(e + ("HHIQQQIHHHHHH" if w else "HHIIIIIHHHHHH"), kind, machine, 1, 0, 64 if w else 52, 0, 0, 64 if w else 52, 56 if w else 32, 1 if interp else 0, 0, 0, 0) + ph + interp
    for n, d, k, p_ in (("a.elf", elf(2, 1, 3, 183, b"/lib/ld-linux-aarch64.so.1\0"), "Linux program (ELF)", "ARM64 (64-bit)"), ("b.so", elf(1, 2, 3, 8), "Linux library (ELF)", "MIPS (32-bit), big-endian"), ("c.elf", elf(2, 1, 2, 62), "Linux program (ELF)", "x64 (64-bit)")):
        t, rc, r, v = show(put(n, d)); check(f"ELF {p_}", (r.get("Kind"), r.get("Processor")) == (k, p_) and ("Started by" in r) == (n == "a.elf"), r)
    t, rc, r, v = show(put("dos.exe", b"MZ" + b"\0" * 200)); check("an MS-DOS program", r.get("Kind") == "MS-DOS program", r)
    t, rc, r, v = show(put("words.exe", "not a program")); check("words named .exe: the plain card", v == "files.info", v)
    rnd = random.Random(3); base = bytearray((win / "System32/notepad.exe").read_bytes()); bad = []
    def one(i):
        q = random.Random(i); b = bytearray(base)
        for _ in range(q.randint(1, 30)): b[q.randrange(1024) if q.random() < .5 else q.randrange(len(b))] = q.choice((0, 255, 127, q.randrange(256)))
        if i % 3 == 0: b = b[:q.randrange(100, len(b))]
        if i % 4 == 1:   # the resource directory itself
            at = b.find(b".rsrc"); o = struct.unpack_from("<I", b, at + 20)[0]
            for _ in range(40): b[min(len(b) - 1, o + q.randrange(4000))] = q.randrange(256)
        if show(put(f"f{i}.exe", bytes(b)))[1]: bad.append(i)
    with concurrent.futures.ThreadPoolExecutor(3) as ex: list(ex.map(one, range(40)))
    check("40 damaged programs", not bad, bad)

# ---------------------------------------------------------------- certificates, with values that were read by OpenSSL when they were made
CERT = """-----BEGIN CERTIFICATE-----
MIICfTCCAWWgAwIBAgIUI8IrwUAkfEj3IpNWnIWoxwPiHbAwDQYJKoZIhvcNAQEL
BQAwMjELMAkGA1UEBhMCREUxETAPBgNVBAoMCFRlc3QgT3JnMRAwDgYDVQQDDAdU
ZXN0IENBMB4XDTI2MTIyMzEyMDcyNVoXDTI3MDEyMjEyMDcyNVowFzEVMBMGA1UE
AwwMZXhhbXBsZS50ZXN0MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEgYx0OUuI
ZAHuRiDfimmzQ0IR1+X3doPZ+riWPU5oIV9bkwMqovkB0rGwt7QKow8yAtR1rXSS
0TfwDz/UQnxHrKNxMG8wLQYDVR0RBCYwJIIMZXhhbXBsZS50ZXN0gg4qLmV4YW1w
bGUudGVzdIcECgAAATAdBgNVHQ4EFgQUijhe2gSHmbOaUXb+BeAndu/cY00wHwYD
VR0jBBgwFoAUnJiFjXDqkgr12NdVcn9sQcBPJy0wDQYJKoZIhvcNAQELBQADggEB
AJltZVaZ84VzzXwJ/X1eLPaqxNN3/AejXXtQv5zpLu0n+JGjgClJwM/AAja7OA59
7m5HV/e+fuE14Ubhhw00megW7H6gRAjDMNQ4mv/DAg3TSp2eKMbhHdLIXve9xWBJ
rgunqnffXwawwReK2Z84NIKqxH+rPhrsVkCwgL6gL8i2Yvbpzu89Oy5FciRuTYm2
oIZS35ycTI0fc6JzuDkq/SWvgcjJfVQwEd8QWHGxFdZs4UlFctMc2SpQW/JFXYiL
3eBg8mGqE52xM/8fG2cnxr54N7RbJu0t5XOw+uX8GZCNM0lPGEOMzDpaYarVxhtp
Mlw/x3qDBtlixC7FjEsGdk0=
-----END CERTIFICATE-----
"""
KEYWORDS = "c2VjcmV0LWtleS1ieXRlcy10aGF0LW11c3Qtbm90LWFwcGVhcg=="
def certificates():
    fp = "12:6C:D0:7A:57:EC:91:08:13:56:5F:4E:8B:6B:48:58:BD:F9:3F:04:86:44:53:AF:F0:C5:A8:90:BC:2B:10:E3"; der = base64.b64decode("".join(CERT.split("\n")[1:-2]))
    for n, d in (("a.pem", CERT), ("b.crt", CERT.replace("\n", "\r\n")), ("c.cer", der), ("d.pem", "Some words before\n" + CERT)):
        t, rc, r, v = show(put(n, d)); check(f"{n}: whose, for what, fingerprint", not rc and v == "files.certificate" and "doc heading = example.test" in t and r.get("SHA-256") == fp and r.get("For") == "example.test\n*.example.test\n10.0.0.1" and r.get("Issued by") == "Test CA" and r.get("Public key") == "ECC, 256 bits" and r.get("Today") == ("Expired" if dt.date.today() > dt.date(2027, 1, 23) else "Within these dates"), r)
    for n, kind, locked in (("k1.pem", "PRIVATE KEY", False), ("k2.key", "RSA PRIVATE KEY", False), ("id_rsa", "OPENSSH PRIVATE KEY", False), ("k3.pem", "ENCRYPTED PRIVATE KEY", True)):
        t, rc, r, v = show(put(n, f"-----BEGIN {kind}-----\n{KEYWORDS}\n-----END {kind}-----\n"), "wait:100;ckey:a;ckey:c;wait:100"); check(f"{n}: a private key is named, not shown", "doc heading = Private key" in t and KEYWORDS not in t and ("is locked" in t) == locked, t[:900])
    t, rc, r, v = show(put("both.pem", CERT + f"-----BEGIN PRIVATE KEY-----\n{KEYWORDS}\n-----END PRIVATE KEY-----\n")); check("a certificate with its key", "example.test" in t and "with a private key" in t and KEYWORDS not in t, t[:900])
    t, rc, r, v = show(put("pub.pem", "-----BEGIN PUBLIC KEY-----\nQUJD\nREVG\n-----END PUBLIC KEY-----\n")); check("a public key is shown", "doc heading = Public key" in t and "QUJD" in t and "REVG" in t and "-----END PUBLIC KEY-----" in t, t[:900])
    t, rc, r, v = show(put("k.der", b"\x30\x20" + b"\x02\x01\x00" + b"secretbytes" * 3)); check("a key in binary form", "may be a private key" in t and "secretbytes" not in t, t[:600])
    t, rc, r, v = show(put("box.pfx", b"\x30\x82\x01\x00" + b"\1" * 256)); check("pfx: explained, not opened", "Pluto doesn't open it" in t, t[:600])
    t, rc, r, v = show(put("deck.key", zipped({"preview.jpg": b"1"}))); check("a Keynote file isn't a key", v != "files.key", v)
    t, rc, r, v = show(put("note.pem", "only words\n")); check("words named .pem: text", (v or "").startswith("docs."), v)
    bad = []
    def one(i):
        q = random.Random(i); b = bytearray(der)
        for _ in range(q.randint(1, 8)): b[q.randrange(len(b))] = q.randrange(256)
        if show(put(f"x{i}.cer", bytes(b)))[1]: bad.append(i)
    with concurrent.futures.ThreadPoolExecutor(3) as ex: list(ex.map(one, range(24)))
    check("24 damaged certificates", not bad, bad)

def protected():
    for n, d in (("s.msix", zipped({"AppxManifest.xml": MANIFEST})), ("s.pem", CERT), ("s.exe", Path(os.environ["SystemRoot"], "System32/notepad.exe").read_bytes()), ("s.deb", ar(("debian-binary", b"2.0\n"), ("control.tar", tar({"./control": CONTROL.encode()}, bytes)), ("data.tar", tar({"./a": b"1"}, bytes))))):
        r = subprocess.run([str(exe), "--isolation-test", str(put(n, d))], capture_output=True, timeout=50); check("protected viewer: " + n, r.returncode == 0, r.returncode)

with concurrent.futures.ThreadPoolExecutor(4) as ex:
    for f in [ex.submit(g) for g in (packages, programs, certificates, protected)]:
        try: f.result()
        except Exception as e: failed.append(repr(e)); print("FAIL", repr(e), flush=True)
print(f"{len(failed)} failed" if failed else "all passed"); sys.exit(len(failed))
