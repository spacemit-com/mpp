"""Loopback-only HLS, FLV and RTMP tests with FFmpeg."""
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import shutil


def run(*args):
    return subprocess.check_output(args, timeout=20)


def ffmpeg(*args):
    return run('ffmpeg', '-nostdin', '-v', 'error', *args)


def digest(path):
    return ffmpeg('-i', path, '-map', '0:v:0', '-vsync', '0', '-f', 'hash', '-')


class MediaHandler(SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path not in ('/live.flv', '/chunked.flv', '/close.flv'):
            return super().do_GET()
        data = (Path(self.directory) / 'input.flv').read_bytes()
        self.wfile.write(b'HTTP/1.1 200 OK\r\nConnection: close\r\n')
        time.sleep(0.03)
        if self.path == '/close.flv':
            self.wfile.write(b'\r\n' + data)
            return
        self.wfile.write(b'Transfer-Encoding: chunked\r\n\r\n')
        for offset in range(0, len(data), 997):
            chunk = data[offset:offset + 997]
            self.wfile.write(f'{len(chunk):x}\r\n'.encode() + chunk + b'\r\n')
        if self.path == '/live.flv':
            # A live reader must deliver frames while the response is still open.
            self.connection.settimeout(10)
            self.connection.recv(1)
        else:
            self.wfile.write(b'0\r\n\r\n')


def main():
    if not shutil.which('ffmpeg'):
        return 77
    binary = sys.argv[1]
    with tempfile.TemporaryDirectory(dir='.') as tmp:
        root = Path(tmp)
        video = root / 'input.mp4'
        ffmpeg('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-frames:v', '36',
               '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '12', '-bf', '0', '-threads', '1', video)
        expected = digest(video)
        ffmpeg('-i', video, '-c', 'copy', root / 'input.flv')
        ffmpeg('-i', video, '-c', 'copy', '-hls_time', '0.4', root / 'input.m3u8')
        with ThreadingHTTPServer(('127.0.0.1', 0), partial(MediaHandler, directory=tmp)) as http:
            worker = threading.Thread(target=http.serve_forever, daemon=True)
            worker.start()
            try:
                for name in ('input.flv', 'input.m3u8?token=dir/key', 'chunked.flv', 'live.flv', 'close.flv'):
                    path = root / (name.partition('?')[0] + '.h264')
                    run(binary, f'http://127.0.0.1:{http.server_port}/{name}', path)
                    assert digest(path) == expected
                    print('PASS', name, '36 frames and decoded hash')
            finally:
                http.shutdown()
                worker.join()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            url = f'rtmp://127.0.0.1:{sock.getsockname()[1]}/live/test'
        if '--rtsp' in sys.argv:
            hevc = root / 'hevc.mp4'
            ffmpeg('-i', video, '-c:v', 'libx265', '-g', '12', '-bf', '0', '-threads', '1',
                   '-x265-params', 'pools=1:frame-threads=1:scenecut=0:log-level=error', hevc)
            for src in (video, hevc):
                for mode in ('tcp', 'udp'):
                    dump = root / ('received.h264' if src == video else 'received.hevc')
                    run(binary, src, url.replace('rtmp://', 'rtsp://'), mode, dump)
                    assert digest(dump) == digest(src)
                    print('PASS RTSP', src, mode)
        pull = root / 'pull.h264'
        server = subprocess.Popen([binary, '--serve', root / 'input.flv'], stdout=subprocess.PIPE, text=True)
        try:
            port = int(server.stdout.readline())
            run(binary, f'rtmp://127.0.0.1:{port}/live/camera/test?key=a+b%2Fc', pull)
            assert server.wait(timeout=5) == 0
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
        assert digest(pull) == expected
        print('PASS RTMP pull and decoded hash')
        saved = root / 'pushed.flv'
        listener = subprocess.Popen(['ffmpeg', '-nostdin', '-v', 'error', '-listen', '1', '-i', url,
                                     '-c', 'copy', saved])
        try:
            time.sleep(0.5)
            run(binary, video, url)
            assert listener.wait(timeout=10) == 0
        finally:
            if listener.poll() is None:
                listener.kill()
                listener.wait()
        assert digest(saved) == expected
        print('PASS RTMP publish and decoded hash')
    return 0


if __name__ == '__main__':
    sys.exit(main())
