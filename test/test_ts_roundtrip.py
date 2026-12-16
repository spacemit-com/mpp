"""Compare TS input, MPP remux and independently decoded segments."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def run(*args):
    return subprocess.check_output(args, text=True)


def packets(path):
    result = run("ffprobe", "-v", "error", "-select_streams", "v:0", "-show_packets",
                 "-show_entries", "packet=pts,flags", "-of", "json", path)
    return [(int(p["pts"]), int("K" in p["flags"])) for p in json.loads(result)["packets"]]


def hashes(path):
    raw = run("ffmpeg", "-v", "error", "-xerror", "-i", path, "-map", "0:v:0", "-f", "framemd5", "-")
    return [line.split(",")[-1].strip() for line in raw.splitlines() if not line.startswith("#")]


def check_video(source, output, result, width, height):
    ref = packets(source)
    actual = [tuple(map(int, row.split()[1:])) for row in result.splitlines() if row.startswith("frame ")]
    assert actual == [(pts * 100 // 9, key, width, height) for pts, key in ref], actual[:3]
    tracks = run("ffprobe", "-v", "error", "-show_entries", "stream=codec_type", "-of", "json", output)
    assert json.loads(tracks)["streams"] == [{"codec_type": "video"}]
    assert packets(output) == ref
    decoded = hashes(source)
    assert len(decoded) == len(ref) and hashes(output) == decoded


def check_upstream(root, source):
    # ireader/media-server 404cab7, libmpeg/test/mpeg-ts-dec-test.cpp and mpeg-ts-test.cpp.
    assert hashlib.sha256(source.read_bytes()).hexdigest() == (
        "549e3ab7a13816f8aa878945844417c189978b07952488b3f3f523d199d4327a"
    ), "Expected libmpeg/test/fileSequence0.ts from media-server 404cab7"
    ref = packets(source)
    assert len(ref) == 150 and ref[0][0] == 900000
    assert [i for i, (_, key) in enumerate(ref) if key] == [0, 30, 60, 90, 120]
    es = root / "video.h264"
    output = root / "remux.ts"
    result = run(sys.argv[1], source, output, es)
    # Exact Annex-B output of the upstream mpeg_ts_dec_test, including its final flush.
    assert hashlib.sha256(es.read_bytes()).hexdigest() == (
        "3542e0ee23deb29667643110051a9d529da28e7b8f8c5d93cb3308d9fa945b10"
    )
    check_video(source, output, result, 192, 144)
    print("PASS fileSequence0.ts: 150 frames, 5 keys, upstream Annex-B SHA-256, video-only remux and MD5")


def check_programs(root):
    # Adapt mpeg-ts-multi-program-test.cpp to MPP's single-video output.
    # Delay the second program so the first completed video AU belongs to program 101.
    source = root / "programs.ts"
    run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=1",
        "-itsoffset", "0.2", "-f", "lavfi", "-i", "testsrc2=s=160x96:r=25:d=1",
        "-map", "0:v", "-map", "1:v", "-c:v", "libx264", "-threads", "1", "-bf", "0",
        "-g", "12", "-fps_mode", "passthrough", "-program", "program_num=101:st=0",
        "-program", "program_num=202:st=1", "-f", "mpegts", source)
    info = run("ffprobe", "-v", "error", "-show_programs", "-of", "json", source)
    programs = json.loads(info)["programs"]
    assert [(p["program_id"], p["streams"][0]["width"]) for p in programs] == [(101, 320), (202, 160)]
    output = root / "selected.ts"
    result = run(sys.argv[1], source, output)
    check_video(source, output, result, 320, 180)
    print("PASS two programs: isolated first video PID, PTS and decoded MD5")


def check(root, encoder):
    source = root / (encoder + ".ts")
    opts = ["-x265-params", "pools=1:frame-threads=1:open-gop=0:log-level=error"] if encoder == "libx265" else []
    run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=30000/1001",
        "-f", "lavfi", "-i", "sine=sample_rate=48000", "-frames:v", "36", "-c:v", encoder,
        "-threads", "1", "-g", "12", "-bf", "0", *opts, "-c:a", "aac", "-f", "mpegts", source)
    ref = packets(source)
    decoded = hashes(source)
    assert len(ref) == len(decoded) == 36
    assert [i for i, (_, key) in enumerate(ref) if key] == [0, 12, 24]
    prefix = root / ("prefixed-" + source.name)
    prefix.write_bytes(b"junk\x47bad-sync" + source.read_bytes())
    pattern = root / (encoder + "-%d.ts")
    result = run(sys.argv[1], prefix, pattern)
    actual = [tuple(map(int, row.split()[1:])) for row in result.splitlines() if row.startswith("frame ")]
    assert actual == [(pts * 100 // 9, key, 320, 180) for pts, key in ref], actual[:3]
    parts = [root / (encoder + f"-{i}.ts") for i in (1, 2)]
    assert [packets(path) for path in parts] == [ref[:12], ref[12:]]
    assert hashes(parts[0]) + hashes(parts[1]) == decoded
    remux = root / ("out-" + source.name)
    run(sys.argv[1], source, remux)
    assert packets(remux) == ref and hashes(remux) == decoded
    raw = source.read_bytes()
    m2ts = b"".join(i.to_bytes(4, "big") + raw[i:i + 188] for i in range(0, len(raw), 188))
    for ext in ("m2ts", "MTS", "ts"):
        wrapped = root / f"wrapped-{encoder}.{ext}"
        wrapped.write_bytes(m2ts)
        restored = root / f"restored-{encoder}-{ext}.ts"
        run(sys.argv[1], wrapped, restored)
        assert packets(restored) == ref and hashes(restored) == decoded
    reread = root / ("reread-" + source.name)
    run(sys.argv[1], remux, reread)
    assert packets(reread) == ref and hashes(reread) == decoded
    single = root / ("single-" + source.name)
    run("ffmpeg", "-v", "error", "-i", source, "-map", "0:v:0", "-frames:v", "1",
        "-c:v", "copy", "-f", "mpegts", single)
    last = root / ("last-" + source.name)
    run(sys.argv[1], single, last)
    assert packets(last) == packets(single) and hashes(last) == decoded[:1]
    partial = root / ("partial-" + source.name)
    partial.write_bytes(single.read_bytes()[:-1])
    run(sys.argv[1], partial, "--truncated")
    print(f"PASS {encoder}: 36 frames, 3 keys, 12+24 split, 90 kHz PTS and decoded MD5")


if __name__ == "__main__":
    if not shutil.which("ffmpeg") or not shutil.which("ffprobe"):
        sys.exit(77)
    with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
        if len(sys.argv) == 3:
            check_upstream(Path(directory), Path(sys.argv[2]))
            sys.exit(0)
        encoders = run("ffmpeg", "-hide_banner", "-encoders")
        if not all(name in encoders for name in ("libx264", "libx265", " aac ")):
            sys.exit(77)
        check_programs(Path(directory))
        for codec in ("libx264", "libx265"):
            check(Path(directory), codec)
