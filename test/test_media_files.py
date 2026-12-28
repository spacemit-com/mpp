"""Compare decoded video across container adapters and fragmented recording."""
from pathlib import Path
import json
import shutil
import subprocess
import tempfile
import sys


def ffmpeg(*args):
    return subprocess.check_output(['ffmpeg', '-nostdin', '-v', 'error', '-xerror', *args])


def digest(path):
    return ffmpeg('-i', path, '-map', '0:v:0', '-vsync', '0', '-f', 'hash', '-')


def timestamps(path):
    raw = subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v:0',
                                   '-show_entries', 'packet=pts_time,dts_time', '-of', 'json', path])
    packets = json.loads(raw)['packets']
    pts = [round(float(p['pts_time']) * 1000000) for p in packets]
    dts = [round(float(p['dts_time']) * 1000000) for p in packets]
    assert len(pts) == 36 and any(a > b for a, b in zip(pts, pts[1:]))
    assert all(a < b for a, b in zip(dts, dts[1:]))
    return [t - pts[0] for t in pts]


def main():
    if not shutil.which('ffmpeg') or not shutil.which('ffprobe'):
        return 77
    with tempfile.TemporaryDirectory(dir='.') as tmp:
        root = Path(tmp)
        for codec, encoder, opts in (
                ('avc', 'libx264', ['-sc_threshold', '0']),
                ('hevc', 'libx265', ['-x265-params', 'pools=1:frame-threads=1:scenecut=0:log-level=error'])):
            src = root / (codec + '.mp4')
            ffmpeg('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-frames:v', '36',
                   '-c:v', encoder, '-preset', 'ultrafast', '-threads', '1', '-bf', '0', '-g', '12', *opts, src)
            expected = digest(src)
            for ext in (['mp4', 'mkv', 'flv', 'MOV'] if codec == 'avc' else ['mp4', 'mkv']):
                video = src.with_suffix('.' + ext)
                if video != src:
                    ffmpeg('-i', src, '-c', 'copy', video)
                out = root / 'out.mp4'
                subprocess.run([sys.argv[1], video, out, '0'], check=True)
                assert out.read_bytes().count(b'moof') == 3
                assert digest(out) == expected
                second = root / 'second.mp4'
                subprocess.run([sys.argv[1], out, second, '700'], check=True)
                assert second.read_bytes().count(b'moof') == 2
                assert digest(second) == expected
                print('PASS', codec, ext, 'fMP4 readback, fragment count and decoded hash')
            bframes = root / (codec + '-b.mp4')
            ffmpeg('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-frames:v', '36',
                   '-c:v', encoder, '-preset', 'veryfast', '-threads', '1', '-bf', '3', '-g', '12', *opts, bframes)
            subprocess.run([sys.argv[1], bframes, out, '0', 'reordered'], check=True)
            assert digest(out) == digest(bframes)
            assert max(abs(a - b) for a, b in zip(timestamps(bframes), timestamps(out))) <= 1000
            print('PASS', codec, 'B-frame PTS, increasing DTS and decoded hash')
        part2 = root / 'part2.mp4'
        stream = root / 'part2.m4v'
        ffmpeg('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-frames:v', '36',
               '-c:v', 'mpeg4', '-threads', '1', '-g', '12', part2)
        subprocess.run([sys.argv[1], part2, stream, 'mpeg4'], check=True)
        assert digest(stream) == digest(part2)
    return 0


if __name__ == '__main__':
    sys.exit(main())
