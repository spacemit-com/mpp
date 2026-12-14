# media-server in MPP

Source [ireader/media-server](https://github.com/ireader/media-server/tree/404cab74825388fa7e6c473102fb74d3bc7cbf76)
at revision `404cab74825388fa7e6c473102fb74d3bc7cbf76`. See [LICENSE](upstream/LICENSE).
CMake builds position-independent static archives with hidden symbols. No
third-party types are exposed in installed MPP headers.

| Library | Responsibility |
| --- | --- |
| libmpeg | TS demux and recording, segment input for HLS |
| libmov | MP4 and fragmented MP4 reading, fragmented recording |
| libmkv | Matroska reader |
| libflv | FLV tags, codec configuration and Annex-B conversion |
| librtmp | Publish and play handshake, commands, chunks and control messages |
| librtp | RTP packetization, depacketization, reordering and RTCP |
| librtsp | RTSP client, server, SDP, interleaving and media mux/demux |
| libhls | Media playlist parser |

MPP owns channel state, callbacks, binding, network sockets, RTSP track
selection, client queues, recording policy and file rotation. Its adapters live in
`mpi/demux/adapter` and `mpi/mux/adapter`. HTTP-FLV reads tags incrementally. HLS reads
unencrypted TS media playlists and feeds segments to libmpeg in blocks.
Both accept plain HTTP with Content-Length, chunked transfer or close-delimited
bodies. File and network outputs remain video-only.

MPP uses private source subsets of [ireader/sdk](https://github.com/ireader/sdk/tree/e84a3d1a91cacdd8dedbbc931a2886b99bec4846)
for the HTTP client, URI parsing, authentication and utilities, and [ireader/avcodec](https://github.com/ireader/avcodec/tree/f5637e6dfec3291f5bd697c092da91586c4faba8)
for SPS dimensions, bitstream filters and packet ownership. Their licenses are in upstream/ireader.

## Local changes to upstream

* librtsp supports fragmented replies, single-track PLAY without RTP-Info,
  SETUP authentication retry, session timeout, SDP frame rate and codec
  configuration access, and live SDP before the first keyframe. It handles
  zero PTS and empty reply bodies. librtp signals the end of a marked packet
  after reordering so the filter can output the last access unit immediately.
* ireader/avcodec accumulates bit fields in an unsigned 64-bit value.

* libmov preserves microsecond PTS/DTS in the internal read callback, reports
  track FPS, rejects zero timescales, chooses preceding sync samples, avoids
  null zero-length copies and records sync flags for multi-GOP fragments.
* libmkv releases parsed metadata, guards optional callbacks and invalid tracks,
  reports FPS and selects preceding cues.
* libflv preserves prefix SEI ordering and H.264 start-code lengths used by
  the MPP MKV regression. The AAC parser passes its bit-reader pointer directly.
* librtmp uses memcpy for handshake words at unaligned offsets. Its optional
  stream-path mode preserves nested stream names and encoded query values.
* ireader/sdk validates ports and IPv6 brackets. The HTTP client uses MPP's
  blocking transport, handles split headers and close-delimited responses,
  propagates read and allocation errors and requires explicit redirect handling.

When refreshing the source snapshot, reapply these changes and run the
[media regression tests](../../test/readme.md).
