cmake -S . -B build -DBUILD_ROS2_EXAMPLES=AUTO/ON/OFF
cmake --build build --target build_ros2_examples

* `publish_mode:="copy"/"mpp_zero_copy"`
* `./test_rtsp_pull rtsp://<ip>:<port>/<path>`: verify RTSP pull with DEMUX
* `bash scripts/run_rtsp_pull_on_board.sh --host <board_ip> --rtsp-url rtsp://<ip>:<port>/<path>`: build, upload, and run board-side verification

## Media adapters

Build with the default DEMUX options and Python 3, ffmpeg and ffprobe on the
test host. Run the following after configuring the TS fixture below.

```sh
cmake --build build --parallel 4
ctest --test-dir build -R '^test_(media_|demux_mkv|ts_|mp4_|mux_)' --output-on-failure
```

The file tests verify MJPEG sample allocation, video hashes, seeking, and
fragment boundaries. Network tests use loopback listeners for RTSP over TCP
and UDP, RTMP publish and play, HTTP-FLV and HLS. Test media are generated
locally. Set TMPDIR inside the build directory to keep temporary fixtures there.

## MPEG-TS integration

The default TS round trip generates H.264, H.265, AAC and multi-program
fixtures with FFmpeg. To also replay the media-server reference sample,
point CMake at the file from ireader/media-server commit
`404cab74825388fa7e6c473102fb74d3bc7cbf76`.

```bash
cmake -S . -B build -DBUILD_TESTS=ON \
    -DMPP_TS_UPSTREAM_SAMPLE=/path/to/media-server/libmpeg/test/fileSequence0.ts
cmake --build build --target test_ts_roundtrip
ctest --test-dir build -R '^test_ts_(roundtrip|upstream)$' -V
```

`test_ts_upstream` compares MPP Annex-B output with the digest from
`mpeg-ts-dec-test.cpp`. It also checks the video-only TS remux against
the source packet timestamps, keyframes and decoded frame hashes.

## Packed RGB encoder regression (no hardware)

```bash
cmake -S . -B build -DBUILD_TESTS=ON -DBUILD_ROS2_EXAMPLES=OFF
cmake --build build --target test_venc_rgb_mapping test_venc_rgb_layout --parallel 2
ctest --test-dir build -R '^test_venc_rgb_' --output-on-failure
```

These tests use the actual plugin mapping and format-request implementation,
with unused hardware entry points discarded and `ioctl` scripted in the layout
test. They do not open a camera, VPU, DMA heap or network connection. They cover
all four packed RGB byte orders, aligned/padded row sizes, stale planar state,
driver-returned padding and unchanged NV12/YUYV layout. They also check the
BGRA/ABGR mapping against the Linux byte-order table, not just a self-consistent
round trip. Both tests fail before the fix.

Hardware validation is separate: encode known BGRA color bars and asymmetric
top/bottom stripes through DMA-BUF input, then decode and check channel order
and row alignment. Do not treat the software tests as a VPU encode test.

## AI / AO audio regression (no hardware)

```bash
cmake -S . -B build -DBUILD_TESTS=ON -DBUILD_ROS2_EXAMPLES=OFF
cmake --build build --target test_aio_resample test_aio_ai test_aio_ao test_aio_concurrency test_aio_alloc --parallel 2
ctest --test-dir build -R '^test_aio_' --output-on-failure
```

These tests link `mpi/aio` with a scripted pcm backend (`test/aio/fake`) in
place of the ALSA plugin: the test drives the "sound card" period by period
and checks every sample, no sound card is opened. `docs/aio.md` lists what
each of them covers.

Hardware validation is separate: `test_aio_hw` is built but not registered
with CTest. Run it on a board with a sound card and the ALSA plugin; the
usage is at the top of `test/aio/test_aio_hw.c`.
