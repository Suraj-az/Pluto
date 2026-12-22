"""Check Pluto's local AV tools on generated data, including actual round trips."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def run(*args):
    p = subprocess.run(args, capture_output=True, timeout=60)
    if p.returncode:
        raise RuntimeError(f"exit {p.returncode}: {args}\n" + p.stderr.decode(errors="replace")[-1200:])
    return p.stdout.decode(errors="replace")


def test(folder, out):
    ff = folder / "ffmpeg.exe"
    probe = folder / "ffprobe.exe"
    for program in (ff, probe):
        version = run(program, "-version")
        print(version.splitlines()[0])
        if "--enable-nonfree" in version:
            raise RuntimeError("Non-redistributable FFmpeg configuration")
    for report, items in [
        ("-filters", "drawtext subtitles loudnorm rubberband zscale overlay xfade paletteuse"),
        ("-encoders", "libx264 libx265 libaom-av1 libwebp libvpx-vp9 prores_ks libvorbis libopus libmp3lame aac"),
        ("-decoders", "h264 hevc prores exr dpx jpeg2000"),
    ]:
        available = set(run(ff, "-hide_banner", report).split())
        missing = set(items.split()) - available
        if report == "-decoders" and not {"av1", "libdav1d", "libaom-av1"} & available:
            missing.add("AV1")
        if missing:
            raise RuntimeError(f"Missing {report}: {missing}")

    # Tight float rows in the Gaussian filter need not start on a SIMD
    # boundary. Cover subsampled planes and the editor's full-resolution
    # colour path, and verify that the blur produces two actual frames.
    for fmt in ("yuv420p", "yuv444p", "yuv444p10le"):
        path = out / (fmt + ".rgb")
        run(ff, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=size=270x480:rate=30",
            "-vf", f"format={fmt},gblur=steps=3:sigma=1.2", "-frames:v", "2",
            "-pix_fmt", "rgb24", "-f", "rawvideo", path)
        if path.stat().st_size != 2 * 270 * 480 * 3 or len(set(path.read_bytes())) < 32:
            raise ValueError(("portrait blur", fmt))
        print("PASS portrait blur", fmt)

    def generate(name, source, options, kind, codec):
        path = out / name
        run(ff, "-v", "error", "-f", "lavfi", "-i", source, *options.split(), path)
        data = json.loads(run(probe, "-v", "error", "-show_streams", "-of", "json", path))
        stream, = data["streams"]
        if stream["codec_type"] != kind or stream["codec_name"] != codec:
            raise ValueError((name, stream))
        if kind == "video" and (stream["width"], stream["height"]) != (320, 180):
            raise ValueError((name, "dimensions"))
        run(ff, "-v", "error", "-xerror", "-i", path, "-f", "null", "-")
        print("PASS", name, codec, path.stat().st_size)

    video = "testsrc2=size=320x180:rate=24:duration=0.5"
    audio = "sine=frequency=440:duration=0.5:sample_rate=48000"
    for name, options, codec in [
        ("sample.mp4", "-c:v libx264 -preset ultrafast", "h264"),
        ("sample.mkv", "-c:v libx265 -preset ultrafast -x265-params pools=2", "hevc"),
        ("sample.mov", "-c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le", "prores"),
        ("sample.webm", "-c:v libvpx-vp9 -speed 8", "vp9"),
        ("sample.webp", "-frames:v 1 -c:v libwebp", "webp"),
        ("sample.avif", "-frames:v 1 -c:v libaom-av1 -still-picture 1 -cpu-used 8", "av1"),
        ("sample.exr", "-frames:v 1 -pix_fmt gbrpf32le -c:v exr", "exr"),
        ("sample.dpx", "-frames:v 1 -c:v dpx", "dpx"),
    ]:
        generate(name, video, options, "video", codec)
    for ext, encoder, codec in [("m4a", "aac", "aac"), ("opus", "libopus", "opus"),
                                ("mp3", "libmp3lame", "mp3"), ("ogg", "libvorbis", "vorbis")]:
        generate("sample." + ext, audio, "-c:a " + encoder, "audio", codec)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("bin", type=Path, help="Folder with verified ffmpeg.exe and ffprobe.exe")
    with tempfile.TemporaryDirectory() as temp:
        test(cli.parse_args().bin.resolve(strict=True), Path(temp))
