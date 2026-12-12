# mxl-srt-gateway — Specification

Status: Draft v0.3 (for implementation by Claude Code or Cursor in a new, empty repository)

Changelog: v0.3 — caller and listener mode required for both directions, with a mode table and tests (§5.0). v0.2 — multichannel audio in both directions made a v1 requirement (§5.5, §6.2); SRT sources from internal WAN **and** the internet through the corporate firewall, with the security rules that follow (§5.7, §10); candidate list updated (§13).
Repository: `LeeO86/mxl-srt-gateway` (name can still change)
Aligns with: `LeeO86/mxl-decklink`, `LeeO86/mxl-st2110-gateway`, `LeeO86/mxl-fabrics-agent`,
`LeeO86/mxl-multiviewer`, `LeeO86/mxl-webrtc-monitor`, the (private) platform repository

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119.

---

## 1. Purpose and scope

`mxl-srt-gateway` bridges compressed SRT contribution streams and uncompressed MXL
flows, in both directions, on one host:

- **Ingest (SRT → MXL):** receive an MPEG-TS over SRT, decode (NVDEC or CPU),
  **adapt the video to the configured target format** (deinterlace, interlace,
  scale, frame-rate convert, colour convert), frame-synchronise to TAI, and write
  MXL `video/v210` and `audio/float32` flows.
- **Egress (MXL → SRT):** read MXL video and audio flows, optionally convert the
  format, encode (NVENC or CPU), multiplex into MPEG-TS and send over SRT.

One container serves several **channels**; each channel is either ingest or egress.

Design principles:

1. **MXL side is standard NMOS.** Ingest channels are BCP-007-03 MXL senders,
   egress channels are BCP-007-03 MXL receivers; both are routed by the platform's
   crosspoint like every other media function.
2. **The MXL timeline is TAI.** SRT sources are not locked to the facility clock.
   Ingest therefore always runs a frame synchroniser: video repeats/drops frames,
   audio follows the video timeline, resampled with drift compensation. The MXL
   output never stalls and never runs ahead of TAI.
3. **Compressed edge, own timing core.** Demux, decode, encode and mux use the
   FFmpeg libraries (libavformat, libavcodec, libavfilter, libswresample), SRT uses
   libsrt directly. Timing, frame sync and MXL I/O are own C++ code, not driven by
   a library clock. GStreamer is not used.
4. **GPU when available, CPU always possible.** NVDEC/NVENC and CUDA filters when
   an NVIDIA GPU is present; complete CPU fallback in the same image.
5. **Conventions of the sibling repos**: config model, admin UI, `/metrics`, exit
   codes, CI, Compose and Kubernetes, uid 1000, MXL root `/Volumes/mxl`.

Out of scope for v1 (see §13 for the candidates): SRT socket groups/bonding,
SCTE-35, subtitles/teletext, HDR, ST 2110, RTMP/RIST/WebRTC, recording.

---

## 2. Architecture

```
 INGEST channel
 libsrt (caller/listener) ─► TS demux (libavformat, custom AVIO)
   ─► video decode (NVDEC | CPU) ─► format adapter (CUDA | CPU filters)
   ─► audio decode ─► resampler (drift compensation) ─► audio queue (aligned to
      video PTS) ─► channel map
   ─► frame synchroniser (TAI clock) ─► MXL writers (v210, float32)

 EGRESS channel
 MXL readers (v210, float32, TAI-aligned)
   ─► optional format adapter ─► video encode (NVENC | CPU)
   ─► audio map ─► audio encode
   ─► TS mux (libavformat, custom AVIO) ─► libsrt (caller/listener)

 per process: nmos-cpp node, web server (UI, REST, WebSocket), /metrics
```

- One thread group per channel; a failing channel never affects another.
- The libsrt socket is owned by the channel; libavformat reads/writes through a
  custom AVIO context, so SRT statistics and options are fully under our control.

---

## 3. Technology and build

- C++20, CMake ≥ 3.24, Ninja; GCC ≥ 12 or Clang ≥ 16.
- MXL `dmf-mxl/mxl` `main` at `ce5ac2b` (event flows for encoded media; one build
  variable), `-DMXL_ENABLE_FABRICS_OFI=OFF`.
