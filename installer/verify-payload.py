"""Compare a PLZ1 payload with verify-stage.ps1's inventory. Uses the Windows LZMS decoder."""
import ctypes as ct
from ctypes import wintypes
import hashlib
import io
import json
from pathlib import Path
import struct
import sys


def verify(payload, inventory):
    expected = {row["path"]: row for row in inventory}
    cab = ct.WinDLL("cabinet", use_last_error=True)
    handle = wintypes.HANDLE()
    cab.CreateDecompressor.argtypes = [wintypes.DWORD, ct.c_void_p, ct.POINTER(wintypes.HANDLE)]
    cab.Decompress.argtypes = [wintypes.HANDLE, ct.c_void_p, ct.c_size_t, ct.c_void_p,
                               ct.c_size_t, ct.POINTER(ct.c_size_t)]
    cab.CloseDecompressor.argtypes = [wintypes.HANDLE]

    def numbers(fmt):
        return struct.unpack("<" + fmt, payload.read(struct.calcsize("<" + fmt)))

    if payload.read(4) != b"PLZ1":
        raise ValueError("Incorrect payload format")
    count, piece_count, block_count = numbers("III")
    if count != len(expected):
        raise ValueError("Payload entry count differs")
    names = []
    for _ in range(count):
        length, = numbers("H")
        name = payload.read(length).decode("utf-8")
        size, _crc = numbers("QI")
        if name in names or name not in expected or expected[name]["bytes"] != size:
            raise ValueError(f"Unexpected entry or size difference: {name}")
        names.append(name)
    pieces = [numbers("IQI") for _ in range(piece_count)]
    blocks = [numbers("II") for _ in range(block_count)]
    if not cab.CreateDecompressor(5, None, ct.byref(handle)):
        raise ct.WinError(ct.get_last_error())
    hashes = [hashlib.sha256() for _ in names]
    offsets = [0] * count
    piece = consumed = 0
    try:
        for raw_size, packed_size in blocks:
            if not 0 < raw_size <= 64 << 20 or not 0 < packed_size <= 65 << 20:
                raise ValueError("Invalid payload block size")
            data = payload.read(packed_size)
            raw = ct.create_string_buffer(raw_size)
            written = ct.c_size_t()
            if len(data) != packed_size or not cab.Decompress(handle, data, len(data), raw, raw_size, ct.byref(written)):
                raise ValueError("Cannot decompress payload block")
            if written.value != raw_size:
                raise ValueError("Decompressed size differs")
            view = memoryview(raw).cast("B")
            pos = 0
            while pos < raw_size:
                idx, offset, length = pieces[piece]
                if length == 0 or offsets[idx] != offset + consumed:
                    raise ValueError("Invalid payload piece")
                take = min(length - consumed, raw_size - pos)
                hashes[idx].update(view[pos:pos + take])
                offsets[idx] += take
                pos += take
                consumed += take
                if consumed == length:
                    piece += 1
                    consumed = 0
        if payload.read(1) or piece != len(pieces) or consumed:
            raise ValueError("Unexpected end or trailing payload")
        for i, name in enumerate(names):
            if offsets[i] != expected[name]["bytes"] or hashes[i].hexdigest().upper() != expected[name]["sha256"]:
                raise ValueError(f"Payload differs from staging: {name}")
    finally:
        cab.CloseDecompressor(handle)
    print(f"Verified {count} packed entries across {block_count} blocks")


def read_setup_payload(path):
    # Map only resource data. Windows never starts the installer.
    kernel = ct.WinDLL("kernel32", use_last_error=True)
    handle = wintypes.HANDLE
    for name, args, result in [
        ("LoadLibraryExW", [wintypes.LPCWSTR, handle, wintypes.DWORD], handle),
        ("FindResourceW", [handle, wintypes.LPCWSTR, ct.c_void_p], handle),
        ("SizeofResource", [handle, handle], wintypes.DWORD),
        ("LoadResource", [handle, handle], handle),
        ("LockResource", [handle], ct.c_void_p),
        ("FreeLibrary", [handle], wintypes.BOOL),
    ]:
        fn = getattr(kernel, name)
        fn.argtypes, fn.restype = args, result
    module = kernel.LoadLibraryExW(str(path.resolve(strict=True)), None, 0x22)
    if not module:
        raise ct.WinError(ct.get_last_error())
    try:
        resource = kernel.FindResourceW(module, "PAYLOAD", 10)
        if not resource:
            raise ct.WinError(ct.get_last_error())
        size = kernel.SizeofResource(module, resource)
        data = kernel.LockResource(kernel.LoadResource(module, resource))
        if not data or not size:
            raise ValueError("Installer payload is empty or unreadable")
        return io.BytesIO(ct.string_at(data, size))
    finally:
        kernel.FreeLibrary(module)


if __name__ == "__main__":
    path = Path(sys.argv[1])
    with (read_setup_payload(path) if path.suffix.lower() == ".exe" else path.open("rb")) as stream:
        verify(stream, json.loads(Path(sys.argv[2]).read_text(encoding="utf-8-sig")))
