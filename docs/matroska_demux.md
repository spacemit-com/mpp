# Matroska input

The bundled media-server libmkv reader is enabled by default. Set
`-DDEMUX_BUILD_MKV=OFF` to disable MKV input. Building the library needs
no FFmpeg headers or runtime libraries.

MPP selects a supported video track from local paths or file URIs, skips
audio and subtitles, and exposes H.264 and HEVC as Annex-B. MJPEG samples
retain their original bytes. The reader owns the packet data until the
next read, seek or close. Width and height come from TrackEntry. Frame
rate comes from DefaultDuration when present and is otherwise zero.

Seek uses the preceding Matroska cue and resumes at the cluster boundary.
Files without cues can be read sequentially. A failed seek returns
`ERR_DEMUX_READ_FAIL`. The adapter converts libmkv's millisecond timestamps
to the MPP microsecond time base.

## Regression tests

```sh
cmake -S . -B build -DBUILD_TESTS=ON -DBUILD_ROS2_EXAMPLES=OFF
cmake --build build --target test_demux_mkv test_mp4_read_buffer test_media_files
ctest --test-dir build -R '^(test_demux_mkv|test_mp4_read_buffer|test_media_files)$' --output-on-failure
```

The generated fixtures use Python 3, ffmpeg and ffprobe. The test checks
packet counts, PTS, MJPEG hashes, H.264 and HEVC Annex-B bytes, audio skip,
file URIs, repeat close, reopen, seek, malformed input and unsupported video.
The MP4 comparison requires the MP4 reader to be enabled as well.

To inspect a recording, run `build/test/test_demux_mkv recording.mkv packets.csv video.es`.
The ledger lists each packet's index, PTS in microseconds, byte count and
keyframe flag. The Python regression computes SHA-256 from the ES dump.