- nmos-cpp at the commit used by mxl-decklink / mxl-fabrics-agent / mxl-multiviewer.
- libsrt 1.5.x (exact version pinned), built with encryption (OpenSSL).
- FFmpeg 7.x libraries (exact version pinned), built in the image with: libsrt not
  required (we use libsrt directly), nvcodec headers (NVDEC/NVENC via
  `ffnvcodec`), CUDA filters if available (`scale_cuda`, `bwdif_cuda` or
  `yadif_cuda`), libx264, libx265 (optional), libsoxr (unused since 1.3.1: the
  ingest resamples with libswresample's own engine, see 5.4). Record the
  configure line in `IMPLEMENTATION_PLAN.md`. Licensing: an image containing
  libx264/libx265 is GPL; document that in the README and `THIRD_PARTY_NOTICES.md`.
- CUDA runtime linked statically, as in mxl-multiviewer; the image MUST start on a
  host without a GPU and fall back to CPU.
- Web UI: Vue 3 SPA embedded in the binary, no CDN.
- Tests: doctest (vendored), shell integration tests.
- Follow the real APIs of the pinned libraries; record every deviation.

Repository layout as the siblings (`.github/workflows`, `cmake`, `deploy`,
`docker`, `src`, `tests`, `third_party`, `web`, `AGENTS.md`,
`IMPLEMENTATION_PLAN.md`, `README.md`, `SPECIFICATION.md`, `LICENSE`).

---

## 4. NMOS

- One nmos-cpp Node, one Device ("MXL SRT Gateway"); deterministic UUIDv5 IDs from
  `NMOS_SEED` and the channel/essence index.
- **Ingest channel** → per essence an MXL sender with IS-04 Source and Flow:
  one video sender, one audio sender per audio output flow (see §5.5). Group hint
  `urn:x-nmos:tag:grouphint/v1.0` = `<channel label>:Video` / `:Audio <n>`.
  Active params point at this process's own output domain and flow IDs.
  A change of the **target format** mints a new flow ID and updates the IS-04 Flow
  and the sender's active `mxl_flow_id` (like mxl-decklink). A change of the
  **source** format does **not** change the flow, because the adapter keeps the
  output at the target format.
- **Egress channel** → one video receiver and one audio receiver (grouped).
  Activation is accepted even if the domain or flow is not on disk yet (`waiting`,
  retry with backoff); the IS-04 `subscription` is updated on every activation.
- The SRT side is configured through the UI/REST API, not NMOS, in v1. (NMOS
  control of the SRT side is a candidate feature, §13.)
- Static registry (`NMOS_REGISTRY_ADDRESS`/`_PORT`), DNS-SD off by default.
- The node advertises an address reachable from the registry and crosspoint (pod
  IP on the pod network; host IP with host networking).

---

## 5. Ingest (SRT → MXL)

### 5.0 SRT connection modes (both directions)

Every channel, ingest and egress, MUST support both **caller** and **listener**
mode, selectable per channel in the UI, REST API and config file, and changeable at
runtime (only that channel reconnects). Rendezvous mode is optional.

| Direction | Caller | Listener | Default |
| --- | --- | --- | --- |
| Ingest (SRT → MXL) | gateway connects to a remote SRT sender/listener and pulls the stream | gateway waits on a local UDP port for a remote caller to push | listener |
| Egress (MXL → SRT) | gateway connects to a remote SRT listener and pushes the stream | gateway waits on a local UDP port for a remote caller to pull | caller |

- Caller settings: remote host/IP and port, optional local bind address/port,
  `streamid` to send, connect timeout, reconnect backoff (1 s → 10 s).
- Listener settings: local bind address (default: the node IP), port from
  `SRT_PORT_RANGE`, accepted `streamid` values, maximum one connected peer per
  channel (a second peer is rejected and logged).
- Both modes share latency, encryption, bandwidth and payload options, the
  statistics, and the access rules of §5.7; the UI shows the connected peer's
  address in both modes.
- Integration tests cover all four combinations (ingest caller/listener, egress
  caller/listener).

### 5.1 SRT input

- Modes: **listener** (default) and **caller** (§5.0); rendezvous optional.
- Options per channel: port / remote host:port, `latency_ms` (default 200),
  passphrase and key length (AES-128/192/256), `streamid` (caller: sent; listener:
  accepted values configurable), max bandwidth / overhead, payload size 1316.
- Listener accepts one connection per channel; a second caller is rejected and
  logged (`second_peer`). On an ingest listener, when the connected peer has
  sent nothing for 1 s and another caller waits, that caller is accepted and
  checked (passphrase, `peer_allow`, `accepted_streamids`, rate limit) and, only
  if it passes, replaces the peer (`srt_peer_replaced`); otherwise it is rejected
  as `second_peer` (the failed check in the log line's `check`) and the peer
  stays. A sender killed without an SRT shutdown is
  only noticed after SRT's 5 s idle timeout. While the peer has been silent for
  less than 1 s a waiting caller is left queued, not rejected. An egress
  listener does not replace its peer; it can serve several callers (§6.3).
- Reconnect: caller retries with backoff (1 s → 10 s); listener keeps listening.
  Every new connection is a new stream for the ingest: the bytes left from the
  old one are dropped and the demuxer and decoders start again
  (`srt_stream_restart`, `reason` `reconnect`), so new PIDs, a new PTS/PCR base
  or another format are probed from scratch. A failover or failback does the
  same (`reason` `switch`) and drops what the other link queued while it was not
  read. A stream that cannot be opened is retried and logged
  (`ingest_probe_failed`, at most every 5 s). A lost link logs `srt_disconnected`
  and its SRT statistics (rate, RTT, buffer) read 0 until it is back.
- Optional backup input: a second SRT source (listener port or caller URL);
  automatic switch on loss of the main input after `failover_ms`, switch back
  after `failback_ms` of stable main signal (or manual). SRT socket groups are not
  used in v1.

### 5.2 Demux and decode

- MPEG-TS; program selection: first program (default), by program number, or by
  service name; video PID and audio PIDs selectable (default: first video, all
  audio).
- Video codecs: H.264, HEVC, MPEG-2 (NVDEC or CPU); AV1 if the GPU supports it.
  4:2:0 and 4:2:2, 8- and 10-bit (NVDEC may not support 4:2:2 for all codecs —
  fall back to CPU decode for that stream and report it).
- Audio codecs: AAC (LC, HE), MP2, AC-3/E-AC-3 (decoder availability as built),
  SMPTE 302M (PCM), Opus.
- Decoder selection `DECODER=auto|nvdec|cpu`; per channel the chosen decoder is
  shown in status and metrics.
- GPU copies (Livemotion, `GPU_FLOWS=auto|off`, `GPU_FLOWS_HOST=on-demand|always`):
  with NVDEC the v210 picture of each grain is written into the video flow's GPU
  copy (mxl-gpu 0.2, native writer, 16 slots, more when a reader asks) and the host
  grain only while a reader wants it (core MXL `lastReadTime` within 200 ms, or a
  GPU reader that fell back), else it is committed `MXL_GRAIN_FLAG_INVALID`. The
  bytes are those of the NVDEC path without GPU copies. Without NVDEC, libmxl-gpu
  or CUDA, or with `off`, the ingest writes its host flow as before (README, "GPU
  copies").
- `mxl-encoder` reads GPU copies (Livemotion, 1.5.1-lm.6, its `GPU_FLOWS=auto|off`
  from the environment): when its video encodes on NVENC with CUDA frames at the
  source's raster (progressive, no scaling), each grain is converted from the
  copy's slot on NVENC's GPU straight into the NV12 frame (wait until the tick's
  deadline, convert, synchronize, `mxlGpuReaderCheckGrain`); any miss reads the
  host grain for that frame and asks for host grains (`mxlGpuReaderWantHost`)
  until 2 s pass without a miss. It holds no host demand while the copy serves,
  so a GPU-only source read only by encoders stays GPU-only (README,
  "mxl-encoder", "GPU copies").
- `mxl-encoder` updates without interruption (Livemotion, 1.5.1-lm.7; lm-mxl-stack
  `docs/function-handover.md`, the vendored mxl-handover C++ header v0.3.0): started
  with `LM_HANDOVER=standby` while another process of the instance runs (it holds the
  presence lock `STATE_DIR/.mxl-handover.lock`, taken first thing and held for the
  whole run, from 1.5.1-lm.8; or writes any flow in the output domain), it opens them,
  writes, registers and saves nothing, refuses control and encodes nothing until it
  loads the running one's snapshot (the document and the receivers' IS-05
  activations); then it encodes without writing (warm). At grain `at` the old one
  writes the AUs of the frames below `at`, the new one those from `at` (an audio AU by
  the grain its PTS falls in; audio framed at multiples of the codec's frame size from
  the TAI epoch, so both sides' AUs coincide). The new side's first frame is an IDR
  with its parameter sets; with B-frames the old side's last frame is a P. Each flow's
  first new AU waits (500 ms at most) until the old side committed its last one and
  continues its sequence numbers without the discontinuity flag: readers see one
  stream (README, "mxl-encoder", "Updates without interruption").

### 5.3 Target format and adaptation

Each ingest channel has a **target format** that defines the MXL output flow:
raster (1920×1080, 1280×720, 3840×2160), scan (progressive/interlaced), rate
(23.98, 24, 25, 29.97, 30, 50, 59.94, 60 frames or 1080i at 25 and 29.97 frames),
colour BT.709 (v1; SDR only). The output is always the target, whatever arrives.

Interlaced video and its ANC follow the shared MXL interlaced convention:
https://github.com/LeeO86/mxl-multiviewer/blob/main/docs/mxl-interlaced.md

| Source → Target | Processing |
| --- | --- |
| interlaced → progressive, same field rate (e.g. 1080i50 → 1080p50) | field-rate deinterlace (bwdif, one frame per field) |
| interlaced → progressive, frame rate (e.g. 1080i50 → 1080p25) | frame-rate deinterlace (bwdif, one frame per frame) |
| progressive → interlaced (e.g. 1080p50 → 1080i50) | interlace (two frames → one frame, top field first; field order configurable) |
| progressive 25 → interlaced 25 (1080p25 → 1080i50) | PsF-style: both fields from the same frame |
| raster change | scale (bicubic/lanczos on CPU, `scale_cuda` on GPU), aspect preserved with pillar-/letterbox or fill (configurable) |
| SD (BT.601) → HD | colour matrix conversion to BT.709 |
| frame-rate change (e.g. 59.94 → 50) | handled by the frame synchroniser (repeat/drop); no motion interpolation in v1 |
| interlaced → interlaced, different field order | field shift, configurable |
| anamorphic SD | honour the source sample aspect ratio |

- Detection: field order, scan and aspect come from the stream; per channel an
  override (`source_scan=auto|progressive|tff|bff`) handles mis-flagged streams.
- Deinterlacer selection: `bwdif` (default), `yadif`, `weave` (none); on GPU the
  CUDA variant when available, else CPU.
- Conversion to v210 (10-bit 4:2:2) at the end of the adapter; 8-bit sources are
  expanded.

### 5.4 Frame synchroniser and timing

- The MXL writer runs on the TAI grain clock of the target rate: for each output
  grain index, it takes the newest adapted frame whose (source-time-mapped)
  presentation time is ≤ output time − `sync_latency_ms` (default 120 ms,
  0–2000). The adapted frames wait for it in a queue that holds
  `sync_latency_ms` + 100 ms of them (at least 8).
- Source timestamps are mapped to the local timeline with an offset that follows
  the earliest frames: the minimum of TAI − PTS (when a decoded frame is ready)
  over 50 frames. A window minimum within max(40 ms, `sync_latency_ms` / 2)
  moves it by at most 1 ms (a drifting source clock); two in a row beyond that
  (a jump in the source timestamps, a source that now arrives earlier or later
  for good) step it, and the queued audio moves by the same step at once. Frames
  that come late (a sender's bursts, a busy decoder) are what `sync_latency_ms`
  absorbs; they do not move the mapping. The synchroniser **repeats** a frame
  when the source is slow and **drops** one when it is fast. Repeat/drop events
  are counted (metrics) and spaced, not bursty.
- Audio is resampled to 48 kHz float32 (libswresample's own engine, 64-tap
  filters, always on, also 48 → 48 kHz; soxr has no drift compensation) and
  queued with its source timestamps. Before each grain, the writer lines the
  queue up with the video: the first queued sample plays at its mapped
  presentation time + `sync_latency_ms` + the phase the synchroniser shows the
  frames with: a frame is shown on the first grain at or after its mapped time
  + `sync_latency_ms`, so it waits a fixed part of a grain (0 to 1 grain, the
  mapping's phase against the grid), measured on each newly shown frame and
  smoothed over about 20 frames (a change beyond 5 ms is taken at once); half a
  grain until a frame was shown. (Up to 1.4.5 it was always half a grain: a
  steady AV error of up to half a grain, −5 ms on a 50p loop.) Without a
  video mapping it holds the queue at `sync_latency_ms`. It acts on the mean error over 25 grains:
  - at the start, it drops the older samples or inserts silence until the mean
    error is within 20 ms;
  - after that, the resampler plays the audio faster or slower by error / 2 s,
    at most 0.5 % (`swr_set_compensation`), so drift and the jitter of a decoder
    that falls behind are corrected without a click;
  - a mean error beyond `av_resync_ms` (per ingest channel, default 40,
    40–1000; a jump in the source timestamps, a long stall, a source restart)
    is stepped again at once, and the alignment starts over;
  - the audio is held as late as the latest audio of those grains arrived for
    its due time, plus 10 ms, at most 1 s: a rise is inserted at once and the video waits
    as long (up to 80 ms, the first track's hold); when less would do, the hold
    shrinks by at most 0.5 ms per 25 grains. A source that sends its audio in
    bursts later than `sync_latency_ms` (FFmpeg's MPEG-TS muxer) plays a little
    later, in lip sync, rather than with gaps. A rise or a fall of the hold by
    more than `av_resync_ms` is made only when two such windows in a row ask
    for it, then at once (the step removes the audio a dropped hold delayed):
    one late batch (the audio a sender's muxer kept back while its source
    restarted) is not held, and a hold no longer needed does not linger;
  - each of those steps once aligned, each hold rise beyond `av_resync_ms`, and
    each step of the video mapping is a resync: log `av_resync` (`channel`,
    `essence`, `track`, `jump_ms`, + later), metrics `av_resyncs_total` and
    `av_resync_jump_ms` (§9), channel status `av_resyncs`;
  - a step of the video mapping moves the queued audio with it; a step above
    1 s (a source restart, a timestamp jump) clears the audio queues instead.
    Every packet's PTS and DTS are unwrapped first (MPEG-TS: 33 bits at 90 kHz,
    a wrap every 26.5 h; FFmpeg undoes it only for a stream that started more
    than 60 s into the range), so the wrap is no step;
  - a gap in the source's audio timestamps (a sender that skipped grains, lost
    packets) is filled with silence where it is, so the queued audio keeps its
    times; audio that is missing is no reason to hold.
  Output is always at exactly the grain cadence (e.g. 960 samples per grain at
  50, 1601/1602 cadence at 59.94). `audio_drift_ppm` is the resampling
  correction of the first track (samples dropped + or inserted − per sample
  written, in ppm), averaged over about a minute; steps and the first 10 s
  after each (the error a step leaves) are not counted.
- Lip sync: video and audio share the same mapped timeline; a per-channel
  `audio_offset_ms` (−1000 to 1000, default 0; + plays the audio later)
  corrects source offsets: it moves the time the ingest lines the audio up
  with. Egress channels ignore it. Codec delays (encoder lookahead and
  B-frames, NVENC's frames in flight, decoder reordering, NVDEC's queue) are
  carried by the timestamps: they add latency, not an A/V offset, and are
  reported per channel as `codec_delay_ms`.
- A/V sync contract v1: `av: {video_delay_ms, audio_delay_ms}` (0 to 1000 each)
  stamps that path later: the synchroniser chooses the frame for the output
  time minus the video delay (whole frames, rounded up; the excess goes to the
  audio) and the audio is lined up that much later; a change moves the queued
  audio at once (silence inserted or its head dropped). Applied live
  (`GET /api/v1/av`, `PUT /api/v1/av/{id}`, or the channel document; `av` is
  not part of the restart signature). Egress channels have none.
- Loss of signal: hold the last frame for `hold_ms` (default 500), then black or
  slate (configurable, slate shows the channel label and "NO SIGNAL"); audio goes
  to silence. **The MXL flows keep running** at TAI; NMOS state does not change.
- Source format change during operation: the adapter reconfigures; the MXL flow
  stays the same (target format unchanged).

### 5.5 Multichannel audio (v1 requirement)

- Input: **all** audio PIDs of the selected program are decoded, each with its full
  channel layout: stereo, 5.1, 7.1 and multichannel AAC, AC-3/E-AC-3, SMPTE 302M
  (2/4/6/8 channels per PID; several 302M PIDs together for 16 channels), Opus.
  The UI lists every decoded track with codec, layout, language and live meters.
- Output: one or more `audio/float32` flows per channel (default one flow, 16
  channels, configurable 2–64).
- Routing matrix from decoded tracks/channels to output channels (UI matrix like
  mxl-decklink), with per-output gain (dB) and mute; unused outputs are silent.
- Downmix/upmix presets (5.1 → stereo, mono → stereo dual).
- Presets for typical layouts: "16 ch from 8 stereo PIDs", "5.1 + stereo",
  "302M 16 ch" (two 8-channel PIDs).
- A track that disappears from the stream leaves its mapped outputs silent and
  raises an alarm; it is picked up again automatically when it returns.

### 5.7 Access control for internet-facing listeners

SRT sources come from internal WAN sites **and** from the internet through the
corporate firewall. Therefore:

- Each channel has a `exposure` setting: `internal` (default) or `internet`.
- `internet` channels MUST use encryption (passphrase, AES-256 by default) and,
  in listener mode, a `streamid` allow-list; connections without matching
  passphrase/streamid are rejected and logged with peer IP and reason.
- Optional allow-list of peer IP ranges per channel.
- Connection attempts are rate-limited per peer; repeated failures are counted
  (metric) and logged.
- Passphrases are stored only in the config file (or a Kubernetes Secret), never
  returned by the API, and masked in logs.
- Recommendation documented in the README: prefer **caller** mode towards a
  remote listener when the far end allows it (only outbound UDP needed); use
  listener mode on the internet only with the firewall/NAT rule described in §10.

### 5.6 Ancillary

- Timecode: optional; if the stream carries SEI/GOP timecode it is shown in status
  only (no ANC output in v1).

---

## 6. Egress (MXL → SRT)

### 6.1 MXL input

- Video and audio receivers per §4; readers read the grain `read_offset_grains`
  (default 2) before the output grain's time, or the newest one when the source
  runs later (more on mirror domains), aligned via the MXL synchronisation group
  for video and audio. An interlaced flow holds one field per grain at twice the
  declared rate; the offset counts frames. Audio is read at the same offset:
  the output grain's samples, `read_offset_grains` source frames earlier.
  Each encoded audio frame is stamped with the time of its first sample.
- The stream's timestamps follow the output grain's TAI time. A loop that falls
  more than 4 grains behind continues at the current grain; the grains it
  skipped leave a gap in the video and audio timestamps, so the stream's clock
  stays TAI's.
- Missing flow → `waiting` with slate/silence encoded (the SRT output keeps
  running so the far end does not reconnect); no grains → `no_signal`, same
  behaviour.
- A source grain that is missing, invalid, or not committed by the frame's send
  deadline (half a grain after the output grain's tick; the audio waits until
  the next tick) repeats the last good frame; the slate is sent only when no
  good grain came for longer than `hold_ms` (default 500; 0: at once), and the
  first good grain after it is sent at once. Counted in
  `egress_repeated_frames_total` and `egress_slate_frames_total`; audio the
  flow does not have in time is silence (`egress_audio_silent_grains_total`).
- A re-created flow (the writer restarted: same flow id, new files) is opened
  again within about 1 s, without a channel restart: every 250 ms the egress
  checks the flow's `data` file against the device/inode it opened, and MXL's
  `MXL_ERR_FLOW_INVALID`, and reopens only the flow that changed. Video and
  audio are checked on their own. When the head of either has not moved for
  1 s (a flow re-created under the same inode, or a paused writer), both open
  flows are opened again, once per stall (again after the head moved). A
  missing flow is retried every 200 ms. Each activation (also of
  the same flow id) and each channel start opens the flows in a new MXL
  instance: MXL shares one reader per flow id within an instance, so a reader
  left open elsewhere would hand back the deleted files. Logs:
  `mxl_flow_open` (`reason` `activation`, `recreated`, `stalled`) and
  `mxl_flow_reopen`; metric `mxl_flow_reopens_total{channel,reason}` with
  `reason` `recreated` or `stalled`.

### 6.2 Format and encode

- Output format per channel: raster, scan, rate. Same adaptation matrix as §5.3,
  applied before encoding (e.g. MXL 1080i50 → 1080p50 for an H.264 progressive
  stream, or 2160p50 → 1080p50 for contribution).
- Video codecs: H.264 (default), HEVC. `ENCODER=auto|nvenc|cpu`. Settings: CBR
  bitrate (default 15 Mbit/s 1080p50), GOP length (default 1 s), B-frames
  (default 0 for low latency), profile/level, NVENC preset and tuning
  (`ll`/`ull`), x264 preset, `zerolatency` and thread count. Interlaced encoding only where the
  encoder supports it (detect at start; otherwise refuse that configuration with
  a clear error).
- Audio (multichannel, v1 requirement): up to **16 tracks**, each its own PID with
  a channel selection from the MXL audio flow and a layout: mono, stereo, 5.1, 7.1.
  Codecs: AAC-LC (default; 192 kbit/s per stereo pair, scaled for 5.1/7.1),
  MP2 (mono/stereo), AC-3 only if the encoder is available in the build,
  SMPTE 302M (PCM, transparent, 2/4/6/8 channels per PID — e.g. 16 channels as
  two 8-channel PIDs), Opus (only if the far end supports it in TS). Each
  encoder gets its own sample format (302M: 24 bit in 32-bit integers, MP2:
  16 bit; full scale, clipped); FFmpeg's experimental encoders (302M, its own
  Opus) are allowed. An encoder that does not open leaves its track out and logs
  `audio_encoder_failed`. In CBR mode the mux rate adds each encoder's own rate
  (302M: 48000 × channels × 28 bit/s).
- Per track: language code (ISO 639) and descriptor in the PMT, gain, mute.
- Presets mirror §5.5 ("8 × stereo AAC", "16 ch 302M", "5.1 + stereo").

### 6.3 TS mux and SRT output

- MPEG-TS with configurable service name/provider, program number, PIDs, PCR
  interval (default 40 ms), mux mode CBR (with null padding, default) or VBR.
- SRT modes caller (default) and listener (§5.0); same options as §5.1. Optional second
  destination (duplicate output to a backup receiver).
- Reconnect handling: caller retries with backoff; the encoder keeps running so a
  reconnect starts at the next IDR within one GOP.
- **Several callers on one listener** (`srt.max_callers`, 1–64, default 1;
  Livemotion 1.5.1-lm.10). Each caller gets the same TS from the moment it
  connects; the raw egress makes its next frame an IDR for it. The mux hands each
  TS chunk to the fan-out, which copies it into one queue per caller and never
  waits on SRT; a sender thread per caller drains its queue. A caller whose
  oldest chunk is older than 2 × `latency_ms` (at least 1 s; 64 MiB at most) is
  dropped (`srt_caller_dropped`, `behind`), one whose link breaks or that hangs up
  as `lost`; the others are not touched. While `max_callers` are connected a
  further caller that passes the access checks (§5.7) is turned away
  (`srt_rejected`, `max_callers`). Each caller is capped at the stream's rate plus
  `overhead` % (`SRTO_MAXBW` 0 with `SRTO_OHEADBW`; 1.5.1-lm.11) unless
  `max_bandwidth` is set: SRT's default leaves retransmissions to a caller on a
  bad link unlimited. The fan-out sits where the TS leaves the mux,
  so every egress source has it. Above 1 only for an egress listener. With 1: one
  peer, a second is turned away as `second_peer`. Status `srt.callers` and
  per-caller metrics (§9).

### 6.6 RTMP output (Livemotion, 1.5.1-lm.9)

- An egress channel with `rtmp.url` (`rtmp://` or `rtmps://`, the stream key in
  `rtmp.stream_key`, appended as the last path element) publishes FLV to that server instead
  of MPEG-TS over SRT. Only with `egress.source` `coded`: video H.264 or HEVC (enhanced RTMP),
  audio the first AAC stream of `egress.streams` (one track). No backup link.
- A connection starts at a video IDR (its parameter sets are the decoder configuration
  record), timestamps from 0 ms; AAC frames go without their ADTS header, the
  AudioSpecificConfig from it. Connect and each write time out (10 s, 5 s); a failure is
  retried after 1 s, doubling to 10 s. Stream key: a secret (§7).
- `rtmp.mode` `listener` (1.5.1-lm.12): the channel listens on `rtmp.local_port` (TCP, inside
  `SRT_PORT_RANGE`, unique among listeners) at `/live/<stream_key>` and serves one player at a
  time, from its next IDR. The stream key is required; a player with another stream name is
  refused (patched FFmpeg). No RTMPS listener.

### 6.7 RTMP input (Livemotion, 1.5.1-lm.12)

- An ingest channel with `rtmp` reads FLV over RTMP instead of MPEG-TS over SRT; the demuxer
  probes it and decoding, frame sync and flows are as for SRT (§5). `caller` plays
  `url/stream_key` (reconnect after 1 s doubling to 10 s); `listener` takes one publisher at
  `rtmp://<host>:<local_port>/live/<stream_key>` (stream key required, other stream names
  refused). A new connection restarts the demuxer; 5 s without data ends a connection. A
  listener waits 30 s for a peer and listens again. No backup link.

---

## 7. Web UI and API

- **Dashboard:** per channel: direction, state (`idle`, `connecting`, `waiting`,
  `no_signal`, `running`, `error`), SRT peer, SRT statistics (RTT, packet loss,
  retransmits, dropped, buffer, bitrate), detected source format, target format,
  decoder/encoder in use (`video_codec_hw`: `nvdec`, `nvenc` or `none`),
  frame-sync repeats/drops, audio drift, audio meters
  (WebSocket), JPEG thumbnail of the current frame (low rate).
- **Channels:** create/edit/delete ingest and egress channels with all settings
  above; changes apply per channel at runtime (only that channel restarts).
- **Audio:** the matrix (ingest) or the tracks (egress) per channel.
- **NMOS & MXL:** node info, registration, senders/receivers with active
  parameters, the MXL domains and flows on the host (egress source picker).
- **Status:** health, versions, process, per-channel counters.
- **Settings:** effective configuration with origins; the owned settings editable
  (§8.1); export/import of what the gateway owns, `KEY=value` export.
- REST under `/api/v1/…` (channels CRUD, status, statistics, config, info,
  domains), WebSocket `/api/v1/events`; `/livez`, `/readyz`, `/statusz`,
  `/metrics` on `WEB_PORT`.
- Unauthenticated by design (lab network), like the siblings; SRT passphrases are
  write-only in the UI and returned by the API only on an explicit `?secrets=1`
  (`GET /channels/:id/peer-url`: the far end's `srt://` URL). The config export
  never has them (§8.1).
- Each channel's status has `peer_url` (the `srt://` URL the far end opens, without
  the passphrase), `connect_failures`, `last_failure` and `last_failure_at` (UTC) of
  its main link (README, "Caller failures and the peer URL").

### 7.1 Widgets (1.4.0, operator screens)

The contract of mxl-webrtc-monitor 1.3.0, mxl-replay 1.4.0 and mxl-color-corrector 1.1.0.

- `GET /widgets` answers `[{id, title, params, min_size: {w, h}, version}]` (`params` a
  JSON schema of the query). It carries `Access-Control-Allow-Origin` for an `Origin`
  that `WIDGET_FRAME_ANCESTORS` lists (or `*`), and `Vary: Origin`; GET only (405 otherwise).
- `channel-status` (`channel`, required: the id of a configured channel, listed as the
  schema's `enum`; `min_size` 360×200): one channel's name, direction and state; listening
  (listener), calling (caller) or rendezvous until a peer is connected, then the peer;
  backup input or second destination on air; source and target format; rate, RTT, lost
  and retransmitted packets, configured SRT latency, SRT buffer, dropped packets; the MXL
  audio meters (ingest); the error and alarms; Start/Stop, which sets the channel's
  `enabled` (Stop asks once more within 3 s).
- `GET /widget/channel-status?channel=<id>[&theme=dark|light|transparent]` is the embedded
  page with only that widget, no app chrome, on the gateway's own API (same origin,
  WebSocket `/api/v1/events` included). An invalid parameter answers 400, an unknown widget
  404. These routes carry `Content-Security-Policy: frame-ancestors <WIDGET_FRAME_ANCESTORS>`
  and no `X-Frame-Options`.
- The page posts `{type: "widget-ready"}` once it shows the channel, and
  `{type: "widget-size", w, h}` then and on every resize, to `window.parent`.
- No video preview: the pictures are JPEG thumbnails, so the platform's preview contract
  (`PREVIEW_*`) does not apply.

---

## 8. Configuration

Environment over the stored settings (`STATE_DIR/settings.json`, or the JSON
config file `SRTGW_CONFIG_FILE`) over defaults; invalid configuration exits 78;
changes that need a restart are flagged `restart_required`.

| Key | Default | Meaning |
| --- | --- | --- |
| `HOST_ID` | hostname | default `NMOS_SEED` prefix. Not used as an announced address |
| `MXL_DOMAIN_SCAN_PATH` | `/Volumes/mxl` | parent of domain directories, mirrors included |
| `MXL_OUTPUT_DOMAIN_DIR` | `/Volumes/mxl/srtgw-<seed-short>` | own output domain, created if missing |
| `MXL_OUTPUT_DOMAIN_ID` | UUIDv5 from the seed | stable domain id. A different id already in `domain_def.json` is not overwritten |
| `MXL_HISTORY_DURATION_MS` | `1000` | history duration when this process creates `options.json`. `SRTGW_HISTORY_DURATION_NS` is the previous name |
| `MXL_CLEANUP_ON_EXIT` | `false` | SIGTERM deletes only this output domain directory |

The supervisor garbage-collects the output domain every 400 ms (`mxlGarbageCollectFlows`:
flows no writer holds). It never runs while a flow writer is being created: a flow left by
a killed run (same id, unlocked) is reopened by its new writer, and a collection between
the writer finding it and locking it would delete it under the writer.
| `STATE_DIR` | `/config` | `settings.json`, `channel-state.json` (§8.1) and IS-05 `routes.json` |
| `SHUTDOWN_TIMEOUT_S` | `10` | SIGTERM budget. Exit code is 143. All channels are asked to stop at once and end in parallel (no blocking wait: backoffs and SRT connects wake within 20 ms), well within it (`tests/integration/stop.sh`: under 1 s with 3 egress and 3 ingest channels) |
| `DECODER` / `ENCODER` | `auto` | `auto`, `nvdec`/`nvenc`, `cpu` |
| `GPU_FLOWS` | `auto` | `auto`: an NVDEC ingest writes its video into the flow's GPU copy (§5.2); `off`: host flow only |
| `GPU_FLOWS_HOST` | `on-demand` | host grains of a GPU copy: `on-demand` or `always` |
| `SRT_PORT_RANGE` | `9000-9099` | allowed listener ports |
| `NMOS_REGISTRY_ADDRESS` / `NMOS_REGISTRY_PORT` | empty / 3210 | Registration API |
| `NMOS_QUERY_ADDRESS` / `NMOS_QUERY_PORT` | registry address / registry port + 1 | Query API. `/readyz` requires the node to be listed there when a registry is set |
| `NMOS_DNS_SD` | false | off disables browse and mDNS advertisement |
| `NMOS_PORT` | 3272 | Node API. WebSocket is this port + 1 |
| `NMOS_SEED` | `HOST_ID-srtgw` | UUIDv5 for node, device, flows, senders, receivers, domain id |
| `NMOS_LABEL` | unset | node and device label. Unset keeps the previous labels |
| `NMOS_TAGS` | empty | JSON object of tag to string array, on the node and device |
| `NMOS_HOST_ADDRESS` | first non-loopback IPv4 | announced address. `SRTGW_PUBLIC_IP` is the same setting |
| `SRT_PEER_URL_HOST` | empty | host name or IP in `peer_url` instead of `local_address` and the announced address (§9). Only the peer URL uses it |
| `WEB_PORT` | 8120 | UI, REST, health, metrics, widgets |
| `WIDGET_FRAME_ANCESTORS` | `'self'` | CSP `frame-ancestors` of the widget pages (§7.1). `;`, `,` or control characters are invalid |
| `LOG_LEVEL` | `info` | JSON logs |

Defaults do not collide with the sibling defaults under host networking.

### 8.1 Ownership, persistence, export and import (1.5.1-lm.5)

Every setting has one owner and is stored only there.

| What | Owner | Stored |
| --- | --- | --- |
| `DECODER`, `ENCODER`, `GPU_FLOWS`, `GPU_FLOWS_HOST`, `LOG_LEVEL` | the gateway | `STATE_DIR/settings.json` (only the ones set) |
| audio matrix per channel (`PUT /channels/:id/matrix`: ingest `audio_outputs`, egress `egress.audio_tracks`) | the gateway | `STATE_DIR/channel-state.json`, by channel id |
| every other setting of the table (host, ports, NMOS identity, MXL domain, `STATE_DIR`, history, shutdown, widget origins, peer URL host) | the host / deployment | the environment |
| the channel list and the channel documents | the channel API's client (Livemotion's orchestrator) | not stored by the gateway (`SRTGW_CHANNELS_JSON` seeds them at start) |
| A/V delays (`/api/v1/av`) | the A/V sync client | not stored (re-pushed) |

- `PUT /api/v1/config` takes the changed keys; `null` resets one (the key
  leaves the file). Without a config file a key that is not owned is a 400
  with `fields: {KEY: why}`; with one, every key. An unknown key, and a key the
  environment sets (value or `null`), is a 400 either way. A value stored
  before the environment set it is not used and is dropped on the next write.
  At start a stored value this version does not take, an unreadable file, or a
  channel state entry that does not apply falls back to the default (logged);
  the gateway still starts. Files are written atomically (temporary file, fsync, rename).
- `GET /api/v1/config` lists every effective value with `origin`
  (`env`, `file` for a stored one, `default`), `restart_required`, `owned`
  (the keys above) and `settings_file`.
- `GET /api/v1/config/export` → `{"format": "mxl-srt-gateway", "version": 2,
  "settings": {stored owned settings}, "channel_state": {"<id>": {"audio_outputs"
  | "egress": {"audio_tracks"}}}}`. No channels, secrets or host values.
- `POST /api/v1/config/import` replaces the stored owned settings (a missing
  one is reset; one the environment sets here, or a value it cannot take, is
  skipped) and, when it has a `channel_state` object, replaces the channel
  state as a whole: each entry on its own (one that does not apply is skipped:
  that channel's matrix is dropped and it goes back to its own audio), an unknown id is kept and applies when
  that channel is created (with a config file it is skipped), and a channel
  whose matrix is not in the import goes back, live, to its own document's
  audio or the defaults. Nothing else:
  channel definitions, host and environment settings in the document are
  skipped and named in `warnings`. Exports of 1.5.1-lm.1 to lm.4 (all
  settings at the top level, `origin`, `channels`) import without error: owned
  settings with `origin: file` and a value other than the default are taken
  (lm.1–lm.4 marked everything an import carried as `file`), the rest is a warning. The own
  export imports as a no-op; `restart_required` only when `DECODER`,
  `ENCODER`, `GPU_FLOWS` or `GPU_FLOWS_HOST` changed.
- A channel created with an id that has stored audio gets it; a channel
  document (a `PUT`, or `SRTGW_CHANNELS_JSON` at start) that sets audio itself (`audio_outputs`, `audio_preset`,
  `egress.audio_tracks`, `egress.audio_preset`) replaces it; `DELETE` drops it.
- `SRTGW_CONFIG_FILE` (standalone) replaces both files: it holds the set
  settings, the channels (with passphrases) and `channel_state`, written on
  every change, as before. Export and import are the same as without it; the
  file is the backup of the channels.

---

## 9. Metrics (prefix `mxl_srt_gateway_`)

Per channel: `channel_state`, `srt_rtt_ms`, `srt_pkt_loss_total`,
`srt_pkt_retrans_total`, `srt_pkt_drop_total`, `srt_bitrate_bps`,
`srt_buffer_ms`, `srt_connected`, `video_frames_out_total`, `framesync_repeats_total`,
`framesync_drops_total`, `audio_drift_ppm`, `audio_fifo_ms`, `decode_errors_total`,
`decode_fps`, `encode_fps`, `codec_delay_ms` (video codec delay, smoothed:
ingest from a packet's arrival to its picture, egress from a frame into the
encoder to its packet), `encode_latency_seconds` (histogram), `codec_info`
(info gauge with decoder/encoder, source and target format), `failover_active`,
`mxl_flow_reopens_total` (label `reason` `recreated` or `stalled`: egress
readers opened again because their flow was re-created or its head stalled,
§6.1), `av_resyncs_total` and `av_resync_jump_ms` (label `essence` `video` or
`audio`: ingest re-anchors, §5.4, and the last one's size in ms), `av_delay_ms`
(label `essence`: the applied A/V delays of an ingest, §5.4),
`egress_repeated_frames_total`, `egress_slate_frames_total` and
`egress_audio_silent_grains_total` (§6.1), `srt_connect_failures_total` (failed
connect attempts of a caller or rendezvous main link), the GPU copy of an
ingest's video flow (§5.2): `gpu_flow_active`, `gpu_flow_grains_total`,
`gpu_flow_host_grains_total` (label `written` `true` or `false`),
`gpu_flow_slots`, `gpu_flow_grows_total`, `gpu_flow_ms` (label `step`
`convert`, `copy`, `host`), an egress listener's callers (§6.3): `srt_callers`,
`srt_max_callers`, `srt_callers_accepted_total`, `srt_callers_rejected_full_total`,
`srt_callers_dropped_total` (label `reason` `behind` or `lost`) and per caller
(label `caller` = `<ip>:<port>`) `srt_caller_rtt_ms`, `srt_caller_pkt_loss_total`,
`srt_caller_pkt_retrans_total`, `srt_caller_pkt_drop_total`,
`srt_caller_bitrate_bps`, `srt_caller_buffer_ms`, `srt_caller_queue_ms`,
`srt_caller_connected_seconds`, plus process. An egress's `srt_pkt_loss_total`,
`srt_pkt_drop_total` and `srt_buffer_ms` are the sender's (1.5.1-lm.10). No GPU gauges (removed in 1.4.2): each read ran `nvidia-smi`,
which adds load on the GPU's management processor (GSP); the node's DCGM
exporter has GPU memory, NVENC/NVDEC utilisation, temperature and clocks.
Each open of a video decoder or encoder logs `codec_opened` with `channel`,
`direction`, `codec`, `hw` (`nvdec`, `nvenc`, `none`) and `fallback` (why the
NVIDIA codec was wanted but not used: `no_nvdec_decoder`, `no_nvenc_encoder`,
`cuda_unavailable`, `open_failed`; empty otherwise).
Grafana dashboard in `deploy/grafana/`.

---

## 10. Deployment

- **Pod network by default** (platform rule): MXL root `hostPath`, uid 1000,
  optional `nvidia.com/gpu` with `runtimeClassName: nvidia`.
- SRT listener ports: exposed per channel as UDP `hostPort` (or a NodePort range)
  on the node's management/WAN-facing IP; the UI shows the address and port a
  remote caller must use (`SRTGW_PUBLIC_IP` from `status.hostIP` via downward API).
  Caller mode needs only outbound UDP. Document the firewall requirement: SRT is
  UDP and does not pass the corporate HTTP proxy.
- Internet exposure: the README and `docs/network.md` describe what the network
  team must provide per `internet` listener channel — a NAT/firewall rule from a
  public address and UDP port to the node IP and listener port, limited to known
  peer ranges where possible — and for `internet` caller channels the outbound UDP
  rule to the remote listener. The gateway exposes, per channel, the exact
  public/internal address and port as a ready-to-copy request in the UI.
- Internet and internal channels can run in the same container; for stricter
  separation, run a second instance on a dedicated node or interface (documented).
- Compose demo: nmos-cpp registry; the gateway with one egress channel reading a
  test flow (mxl-test-player or mxl-decklink mock) and sending SRT to a second
  instance's ingest listener on the same host (loopback), whose MXL output is
  routed to mxl-webrtc-monitor. Host-network Compose file for real hosts.
- Kubernetes Deployment (and GPU variant) that `mxl-poc-platform` can vendor;
  ServiceMonitor; ConfigMap; PVC or hostPath for `/config`.
- CI as siblings: build, unit and integration tests (CPU paths), GHCR image
  `ghcr.io/leeo86/mxl-srt-gateway`, tags `vX.Y.Z`/`X.Y`/`X`/`latest`,
  `nightly-dev`, `git-<sha>`; label `io.dmf.mxl.revision`.
- Exit codes: 0, 75, 78, 143 as siblings.

---

## 11. Testing

- Unit: adaptation decision table (§5.3) for every source/target pair; frame
  synchroniser repeat/drop decisions with synthetic clocks (slow, fast, jittery
  sources); audio cadence at 59.94; channel mapping and gain; config precedence;
  ID derivation.
- Integration (CPU, CI):
  1. FFmpeg CLI generates a 1080i50 H.264 + AAC TS with test pattern and sends it
     over SRT to an ingest channel with target 1080p50; check the MXL flow is
     1080p50, frame count matches TAI over 60 s, field-order test pattern
     deinterlaces correctly (pixel checks), audio cadence exact.
  2. Source at 59.94 into a 50p target: repeats/drops within expected counts, no
     MXL gaps.
  3. Kill the SRT source: MXL output continues with hold → slate; reconnect resumes
     (`tests/integration/reconnect.sh`: caller and listener ingest, the source
     restarts with a new PTS base, other PIDs, HEVC, another format, and from
     another source port; a failover to the backup link; a caller with the
     wrong `streamid` does not replace a silent peer; video decodes and audio
     is back within a few seconds).
  4. Egress from an MXL test flow to SRT, received by FFmpeg/`srt-live-transmit`;
     verify codec, resolution, bitrate, PCR interval.
  5. Multichannel: a TS with 8 stereo AAC PIDs and one with two 8-channel 302M
     PIDs map to a 16-channel MXL flow with correct channel order (per-channel
     tone frequencies); egress back to 8 × stereo AAC and 16 ch 302M, verified
     with FFmpeg.
  6. Internet exposure: an `internet` listener rejects a caller without passphrase
     or with a wrong `streamid` and logs the reason.
  7. NMOS: IS-05 activation of an egress receiver to a flow that does not exist
     yet → `waiting` → running when the flow appears.
  8. A re-created flow (`tests/integration/reopen.sh`): the writer of the
     egress's flows restarts (same ids, new files); video moves again and audio
     is back within ~1 s, no mapping of the deleted files is left; a new
     activation of the same flow, a deactivation (readers released) and activation
     with the writer restarted in between, and a channel restart open it fresh.
     A steady flow is not reopened in 10 s; a paused writer (flows kept)
     costs exactly one stall reopen of video and audio.
  9. Lip sync after a source restart (`tests/integration/avsync.sh`, marks
     measured by `mxl-srt-avsync-check` on the ingest's MXL output): the MXL
     writer behind an egress → SRT → ingest loop restarts, and an ffmpeg
     sender restarts with a new PTS base; 3 s after either the AV offset is
     back at its value before (within 25 ms and 80 ms).
  10. A source that misses grains (`tests/integration/egress_gaps.sh`): of the
     writer's video grains 20 % are skipped, invalid or 120 ms late; the egress
     sends no slate, keeps its rate, and every AV mark (3 white frames and a
     tone) reaches the ingest behind SRT whole.
- NMOS conformance: AMWA IS-04-01, IS-05-01, IS-05-02, BCP-007-03-01 (script or CI).
- Hardware (documented): NVDEC/NVENC on A4000 and L4; number of concurrent
  1080p50 ingest and egress channels per GPU; end-to-end latency
  (SRT latency + `sync_latency_ms` + codec) measured with the A/V sync pattern of
  mxl-test-player.

---

## 12. Implementation order

1. Skeleton, config, ops endpoints, metrics, CI, Dockerfile with FFmpeg/libsrt.
2. Ingest with CPU decode, progressive only, frame synchroniser, MXL writer.
3. Adaptation matrix on CPU (deinterlace, interlace, scale, colour).
4. NMOS senders; output domain.
5. Egress with CPU encode; NMOS receivers.
6. NVDEC/NVENC and CUDA filters; fallback logic.
7. Backup input/output, audio matrix UI, dashboard, Compose/Kubernetes, docs.

---

## 13. Candidate features (decide before or during implementation)

Not in v1 unless confirmed:

Decided for v1: format conversion (§5.3, §6.2) and multichannel audio (§5.5,
§6.2). Not selected for v1, kept for later:

- SRT socket groups (main/backup bonding in "broadcast" mode).
- SCTE-35 pass-through between TS and MXL data flows.
- Subtitles/teletext (DVB subtitles, teletext pass-through).
- NMOS control of the SRT side (IS-05 with the SRT transport, if defined in the
  AMWA parameter registers for the pinned nmos-cpp).
- HDR (HLG/PQ, BT.2020) passing through to MXL.
- Timecode as ANC (`video/smpte291`) flow from stream timecode.
- Motion-compensated frame-rate conversion.

## 14. Open points

- Which public addresses/ports the network team can provide for internet-facing
  listeners, and whether a dedicated node/interface is required for them.
- Typical channel counts per host for sizing.
